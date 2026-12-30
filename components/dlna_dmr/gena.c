#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_random.h"
#include "freertos/semphr.h"
#include "internal.h"
#include "lwip/sockets.h"
#define NS 9
typedef struct {
  char sid[48], url[384];
  int service;
  int64_t until, retry_at;
  unsigned seq, version, failures;
} subscription;
static subscription subs[NS];
static portMUX_TYPE spin = portMUX_INITIALIZER_UNLOCKED;
static esp_err_t reject(httpd_req_t *r) {
  httpd_resp_set_status(r, "412 Precondition Failed");
  return httpd_resp_sendstr(r, "");
}
esp_err_t subscribe(httpd_req_t *r) {
  char sid[48] = {0}, cb[390] = {0};
  int service = (int)(intptr_t)r->user_ctx;
  bool remove = r->method == HTTP_UNSUBSCRIBE;
  bool fresh = httpd_req_get_hdr_value_str(r, "SID", sid, sizeof sid) != ESP_OK;
  if (fresh) {
    if (remove || httpd_req_get_hdr_value_str(r, "CALLBACK", cb, sizeof cb) ||
        strncasecmp(cb, "<http://", 8))
      return reject(r);
    char *end = strchr(cb, '>');
    if (!end || end - cb >= 384)
      return reject(r);
    *end = 0;
    struct sockaddr_storage addr = {0};
    socklen_t len = sizeof addr;
    char host[20];
    if (getpeername(httpd_req_to_sockfd(r), (struct sockaddr *)&addr, &len))
      return reject(r);
    const void *v4 = NULL;
    if (addr.ss_family == AF_INET)
      v4 = &((struct sockaddr_in *)&addr)->sin_addr;
    else if (addr.ss_family == AF_INET6)
      v4 = &((struct sockaddr_in6 *)&addr)->sin6_addr.s6_addr[12];
    if (!v4 || !inet_ntop(AF_INET, v4, host, sizeof host))
      return reject(r);
    size_t n = strcspn(cb + 8, ":/");
    if (n != strlen(host) || memcmp(host, cb + 8, n))
      return reject(r);
    snprintf(sid, sizeof sid, "uuid:%08lx-71ba-4a37-8194-%08lx1273",
             (unsigned long)esp_random(), (unsigned long)esp_random());
  }
  int64_t now = esp_timer_get_time();
  bool ok = false;
  portENTER_CRITICAL(&spin);
  int reuse = -1;
  if (fresh)
    for (int i = 0; i < NS; i++) {
      if (subs[i].service == service && !strcmp(subs[i].url, cb + 1)) {
        reuse = i;
        break;
      }
    }
  for (int i = 0; i < NS; i++) {
    subscription *p = subs + i;
    if (fresh ? (reuse >= 0 ? i == reuse : p->until <= now)
              : (p->until > now && p->service == service &&
                 !strcmp(p->sid, sid))) {
      if (fresh) {
        *p = (subscription){.service = service};
        strcpy(p->sid, sid);
        strcpy(p->url, cb + 1);
        memcpy(p->url, "http://", 7);
      }
      p->retry_at = 0;
      p->failures = 0;
      p->until = remove ? 0 : now + 1800000000LL;
      ok = true;
      break;
    }
  }
  portEXIT_CRITICAL(&spin);
  if (!ok)
    return reject(r);
  if (!remove) {
    httpd_resp_set_hdr(r, "SID", sid);
    httpd_resp_set_hdr(r, "TIMEOUT", "Second-1800");
  }
  return httpd_resp_sendstr(r, "");
}
typedef struct {
  char xml[640], body[2048];
  player_info_t latest, old;
  subscription copy;
} event_buffers;
static event_buffers *mem;
static bool notify(subscription *sub, player_info_t *p) {
  char seq[16], *xml = mem->xml, *body = mem->body;
  snprintf(seq, sizeof seq, "%u", sub->seq);
  if (sub->service == 0) {
    unsigned sec = p->position_ms / 1000;
    unsigned track = p->state != PLAYER_IDLE;
    snprintf(
        xml, sizeof mem->xml,
        "<Event xmlns=\"urn:schemas-upnp-org:metadata-1-0/AVT/\"><InstanceID "
        "val=\"0\"><TransportState val=\"%s\"/><TransportStatus "
        "val=\"%s\"/><TransportPlaySpeed val=\"1\"/><NumberOfTracks val=\"%u\"/>"
        "<CurrentTrack val=\"%u\"/><CurrentTrackDuration val=\"%02u:%02u:%02u\"/>"
        "<RelativeTimePosition val=\"%02u:%02u:%02u\"/>"
        "<AbsoluteTimePosition val=\"%02u:%02u:%02u\"/></InstanceID></Event>",
        transport(p), p->state == PLAYER_ERROR ? "ERROR_OCCURRED" : "OK",
        track, track,
        (unsigned)p->duration_ms / 3600000,
        (unsigned)p->duration_ms / 60000 % 60,
        (unsigned)p->duration_ms / 1000 % 60,
        sec / 3600, sec / 60 % 60, sec % 60,
        sec / 3600, sec / 60 % 60, sec % 60);
  } else
    snprintf(
        xml, sizeof mem->xml,
        "<Event xmlns=\"urn:schemas-upnp-org:metadata-1-0/RCS/\"><InstanceID "
        "val=\"0\"><Volume channel=\"Master\" val=\"%u\"/><Mute "
        "channel=\"Master\" val=\"%d\"/></InstanceID></Event>",
        p->volume, p->mute);
#define BEGIN                                                                  \
  "<?xml version=\"1.0\"?><e:propertyset "                                     \
  "xmlns:e=\"urn:schemas-upnp-org:event-1-0\"><e:property>"
#define FINISH "</e:property></e:propertyset>"
  if (sub->service == 2)
    strcpy(
        body, BEGIN
        "<SourceProtocolInfo/></e:property><e:property><SinkProtocolInfo>" PROTO
        "</SinkProtocolInfo></e:property><e:property><CurrentConnectionIDs>0</"
        "CurrentConnectionIDs>" FINISH);
  else {
    char *escaped = escape(xml);
    if (!escaped)
      return false;
    snprintf(body, sizeof mem->body, BEGIN "<LastChange>%s</LastChange>" FINISH,
             escaped);
    free(escaped);
  }
  esp_http_client_config_t cfg = {.url = sub->url,
                                  .method = HTTP_METHOD_NOTIFY,
                                  .timeout_ms = 800,
                                  .disable_auto_redirect = true};
  esp_http_client_handle_t c = esp_http_client_init(&cfg);
  if (!c)
    return false;
  esp_http_client_set_header(c, "NT", "upnp:event");
  esp_http_client_set_header(c, "NTS", "upnp:propchange");
  esp_http_client_set_header(c, "SID", sub->sid);
  esp_http_client_set_header(c, "SEQ", seq);
  esp_http_client_set_post_field(c, body, strlen(body));
  esp_http_client_set_header(c, "Content-Type", "text/xml; charset=utf-8");
  bool ok = esp_http_client_perform(c) == ESP_OK &&
            esp_http_client_get_status_code(c) / 100 == 2;
  esp_http_client_cleanup(c);
  return ok;
}
void events(void *arg) {
  while (!(mem = heap_caps_calloc(1, sizeof(*mem),
                                  MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)))
    vTaskDelay(pdMS_TO_TICKS(1000));
  player_info_t *p = &mem->latest, *old = &mem->old;
  stream_player_watch_end();
  unsigned rev[] = {1, 1, 1};
  int64_t remind_at = 0;
  unsigned reminders = 0;
  for (;;) {
    ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(150));
    stream_player_snapshot(p);
    unsigned previous_end = old->end_event;
    // A background controller may ACK the HTTP callback before its
    // playback service resumes. Reannounce only the unchanged natural end.
    int64_t tick = esp_timer_get_time();
    if (p->state != PLAYER_STOPPED || !p->duration_ms ||
        p->position_ms != p->duration_ms || old->track != p->track) {
      remind_at = 0;
    } else if (previous_end != p->end_event) {
      reminders = 0;
      remind_at = tick + 3500000;
    } else if (remind_at && tick >= remind_at) {
      ++rev[0];
      remind_at = ++reminders == 1 ? tick + 8500000 : 0;
      ESP_LOGI("gena", "still at EOF; refresh %u", reminders);
    }
    if (p->end_event != old->end_event || p->state != old->state ||
        p->track != old->track || p->duration_ms != old->duration_ms)
      rev[0]++;
    if (p->mute != old->mute || p->volume != old->volume)
      rev[1]++;
    *old = *p;
    for (int i = 0; i < NS; i++) {
      subscription *copy = &mem->copy;
      subscription *sub = &subs[i];
      int64_t now = esp_timer_get_time();
      portENTER_CRITICAL(&spin);
      bool send = sub->until > now && sub->version != rev[sub->service] &&
                  (now >= sub->retry_at ||
                   (sub->service == 0 && p->end_event != previous_end));
      if (send) {
        *copy = *sub;
      }
      portEXIT_CRITICAL(&spin);
      if (send) {
        bool ok = notify(copy, p);
        if (copy->service == 0 &&
            (!ok || copy->failures || previous_end != p->end_event ||
             p->state == PLAYER_STOPPED))
          ESP_LOGI("gena", "%s seq=%u retry=%u delivered=%d", transport(p),
                   copy->seq, copy->failures, ok);
        portENTER_CRITICAL(&spin);
        if (!strcmp(sub->sid, copy->sid)) {
          if (ok) {
            sub->failures = 0;
            sub->retry_at = 0;
            sub->version = rev[sub->service];
            if (++sub->seq == 0)
              sub->seq = 1;
          } else {
            // A sleeping phone may miss multiple callbacks. Retry the latest
            // state with the same SEQ until renewal, unsubscribe or expiry.
            if (sub->failures < 6)
              sub->failures++;
            sub->retry_at = esp_timer_get_time() + (250000LL << sub->failures);
          }
        }
        portEXIT_CRITICAL(&spin);
      }
    }
  }
}

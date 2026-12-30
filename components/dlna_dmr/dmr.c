#include "dmr.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_mac.h"
#include "internal.h"
#include "services.inc"
char uuid[48];
static media_t *m,
    *next; // Only the HTTP server task accesses this scratch copy.
const char *transport(player_info_t *p) {
  static const char *state[] = {"NO_MEDIA_PRESENT", "TRANSITIONING", "PLAYING",
                                "PAUSED_PLAYBACK",  "STOPPED",       "STOPPED"};
  return state[p->state];
}
static esp_err_t get(httpd_req_t *r) {
  httpd_resp_set_type(r, "text/xml; charset=utf-8");
  int i = (int)(intptr_t)r->user_ctx;
  if (i >= 0)
    return httpd_resp_sendstr(r, scpd[i]);
  char *name = escape(CONFIG_SPEAKER_NAME[0] ? CONFIG_SPEAKER_NAME : "ESP32-S3 智能音箱");
  char *body = NULL;
  if (!name)
    return ESP_FAIL;
#define SERVICE(n)                                                             \
  "<service><serviceType>" URN n                                               \
  ":1</serviceType><serviceId>urn:upnp-org:serviceId:" n                       \
  "</serviceId><SCPDURL>/" n ".xml</SCPDURL><controlURL>/upnp/control/" n      \
  "</controlURL><eventSubURL>/upnp/event/" n "</eventSubURL></service>"
  int len = asprintf(
      &body,
      "<?xml version=\"1.0\" encoding=\"utf-8\"?><root "
      "xmlns=\"urn:schemas-upnp-org:device-1-0\" "
      "xmlns:dlna=\"urn:schemas-dlna-org:device-1-0\"><specVersion><major>1</"
      "major><minor>0</minor></specVersion><device><deviceType>" DMR
      "</deviceType><friendlyName>%s</friendlyName><manufacturer>ATK</"
      "manufacturer><modelName>DNESP32S3</modelName><UDN>%s</"
      "UDN><dlna:X_DLNADOC>DMR-1.50</dlna:X_DLNADOC><serviceList>" SERVICE(
          "AVTransport") SERVICE("RenderingControl")
          SERVICE("ConnectionManager") "</serviceList></device></root>",
      name, uuid);
  free(name);
  if (len < 0)
    return ESP_FAIL;
  esp_err_t e = httpd_resp_send(r, body, len);
  free(body);
  return e;
}
#define ENVELOPE                                                               \
  "<?xml version=\"1.0\" encoding=\"utf-8\"?><s:Envelope "                     \
  "xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "                     \
  "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\"><s:Body>"
#define END "</s:Body></s:Envelope>"
static esp_err_t fault(httpd_req_t *r, int code) {
  char b[520];
  httpd_resp_set_status(r, "500 Internal Server Error");
  snprintf(b, sizeof b,
           ENVELOPE
           "<s:Fault><faultcode>s:Client</faultcode><faultstring>UPnPError</"
           "faultstring><detail><UPnPError "
           "xmlns=\"urn:schemas-upnp-org:control-1-0\"><errorCode>%d</"
           "errorCode><errorDescription>%s</errorDescription></UPnPError></"
           "detail></s:Fault>" END,
           code,
           code == 401   ? "Invalid Action"
           : code == 402 ? "Invalid Args"
                         : "Action Failed");
  return httpd_resp_sendstr(r, b);
}
static void hms(char *s, unsigned ms) {
  unsigned t = ms / 1000;
  snprintf(s, 24, "%02u:%02u:%02u", t / 3600, t / 60 % 60, t % 60);
}
#define IS(x) (!strcmp(action, x))
static int dispatch(int i, const char *action, char *body, char **reply) {
  player_info_t p = {0};
  char val[64], dur[24], pos[24];
  if (i == 0 && (IS("Play") || IS("Pause") || IS("Stop") ||
                 IS("Next") || IS("Previous")))
    ESP_LOGI("dmr", "controller: %s", action);
  bool enqueue = IS("SetNextAVTransportURI");
  if (i == 0 && (IS("SetAVTransportURI") || enqueue)) {
    if (field(body, enqueue ? "NextURI" : "CurrentURI", m->uri,
              sizeof m->uri) != 1 ||
        field(body, enqueue ? "NextURIMetaData" : "CurrentURIMetaData", m->meta,
              sizeof m->meta) < 0)
      return 402;
    if (*m->uri &&
        (strpbrk(m->uri, "\r\n") || (strncasecmp(m->uri, "http://", 7) &&
                                     strncasecmp(m->uri, "https://", 8))))
      return 714;
    metadata(m->meta, &p);
    ESP_LOGI("dmr","%s present=%d",action,!!*m->uri);
    if (enqueue)
      return player_queue(m, &p) ? 501 : 0;
    return stream_player_set_uri(m, &p) ? 501 : 0;
  }
  if (i == 0 && IS("Next"))
    return stream_player_next() ? 501 : 0;
  if (i == 0 && IS("Previous"))
    return stream_player_prev() ? 501 : 0;
  if (i == 0 && IS("GetMediaInfo"))
    player_pair(&p, m, next);
  else
    player_media(&p, i == 0 ? m : NULL);
  hms(dur, p.duration_ms);
  hms(pos, p.position_ms);
#define RESP(...) return asprintf(reply, __VA_ARGS__) < 0 ? 501 : 0
  if (i == 0) {
    if (IS("Play"))
      return stream_player_play() ? 701 : 0;
    if (IS("Pause"))
      return stream_player_pause() ? 701 : 0;
    if (IS("Stop"))
      return stream_player_stop() ? 501 : 0;
    if (IS("Seek")) {
      if (field(body, "Unit", val, sizeof val) != 1 ||
          (strcmp(val, "REL_TIME") && strcmp(val, "ABS_TIME")))
        return 710;
      if (field(body, "Target", val, sizeof val) != 1)
        return 402;
      uint32_t t = parse_clock(val);
      ESP_LOGI("dmr", "controller: Seek %u/%u ms", (unsigned)t,
               (unsigned)p.duration_ms);
      return t == UINT32_MAX || stream_player_seek(t) ? 711 : 0;
    }
    if (IS("GetTransportInfo")) {
      RESP("<CurrentTransportState>%s</"
           "CurrentTransportState><CurrentTransportStatus>%s</"
           "CurrentTransportStatus><CurrentSpeed>1</CurrentSpeed>",
           transport(&p), p.state == PLAYER_ERROR ? "ERROR_OCCURRED" : "OK");
    }
    if (IS("GetPositionInfo") || IS("GetMediaInfo")) {
      char *u = escape(m->uri), *md = escape(m->meta);
      int n = -1;
      if (u && md) {
        if (IS("GetPositionInfo"))
          n = asprintf(reply,
                       "<Track>%d</Track><TrackDuration>%s</"
                       "TrackDuration><TrackMetaData>%s</"
                       "TrackMetaData><TrackURI>%s</TrackURI><RelTime>%s</"
                       "RelTime><AbsTime>%s</AbsTime><RelCount>2147483647</"
                       "RelCount><AbsCount>2147483647</AbsCount>",
                       !!*u, dur, md, u, pos, pos);
        else {
          char *nu = escape(next->uri), *nm = escape(next->meta);
          if (nu && nm)
            n = asprintf(
                reply,
                "<NrTracks>%d</NrTracks><MediaDuration>%s</"
                "MediaDuration><CurrentURI>%s</"
                "CurrentURI><CurrentURIMetaData>%s</"
                "CurrentURIMetaData><NextURI>%s</NextURI><NextURIMetaData>%s</"
                "NextURIMetaData><PlayMedium>NETWORK</"
                "PlayMedium><RecordMedium>NOT_IMPLEMENTED</"
                "RecordMedium><WriteStatus>NOT_IMPLEMENTED</WriteStatus>",
                !!*u, dur, u, md, nu, nm);
          free(nu);
          free(nm);
        }
      }
      free(u);
      free(md);
      return n < 0 ? 501 : 0;
    }
    if (IS("GetDeviceCapabilities")) {
      RESP("<PlayMedia>NETWORK</PlayMedia><RecMedia>NOT_IMPLEMENTED</"
           "RecMedia><RecQualityModes>NOT_IMPLEMENTED</RecQualityModes>");
    }
    if (IS("GetTransportSettings")) {
      RESP("<PlayMode>NORMAL</PlayMode><RecQualityMode>NOT_IMPLEMENTED</"
           "RecQualityMode>");
    }
    if (IS("GetCurrentTransportActions")) {
      RESP("<Actions>Play,Pause,Stop,Seek,Next,Previous</Actions>");
    }
  }
  if (i == 1) {
    if (IS("GetMute")) {
      RESP("<CurrentMute>%d</CurrentMute>", p.mute);
    }
    if (IS("GetVolume")) {
      RESP("<CurrentVolume>%d</CurrentVolume>", p.volume);
    }
    if (IS("SetMute")) {
      if (field(body, "DesiredMute", val, sizeof val) != 1)
        return 402;
      bool yes = !strcmp(val, "1") || !strcasecmp(val, "true");
      if (!yes && strcmp(val, "0") && strcasecmp(val, "false"))
        return 402;
      return stream_player_mute(yes) ? 501 : 0;
    }
    if (IS("SetVolume")) {
      if (field(body, "DesiredVolume", val, sizeof val) != 1 || !*val)
        return 402;
      char *end;
      long v = strtol(val, &end, 10);
      if (*end || v < 0 || v > 100)
        return 402;
      return stream_player_volume(v) ? 501 : 0;
    }
  }
  if (i == 2) {
    if (IS("GetProtocolInfo")) {
      RESP("<Source/><Sink>" PROTO "</Sink>");
    }
    if (IS("GetCurrentConnectionIDs")) {
      RESP("<ConnectionIDs>0</ConnectionIDs>");
    }
    if (IS("GetCurrentConnectionInfo")) {
      RESP("<RcsID>0</RcsID><AVTransportID>0</"
           "AVTransportID><ProtocolInfo>http-get:*:audio/%s:*</"
           "ProtocolInfo><PeerConnectionManager/><PeerConnectionID>-1</"
           "PeerConnectionID><Direction>Input</Direction><Status>OK</Status>",
           !strcmp(p.protocol, "AAC")    ? "aac"
           : !strcmp(p.protocol, "M4A")  ? "mp4"
           : !strcmp(p.protocol, "WAV")  ? "wav"
           : !strcmp(p.protocol, "FLAC") ? "flac"
           : !strcmp(p.protocol, "L16")  ? "L16"
                                         : "mpeg");
    }
  }
  return 401;
}
static esp_err_t post(httpd_req_t *r) {
  httpd_resp_set_hdr(r, "EXT", "");
  int retries = 0;
  char hdr[240];
  int i = (int)(intptr_t)r->user_ctx;
  httpd_resp_set_type(r, "text/xml; charset=utf-8");
  if (httpd_req_get_hdr_value_str(r, "SOAPAction", hdr, sizeof hdr))
    return fault(r, 401);
  char *a = strchr(hdr, '#');
  if (!a)
    return fault(r, 401);
  a++;
  a[strcspn(a, "\"' \r\n")] = 0;
  if (r->content_len > 196608)
    return fault(r, 402);
  char *body = malloc(r->content_len + 1);
  if (!body)
    return fault(r, 501);
  size_t off = 0;
  while (off < r->content_len) {
    int n = httpd_req_recv(r, body + off, r->content_len - off);
    if (n == HTTPD_SOCK_ERR_TIMEOUT && retries++ < 3)
      continue;
    if (n <= 0) {
      free(body);
      return ESP_FAIL;
    }
    off += n;
  }
  body[off] = 0;
  char *reply = NULL, *resp = NULL;
  int code = dispatch(i, a, body, &reply);
  free(body);
  if (code)
    return fault(r, code);
  int len = asprintf(&resp,
                     ENVELOPE "<u:%sResponse xmlns:u=\"" URN
                              "%s:1\">%s</u:%sResponse>" END,
                     a, services[i], reply ? reply : "", a);
  free(reply);
  if (len < 0)
    return fault(r, 501);
  esp_err_t e = httpd_resp_send(r, resp, len);
  free(resp);
  return e;
}
esp_err_t dmr_start(void) {
  uint8_t mac[6];
  ESP_RETURN_ON_ERROR(esp_read_mac(mac, ESP_MAC_WIFI_STA), "dmr", "mac");
  snprintf(uuid, sizeof uuid,
           "uuid:7387a110-3a74-4b6f-928a-%02x%02x%02x%02x%02x%02x", mac[0],
           mac[1], mac[2], mac[3], mac[4], mac[5]);
  m = calloc(2, sizeof *m);
  if (m)
    next = m + 1;
  if (!m)
    return ESP_ERR_NO_MEM;
  httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
  cfg.core_id = 0;
  cfg.task_priority = 5;
  cfg.stack_size = 10240;
  cfg.task_caps=MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT;
  cfg.server_port = 8080;
  cfg.max_uri_handlers = 16;
  cfg.lru_purge_enable = true;
  httpd_handle_t h;
  ESP_RETURN_ON_ERROR(httpd_start(&h, &cfg), "dmr", "server");
  httpd_uri_t route = {.uri = "/description.xml",
                       .method = HTTP_GET,
                       .handler = get,
                       .user_ctx = (void *)(intptr_t)-1};
  ESP_RETURN_ON_ERROR(httpd_register_uri_handler(h, &route), "dmr", "desc");
  for (int i = 0; i < 3; i++) {
    char path[72];
    route.uri = path;
    route.user_ctx = (void *)(intptr_t)i;
#define ADD(fmt, method_, func)                                                \
  do {                                                                         \
    snprintf(path, sizeof path, fmt, services[i]);                             \
    route.method = method_;                                                    \
    route.handler = func;                                                      \
    ESP_RETURN_ON_ERROR(httpd_register_uri_handler(h, &route), "dmr",          \
                        "route");                                              \
  } while (0)
    ADD("/%s.xml", HTTP_GET, get);
    ADD("/upnp/control/%s", HTTP_POST, post);
    ADD("/upnp/event/%s", HTTP_SUBSCRIBE, subscribe);
    ADD("/upnp/event/%s", HTTP_UNSUBSCRIBE, subscribe);
  }
  if (xTaskCreatePinnedToCoreWithCaps(ssdp, "ssdp", 4096, NULL, 4, NULL, 0,
                                      MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) !=
          pdPASS ||
      xTaskCreatePinnedToCoreWithCaps(events, "gena", 5120, NULL, 4, NULL, 0,
                                      MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) !=
          pdPASS)
    return ESP_ERR_NO_MEM;
  return ESP_OK;
}

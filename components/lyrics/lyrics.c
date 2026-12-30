#include "lyrics.h"
#include "sdkconfig.h"
#if CONFIG_SPEAKER_LYRICS
#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "mbedtls/base64.h"
#include "wifi_manager.h"
#include <ctype.h>
#include <float.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define LIMIT (192 * 1024)
typedef struct {
  uint32_t ms;
  uint16_t index, serial;
} stamp;
typedef struct {
  uint32_t id;
  unsigned count;
  stamp tags[512];
  char text[28672];
} book;
static book *front, *back;
static SemaphoreHandle_t guard;
static int by_time(const void *a, const void *b) {
  const stamp *l = a, *r = b;
  return l->ms == r->ms ? (int)l->serial - r->serial : (l->ms < r->ms ? -1 : 1);
}
static bool parse(book *b, const char *source) {
  size_t n = strlen(source);
  if (!n || n >= sizeof b->text)
    return false;
  memcpy(b->text, source, n + 1);
  b->count = 0;
  char *save = NULL;
  for (char *p = strtok_r(b->text, "\r\n", &save); p && b->count < 512;
       p = strtok_r(NULL, "\r\n", &save)) {
    unsigned first = b->count;
    while (*p == '[' && isdigit((unsigned char)p[1]) && b->count < 512) {
      char *end;
      unsigned long m = strtoul(p + 1, &end, 10);
      if (m > 999 || *end != ':' || !isdigit((unsigned char)end[1]))
        break;
      unsigned long sec = strtoul(end + 1, &end, 10);
      if (sec >= 60)
        break;
      unsigned ms = 0;
      if (*end == '.' || *end == ':') {
        end++;
        int mul = 100;
        while (isdigit((unsigned char)*end)) {
          ms += (*end++ - '0') * mul;
          mul /= 10;
        }
      }
      if (*end != ']')
        break;
      p = end + 1;
      unsigned idx = b->count++;
      b->tags[idx] = (stamp){(m * 60 + sec) * 1000 + ms, 0, idx};
    }
    while (*p == ' ' || *p == '\t')
      p++;
    if (!*p)
      b->count = first;
    for (unsigned j = first; j < b->count; j++)
      b->tags[j].index = p - b->text;
  }
  qsort(b->tags, b->count, sizeof(stamp), by_time);
  return b->count != 0;
}
static bool use_result(cJSON *item) {
  cJSON *v = cJSON_GetObjectItemCaseSensitive(item, "syncedLyrics");
  return cJSON_IsString(v) && parse(back, v->valuestring);
}
static void encode(char *dst, const char *src) {
  const char *hex = "0123456789ABCDEF";
  while (*src) {
    unsigned char c = *src++;
    if (isalnum(c) || strchr("-._~", c))
      *dst++ = c;
    else {
      *dst++ = '%';
      *dst++ = hex[c >> 4];
      *dst++ = hex[c & 15];
    }
  }
  *dst = 0;
}
static bool valid(uint32_t id) {
  player_info_t p;
  stream_player_snapshot(&p);
  return p.track == id && (p.state == PLAYER_PLAYING ||
                          p.state == PLAYER_BUFFERING ||
                          p.state == PLAYER_PAUSED);
}
static cJSON *request(const char *url, uint32_t id) {
  if (!valid(id))
    return NULL;
  bool secure = !strncasecmp(url, "https://", 8);
  if (!secure && strncasecmp(url, "http://", 7))
    return false;
  char *json = heap_caps_malloc(LIMIT + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!json)
    return false;
  esp_http_client_config_t cfg = {.url = url,
                                  .timeout_ms = 4500,
                                  .crt_bundle_attach =
                                      secure ? esp_crt_bundle_attach : NULL,
                                  .user_agent = "DNESP32S3-DMR/2.0",
                                  .buffer_size_tx = 2048,
                                  .buffer_size = 3072};
  esp_http_client_handle_t c = esp_http_client_init(&cfg);
  size_t n = 0;

  if (c && !esp_http_client_open(c, 0)) {
    int64_t size = esp_http_client_fetch_headers(c);
    if (esp_http_client_get_status_code(c) == 200 && size <= LIMIT) {
      while (n < LIMIT && valid(id)) {
        int got = esp_http_client_read(c, json + n,
                                       LIMIT - n > 4096 ? 4096 : LIMIT - n);
        if (got <= 0)
          break;
        n += got;
        if (size > 0 && n == size)
          break;
      }
    }
  }
  if (c)
    esp_http_client_cleanup(c);
  json[n] = 0;
  cJSON *root = n && valid(id) ? cJSON_Parse(json) : NULL;
  free(json);
  return root;
}
static bool query(const char *url, uint32_t id) {
  bool ok = false;
  cJSON *root = request(url, id);
  if (root) {
    if (cJSON_IsArray(root)) {
      player_info_t current;
      stream_player_snapshot(&current);
      // Prefer closest known duration. Keep JSON order for ties. Discard only
      // malformed candidates, never an earlier successful parse.
      while (!ok && current.track == id) {
        cJSON *item, *best = NULL;
        double best_delta = DBL_MAX;
        cJSON_ArrayForEach(item, root) {
          cJSON *line = cJSON_GetObjectItemCaseSensitive(item, "syncedLyrics");
          if (!cJSON_IsString(line) || !*line->valuestring)
            continue;
          cJSON *dur = cJSON_GetObjectItemCaseSensitive(item, "duration");
          double delta = 0;
          if (current.duration_ms)
            delta = cJSON_IsNumber(dur) && dur->valuedouble > 0
                        ? fabs(dur->valuedouble - current.duration_ms / 1000.0)
                        : DBL_MAX;
          if (!best || delta < best_delta) {
            best = item;
            best_delta = delta;
          }
        }
        if (!best)
          break;
        ok = use_result(best);
        if (!ok)
          cJSON_DeleteItemFromObjectCaseSensitive(best, "syncedLyrics");
      }
    } else
      ok = use_result(root);
    cJSON_Delete(root);
  }
  return ok;
}
static void normalize(char *s) {
  const char *pairs[][2] = {{"(", ")"}, {"[", "]"}, {"（", "）"}, {"【", "】"}};
  for (int n = 0; n < 4; n++) {
    size_t len = strlen(s);
    while (len && isspace((unsigned char)s[len - 1]))
      s[--len] = 0;
    bool changed = false;
    for (int j = 0; j < 4; j++) {
      size_t tail = strlen(pairs[j][1]);
      if (len <= tail || strcmp(s + len - tail, pairs[j][1]))
        continue;
      char *last = NULL;
      for (char *q = s; (q = strstr(q, pairs[j][0])); q++)
        last = q;
      if (last && last > s) {
        *last = 0;
        changed = true;
        break;
      }
    }
    if (!changed)
      break;
  }
}
typedef struct {
  char title[576], artist[384], url[1536], clean[192], token[768];
  unsigned char decoded[28672];
} search_buffers;
static const char *string_field(cJSON *obj, const char *key) {
  return cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(obj, key));
}
static bool kugou(search_buffers *m, player_info_t *p, bool with_artist) {
  const char *a = with_artist ? m->artist : "";
  int n = snprintf(
      m->url, sizeof m->url,
      "http://krcs.kugou.com/search?ver=1&client=mobi&man=yes&keyword=%s%s%s",
      a, *a ? "%20-%20" : "", m->title);
  if (n < 0 || n + 32 >= sizeof m->url)
    return false;
  if (p->duration_ms)
    snprintf(m->url + n, sizeof m->url - n, "&duration=%lu",
             (unsigned long)p->duration_ms);
  cJSON *root = request(m->url, p->track);
  if (!root)
    return false;
  cJSON *candidates = cJSON_GetObjectItemCaseSensitive(root, "candidates"),
        *item, *best = NULL;
  double delta = DBL_MAX;
  cJSON_ArrayForEach(item, candidates) {
    cJSON *id = cJSON_GetObjectItemCaseSensitive(item, "id");
    const char *key = string_field(item, "accesskey");
    if (!key || !*key || strlen(key) > 255 ||
        (!cJSON_IsString(id) && !cJSON_IsNumber(id)))
      continue;
    cJSON *dur = cJSON_GetObjectItemCaseSensitive(item, "duration");
    double ms = cJSON_IsString(dur) ? strtod(dur->valuestring, NULL)
                                    : cJSON_GetNumberValue(dur);
    double diff = !p->duration_ms ? 0
                  : ms > 0        ? fabs(ms - p->duration_ms)
                                  : DBL_MAX;
    if (!best || diff < delta) {
      best = item;
      delta = diff;
    }
  }
  bool ok = false;
  if (best) {
    cJSON *id = cJSON_GetObjectItemCaseSensitive(best, "id");
    char number[32];
    const char *value = cJSON_GetStringValue(id);
    if (!value) {
      snprintf(number, sizeof number, "%.0f", id->valuedouble);
      value = number;
    }
    if (*value && strlen(value) < sizeof number &&
        strspn(value, "0123456789") == strlen(value)) {
      encode(m->token, string_field(best, "accesskey"));
      snprintf(
          m->url, sizeof m->url,
          "http://lyrics.kugou.com/"
          "download?ver=1&client=pc&id=%s&accesskey=%s&fmt=lrc&charset=utf8",
          value, m->token);
      ok = true;
    }
  }
  cJSON_Delete(root);
  if (!ok || !valid(p->track))
    return false;
  root = request(m->url, p->track);
  const char *data = string_field(root, "content");
  size_t size = 0;
  ok =
      data && !mbedtls_base64_decode(m->decoded, sizeof m->decoded - 1, &size,
                                     (const unsigned char *)data, strlen(data));
  if (ok) {
    m->decoded[size] = 0;
    char *lrc = (char *)m->decoded;
    if (!strncmp(lrc, "\xef\xbb\xbf", 3))
      lrc += 3;
    ok = parse(back, lrc);
  }
  cJSON_Delete(root);
  return ok;
}
static void worker(void *arg) {
  search_buffers *mem = arg;
  uint32_t seen = 0;
  player_info_t p;
  char *title = mem->title, *artist = mem->artist, *url = mem->url;
  for (;;) {
    vTaskDelay(pdMS_TO_TICKS(200));
    stream_player_snapshot(&p);
    // A URI alone may be rejected by the decoder or replaced during a skip.
    // Wait for actual PCM output before starting any lyric connections.
    if (seen == p.track || p.state != PLAYER_PLAYING || !p.position_ms ||
        !wifi_manager_connected())
      continue;
    seen = p.track;
    if (!p.title[0])
      continue;
    char *sep = strstr(p.title, " - ");
    if (!*p.artist && sep && sep > p.title && sep[3]) {
      *sep = 0;
      strlcpy(p.artist, p.title, sizeof p.artist);
      memmove(p.title, sep + 3, strlen(sep + 3) + 1);
    }
    encode(artist, p.artist);
    strlcpy(mem->clean, p.title, sizeof mem->clean);
    normalize(mem->clean);
    int variants = *mem->clean && strcmp(mem->clean, p.title) ? 2 : 1;
    bool hit = false;
    for (int i = 0; i < variants && !hit && valid(seen); i++) {
      encode(title, i ? mem->clean : p.title);
      hit = kugou(mem, &p, true);
    }
    if (!hit && *artist && valid(seen))
      hit = kugou(mem, &p, false);
    const char *source = "kugou";
    if (!hit && valid(seen)) {
      ESP_LOGI("lyrics", "kugou miss, fallback lrclib");
      source = "lrclib";
      for (int k = 0; k < variants * 2 && !hit && valid(seen); k++) {
        encode(title, k >= 2 ? mem->clean : p.title);
        int n = (k & 1) ? snprintf(url, sizeof mem->url, "%s/search?q=%s%%20%s",
                                   CONFIG_SPEAKER_LRC_BASE, title, artist)
                        : snprintf(url, sizeof mem->url,
                                   "%s/get?track_name=%s&artist_name=%s",
                                   CONFIG_SPEAKER_LRC_BASE, title, artist);
        if (n > 0 && n < sizeof mem->url)
          hit = query(url, seen);
      }
      if (!hit && valid(seen))
        ESP_LOGI("lyrics", "lrclib miss");
    }
    if (hit && valid(seen)) {
      back->id = seen;
      xSemaphoreTake(guard, portMAX_DELAY);
      book *tmp = front;
      front = back;
      back = tmp;
      xSemaphoreGive(guard);
      ESP_LOGI("lyrics", "%s hit (%u lines)", source, front->count);
    }
  }
}
bool lyrics_view(const player_info_t *p, lyric_lines *out) {
  if (!guard || !xSemaphoreTake(guard, portMAX_DELAY))
    return false;
  bool ok = front->id == p->track && front->count;
  if (ok) {
    unsigned lo = 0, hi = front->count;
    while (lo < hi) {
      unsigned mid = (lo + hi) / 2;
      if (front->tags[mid].ms <= p->position_ms)
        lo = mid + 1;
      else
        hi = mid;
    }
    int cur = (int)lo - 1;
    if (out->track != p->track || out->index != cur || !out->cached) {
      out->track = p->track;
      out->index = cur;
      out->cached = true;
      strlcpy(out->full, cur >= 0 ? front->text + front->tags[cur].index : "",
              sizeof out->full);
      for (int row = 0; row < 5; row++) {
        int index = cur + row - 2;
        strlcpy(out->line[row],
                index >= 0 && index < (int)front->count
                    ? front->text + front->tags[index].index
                    : "",
                sizeof out->line[row]);
      }
    }
    out->begin = cur >= 0 ? front->tags[cur].ms : 0;
    out->end = lo < front->count ? front->tags[lo].ms : p->duration_ms;
    if (out->end <= out->begin)
      out->end = out->begin + 4000;
  }
  xSemaphoreGive(guard);
  return ok;
}
esp_err_t lyrics_start(void) {
  front =
      heap_caps_calloc(2, sizeof(book), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!front)
    return ESP_ERR_NO_MEM;
  back = front + 1;
  guard = xSemaphoreCreateMutex();
  if (!guard)
    return ESP_ERR_NO_MEM;
  search_buffers *search =
      heap_caps_malloc(sizeof(*search), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!search)
    return ESP_ERR_NO_MEM;
  // Share CPU0 with IDLE0 even during a synchronous HTTPS handshake.
  if (xTaskCreatePinnedToCoreWithCaps(worker, "lyrics", 8192, search,
                                      tskIDLE_PRIORITY, NULL, 0,
                                      MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) !=
      pdPASS) {
    free(search);
    return ESP_ERR_NO_MEM;
  }
  return ESP_OK;
}
#else
esp_err_t lyrics_start(void) { return ESP_OK; }
bool lyrics_view(const player_info_t *p, lyric_lines *out) { return false; }
#endif

#include "audio_bus.h"
#include "dsp.h"
#include "esp_timer.h"
#include "voice_prompts.h"
#include <stdatomic.h>
static int64_t ending;

#include "audio_codec.h"
#include "board_audio.h"
#include "decoder.h"
#include "esp_check.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "sdkconfig.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#define CAP (384 * 1024)
#define LOCK() xSemaphoreTake(mu, portMAX_DELAY)
#define UNLOCK() xSemaphoreGive(mu)
static SemaphoreHandle_t mu;
static player_info_t s;
static media_t *media;
static TaskHandle_t end_listener;
void stream_player_watch_end(void) {
  LOCK();
  end_listener = xTaskGetCurrentTaskHandle();
  UNLOCK();
}
static char *url;
static uint8_t *ring, *chunk;
static size_t head, used;
static unsigned generation, ready;
static bool active, eof, failed, audible, pa_on, is_ducked;
static atomic_bool prompt_busy;
static session_t feed;
static format_info known;
static esp_err_t safe_set_sample_rate(uint32_t rate) {
  if (audio_bus_sample_rate() == rate)
    return ESP_OK;
  if (audible) {
    (void)audio_codec_mute(true);
    audible = false;
    vTaskDelay(pdMS_TO_TICKS(55));
  }
  if (pa_on) {
    (void)board_audio_speaker_enable(false);
    pa_on = false;
    vTaskDelay(pdMS_TO_TICKS(12));
  }
  return audio_bus_set_sample_rate(rate);
}

static esp_err_t output(void) {
  bool want_unmute =
      !ending && active && s.state == PLAYER_PLAYING && !s.mute && s.volume;
  // Keep PA powered through brief mid-song buffering dips to avoid click/pop.
  bool keep_pa = !ending && active &&
                 (s.state == PLAYER_PLAYING || s.state == PLAYER_BUFFERING) &&
                 !s.mute && s.volume;
  esp_err_t e = ESP_OK;
  if (!want_unmute && audible) {
    e = audio_codec_mute(true);
    audible = false;
    if (!e && !keep_pa && pa_on)
      vTaskDelay(pdMS_TO_TICKS(55));
  }
  if (!e && !keep_pa && pa_on) {
    e = board_audio_speaker_enable(false);
    if (!e)
      pa_on = false;
  }
  if (!e)
    e = audio_codec_set_output_volume(s.volume);
  if (!e && want_unmute) {
    if (!pa_on) {
      e = audio_codec_mute(true);
      if (!e)
        e = board_audio_speaker_enable(true);
      if (!e) {
        pa_on = true;
        vTaskDelay(pdMS_TO_TICKS(18));
      }
    }
    if (!e && !audible) {
      e = audio_codec_mute(false);
      if (!e)
        audible = true;
    }
  }
  if (e) {
    audio_codec_mute(true);
    board_audio_speaker_enable(false);
    audible = false;
    pa_on = false;
    ESP_LOGE("player", "codec output: %s", esp_err_to_name(e));
  }
  return e;
}
void player_media(player_info_t *p, media_t *m) {
  LOCK();
  *p = s;
  if (m)
    *m = *media;
  UNLOCK();
}
void stream_player_snapshot(player_info_t *p) { player_media(p, NULL); }
static void restart(bool run, player_state_t state, uint32_t pos) {
  ending = 0;
  ++generation;
  ready = 0;
  active = run;
  eof = failed = false;
  used = head = 0;
  s.state = state;
  s.position_ms = pos;
  output();
  if (!run && !atomic_load(&prompt_busy))
    ESP_ERROR_CHECK_WITHOUT_ABORT(safe_set_sample_rate(16000));
}
// History includes the cursor. A new external selection truncates only the
// forward branch.
#define HISTORY 15
typedef struct {
  media_t m;
  player_info_t info;
} entry;
static entry *history, *queued;
static unsigned first, total, cursor;
static entry *at(unsigned i) { return history + (first + i) % HISTORY; }
static void select_track(entry *e, bool start) {
  unsigned id = s.track + 1, end_event = s.end_event;
  uint8_t volume = s.volume;
  bool mute = s.mute;
  *media = e->m;
  s = e->info;
  s.track = id;
  s.end_event = end_event;
  s.volume = volume;
  s.mute = mute;
  known = (format_info){0};
  restart(start,
          start         ? PLAYER_BUFFERING
          : *media->uri ? PLAYER_STOPPED
                        : PLAYER_IDLE,
          0);
}
static void append(const media_t *m, const player_info_t *info, bool start) {
  if (total)
    total = cursor + 1;
  if (total == HISTORY) {
    first = (first + 1) % HISTORY;
    total--;
  }
  cursor = total++;
  entry *e = at(cursor);
  e->m = *m;
  e->info = *info;
  select_track(e, start);
}
esp_err_t stream_player_set_uri(const media_t *m, const player_info_t *info) {
  LOCK();
  queued->m.uri[0] = 0;
  if (!*m->uri) {
    first = total = cursor = 0;
    queued->info = (player_info_t){0};
    queued->m.meta[0] = 0;
    select_track(queued, false);
  } else {
    append(m, info, false);
  }
  UNLOCK();
  return ESP_OK;
}
esp_err_t player_queue(const media_t *m, const player_info_t *info) {
  LOCK();
  queued->m = *m;
  queued->info = *info;
  UNLOCK();
  return ESP_OK;
}
static entry *following(void) {
  return cursor + 1 < total ? at(cursor + 1) : *queued->m.uri ? queued : NULL;
}
void player_pair(player_info_t *p, media_t *m, media_t *next) {
  LOCK();
  *p = s;
  *m = *media;
  entry *e = following();
  if (e)
    *next = e->m;
  else
    next->uri[0] = next->meta[0] = 0;
  UNLOCK();
}
static void advance(void) {
  entry *e = following();
  if (!e) {
    // Identical to a successful EOF: invalidate the stream session before
    // notification.
    restart(false, *media->uri ? PLAYER_STOPPED : PLAYER_IDLE,
            *media->uri ? s.duration_ms : 0);
    if (*media->uri) {
      s.end_event++;
      if (end_listener)
        xTaskNotifyGive(end_listener);
    }
  } else if (e == queued) {
    append(&queued->m, &queued->info, true);
    queued->m.uri[0] = 0;
  } else {
    cursor++;
    select_track(e, true);
  }
}
esp_err_t stream_player_next(void) {
  LOCK();
  if (following() || !*media->uri)
    advance();
  else {
    restart(false, PLAYER_PLAYING,
            s.duration_ms > 1000 ? s.duration_ms - 1000 : s.duration_ms);
    ending = esp_timer_get_time();
  }
  UNLOCK();
  return ESP_OK;
}
esp_err_t stream_player_prev(void) {
  LOCK();
  if (total) {
    if (cursor)
      cursor--;
    select_track(at(cursor), true);
  }
  UNLOCK();
  return ESP_OK;
}
esp_err_t stream_player_play(void) {
  LOCK();
  esp_err_t e = ESP_OK;
  if (!*media->uri)
    e = ESP_ERR_INVALID_STATE;
  else if (!active)
    restart(true, PLAYER_BUFFERING,
            s.duration_ms && s.position_ms >= s.duration_ms ? 0
                                                            : s.position_ms);
  else if (s.state == PLAYER_PAUSED)
    s.state = PLAYER_BUFFERING;
  UNLOCK();
  return e;
}
esp_err_t stream_player_pause(void) {
  LOCK();
  bool ok = active || ending;
  if (ok) {
    ending = 0;
    s.state = PLAYER_PAUSED;
    output();
    if (!atomic_load(&prompt_busy))
      ESP_ERROR_CHECK_WITHOUT_ABORT(safe_set_sample_rate(16000));
  }
  UNLOCK();
  return ok ? ESP_OK : ESP_ERR_INVALID_STATE;
}
esp_err_t stream_player_stop(void) {
  LOCK();
  restart(false, *media->uri ? PLAYER_STOPPED : PLAYER_IDLE, 0);
  UNLOCK();
  return ESP_OK;
}
esp_err_t stream_player_seek(uint32_t ms) {
  LOCK();
  if (!*media->uri) {
    UNLOCK();
    return ESP_ERR_INVALID_STATE;
  }
  if (s.duration_ms && ms > s.duration_ms)
    ms = s.duration_ms;
  restart(active,
          !active                    ? PLAYER_STOPPED
          : s.state == PLAYER_PAUSED ? PLAYER_PAUSED
                                     : PLAYER_BUFFERING,
          ms);
  UNLOCK();
  return ESP_OK;
}
esp_err_t stream_player_seek_rel(int32_t delta_ms) {
  LOCK();
  if (!*media->uri) {
    UNLOCK();
    return ESP_ERR_INVALID_STATE;
  }
  int64_t target = (int64_t)s.position_ms + (int64_t)delta_ms;
  if (target < 0)
    target = 0;
  if (s.duration_ms > 2000 && target > (int64_t)s.duration_ms - 2000)
    target = (int64_t)s.duration_ms - 2000;
  else if (s.duration_ms && target > (int64_t)s.duration_ms)
    target = s.duration_ms;
  restart(active,
          !active                    ? PLAYER_STOPPED
          : s.state == PLAYER_PAUSED ? PLAYER_PAUSED
                                     : PLAYER_BUFFERING,
          (uint32_t)target);
  UNLOCK();
  return ESP_OK;
}
esp_err_t stream_player_volume(uint8_t vol) {
  LOCK();
  s.volume = vol > 100 ? 100 : vol;
  esp_err_t e = output();
  UNLOCK();
  return e;
}
esp_err_t stream_player_mute(bool mute) {
  LOCK();
  s.mute = mute;
  esp_err_t e = output();
  UNLOCK();
  return e;
}
static bool current(unsigned id) {
  LOCK();
  bool ok = id == generation && active;
  UNLOCK();
  return ok;
}
// Producer and consumer check the session id under the same lock as every ring
// transfer.
static bool push(unsigned id, size_t len) {
  size_t i = 0;
  while (i < len) {
    LOCK();
    if (id != generation || !active) {
      UNLOCK();
      return false;
    }
    size_t tail = (head + used) % CAP, n = len - i;
    if (n > CAP - used)
      n = CAP - used;
    if (n > CAP - tail)
      n = CAP - tail;
    memcpy(ring + tail, chunk + i, n);
    used += n;
    i += n;
    UNLOCK();
    if (!n)
      vTaskDelay(5);
  }
  return true;
}
size_t pull(session_t *d, void *dst, size_t len) {
  size_t i = 0;
  while (i < len) {
    LOCK();
    if (d->id != generation || !active) {
      UNLOCK();
      return 0;
    }
    size_t n = len - i;
    if (n > used)
      n = used;
    if (n > CAP - head)
      n = CAP - head;
    if (n) {
      if (dst)
        memcpy((uint8_t *)dst + i, ring + head, n);
      head = (head + n) % CAP;
      used -= n;
      i += n;
    }
    bool end = eof && !used;
    if (!n && !end && s.state == PLAYER_PLAYING) {
      s.state = PLAYER_BUFFERING;
      output();
    }
    UNLOCK();
    if (end)
      break;
    if (!n)
      vTaskDelay(4);
  }
  return i;
}
bool emit(session_t *d, int16_t *pcm, unsigned count, uint64_t frame) {
  format_info *f = &d->fmt;
  if (f->rate < 8000 || f->rate > 48000 || f->channels < 1 || f->channels > 2)
    return false;
  uint64_t goal = (uint64_t)d->target * f->rate / 1000;
  if (frame + count <= goal) {
    if ((frame / 512) % 8 == 0)
      vTaskDelay(1);
    return current(d->id);
  }
  if (frame < goal) {
    unsigned skip = goal - frame;
    pcm += skip * f->channels;
    count -= skip;
    frame += skip;
  }
  for (;;) {
    LOCK();
    if (d->id != generation || !active) {
      UNLOCK();
      return false;
    }
    if (s.state != PLAYER_PAUSED && !atomic_load(&prompt_busy))
      break;
    UNLOCK();
    vTaskDelay(10);
  }
  if (s.state != PLAYER_PLAYING || s.rate != f->rate) {
    if (safe_set_sample_rate(f->rate)) {
      UNLOCK();
      return false;
    }
    dsp_fade_in();
    s.rate = f->rate;
    s.bitrate = f->bitrate;
    if (f->duration)
      s.duration_ms = f->duration;
    known = *f;
    strcpy(s.protocol, f->kind == AAC    ? "AAC"
                       : f->kind == M4A  ? "M4A"
                       : f->kind == MP3  ? "MP3"
                       : f->kind == FLAC ? "FLAC"
                       : f->kind == L16  ? "L16"
                                         : "WAV");
    s.state = PLAYER_PLAYING;
    if (output()) {
      UNLOCK();
      return false;
    }
    ESP_LOGI("player", "%s %u Hz %u ch, decoder stack free %u", s.protocol,
             (unsigned)s.rate, (unsigned)f->channels,
             (unsigned)uxTaskGetStackHighWaterMark(NULL));
  }
  UNLOCK();
  if (f->channels == 1)
    for (int i = count - 1; i >= 0; i--) {
      int16_t v = pcm[i];
      pcm[2 * i] = pcm[2 * i + 1] = v;
    }
#ifdef CONFIG_SPEAKER_DSP
  dsp_process(pcm, count, f->rate, d->id, true);
#endif
  // Never wait on DMA under the player lock. Recheck session after each
  // wait, including pause/resume during a large FLAC frame.
  for (unsigned sent = 0; sent < count;) {
    LOCK();
    if (generation != d->id) {
      UNLOCK();
      return false;
    }
    if (s.state == PLAYER_PAUSED || atomic_load(&prompt_busy)) {
      UNLOCK();
      dsp_fade_in();
      vTaskDelay(10);
      continue;
    }
    if (s.state == PLAYER_BUFFERING) {
      if (safe_set_sample_rate(f->rate)) {
        UNLOCK();
        return false;
      }
      dsp_fade_in();
      s.state = PLAYER_PLAYING;
      if (output()) {
        UNLOCK();
        return false;
      }
    }
    size_t written = 0, n = count - sent > 512 ? 512 : count - sent;
    audio_bus_begin_write();
    UNLOCK();
    esp_err_t e = audio_bus_finish_write(pcm + 2 * sent, n * 4, &written, 200);
    if (e || written != n * 4)
      return false;
    sent += n;
  }
  LOCK();
  bool ok = d->id == generation;
  if (ok)
    s.position_ms = (frame + count) * 1000 / f->rate;
  UNLOCK();
  return ok;
}
typedef struct {
  uint64_t start;
  char type[128];
} headers_t;
static esp_err_t header(esp_http_client_event_t *ev) {
  if (ev->event_id == HTTP_EVENT_ON_HEADER) {
    headers_t *a = ev->user_data;
    if (!strcasecmp(ev->header_key, "Content-Range") &&
        !strncasecmp(ev->header_value, "bytes ", 6))
      a->start = strtoull(ev->header_value + 6, NULL, 10);
    if (!strcasecmp(ev->header_key, "Content-Type"))
      strlcpy(a->type, ev->header_value, sizeof a->type);
  }
  return ESP_OK;
}
// Each attempt starts from the original URI, since redirect targets can expire.
// cursor counts only committed bytes; feed and the decoder survive retries.
static bool attempt(session_t *d, uint64_t *cursor, bool *started) {
  headers_t h = {0};
  esp_http_client_config_t cfg = {.url = url,
                                  .timeout_ms = 4200,
                                  .buffer_size = 12288,
                                  .buffer_size_tx = 10240,
                                  .crt_bundle_attach = esp_crt_bundle_attach,
                                  .event_handler = header,
                                  .user_data = &h,
                                  .user_agent =
                                      "Mozilla/5.0 ESP32S3 DLNADOC/1.50"};
  esp_http_client_handle_t c = esp_http_client_init(&cfg);
  if (!c)
    return false;
  bool good = false;
  uint64_t start = *cursor;
  for (int tries = 0; tries < 8 && current(d->id); tries++) {
    if (start) {
      char value[48];
      snprintf(value, sizeof value, "bytes=%llu-", (unsigned long long)start);
      esp_http_client_set_header(c, "Range", value);
    } else
      esp_http_client_delete_header(c, "Range");
    h = (headers_t){0};
    if (esp_http_client_open(c, 0))
      break;
    int64_t length = esp_http_client_fetch_headers(c);
    int status = esp_http_client_get_status_code(c);
    ESP_LOGI("player", "HTTP %d, bytes=%lld, offset=%llu", status,
             (long long)length, (unsigned long long)start);
    if (status == 301 || status == 302 || status == 303 || status == 307 ||
        status == 308) {
      if (esp_http_client_set_redirection(c))
        break;
      esp_http_client_close(c);
      continue;
    }
    if (start && (status == 416 || status == 400 ||
                  (status == 206 && h.start != start))) {
      start = 0;
      esp_http_client_close(c);
      continue;
    }
    if ((status != 200 && status != 206) || length < 0 ||
        (status == 206 && h.start != start))
      break;
    if (status == 200)
      start = 0;
    if (!*started) {
      d->offset = start;
      *cursor = start;
      d->length = length > 0 ? (uint64_t)length + start : 0;
      if (!start) {
        d->fmt = (format_info){.duration = d->fmt.duration};
        if (!strncasecmp(h.type, "audio/L16", 9)) {
          char *r = strstr(h.type, "rate="), *ch = strstr(h.type, "channels=");
          d->fmt.kind = L16;
          d->fmt.rate = r ? atoi(r + 5) : 44100;
          d->fmt.channels = ch ? atoi(ch + 9) : 2;
          d->fmt.bits = 16;
          d->fmt.bytes = d->length;
        }
      }
      LOCK();
      if (generation == d->id) {
        feed = *d;
        ready = d->id;
      }
      UNLOCK();
      *started = true;
    }
    uint64_t received = start;
    while (current(d->id)) {
      int n = esp_http_client_read(c, (char *)chunk, 4096);
      if (n <= 0) {
        good = n == 0 && received == *cursor &&
               (d->length ? received == d->length
                          : (!esp_http_client_is_chunked_response(c) ||
                             esp_http_client_is_complete_data_received(c)));
        break;
      }
      // A server may ignore Range. Discard the already committed prefix in this
      // case.
      size_t drop =
          received < *cursor
              ? (*cursor - received < (uint64_t)n ? *cursor - received : n)
              : 0;
      received += n;
      if (drop == (size_t)n)
        continue;
      if (drop)
        memmove(chunk, chunk + drop, n - drop);
      if (!push(d->id, n - drop)) {
        break;
      }
      *cursor += n - drop;
      if (d->length && *cursor == d->length) {
        good = true;
        break;
      }
    }
    break;
  }
  esp_http_client_cleanup(c);
  return good;
}
static bool fetch(session_t *d) {
  uint64_t cursor = d->offset;
  bool started = false;
  for (int k = 0; k <= 4; k++) {
    for (int ms = 0;; ms += 50) {
      LOCK();
      bool valid = d->id == generation && active;
      bool pause = s.state == PLAYER_PAUSED;
      UNLOCK();
      if (!valid)
        return false;
      if (!pause && ms >= k * 500) {
        break;
      }
      vTaskDelay(pdMS_TO_TICKS(50));
    }
    if (attempt(d, &cursor, &started))
      return true;
  }
  return false;
}
static void network(void *arg) {
  unsigned seen = 0;
  for (;;) {
    LOCK();
    if (!active || generation == seen) {
      UNLOCK();
      vTaskDelay(15);
      continue;
    }
    seen = generation;
    strcpy(url, media->uri);
    session_t d = {.id = seen, .target = s.position_ms, .fmt = known};
    d.fmt.duration = s.duration_ms;
    UNLOCK();
    format_info *f = &d.fmt;
    if (d.target && f->kind == MP3 && f->duration && f->bytes)
      d.offset = f->start + f->bytes * d.target / f->duration;
    else if (d.target && (f->kind == WAVE || f->kind == L16))
      d.offset = f->start + (uint64_t)d.target * f->rate / 1000 * f->channels *
                                (f->bits / 8);
    bool ok = fetch(&d);
    LOCK();
    if (seen == generation) {
      eof = true;
      failed = !ok;
      if (!ready) {
        active = false;
        s.state = PLAYER_ERROR;
        output();
      }
    }
    UNLOCK();
  }
}
static void consumer(void *arg) {
  for (;;) {
    LOCK();
    if (ending) {
      int64_t dt = esp_timer_get_time() - ending;
      if (dt >= 600000)
        s.position_ms = s.duration_ms;
      if (dt >= 1400000) {
        restart(false, PLAYER_STOPPED, s.duration_ms);
        ++s.end_event;
        if (end_listener)
          xTaskNotifyGive(end_listener);
      }
    }
    if (!active || ready != generation || s.state == PLAYER_PAUSED ||
        (!eof && used < 24576)) {
      UNLOCK();
      vTaskDelay(10);
      continue;
    }
    session_t d = feed;
    UNLOCK();
    bool ok = decode(&d);
    if (ok)
      vTaskDelay(
          pdMS_TO_TICKS(8 * 512 * 1000 / (d.fmt.rate ? d.fmt.rate : 16000)));
    LOCK();
    if (d.id == generation) {
      ESP_LOGI("player", "end at %u ms, ok=%d stack=%u",
               (unsigned)s.position_ms, ok && !failed,
               (unsigned)uxTaskGetStackHighWaterMark(NULL));
      if (ok && !failed && !s.duration_ms && s.position_ms)
        s.duration_ms = s.position_ms;
      if (ok && !failed)
        advance();
      else
        restart(false, PLAYER_ERROR, 0);
    }
    UNLOCK();
  }
}
static void *ext(size_t n) {
  return heap_caps_calloc(1, n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}
esp_err_t stream_player_init(void) {
  mu = xSemaphoreCreateMutex();
  history = ext((HISTORY + 1) * sizeof(entry));
  if (!history)
    return ESP_ERR_NO_MEM;
  queued = history + HISTORY;
  ring = ext(CAP);
  media = ext(sizeof *media);
  url = ext(URL_CAP);
  chunk = ext(4096);
  if (!mu || !ring || !media || !url || !chunk || !decoder_init())
    return ESP_ERR_NO_MEM;
  s.volume = CONFIG_SPEAKER_VOLUME;
  ESP_RETURN_ON_ERROR(audio_bus_init(16000), "player", "i2s");
  ESP_RETURN_ON_ERROR(audio_codec_init(true, true), "player", "codec");
  ESP_RETURN_ON_ERROR(output(), "player", "volume");
  if (xTaskCreatePinnedToCoreWithCaps(network, "fetch", 8192, NULL, 6, NULL, 0,
                                      MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) !=
          pdPASS ||
      xTaskCreatePinnedToCore(consumer, "decode", 16384, NULL, 8, NULL, 1) !=
          pdPASS)
    return ESP_ERR_NO_MEM;
  return ESP_OK;
}

void stream_player_duck(bool on) {
  LOCK();
  is_ducked = on;
  audio_codec_duck(on);
  // Applied smoothly inside prompt_begin/prompt_end while DAC is soft-muted,
  // avoiding abrupt +/-18 dB step pops mid-waveform.
  UNLOCK();
}

static void write_silence_ms(uint32_t rate, unsigned dur_ms) {
  int16_t buf[256 * 2];
  memset(buf, 0, sizeof buf);
  uint32_t total = (uint32_t)((uint64_t)rate * dur_ms / 1000);
  uint32_t done = 0;
  while (done < total) {
    uint32_t n = total - done;
    if (n > 256)
      n = 256;
    size_t written = 0;
    audio_bus_begin_write();
    (void)audio_bus_finish_write(buf, n * 4, &written, 300);
    done += n;
  }
}

static void write_tone_seg(uint32_t rate, float freq_hz, unsigned dur_ms,
                           float amp) {
  int16_t buf[256 * 2];
  uint32_t total = (uint32_t)((uint64_t)rate * dur_ms / 1000);
  uint32_t fade_in = rate / 160;
  uint32_t fade_out = rate / 100;
  if (fade_in < 1)
    fade_in = 1;
  if (fade_out < 1)
    fade_out = 1;
  double phase = 0.0;
  double step = freq_hz > 0.0f ? (6.28318530718 * (double)freq_hz / (double)rate)
                               : 0.0;
  uint32_t done = 0;
  while (done < total) {
    uint32_t n = total - done;
    if (n > 256)
      n = 256;
    for (uint32_t i = 0; i < n; i++) {
      uint32_t idx = done + i;
      float env = 1.0f;
      if (idx < fade_in)
        env = 0.5f - 0.5f * cosf(3.14159265f * (float)idx / (float)fade_in);
      else if (idx + fade_out > total) {
        uint32_t rem = total - idx;
        env = 0.5f - 0.5f * cosf(3.14159265f * (float)rem / (float)fade_out);
      }
      int16_t v = freq_hz > 0.0f ? (int16_t)(sin(phase) * amp * env) : 0;
      buf[2 * i] = v;
      buf[2 * i + 1] = v;
      phase += step;
    }
    size_t written = 0;
    audio_bus_begin_write();
    (void)audio_bus_finish_write(buf, n * 4, &written, 300);
    done += n;
  }
}

static const int8_t ima_index_table[16] = {
    -1, -1, -1, -1, 2, 4, 6, 8, -1, -1, -1, -1, 2, 4, 6, 8,
};
static const int16_t ima_step_table[89] = {
    7,     8,     9,     10,    11,    12,    13,    14,    16,    17,
    19,    21,    23,    25,    28,    31,    34,    37,    41,    45,
    50,    55,    60,    66,    73,    80,    88,    97,    107,   118,
    130,   143,   157,   173,   190,   209,   230,   253,   279,   307,
    337,   371,   408,   449,   494,   544,   598,   658,   724,   796,
    876,   963,   1060,  1166,  1282,  1411,  1552,  1707,  1878,  2066,
    2272,  2499,  2749,  3024,  3327,  3660,  4026,  4428,  4871,  5358,
    5894,  6484,  7132,  7845,  8630,  9493,  10442, 11487, 12635, 13899,
    15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767,
};

typedef struct {
  const uint8_t *data;
  uint32_t total;
  uint32_t pos;
  int32_t pred;
  int index;
} ima_dec_t;

static int16_t ima_next(ima_dec_t *d) {
  if (d->pos >= d->total)
    return 0;
  uint8_t byte = d->data[d->pos >> 1];
  uint8_t code = (d->pos & 1) ? (byte >> 4) : (byte & 0x0F);
  d->pos++;
  int step = ima_step_table[d->index];
  int vpdiff = step >> 3;
  if (code & 4)
    vpdiff += step;
  if (code & 2)
    vpdiff += step >> 1;
  if (code & 1)
    vpdiff += step >> 2;
  if (code & 8)
    d->pred -= vpdiff;
  else
    d->pred += vpdiff;
  if (d->pred > 32767)
    d->pred = 32767;
  else if (d->pred < -32768)
    d->pred = -32768;
  d->index += ima_index_table[code];
  if (d->index < 0)
    d->index = 0;
  else if (d->index > 88)
    d->index = 88;
  return (int16_t)d->pred;
}

typedef struct {
  float hp_x1, hp_y1, lp_y;
  uint32_t total, fade_n;
} voice_cond_t;

static int16_t decode_clean_sample(ima_dec_t *dec, voice_cond_t *c,
                                   uint32_t idx) {
  float x = (float)ima_next(dec);
  // 220 Hz DC/rumble HPF + 5.5 kHz de-hiss LPF @ 16 kHz (clears ADPCM hiss)
  float hp = 0.918f * (c->hp_y1 + x - c->hp_x1);
  c->hp_x1 = x;
  c->hp_y1 = hp;
  c->lp_y += 0.68f * (hp - c->lp_y);
  float v = c->lp_y * 0.72f;
  if (idx < c->fade_n)
    v *= (float)idx / (float)(c->fade_n ? c->fade_n : 1);
  else if (idx + c->fade_n > c->total)
    v *= (float)(c->total - idx) / (float)(c->fade_n ? c->fade_n : 1);
  if (v > 23000.f)
    v = 23000.f;
  else if (v < -23000.f)
    v = -23000.f;
  return (int16_t)lroundf(v);
}

static void write_adpcm_clip(const voice_prompt_clip_t *clip, uint32_t rate) {
  if (!clip || !clip->data || clip->sample_count == 0)
    return;
  ima_dec_t dec = {.data = clip->data, .total = clip->sample_count};
  uint32_t fade_n = 96; // 6 ms fade-in / fade-out @ 16 kHz
  if (fade_n * 2 > clip->sample_count)
    fade_n = clip->sample_count / 2;
  voice_cond_t cond = {.total = clip->sample_count, .fade_n = fade_n};

  int16_t s0 = decode_clean_sample(&dec, &cond, 0);
  int16_t s1 =
      clip->sample_count > 1 ? decode_clean_sample(&dec, &cond, 1) : 0;
  uint32_t src_idx = 0;
  uint32_t out_rate = rate ? rate : VOICE_PROMPT_SAMPLE_RATE;
  // 16.16 fixed-point phase step from 16 kHz source to current I2S rate.
  uint32_t step_fp =
      (uint32_t)(((uint64_t)VOICE_PROMPT_SAMPLE_RATE << 16) / out_rate);
  if (step_fp == 0)
    step_fp = 1;
  // Gentle post-interpolation smoothing when upsampling 16 kHz -> 44.1/48 kHz
  float post_lp = 0.f;
  const bool do_post = (out_rate > 24000);
  const float post_a = do_post ? (1.f - expf(-6.2831853f * 6000.f / (float)out_rate)) : 1.f;
  uint64_t phase = 0;
  int16_t buf[256 * 2];
  unsigned filled = 0;
  while (src_idx < clip->sample_count) {
    uint32_t need = (uint32_t)(phase >> 16);
    while (src_idx < need && src_idx < clip->sample_count) {
      s0 = s1;
      src_idx++;
      s1 = (src_idx + 1 < clip->sample_count)
               ? decode_clean_sample(&dec, &cond, src_idx + 1)
               : 0;
    }
    if (src_idx >= clip->sample_count)
      break;
    uint32_t frac = (uint32_t)(phase & 0xFFFFu);
    float fv = (float)(s0 + (((int32_t)(s1 - s0) * (int32_t)frac) >> 16));
    if (do_post) {
      post_lp += post_a * (fv - post_lp);
      fv = post_lp;
    }
    int16_t iv = (int16_t)lroundf(fv);
    buf[2 * filled] = iv;
    buf[2 * filled + 1] = iv;
    filled++;
    phase += step_fp;
    if (filled == 256) {
      size_t written = 0;
      audio_bus_begin_write();
      (void)audio_bus_finish_write(buf, filled * 4, &written, 300);
      filled = 0;
    }
  }
  if (filled > 0) {
    size_t written = 0;
    audio_bus_begin_write();
    (void)audio_bus_finish_write(buf, filled * 4, &written, 300);
  }
}

static void prompt_begin(uint32_t *out_rate) {
  atomic_store(&prompt_busy, true);
  LOCK();
  uint32_t rate = audio_bus_sample_rate();
  uint8_t prompt_vol = s.volume < 55 ? 55 : s.volume;
  bool was_audible = audible;
  // Soft-mute DAC BEFORE changing gain/ducking so mid-waveform music in DMA
  // never jumps suddenly by +18 dB and pops!
  if (was_audible) {
    (void)audio_codec_mute(true);
    audible = false;
  }
  UNLOCK();

  if (was_audible) {
    // Let ES8388 soft-ramp reach 0V and flush residual music out of DMA ring.
    vTaskDelay(pdMS_TO_TICKS(rate <= 24000 ? 55 : 28));
    write_silence_ms(rate, rate <= 24000 ? 45 : 35);
  }

  LOCK();
  audio_codec_duck(false);
  (void)audio_codec_set_output_volume(prompt_vol);
  if (!pa_on) {
    (void)audio_codec_mute(true);
    if (board_audio_speaker_enable(true) == ESP_OK)
      pa_on = true;
    vTaskDelay(pdMS_TO_TICKS(18));
  }
  (void)audio_codec_mute(false);
  audible = true;
  UNLOCK();

  // Stream clean zeros while ES8388 soft-ramp opens (48 ms @ 16k, 17 ms @ 44.1k)
  write_silence_ms(rate, rate <= 24000 ? 56 : 26);
  *out_rate = rate;
}

static void prompt_end(uint32_t rate) {
  // Flush entire I2S DMA ring so the final syllable finishes completely.
  write_silence_ms(rate, rate <= 24000 ? 200 : 110);

  LOCK();
  // Soft-mute DAC BEFORE restoring music volume/ducking or changing clocks!
  if (audible) {
    (void)audio_codec_mute(true);
    audible = false;
  }
  UNLOCK();
  vTaskDelay(pdMS_TO_TICKS(rate <= 24000 ? 55 : 28));

  LOCK();
  audio_codec_duck(is_ducked);
  (void)audio_codec_set_output_volume(s.volume);
  dsp_fade_in();
  (void)output();
  // Only return I2S clock to 16 kHz when playback is truly inactive/paused,
  // NEVER while a track is actively buffering/playing!
  if (!active || s.state == PLAYER_PAUSED || s.state == PLAYER_STOPPED ||
      s.state == PLAYER_IDLE) {
    ESP_ERROR_CHECK_WITHOUT_ABORT(safe_set_sample_rate(16000));
  }
  atomic_store(&prompt_busy, false);
  UNLOCK();
}

static void speak_number_tenths(int tenths, uint32_t rate) {
  if (tenths < 0) {
    write_adpcm_clip(voice_prompt_get(PROMPT_MINUS), rate);
    tenths = -tenths;
  }
  int whole = tenths / 10;
  int frac = tenths % 10;
  if (whole == 0) {
    write_adpcm_clip(voice_prompt_get(PROMPT_D0), rate);
  } else if (whole < 10) {
    write_adpcm_clip(voice_prompt_get((voice_prompt_id_t)(PROMPT_D0 + whole)),
                     rate);
  } else if (whole < 20) {
    write_adpcm_clip(voice_prompt_get(PROMPT_D10), rate);
    if (whole > 10)
      write_adpcm_clip(
          voice_prompt_get((voice_prompt_id_t)(PROMPT_D0 + (whole - 10))),
          rate);
  } else {
    int tens = whole / 10;
    int ones = whole % 10;
    if (tens > 9)
      tens = 9;
    write_adpcm_clip(voice_prompt_get((voice_prompt_id_t)(PROMPT_D0 + tens)),
                     rate);
    write_adpcm_clip(voice_prompt_get(PROMPT_D10), rate);
    if (ones > 0)
      write_adpcm_clip(voice_prompt_get((voice_prompt_id_t)(PROMPT_D0 + ones)),
                       rate);
  }
  write_adpcm_clip(voice_prompt_get(PROMPT_DOT), rate);
  write_adpcm_clip(voice_prompt_get((voice_prompt_id_t)(PROMPT_D0 + frac)),
                   rate);
  write_adpcm_clip(voice_prompt_get(PROMPT_DEG), rate);
}

void stream_player_play_prompt(player_prompt_t prompt) {
  const voice_prompt_clip_t *clip = voice_prompt_get((voice_prompt_id_t)prompt);
  if (!clip)
    return;
  uint32_t rate = 16000;
  prompt_begin(&rate);
  if (prompt == PLAYER_PROMPT_WAKE) {
    // Crisp gentle "ding" immediately followed by "我在"
    write_tone_seg(rate, 1174.7f, 48, 11000.0f);
    write_silence_ms(rate, 18);
  }
  write_adpcm_clip(clip, rate);
  prompt_end(rate);
}

void stream_player_speak_angle(float x_deg, float y_deg, bool is_level) {
  int x10 = (int)lroundf(x_deg * 10.0f);
  int y10 = (int)lroundf(y_deg * 10.0f);
  if (x10 == 0)
    x10 = 0; // avoid -0.0
  if (y10 == 0)
    y10 = 0;
  uint32_t rate = 16000;
  prompt_begin(&rate);
  write_adpcm_clip(voice_prompt_get(PROMPT_AXIS_X), rate);
  speak_number_tenths(x10, rate);
  write_silence_ms(rate, 150);
  write_adpcm_clip(voice_prompt_get(PROMPT_AXIS_Y), rate);
  speak_number_tenths(y10, rate);
  if (is_level) {
    write_silence_ms(rate, 140);
    write_adpcm_clip(voice_prompt_get(PROMPT_LEVEL_OK), rate);
  }
  prompt_end(rate);
}

#include "audio_bus.h"
#include "dsp.h"
#include "esp_timer.h"
#include "voice_prompts.h"
#include <stdatomic.h>
static int64_t ending, await_next_until;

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
#define CAP (1024 * 1024)
#define CHUNK_SZ 16384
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
static unsigned generation, ready, stat_underruns, stat_ranges;
static uint64_t stat_rx_bytes;
static bool active, eof, failed, is_ducked;
static atomic_bool audible, pa_on;
static atomic_bool prompt_busy;
static session_t feed;
static format_info known;
static uint64_t range_offset;
static bool range_read, no_range;
// Increase the refill margin for repeated stalls, not the initial latency.
static size_t budget(const session_t *d, bool refill) {
  uint64_t bps = d->fmt.bitrate;
  if (!bps && d->length && d->fmt.duration)
    bps = d->length * 8000 / d->fmt.duration;
  if (!bps && d->fmt.kind == L16)
    bps = (uint64_t)d->fmt.rate * 16 * d->fmt.channels;
  if (!bps)
    bps = (d->fmt.kind == FLAC || d->fmt.rate > 48000) ? 2400000 : 128000;
  size_t cap = refill ? 262144 : 131072;
  unsigned ms = !refill ? 500 : stat_underruns > 1 ? 2000 : 1000;
  uint64_t n = bps * ms / 8000;
  return n < 4096 ? 4096 : n > cap ? cap : n;
}
// Only the output worker and a serialized spoken prompt can touch the codec.
// No player state lock is held across hardware I/O, DMA drains or settling.
static TaskHandle_t output_task;
static SemaphoreHandle_t codec_gate;
static uint32_t desired_rate = 16000;
static unsigned requested, applied;
static esp_err_t result;
static void write_silence_ms(uint32_t, unsigned);
static esp_err_t output(void) {
  ++requested;
  xTaskNotifyGive(output_task);
  return ESP_OK;
}
static esp_err_t safe_set_sample_rate(uint32_t hz) {
  desired_rate = hz;
  return output();
}
static esp_err_t quiet(void) {
  if (audible) {
    ESP_RETURN_ON_ERROR(audio_codec_mute(true), "player", "ramp");
    audible = false;
    audio_bus_reference(false);
    vTaskDelay(pdMS_TO_TICKS(5 + 800000 / audio_bus_sample_rate()));
  }
  return ESP_OK;
}
static esp_err_t configure_output(uint32_t hz, bool play, bool phones,
                                  uint8_t vol, bool duck, bool changed) {
  bool switching = audio_bus_sample_rate() != hz;
  if (!play || switching || changed)
    ESP_RETURN_ON_ERROR(quiet(), "player", "mute");
  if (pa_on && (phones || !play || switching)) {
    ESP_RETURN_ON_ERROR(board_audio_speaker_enable(false), "player", "PA off");
    pa_on = false;
    vTaskDelay(pdMS_TO_TICKS(12));
  }
  if (switching)
    ESP_RETURN_ON_ERROR(audio_bus_set_sample_rate(hz), "player", "clock");
  audio_codec_duck(duck);
  ESP_RETURN_ON_ERROR(audio_codec_set_output_volume(vol), "player", "volume");
  if (play && !audible) {
    // Wait out a complete ring of stale PCM even on same-rate reconnects.
    vTaskDelay(pdMS_TO_TICKS(2 + 3072000 / hz));
    if (!phones && !pa_on) {
      ESP_RETURN_ON_ERROR(board_audio_speaker_enable(true), "player", "PA on");
      pa_on = true;
      vTaskDelay(pdMS_TO_TICKS(25));
    }
    ESP_RETURN_ON_ERROR(audio_codec_mute(false), "player", "unmute");
    audible = true;
    audio_bus_reference(!phones);
    dsp_fade_in();
  }
  return ESP_OK;
}
static void audio_control(void *arg) {
  unsigned last = 0;
  bool route = false;
  for (;;) {
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    xSemaphoreTake(codec_gate, portMAX_DELAY);
    LOCK();
    unsigned rev = requested, id = generation;
    bool play =
        active && !ending && s.state == PLAYER_PLAYING && !s.mute && s.volume;
    bool phones = s.phones, duck = is_ducked;
    uint8_t volume = s.volume;
    uint32_t hz = desired_rate;
    UNLOCK();
    esp_err_t e = configure_output(hz, play, phones, volume, duck,
                                   last != id || route != phones);
    if (e) {
      audio_codec_mute(true);
      board_audio_speaker_enable(false);
      audible = pa_on = false;
      audio_bus_reference(false);
    }
    last = id;
    route = phones;
    LOCK();
    applied = rev;
    result = e;
    UNLOCK();
    xSemaphoreGive(codec_gate);
  }
}
void stream_player_phones(bool on) {
  LOCK();
  s.phones = on;
  output();
  UNLOCK();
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
  ending = await_next_until = 0;
  ++generation;
  range_read = no_range = false;
  ready = 0;
  active = run;
  eof = failed = false;
  used = head = 0;
  if (run && s.rate > PLAYER_MAX_RATE)
    s.rate = 0;
  stat_underruns = stat_ranges = 0;
  stat_rx_bytes = 0;
  s.state = state;
  s.position_ms = pos;
  output();
  if (!run)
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
  bool mute = s.mute, phones = s.phones;
  *media = e->m;
  s = e->info;
  s.track = id;
  s.end_event = end_event;
  s.volume = volume;
  s.mute = mute;
  s.phones = phones;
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
  // A controller may deliver its single look-ahead URI just after EOF.
  if (*m->uri && (ending || (await_next_until &&
                             esp_timer_get_time() < await_next_until))) {
    append(&queued->m, &queued->info, true);
    queued->m.uri[0] = 0;
  }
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
      await_next_until = esp_timer_get_time() + 30000000;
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
    stat_rx_bytes += n;
    i += n;
    UNLOCK();
    if (!n)
      vTaskDelay(5);
  }
  return true;
}
// The decoder keeps its codec state while a new HTTP generation replaces the
// producer. Old requests cannot push data or report EOF into the new range.
bool stream_reposition(session_t *d, uint64_t pos) {
  LOCK();
  if (d->id != generation || !active || !d->length || pos >= d->length ||
      (no_range && pos)) {
    UNLOCK();
    return false;
  }
  d->id = ++generation;
  range_read = true;
  range_offset = pos;
  head = used = ready = 0;
  failed = eof = false;
  UNLOCK();
  for (;;) {
    LOCK();
    bool valid = d->id == generation && active;
    bool done = ready == d->id;
    bool exact = done && feed.offset == pos;
    UNLOCK();
    if (!valid || done)
      return valid && exact;
    vTaskDelay(2);
  }
}
static int16_t last_pcm[2]; // decoder task only
static void fade_tail(unsigned id) {
  int16_t tail[2 * 192];
  LOCK();
  if (generation != id || !audible || prompt_busy ||
      s.state != PLAYER_BUFFERING || requested != applied) {
    UNLOCK();
    return;
  }
  audio_bus_begin_write();
  UNLOCK();
  for (int i = 0; i < 192; ++i) {
    tail[2 * i] = last_pcm[0] * (191 - i) / 192;
    tail[2 * i + 1] = last_pcm[1] * (191 - i) / 192;
  }
  size_t written;
  audio_bus_finish_write(tail, sizeof tail, &written, 100);
}
size_t pull(session_t *d, void *dst, size_t len) {
  size_t i = 0;
  bool rebuffering = false;
  while (i < len) {
    LOCK();
    if (d->id != generation || !active) {
      UNLOCK();
      return 0;
    }
    bool end = eof && !used;
    if (rebuffering) {
      size_t target = budget(d, true);
      if (!eof && used < target) {
        UNLOCK();
        vTaskDelay(10);
        continue;
      }
      rebuffering = false;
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
    end = eof && !used;
    if (!n && !end) {
      if (s.state == PLAYER_PLAYING) {
        s.state = PLAYER_BUFFERING;
        stat_underruns++;
        rebuffering = true;
        UNLOCK();
        // DMA auto-clears to silence. Keep clocks and PA steady while
        // waiting; the first new PCM block will fade in on resume.
        fade_tail(d->id);
        continue;
      }
    }
    UNLOCK();
    if (end)
      break;
    if (!n)
      vTaskDelay(5);
  }
  return i;
}
bool emit(session_t *d, int16_t *pcm, unsigned count, uint64_t frame) {
  format_info *f = &d->fmt;
  if (f->rate < 8000 || f->rate > PLAYER_MAX_RATE || f->channels < 1 ||
      f->channels > 2) {
    ESP_LOGW("player", "unsupported stream: rate=%u ch=%u", (unsigned)f->rate,
             (unsigned)f->channels);
    return false;
  }
  unsigned dec = 1;
  while (f->rate / dec > 48000)
    dec *= 2;
  uint32_t hw_rate = f->rate / dec;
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
  if (s.state != PLAYER_PLAYING || s.rate != f->rate ||
      desired_rate != hw_rate) {
    if (safe_set_sample_rate(hw_rate)) {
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
    ESP_LOGI("player", "%s %u Hz (hw %u Hz, %ux) %u ch, decoder stack free %u",
             s.protocol, (unsigned)s.rate, (unsigned)hw_rate, dec,
             (unsigned)f->channels,
             (unsigned)uxTaskGetStackHighWaterMark(NULL));
  }
  bool fold = false;
#ifdef CONFIG_SPEAKER_DSP
  fold = !s.phones;
#endif
  UNLOCK();
  if (f->channels == 1)
    for (int i = count - 1; i >= 0; i--) {
      int16_t v = pcm[i];
      pcm[2 * i] = pcm[2 * i + 1] = v;
    }
  unsigned out_count = dsp_resample(pcm, count, dec, d->id, fold);
  // On unusually expensive streams DMA writes may never block. Leave
  // scheduling time for speech detection and the CPU1 idle task too.
  static int64_t last_yield;
  if (dec > 1 && esp_timer_get_time() - last_yield > 80000) {
    vTaskDelay(1);
    last_yield = esp_timer_get_time();
  }
  static int64_t stat_t0;
  static uint64_t stat_rx0;
  static unsigned stat_gen;
  static int stat_peak;
  for (unsigned i = 0; i < out_count; i++) {
    int v = pcm[2 * i];
    if (v < 0)
      v = -v;
    if (v > stat_peak)
      stat_peak = v;
  }
  int64_t now_us = esp_timer_get_time();
  if (stat_gen != d->id) {
    stat_gen = d->id;
    stat_t0 = now_us;
    stat_rx0 = 0;
    stat_peak = 0;
  } else if (now_us - stat_t0 >= 3000000) {
    LOCK();
    size_t ring_k = used / 1024;
    uint64_t rx_now = stat_rx_bytes;
    unsigned ur = stat_underruns, ranges = stat_ranges;
    uint32_t pos = s.position_ms;
    bool aud = audible, pa = pa_on;
    uint8_t vol = s.volume;
    UNLOCK();
    uint32_t dt_ms = (uint32_t)((now_us - stat_t0) / 1000);
    uint32_t kbps =
        dt_ms ? (uint32_t)(((rx_now - stat_rx0) * 1000) / dt_ms / 1024) : 0;
    ESP_LOGI("player",
             "[stat] pos=%ums %u->%uHz ring=%uK/%uK rx=%uKB/s peak=%d ur=%u "
             "vol=%u aud=%d pa=%d ranges=%u",
             (unsigned)pos, (unsigned)f->rate, (unsigned)hw_rate,
             (unsigned)ring_k, (unsigned)(CAP / 1024), (unsigned)kbps,
             stat_peak, ur, (unsigned)vol, (int)aud, (int)pa, ranges);
    ESP_LOGI("player", "internal free=%u min=%u max_block=%u",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL |
                                               MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL |
                                                       MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL |
                                                        MALLOC_CAP_8BIT));
    stat_t0 = now_us;
    stat_rx0 = rx_now;
    stat_peak = 0;
  }
  // Never wait on DMA under the player lock. Recheck session after each
  // wait, including pause/resume during a large FLAC frame.
  for (unsigned sent = 0; sent < out_count;) {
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
      if (safe_set_sample_rate(hw_rate)) {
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
    if (applied != requested) {
      UNLOCK();
      vTaskDelay(2);
      continue;
    }
    if (result) {
      UNLOCK();
      return false;
    }
    bool speaker = !s.phones;
#ifndef CONFIG_SPEAKER_DSP
    speaker = false;
#endif
    size_t written = 0, n = out_count - sent > 512 ? 512 : out_count - sent;
    audio_bus_begin_write();
    UNLOCK();
    dsp_process(pcm + 2 * sent, n, hw_rate, d->id, speaker);
    last_pcm[0] = pcm[2 * (sent + n) - 2];
    last_pcm[1] = pcm[2 * (sent + n) - 1];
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
  uint64_t start, end, total;
  bool valid, close;
  char type[128];
} headers_t;
static bool parse_range(headers_t *h, const char *p) {
  if (strncasecmp(p, "bytes ", 6))
    return false;
  p += 6;
  char *q;
  h->start = strtoull(p, &q, 10);
  if (q == p || *q != '-')
    return false;
  p = q + 1;
  h->end = strtoull(p, &q, 10);
  if (q == p || *q != '/' || h->end < h->start || h->end == UINT64_MAX)
    return false;
  p = q + 1;
  if (!strcmp(p, "*"))
    return true;
  h->total = strtoull(p, &q, 10);
  return q != p && !*q && h->total > h->end;
}
static esp_err_t header(esp_http_client_event_t *ev) {
  if (ev->event_id == HTTP_EVENT_ON_HEADER) {
    headers_t *a = ev->user_data;
    if (!strcasecmp(ev->header_key, "Content-Range"))
      a->valid = parse_range(a, ev->header_value);
    if (!strcasecmp(ev->header_key, "Connection"))
      a->close = !strcasecmp(ev->header_value, "close");
    if (!strcasecmp(ev->header_key, "Content-Type"))
      strlcpy(a->type, ev->header_value, sizeof a->type);
  }
  return ESP_OK;
}
// Each attempt starts from the original URI, since redirect targets can expire.
// cursor counts only committed bytes; feed and the decoder survive retries.
typedef struct {
  bool started, segmented, fresh, sequential;
} transfer_t;
static bool attempt(session_t *d, uint64_t *cursor, transfer_t *t) {
  headers_t h = {0};
  esp_http_client_config_t cfg = {.url = url,
                                  .timeout_ms = 9000,
                                  .buffer_size = 32768,
                                  .buffer_size_tx = 10240,
                                  .crt_bundle_attach = esp_crt_bundle_attach,
                                  .event_handler = header,
                                  .user_data = &h,
                                  .user_agent =
                                      "Mozilla/5.0 ESP32S3 DLNADOC/1.50"};
  esp_http_client_handle_t c = esp_http_client_init(&cfg);
  if (!c)
    return false;
  bool good = false, reused = false;
  uint64_t start = *cursor;
  for (int tries = 0; tries < 8 && current(d->id);) {
    bool bounded = t->segmented && !t->sequential && start && d->length > start;
    if (start) {
      char value[64];
      if (bounded) {
        uint64_t end = d->length - start > 32768 ? start + 32767 : d->length - 1;
        snprintf(value, sizeof value, "bytes=%llu-%llu",
                 (unsigned long long)start, (unsigned long long)end);
      } else
        snprintf(value, sizeof value, "bytes=%llu-", (unsigned long long)start);
      if (esp_http_client_set_header(c, "Range", value))
        break;
    } else
      esp_http_client_delete_header(c, "Range");
    h = (headers_t){0};
    esp_http_client_set_timeout_ms(c, reused ? 1200 : 9000);
    if (esp_http_client_open(c, 0))
      break;
    int64_t length = esp_http_client_fetch_headers(c);
    int status = esp_http_client_get_status_code(c);
    if (!bounded || status != 206)
      ESP_LOGI("player", "HTTP %d, bytes=%lld, offset=%llu", status,
               (long long)length, (unsigned long long)start);
    if (status == 301 || status == 302 || status == 303 || status == 307 ||
        status == 308) {
      if (esp_http_client_set_redirection(c))
        break;
      esp_http_client_close(c);
      reused = false;
      ++tries;
      continue;
    }
    if (start && (status == 416 || status == 400 ||
                  (status == 206 && (!h.valid || h.start != start)))) {
      if (bounded)
        t->segmented = false;
      else
        start = 0;
      esp_http_client_close(c);
      reused = false;
      ++tries;
      continue;
    }
    if ((status != 200 && status != 206) || length < 0 ||
        (status == 206 && (!h.valid || h.start != start ||
                           (length && h.end - start + 1 != (uint64_t)length))))
      break;
    if (status == 200) {
      if (*cursor)
        t->sequential = true;
      start = 0;
    }
    uint64_t total = status == 206 ? h.total : (uint64_t)length;
    if (t->started && d->length && total && d->length != total)
      break;
    if (bounded && status == 206) {
      LOCK();
      if (generation == d->id)
        ++stat_ranges;
      UNLOCK();
    }
    if (d->range_read && !t->started && !start && *cursor) {
      LOCK();
      if (generation == d->id)
        no_range = true;
      UNLOCK();
    }
    if (!t->started) {
      d->offset = start;
      *cursor = start;
      d->length = total ? total : length > 0 ? (uint64_t)length + start : 0;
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
      t->started = true;
    }
    // Keep setup/redirect timeouts independent of media reads. A stalled
    // socket must release the only fetch task so a new URI can start.
    bool resumable = d->length && !t->sequential;
    esp_http_client_set_timeout_ms(c, resumable ? 450 : 1800);
    uint64_t received = start;
    bool next = false;
    while (current(d->id)) {
      bool small = received - start < 65536 || !d->fmt.duration ||
                   d->length * 8000 / d->fmt.duration <= 384000;
      int ask = small ? 4096 : CHUNK_SZ;
      int64_t before = esp_timer_get_time();
      int n = esp_http_client_read(c, (char *)chunk, ask);
      int64_t elapsed = esp_timer_get_time() - before;
      if (!current(d->id))
        break;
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
      if (status == 206 && received == h.end + 1 && length &&
          esp_http_client_is_complete_data_received(c)) {
        next = true;
        break;
      }
      // IDF may return a positive short read on timeout. It may also
      // fill a block very slowly without ever hitting a socket timeout.
      if (resumable && (n < ask || elapsed > 600000))
        break;
    }
    if (next && !h.close && !t->fresh) {
      start = *cursor;
      reused = true;
      tries = 0;
      continue;
    }
    if (!good && !next && resumable && *cursor && current(d->id)) {
      if (!t->segmented)
        ESP_LOGW("player", "slow stream at %llu; using 32 KiB ranges",
                 (unsigned long long)*cursor);
      t->segmented = true;
    }
    break;
  }
  if (!good && reused)
    t->fresh = true;
  esp_http_client_cleanup(c);
  return good;
}
static bool fetch(session_t *d) {
  uint64_t cursor = d->offset;
  transfer_t t = {0};
  for (int k = 0; k <= 4;) {
    for (int ms = 0;; ms += 50) {
      LOCK();
      bool valid = d->id == generation && active;
      bool pause = s.state == PLAYER_PAUSED;
      UNLOCK();
      if (!valid)
        return false;
      if (!pause && ms >= k * 150) {
        break;
      }
      vTaskDelay(pdMS_TO_TICKS(50));
    }
    uint64_t prior = cursor;
    if (attempt(d, &cursor, &t))
      return true;
    // A short successful range is progress, not a failed retry.
    k = cursor > prior ? 0 : k + 1;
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
    if (range_read) {
      d.range_read = true;
      d.offset = range_offset;
      d.target = 0;
    }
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
        await_next_until = esp_timer_get_time() + 30000000;
        ++s.end_event;
        if (end_listener)
          xTaskNotifyGive(end_listener);
      }
    }
    if (!active || ready != generation || s.state == PLAYER_PAUSED) {
      UNLOCK();
      vTaskDelay(10);
      continue;
    }
    size_t initial = budget(&feed, false);
    if (used >= 4 && (!memcmp(ring, "fLaC", 4) || !memcmp(ring, "RIFF", 4)) &&
        !feed.fmt.duration)
      initial = 131072;
    if (!eof && used < initial) {
      UNLOCK();
      vTaskDelay(10);
      continue;
    }
    session_t d = feed;
    UNLOCK();
    bool ok = decode(&d);
    if (ok && current(d.id)) {
      uint32_t dr = d.fmt.rate ? d.fmt.rate : 16000;
      while (dr > 48000)
        dr /= 2;
      for (unsigned ms = 0; ms < 6 * 512 * 1000 / dr && current(d.id); ms += 5)
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    LOCK();
    if (d.id == generation) {
      ESP_LOGI("player", "end at %u ms, ok=%d stack=%u",
               (unsigned)s.position_ms, ok && !failed,
               (unsigned)uxTaskGetStackHighWaterMark(NULL));
      if (ok && !failed && !s.duration_ms && s.position_ms)
        s.duration_ms = s.position_ms;
      if (ok && !failed) {
        ESP_LOGI("player", "EOF: next=%d", following() != NULL);
        advance();
      } else {
        if (d.fmt.rate > PLAYER_MAX_RATE) {
          s.rate = d.fmt.rate;
          ESP_LOGW("player", "input %u Hz exceeds playback limit %u Hz",
                   (unsigned)s.rate, (unsigned)PLAYER_MAX_RATE);
        }
        restart(false, PLAYER_ERROR, 0);
      }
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
  chunk = ext(CHUNK_SZ);
  if (!mu || !ring || !media || !url || !chunk || !decoder_init())
    return ESP_ERR_NO_MEM;
  s.volume = CONFIG_SPEAKER_VOLUME;
  ESP_RETURN_ON_ERROR(audio_bus_init(16000), "player", "i2s");
  ESP_RETURN_ON_ERROR(audio_codec_init(true, true), "player", "codec");
  codec_gate = xSemaphoreCreateMutex();
  if (!codec_gate ||
      xTaskCreatePinnedToCoreWithCaps(
          audio_control, "codec_ctl", 4096, NULL, 9, &output_task, 0,
          MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS)
    return ESP_ERR_NO_MEM;
  LOCK();
  output();
  UNLOCK();
  if (xTaskCreatePinnedToCoreWithCaps(network, "fetch", 8192, NULL, 7, NULL, 0,
                                      MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) !=
          pdPASS ||
      xTaskCreatePinnedToCoreWithCaps(consumer, "decode", 20480, NULL, 8, NULL,
                                      1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) !=
          pdPASS)
    return ESP_ERR_NO_MEM;
  return ESP_OK;
}

void stream_player_duck(bool on) {
  LOCK();
  is_ducked = on;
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
  double step =
      freq_hz > 0.0f ? (6.28318530718 * (double)freq_hz / (double)rate) : 0.0;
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
  int16_t s1 = clip->sample_count > 1 ? decode_clean_sample(&dec, &cond, 1) : 0;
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
  const float post_a =
      do_post ? (1.f - expf(-6.2831853f * 6000.f / (float)out_rate)) : 1.f;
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
  xSemaphoreTake(codec_gate, portMAX_DELAY);
  LOCK();
  atomic_store(&prompt_busy, true);
  uint8_t vol = s.volume < 55 ? 55 : s.volume;
  bool phones = s.phones;
  UNLOCK();
  uint32_t hz = audio_bus_sample_rate();
  ESP_ERROR_CHECK_WITHOUT_ABORT(
      configure_output(hz, true, phones, vol, false, true));
  write_silence_ms(hz, 5 + 800000 / hz);
  *out_rate = hz;
}
static void prompt_end(uint32_t rate) {
  write_silence_ms(rate, 10 + 3072000 / rate);
  ESP_ERROR_CHECK_WITHOUT_ABORT(quiet());
  LOCK();
  atomic_store(&prompt_busy, false);
  output();
  UNLOCK();
  xSemaphoreGive(codec_gate);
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

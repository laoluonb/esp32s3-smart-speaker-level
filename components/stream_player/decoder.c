#include "decoder.h"
#include "esp_audio_dec_default.h"
#include "esp_audio_simple_dec.h"
#include "esp_audio_simple_dec_default.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include <stdlib.h>
#include <string.h>
#define MINIMP3_IMPLEMENTATION
#define MINIMP3_ONLY_MP3
#define MINIMP3_NO_SIMD
#include "minimp3.h"
#define DR_FLAC_IMPLEMENTATION
#define DR_FLAC_NO_STDIO
#define DR_FLAC_NO_OGG
#define DR_FLAC_NO_SIMD
#include "dr_flac.h"
#include "dsp.h"
// Owned exclusively by the decode task. Keep large, persistent objects off its
// stack.
typedef struct {
  mp3dec_t mp;
  int16_t pcm[2304];
  drflac_int32 wide[2048];
  uint8_t data[16384];
  size_t valid;
  uint64_t cursor;
} workspace;
static workspace *w;
bool decoder_init(void) {
  if (esp_audio_dec_register_default() ||
      esp_audio_simple_dec_register_default())
    return false;
  w = heap_caps_calloc(1, sizeof *w, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  s3_mp3_scratch = heap_caps_calloc(1, sizeof(*s3_mp3_scratch),
                                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  return w && s3_mp3_scratch;
}
static size_t read_bytes(void *ctx, void *dst, size_t n) {
  size_t k = n < w->valid ? n : w->valid;
  if (k) {
    if (dst)
      memcpy(dst, w->data, k);
    w->valid -= k;
    memmove(w->data, w->data + k, w->valid);
  }
  if (n > k)
    k += pull(ctx, dst ? (uint8_t *)dst + k : NULL, n - k);
  w->cursor += k;
  return k;
}
static drflac_bool32 forward(void *ctx, int delta, drflac_seek_origin origin) {
  session_t *d = ctx;
  if (origin == DRFLAC_SEEK_END || delta < 0)
    return 0;
  uint64_t pos =
      origin == DRFLAC_SEEK_SET ? (uint64_t)delta : w->cursor + delta;
  if (pos >= w->cursor &&
      (pos - w->cursor <= 65536 || !d->target || !d->length)) {
    size_t n = pos - w->cursor;
    return read_bytes(ctx, NULL, n) == n;
  }
  if (!d->target || !stream_reposition(d, pos))
    return 0;
  w->cursor = pos;
  w->valid = 0;
  return 1;
}
static drflac_bool32 tell(void *ctx, drflac_int64 *pos) {
  *pos = w->cursor;
  return 1;
}
static bool flac(session_t *d) {
  drflac *a = drflac_open(read_bytes, forward, tell, d, NULL);
  if (!a) {
    ESP_LOGW("player", "drflac_open failed");
    return false;
  }
  format_info *f = &d->fmt;
  f->kind = FLAC;
  f->rate = a->sampleRate;
  f->channels = a->channels;
  ESP_LOGI("player", "FLAC open: %u Hz %u ch %u bit", (unsigned)a->sampleRate,
           (unsigned)a->channels, (unsigned)a->bitsPerSample);
  if (!f->rate || f->rate > PLAYER_MAX_RATE || f->channels > 2) {
    ESP_LOGW("player", "FLAC unsupported: rate=%u ch=%u", (unsigned)f->rate,
             (unsigned)f->channels);
    drflac_close(a);
    return false;
  }
  if (a->totalPCMFrameCount)
    f->duration = a->totalPCMFrameCount * 1000 / f->rate;
  uint64_t frame = 0;
  unsigned n;
  bool ok = true;
  f->bits = a->bitsPerSample;
  if (f->duration && d->length)
    f->bitrate = d->length * 8000 / f->duration;
  uint64_t goal = (uint64_t)d->target * f->rate / 1000;
  if (goal && d->length && a->totalPCMFrameCount &&
      goal < a->totalPCMFrameCount) {
    if (drflac_seek_to_pcm_frame(a, goal))
      frame = goal;
    else {
      drflac_close(a);
      if (!stream_reposition(d, 0))
        return false;
      w->valid = w->cursor = 0;
      // Sequential fallback for servers without Range.
      uint32_t saved = d->target;
      d->target = 0;
      a = drflac_open(read_bytes, forward, tell, d, NULL);
      d->target = saved;
      if (!a)
        return false;
    }
  }
  bool played = false;
  while ((n = f->bits > 16 ? drflac_read_pcm_frames_s32(a, 1024, w->wide)
                           : drflac_read_pcm_frames_s16(a, 1024, w->pcm))) {
    if (f->bits > 16)
      for (unsigned i = 0; i < n * f->channels; i++)
        w->pcm[i] = dsp_dither(w->wide[i]);
    played = true;
    if (!emit(d, w->pcm, n, frame)) {
      ok = false;
      break;
    }
    frame += n;
  }
  drflac_close(a);
  return ok && played;
}
static uint32_t le(const uint8_t *p) {
  return p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24);
}
static bool wav_header(session_t *d) {
  uint8_t b[40];
  format_info *f = &d->fmt;
  if (read_bytes(d, b, 12) != 12 || memcmp(b + 8, "WAVE", 4))
    return false;
  while (read_bytes(d, b, 8) == 8) {
    uint32_t n = le(b + 4);
    if (!memcmp(b, "data", 4)) {
      f->start = w->cursor;
      f->bytes = n == UINT32_MAX ? 0 : n;
      return f->channels != 0;
    }
    if (!memcmp(b, "fmt ", 4)) {
      if (n < 16 || read_bytes(d, b, 16) != 16)
        return false;
      n -= 16;
      unsigned tag = le(b) & 65535;
      f->channels = le(b) >> 16;
      f->rate = le(b + 4);
      f->bits = le(b + 12) >> 16;
      if (tag == 65534) {
        if (n < 24 || read_bytes(d, b, 24) != 24)
          return false;
        n -= 24;
        tag = le(b + 8);
      }
      if (tag != 1)
        return false;
    }
    if (n > 16777216)
      return false;
    n += n & 1;
    if (read_bytes(d, NULL, n) != n)
      return false;
  }
  return false;
}
static bool pcm_run(session_t *d) {
  format_info *f = &d->fmt;
  if (!d->offset && f->kind == WAVE && !wav_header(d))
    return false;
  if (f->channels < 1 || f->channels > 2 || f->rate < 8000 ||
      f->rate > PLAYER_MAX_RATE || !f->bits || f->bits % 8 || f->bits > 32)
    return false;
  unsigned width = f->bits / 8, block = width * f->channels;
  f->bitrate = f->rate * block * 8;
  if (f->bytes)
    f->duration = f->bytes * 1000 / block / f->rate;
  uint64_t frame = d->offset ? (d->offset - f->start) / block : 0;
  bool any = false;
  while (1) {
    unsigned want = 512 * block;
    if (f->bytes) {
      if (frame * block >= f->bytes)
        break;
      if (want > f->bytes - frame * block)
        want = f->bytes - frame * block;
    }
    unsigned n = pull(d, w->data, want) / block;
    if (!n)
      break;
    for (unsigned i = 0; i < n * f->channels; i++) {
      uint8_t *p = w->data + i * width;
      w->pcm[i] = width >= 3
                      ? dsp_dither((int32_t)((uint32_t)p[width - 1] << 24 |
                                             (uint32_t)p[width - 2] << 16 |
                                             (uint32_t)p[width - 3] << 8 |
                                             (width == 4 ? p[0] : 0)))
                  : f->kind == L16 ? (p[0] << 8) | p[1]
                  : width == 1     ? ((int)p[0] - 128) * 256
                                   : (p[width - 1] << 8) | p[width - 2];
    }
    if (!emit(d, w->pcm, n, frame))
      return false;
    frame += n;
    any = true;
  }
  return any;
}
static bool mp3(session_t *d) {
  format_info *f = &d->fmt;
  f->kind = MP3;
  mp3dec_init(&w->mp);
  uint64_t frame = d->offset ? (uint64_t)d->target * f->rate / 1000 : 0;
  bool any = false;
  while (1) {
    if (w->valid < 4096)
      w->valid += pull(d, w->data + w->valid, 8192 - w->valid);
    if (w->valid < 4)
      break;
    mp3dec_frame_info_t a = {0};
    int count = mp3dec_decode_frame(&w->mp, w->data, w->valid, w->pcm, &a);
    if (a.frame_bytes <= 0)
      break;
    if (count > 0) {
      if (!any && !d->offset) {
        f->start = w->cursor + a.frame_offset;
        f->bytes = d->length > f->start ? d->length - f->start : 0;
        f->bitrate = a.bitrate_kbps * 1000;
        if (!f->duration && f->bitrate && f->bytes)
          f->duration = f->bytes * 8000 / f->bitrate;
      }
      f->rate = a.hz;
      f->channels = a.channels;
      if (!emit(d, w->pcm, count, frame))
        return false;
      frame += count;
      any = true;
    }
    w->cursor += a.frame_bytes;
    w->valid -= a.frame_bytes;
    memmove(w->data, w->data + a.frame_bytes, w->valid);
  }
  return any;
}
// The parser may consume only part of an ADTS frame or MP4 box. Preserve
// the suffix even when the codec accepts zero bytes. Full window + no progress
// is a bounded failure instead of a loop. Only one task touches the workspace.
static bool aac_run(session_t *d, bool m4a, indexed_audio *index,
                    uint64_t frame) {
  esp_audio_simple_dec_cfg_t cfg = {
      .dec_type = m4a && !index ? ESP_AUDIO_SIMPLE_DEC_TYPE_M4A
                                : ESP_AUDIO_SIMPLE_DEC_TYPE_AAC};
  esp_audio_simple_dec_handle_t h = NULL;
  if (esp_audio_simple_dec_open(&cfg, &h))
    return false;
  uint8_t *out = heap_caps_malloc(16384, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  bool ok = out != NULL;
  d->fmt.kind = m4a ? M4A : AAC;
  while (ok) {
    size_t room = sizeof w->data - w->valid;
    if (!room) {
      ok = false;
      break;
    }
    size_t ask = room < 4096 ? room : 4096;
    size_t got = index ? indexed_read(index, w->data + w->valid, ask)
                       : pull(d, w->data + w->valid, ask);
    if (got == SIZE_MAX) {
      ok = false;
      break;
    }
    w->valid += got;
    bool eof = got < ask;
    if (!w->valid)
      break;
    esp_audio_simple_dec_raw_t raw = {
        .buffer = w->data, .len = w->valid, .eos = eof};
    unsigned drains = 0;
    while (raw.len && ok) {
      esp_audio_simple_dec_out_t pcm = {.buffer = out, .len = 16384};
      raw.consumed = 0;
      esp_audio_err_t err = esp_audio_simple_dec_process(h, &raw, &pcm);
      if ((err != ESP_AUDIO_ERR_OK && err != ESP_AUDIO_ERR_DATA_LACK) ||
          raw.consumed > raw.len || pcm.decoded_size > 16384) {
        ok = false;
        break;
      }
      raw.buffer += raw.consumed;
      raw.len -= raw.consumed;
      if (pcm.decoded_size) {
        esp_audio_simple_dec_info_t info = {0};
        if (esp_audio_simple_dec_get_info(h, &info) ||
            info.bits_per_sample != 16 || info.channel < 1 ||
            info.channel > 2) {
          ok = false;
          break;
        }
        d->fmt.rate = info.sample_rate;
        d->fmt.channels = info.channel;
        unsigned bytes = 2 * info.channel;
        for (unsigned j = 0; j < pcm.decoded_size;) {
          unsigned n = (pcm.decoded_size - j) / bytes;
          if (n > 1024)
            n = 1024;
          if (!n) {
            ok = false;
            break;
          }
          memcpy(w->pcm, out + j, n * bytes);
          if (!emit(d, w->pcm, n, frame)) {
            ok = false;
            break;
          }
          j += n * bytes;
          frame += n;
        }
      }
      if (err == ESP_AUDIO_ERR_DATA_LACK ||
          (!raw.consumed && !pcm.decoded_size))
        break;
      if (raw.consumed)
        drains = 0;
      else if (++drains > 64) {
        ok = false;
        break;
      }
    }
    w->valid = raw.len;
    if (w->valid)
      memmove(w->data, raw.buffer, w->valid);
    if (eof)
      break;
  }
  free(out);
  esp_audio_simple_dec_close(h);
  return ok && frame > 0;
}
bool decode(session_t *d) {
  w->valid = 0;
  w->cursor = d->offset;
  if (d->fmt.kind == L16 || d->fmt.kind == WAVE)
    return pcm_run(d);
  w->valid = pull(d, w->data, 12);
  if (w->valid < 12)
    return false;
  if (!d->offset && !memcmp(w->data, "ID3", 3)) {
    uint32_t n = 0;
    for (int k = 6; k < 10; k++)
      n = n * 128 + (w->data[k] & 127);
    n += 10 + ((w->data[5] & 16) ? 10 : 0);
    if (read_bytes(d, NULL, n) != n)
      return false;
    w->valid += pull(d, w->data + w->valid, 12 - w->valid);
    if (w->valid < 12)
      return false;
  }
  if (!memcmp(w->data + 4, "ftyp", 4)) {
    uint64_t frame = 0;
    indexed_audio *index = NULL;
    if (d->target && d->length && !w->cursor) {
      index = indexed_open(d, w->data, w->valid, &frame);
      w->valid = 0;
      if (!index && !stream_reposition(d, 0))
        return false;
    }
    bool ok = aac_run(d, true, index, frame);
    bool retry = !ok && index != NULL;
    indexed_close(index);
    if (retry && stream_reposition(d, 0)) {
      w->valid = 0;
      return aac_run(d, true, NULL, 0);
    }
    return ok;
  }
  if (w->data[0] == 255 && (w->data[1] & 0xf6) == 0xf0)
    return aac_run(d, false, NULL, 0);
  if (!memcmp(w->data, "fLaC", 4))
    return flac(d);
  if (!memcmp(w->data, "RIFF", 4)) {
    d->fmt.kind = WAVE;
    return pcm_run(d);
  }
  return mp3(d);
}

#include "decoder.h"
#include "esp_heap_caps.h"
#define MINIMP4_IMPLEMENTATION
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wsign-compare"
#pragma GCC diagnostic ignored "-Wformat"
#if !defined(__clang__)
#pragma GCC diagnostic ignored "-Wmaybe-uninitialized"
#pragma GCC diagnostic ignored "-Wunused-variable"
#pragma GCC diagnostic ignored "-Wimplicit-fallthrough"
#endif
#include "minimp4.h"
#pragma GCC diagnostic pop

// Indexed AAC-LC. Read the MP4 tables first (moov can follow mdat), then feed
// complete ADTS packets from the selected sample to the existing AAC codec.
struct indexed_audio {
  MP4D_demux_t mp;
  session_t *d;
  uint64_t start;
  size_t have, left, pos;
  unsigned track, sample, freq, channels;
  uint8_t cache[8192], packet[8192];
};
static int read_at(int64_t off, void *dst, size_t n, void *token) {
  indexed_audio *a = token;
  session_t *d = a->d;
  if (off < 0 || (uint64_t)off > d->length || n > d->length - off)
    return 1;
  uint64_t p = off;
  while (n) {
    uint64_t end = a->start + a->have;
    if (p < a->start || p >= end) {
      if (p < end || p - end > 32768) {
        if (!stream_reposition(d, p))
          return 1;
      } else if (p > end && pull(d, NULL, p - end) != p - end)
        return 1;
      a->start = p;
      size_t take =
          d->length - p > sizeof a->cache ? sizeof a->cache : d->length - p;
      a->have = pull(d, a->cache, take);
      if (!a->have)
        return 1;
    }
    size_t k = a->have - (p - a->start);
    if (k > n)
      k = n;
    memcpy(dst, a->cache + (size_t)(p - a->start), k);
    p += k;
    n -= k;
    dst = (uint8_t *)dst + k;
  }
  return 0;
}
void indexed_close(indexed_audio *a) {
  if (a) {
    MP4D_close(&a->mp);
    free(a);
  }
}
indexed_audio *indexed_open(session_t *d, const uint8_t *prefix, size_t len,
                            uint64_t *frame) {
  indexed_audio *a =
      heap_caps_calloc(1, sizeof *a, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!a)
    return NULL;
  a->d = d;
  memcpy(a->cache, prefix, len);
  a->have = len;
  if (!MP4D_open(&a->mp, read_at, a, d->length)) {
    free(a);
    return NULL;
  }
  for (unsigned i = 0; i < a->mp.track_count; i++) {
    MP4D_track_t *t = &a->mp.track[i];
    if (t->handler_type != MP4D_HANDLER_TYPE_SOUN || t->dsi_bytes < 2 ||
        !t->dsi || t->object_type_indication != 0x40 || (t->dsi[0] >> 3) != 2 ||
        !t->timescale || !t->timestamp || !t->sample_count ||
        t->timestamp_count < t->sample_count)
      continue;
    a->freq = ((t->dsi[0] & 7) << 1) | (t->dsi[1] >> 7);
    a->channels = (t->dsi[1] >> 3) & 15;
    if (a->freq > 12 || !a->channels || a->channels > 2)
      continue;
    static const unsigned rates[] = {96000, 88200, 64000, 48000, 44100,
                                     32000, 24000, 22050, 16000, 12000,
                                     11025, 8000,  7350};
    unsigned j = 0;
    uint64_t goal = (uint64_t)d->target * t->timescale / 1000;
    while (j + 1 < t->sample_count && t->timestamp[j + 1] <= goal)
      j++;
    a->track = i;
    a->sample = j > 2 ? j - 2 : 0;
    *frame = (uint64_t)t->timestamp[a->sample] * rates[a->freq] / t->timescale;
    return a;
  }
  indexed_close(a);
  return NULL;
}
size_t indexed_read(indexed_audio *a, uint8_t *dst, size_t n) {
  size_t done = 0;
  while (done < n) {
    if (!a->left) {
      if (a->sample >= a->mp.track[a->track].sample_count)
        break;
      unsigned sz = 0;
      uint64_t off = MP4D_frame_offset(&a->mp, a->track, a->sample++, &sz, NULL,
                                       NULL, NULL, NULL);
      if (!off || !sz || sz > 8184 || read_at(off, a->packet + 7, sz, a))
        return SIZE_MAX;
      unsigned l = sz + 7;
      uint8_t hdr[] = {255,
                       241,
                       64 | (a->freq << 2),
                       (a->channels << 6) | (l >> 11),
                       l >> 3,
                       (l << 5) | 31,
                       252};
      memcpy(a->packet, hdr, 7);
      a->pos = 0;
      a->left = l;
    }
    size_t k = a->left < n - done ? a->left : n - done;
    memcpy(dst + done, a->packet + a->pos, k);
    a->left -= k;
    a->pos += k;
    done += k;
  }
  return done;
}

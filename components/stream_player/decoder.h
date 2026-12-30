#pragma once
#include "stream_player.h"
#include <stddef.h>
typedef enum { UNKNOWN, MP3, WAVE, FLAC, L16, AAC, M4A } format_t;
typedef struct {
  format_t kind;
  uint32_t rate, channels, bits, bitrate, duration;
  uint64_t start, bytes;
} format_info;
typedef struct {
  unsigned id;
  uint32_t target;
  uint64_t offset, length;
  bool range_read;
  format_info fmt;
} session_t;
bool stream_reposition(session_t *, uint64_t);
size_t pull(session_t *, void *, size_t);
bool emit(session_t *, int16_t *, unsigned, uint64_t);
bool decode(session_t *);
bool decoder_init(void);

typedef struct indexed_audio indexed_audio;
indexed_audio *indexed_open(session_t *, const uint8_t *, size_t, uint64_t *);
void indexed_close(indexed_audio *);
size_t indexed_read(indexed_audio *, uint8_t *, size_t);

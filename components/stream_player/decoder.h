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
  format_info fmt;
} session_t;
size_t pull(session_t *, void *, size_t);
bool emit(session_t *, int16_t *, unsigned, uint64_t);
bool decode(session_t *);
bool decoder_init(void);

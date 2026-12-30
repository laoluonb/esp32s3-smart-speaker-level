#pragma once
#include "stream_player.h"
typedef struct {
  char line[5][112];
  uint32_t begin, end;
  uint32_t track;
  int index;
  bool cached;
  char full[28672];
} lyric_lines;
esp_err_t lyrics_start(void);
bool lyrics_view(const player_info_t *, lyric_lines *);

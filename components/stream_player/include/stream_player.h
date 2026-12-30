#pragma once
#include "esp_err.h"
#include <stdbool.h>
#include <stdint.h>
// Leave CPU time for always-on wake word detection and the display.
#define PLAYER_MAX_RATE 96000U
#define PLAYER_RATE_HINT "请切换到96kHz或更低音质"
#define URL_CAP 8193
#define META_CAP 24577
typedef enum {
  PLAYER_IDLE,
  PLAYER_BUFFERING,
  PLAYER_PLAYING,
  PLAYER_PAUSED,
  PLAYER_STOPPED,
  PLAYER_ERROR
} player_state_t;
typedef struct {
  player_state_t state;
  uint32_t end_event;
  char title[192], artist[128], album[128], protocol[8];
  uint32_t duration_ms, position_ms, rate, bitrate, track;
  uint8_t volume;
  bool mute, phones;
} player_info_t;
static inline bool player_rate_limited(const player_info_t *p) {
  return p->state == PLAYER_ERROR && p->rate > PLAYER_MAX_RATE;
}
typedef struct {
  char uri[URL_CAP], meta[META_CAP];
} media_t;
esp_err_t stream_player_init(void);
esp_err_t stream_player_set_uri(const media_t *, const player_info_t *);
esp_err_t stream_player_play(void);
esp_err_t stream_player_pause(void);
esp_err_t stream_player_stop(void);
esp_err_t stream_player_seek(uint32_t);
esp_err_t stream_player_seek_rel(int32_t delta_ms);
esp_err_t stream_player_volume(uint8_t);
esp_err_t stream_player_mute(bool);
void stream_player_phones(bool on);
void stream_player_snapshot(player_info_t *);
void player_media(player_info_t *, media_t *);

esp_err_t stream_player_next(void);
esp_err_t stream_player_prev(void);
esp_err_t player_queue(const media_t *, const player_info_t *);
void player_pair(player_info_t *, media_t *, media_t *);

// Register the calling event task. Wake it when playback ends, including
// repeated Next.
void stream_player_watch_end(void);

void stream_player_duck(bool on);

typedef enum {
  PLAYER_PROMPT_WAKE = 0,
  PLAYER_PROMPT_PLAY,
  PLAYER_PROMPT_PAUSE,
  PLAYER_PROMPT_STOP,
  PLAYER_PROMPT_NEXT,
  PLAYER_PROMPT_PREV,
  PLAYER_PROMPT_VOL_UP,
  PLAYER_PROMPT_VOL_DOWN,
  PLAYER_PROMPT_MUTE,
  PLAYER_PROMPT_UNMUTE,
  PLAYER_PROMPT_LEVEL,
  PLAYER_PROMPT_MUSIC,
  PLAYER_PROMPT_HOME,
  PLAYER_PROMPT_CAL,
  PLAYER_PROMPT_SCREEN_ON,
  PLAYER_PROMPT_SCREEN_OFF,
  PLAYER_PROMPT_TIMEOUT,
  PLAYER_PROMPT_LEVEL_OK,
  PLAYER_PROMPT_TOL_05,
  PLAYER_PROMPT_TOL_10,
  PLAYER_PROMPT_TOL_20,
  PLAYER_PROMPT_SKIN,
  PLAYER_PROMPT_LOCK,
  PLAYER_PROMPT_FF,
  PLAYER_PROMPT_RW,
  PLAYER_PROMPT_HELP,
} player_prompt_t;
void stream_player_play_prompt(player_prompt_t prompt);
// Speak X(roll) and Y(pitch) angles rounded to 0.1 deg (matching screen display).
void stream_player_speak_angle(float x_deg, float y_deg, bool is_level);

#pragma once
#include <stdbool.h>
#include <stdint.h>

typedef enum {
  LEVEL_SKIN_HUD = 0,    // 战机 HUD 人工地平线
  LEVEL_SKIN_LIQUID = 1, // 玻璃水球 · 液面小船
  LEVEL_SKIN_SPACE = 2,  // 赛博星轨 · 引力水平仪
  LEVEL_SKIN_COUNT = 3,
} level_skin_t;

#define LEVEL_TRAIL_LEN 8

typedef struct {
  float roll;
  float pitch;
  float total_tilt;
  float g_mag;
  float tol_deg;
  bool is_level;
  bool is_locked;
  bool is_muted;
  bool alarm_pulse;
  bool sensor_ok;
  uint8_t volume_pct;
  bool show_vol_osd;
  float anim_phase;
  float boat_offset;
  int16_t trail_x[LEVEL_TRAIL_LEN];
  int16_t trail_y[LEVEL_TRAIL_LEN];
  uint8_t trail_head;
  uint8_t trail_count;
  const char *toast;
} level_ui_state_t;

const char *level_skin_name(level_skin_t skin);
void level_skin_render(level_skin_t skin, const level_ui_state_t *st);

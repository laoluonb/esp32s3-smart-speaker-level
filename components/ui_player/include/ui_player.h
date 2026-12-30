#pragma once
#include <stdbool.h>
#include "esp_err.h"
typedef enum {UI_HOME,UI_MUSIC,UI_LEVEL} ui_page_t;
esp_err_t ui_player_start(void);
void ui_toggle(void);
void ui_light(bool on);
bool ui_is_lit(void);
void ui_voice(bool listening,const char *command);
ui_page_t ui_page(void);
void ui_open(ui_page_t page);
void ui_select(bool level);
void ui_enter(void);
void ui_calibrate(bool clear);
void ui_level_lock_toggle(void);
void ui_level_next_skin(void);
void ui_level_vol_osd(void);
void ui_show_vol_osd(void);
void ui_toast(const char *msg);
void ui_help_toggle(void);
void ui_help_close(void);
void ui_help_flip(void);
bool ui_help_is_open(void);
void ui_level_cycle_tolerance(void);
void ui_level_notify_tol(float tol_deg);
bool ui_level_consume_reached(void);
bool ui_level_display_angles(float *x_roll, float *y_pitch, bool *is_level);

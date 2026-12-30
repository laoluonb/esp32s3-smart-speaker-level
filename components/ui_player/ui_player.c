#include "ui_player.h"
#include "board_qma6100p.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "fb_gfx.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "lcd_gfx.h"
#include "lcd_panel.h"
#include "level_skins.h"
#include "lyrics.h"
#include "wifi_manager.h"
#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

// Refined high-contrast dark-slate palette (RGB565, tuned for 2.4" IPS LCD)
#define BG          0x0021  // #000408 deep obsidian
#define BG_TOP      0x0864  // #080C20 subtle midnight top
#define TOP_BG      0x10A5  // #101428 frosted top bar (sub-pages)
#define TOP_LINE    0x2189  // #203048 hairline
#define FAINT       0x4228  // #424442 muted gray
#define MID         0x8430  // #808480 slate secondary
#define SOFT        0xBDF7  // #BDC0BC silver white
#define ICE         0xCEFF  // #C8DCFF ice white
#define WHITE       0xFFFF
#define CYAN        0x3EDB  // #38DAE0 electric cyan
#define CYAN_DEEP   0x09C7  // #083838 deep cyan tint
#define CYAN_DIM    0x1B6D  // #186C68 muted cyan
#define VIOLET      0x9A7F  // #984CFF accent violet
#define EMERALD     0x2F31  // #28E488 refined emerald (less harsh on IPS)
#define EMERALD_BG  0x09C4  // #083820 deep muted emerald tint
#define AMBER       0xFD66  // #FFAC30 warm amber
#define AMBER_BG    0x3120  // #302400 deep amber tint
#define CORAL       0xFAAC  // #F85460 coral red (steep tilt warning)
#define CORAL_BG    0x3882  // #381010 deep coral tint
#define CARD_TOP    0x0CC5  // #081828 dark slate card top
#define CARD_BOT    0x0843  // #080818 dark slate card bottom
#define CARD_LINE   0x2188  // #203040 subtle border

#define SCR_W 240
#define SCR_H 320
#define SIDE  176

#define DRAW(expr)                                                             \
  do {                                                                         \
    esp_err_t e = (expr);                                                      \
    if (e) {                                                                   \
      ESP_LOGW("UI", "draw %d: %s", __LINE__, esp_err_to_name(e));             \
      retry = true;                                                            \
    }                                                                          \
  } while (0)
#define ROW(y, str, color)                                                     \
  lcd_strip(4, y, 232, str, color, color, BG, 1000, 0, NULL)

static atomic_int page, choice, calibrate, level_lock_req, level_skin_req,
    level_vol_osd_req, level_tol_req, level_tol_toast_idx, level_reached_flag;
static atomic_int help_open, help_tab, toast_seq;
static atomic_bool light = true;
// Exact displayed angles snapshot for F4 spoken angle readout (0.0 deg error vs screen)
static portMUX_TYPE disp_mux = portMUX_INITIALIZER_UNLOCKED;
static float disp_roll, disp_pitch;
static bool disp_valid, disp_is_level;
static char toast_buf[48];
// Full-screen PSRAM framebuffer (240x320x2 = 150 KiB in PSRAM, 0 internal RAM)
static uint16_t *canvas;

typedef struct {
  bool listening;
  const char *name;
} voice_msg;
static QueueHandle_t messages;

void ui_voice(bool listening, const char *command) {
  voice_msg msg = {listening, command};
  if (messages)
    xQueueOverwrite(messages, &msg);
}
void ui_light(bool on) { atomic_store(&light, on); }
bool ui_is_lit(void) { return atomic_load(&light); }
void ui_toggle(void) { ui_light(!atomic_load(&light)); }
ui_page_t ui_page(void) { return atomic_load(&page); }
void ui_open(ui_page_t next) {
  if (next != UI_HOME)
    choice = next == UI_LEVEL;
  page = next;
}
void ui_select(bool level) { choice = level; }
void ui_enter(void) { ui_open(choice ? UI_LEVEL : UI_MUSIC); }
void ui_calibrate(bool clear) { calibrate = clear ? 2 : 1; }
void ui_level_lock_toggle(void) { atomic_fetch_add(&level_lock_req, 1); }
void ui_level_next_skin(void) { atomic_fetch_add(&level_skin_req, 1); }
void ui_level_vol_osd(void) { atomic_store(&level_vol_osd_req, 1); }
void ui_show_vol_osd(void) { atomic_store(&level_vol_osd_req, 1); }
void ui_toast(const char *msg) {
  if (!msg)
    return;
  portENTER_CRITICAL(&disp_mux);
  strlcpy(toast_buf, msg, sizeof toast_buf);
  portEXIT_CRITICAL(&disp_mux);
  atomic_fetch_add(&toast_seq, 1);
}
void ui_help_toggle(void) {
  if (atomic_load(&help_open)) {
    atomic_store(&help_open, 0);
  } else {
    atomic_store(&help_tab, 0);
    atomic_store(&help_open, 1);
  }
}
void ui_help_close(void) { atomic_store(&help_open, 0); }
void ui_help_flip(void) { atomic_store(&help_tab, !atomic_load(&help_tab)); }
bool ui_help_is_open(void) { return atomic_load(&help_open) != 0; }
void ui_level_cycle_tolerance(void) { atomic_fetch_add(&level_tol_req, 1); }
void ui_level_notify_tol(float tol_deg) {
  int idx = tol_deg < 0.75f ? 1 : (tol_deg < 1.5f ? 2 : 3);
  atomic_store(&level_tol_toast_idx, idx);
}
bool ui_level_consume_reached(void) {
  return atomic_exchange(&level_reached_flag, 0) != 0;
}
bool ui_level_display_angles(float *x_roll, float *y_pitch, bool *is_level) {
  if (!x_roll || !y_pitch)
    return false;
  portENTER_CRITICAL(&disp_mux);
  bool ok = disp_valid;
  float r = disp_roll, p = disp_pitch;
  bool lv = disp_is_level;
  portEXIT_CRITICAL(&disp_mux);
  if (ok) {
    *x_roll = r;
    *y_pitch = p;
    if (is_level)
      *is_level = lv;
    return true;
  }
  level_t v = {0};
  if (!qma_last(&v))
    return false;
  float tol = qma_tolerance();
  *x_roll = v.roll;
  *y_pitch = v.pitch;
  if (is_level)
    *is_level = (fabsf(v.roll) <= tol && fabsf(v.pitch) <= tol);
  return true;
}

// ---- Lightweight RGB565 blending & vector primitives ----
static inline uint16_t blend565(uint16_t dst, uint16_t src, uint8_t alpha) {
  if (alpha >= 252)
    return src;
  if (alpha <= 3)
    return dst;
  uint32_t a = alpha, inv = 255 - a;
  uint32_t dr = (dst >> 11) & 0x1F, dg = (dst >> 5) & 0x3F, db = dst & 0x1F;
  uint32_t sr = (src >> 11) & 0x1F, sg = (src >> 5) & 0x3F, sb = src & 0x1F;
  uint32_t r = (sr * a + dr * inv + 127) / 255;
  uint32_t g = (sg * a + dg * inv + 127) / 255;
  uint32_t b = (sb * a + db * inv + 127) / 255;
  return (uint16_t)((r << 11) | (g << 5) | b);
}

static inline uint16_t lerp565(uint16_t c0, uint16_t c1, int num, int den) {
  if (den <= 0 || num <= 0)
    return c0;
  if (num >= den)
    return c1;
  return blend565(c0, c1, (uint8_t)(num * 255 / den));
}

static inline void put_px(uint16_t *buf, int bw, int bh, int x, int y,
                          uint16_t c) {
  if (x >= 0 && x < bw && y >= 0 && y < bh)
    buf[y * bw + x] = c;
}

static inline void blend_px(uint16_t *buf, int bw, int bh, int x, int y,
                            uint16_t c, uint8_t alpha) {
  if (x >= 0 && x < bw && y >= 0 && y < bh)
    buf[y * bw + x] = blend565(buf[y * bw + x], c, alpha);
}

static void add_radial_glow(uint16_t *buf, int bw, int bh, int cx, int cy,
                            int r, uint16_t color, uint8_t max_alpha) {
  int x0 = cx - r < 0 ? 0 : cx - r;
  int x1 = cx + r >= bw ? bw - 1 : cx + r;
  int y0 = cy - r < 0 ? 0 : cy - r;
  int y1 = cy + r >= bh ? bh - 1 : cy + r;
  int r2 = r * r;
  for (int y = y0; y <= y1; y++) {
    int dy = y - cy;
    int dy2 = dy * dy;
    for (int x = x0; x <= x1; x++) {
      int dx = x - cx;
      int d2 = dx * dx + dy2;
      if (d2 >= r2)
        continue;
      int t = r2 - d2;
      // Smooth quadratic falloff
      uint32_t a = (uint32_t)max_alpha * (uint32_t)t / (uint32_t)r2;
      a = a * (uint32_t)t / (uint32_t)r2;
      if (a > 2)
        buf[y * bw + x] = blend565(buf[y * bw + x], color, (uint8_t)a);
    }
  }
}

static void fill_rrect_glass(uint16_t *buf, int bw, int bh, int rx, int ry,
                             int rw, int rh, int r, uint16_t c_top,
                             uint16_t c_bot, uint8_t fill_alpha,
                             uint16_t border, int border_w) {
  int r_out2 = r * r;
  int r_in = r > border_w ? r - border_w : 0;
  int r_in2 = r_in * r_in;
  for (int y = 0; y < rh; y++) {
    int py = ry + y;
    if (py < 0 || py >= bh)
      continue;
    uint16_t fill = lerp565(c_top, c_bot, y, rh > 1 ? rh - 1 : 1);
    int dy = y < r ? (r - 1 - y) : (y >= rh - r ? y - (rh - r) : 0);
    for (int x = 0; x < rw; x++) {
      int px = rx + x;
      if (px < 0 || px >= bw)
        continue;
      int dx = x < r ? (r - 1 - x) : (x >= rw - r ? x - (rw - r) : 0);
      int d2 = dx * dx + dy * dy;
      if (d2 > r_out2)
        continue;
      bool on_edge =
          border_w > 0 &&
          (x < border_w || x >= rw - border_w || y < border_w ||
           y >= rh - border_w || (dx > 0 && dy > 0 && d2 > r_in2));
      if (on_edge) {
        buf[py * bw + px] = border;
      } else {
        buf[py * bw + px] = blend565(buf[py * bw + px], fill, fill_alpha);
        // Subtle glossy top inner highlight
        if (y == border_w && x >= r && x < rw - r)
          buf[py * bw + px] = blend565(buf[py * bw + px], WHITE, 48);
      }
    }
  }
}

static void fill_circle_buf(uint16_t *buf, int bw, int bh, int cx, int cy,
                            int r, uint16_t c) {
  int r2 = r * r;
  for (int y = -r; y <= r; y++)
    for (int x = -r; x <= r; x++)
      if (x * x + y * y <= r2)
        put_px(buf, bw, bh, cx + x, cy + y, c);
}

static void draw_circle_buf(uint16_t *buf, int bw, int bh, int cx, int cy,
                            int r, uint16_t c) {
  int ro2 = r * r;
  int ri2 = (r - 1) * (r - 1);
  for (int y = -r; y <= r; y++)
    for (int x = -r; x <= r; x++) {
      int d2 = x * x + y * y;
      if (d2 <= ro2 && d2 >= ri2)
        put_px(buf, bw, bh, cx + x, cy + y, c);
    }
}

// Sleek rounded-capsule digital clock digit (30 x 46 px, stroke 6 px)
static void draw_seg_h(uint16_t *buf, int bw, int bh, int x, int y, int len,
                       int thick, uint16_t c_top, uint16_t c_bot, int ref_y) {
  int r = thick / 2;
  for (int dy = 0; dy < thick; dy++) {
    uint16_t c = lerp565(c_top, c_bot, y + dy - ref_y, 46);
    int inset = (dy == 0 || dy == thick - 1) ? 2 : (dy == 1 || dy == thick - 2) ? 1 : 0;
    for (int dx = inset; dx < len - inset; dx++)
      put_px(buf, bw, bh, x + dx, y + dy, c);
    (void)r;
  }
}

static void draw_seg_v(uint16_t *buf, int bw, int bh, int x, int y, int len,
                       int thick, uint16_t c_top, uint16_t c_bot, int ref_y) {
  for (int dy = 0; dy < len; dy++) {
    uint16_t c = lerp565(c_top, c_bot, y + dy - ref_y, 46);
    int inset = (dy == 0 || dy == len - 1) ? 2 : (dy == 1 || dy == len - 2) ? 1 : 0;
    for (int dx = inset; dx < thick - inset; dx++)
      put_px(buf, bw, bh, x + dx, y + dy, c);
  }
}

static void draw_big_digit(uint16_t *buf, int bw, int bh, int x, int y,
                           int digit, uint16_t c_top, uint16_t c_bot) {
  static const uint8_t segs[10] = {0x3F, 0x06, 0x5B, 0x4F, 0x66,
                                   0x6D, 0x7D, 0x07, 0x7F, 0x6F};
  if (digit < 0 || digit > 9)
    return;
  uint8_t m = segs[digit];
  if (m & 0x01) draw_seg_h(buf, bw, bh, x + 4, y + 0, 22, 6, c_top, c_bot, y);
  if (m & 0x02) draw_seg_v(buf, bw, bh, x + 24, y + 4, 18, 6, c_top, c_bot, y);
  if (m & 0x04) draw_seg_v(buf, bw, bh, x + 24, y + 24, 18, 6, c_top, c_bot, y);
  if (m & 0x08) draw_seg_h(buf, bw, bh, x + 4, y + 40, 22, 6, c_top, c_bot, y);
  if (m & 0x10) draw_seg_v(buf, bw, bh, x + 0, y + 24, 18, 6, c_top, c_bot, y);
  if (m & 0x20) draw_seg_v(buf, bw, bh, x + 0, y + 4, 18, 6, c_top, c_bot, y);
  if (m & 0x40) draw_seg_h(buf, bw, bh, x + 4, y + 20, 22, 6, c_top, c_bot, y);
}

static void draw_mic_icon(uint16_t *buf, int bw, int bh, int x0, int y0,
                          uint16_t c) {
  for (int y = 0; y <= 6; y++)
    for (int x = 2; x <= 6; x++)
      if (!((y == 0 || y == 6) && (x == 2 || x == 6)))
        put_px(buf, bw, bh, x0 + x, y0 + y, c);
  for (int y = 4; y <= 8; y++) {
    put_px(buf, bw, bh, x0, y0 + y, c);
    put_px(buf, bw, bh, x0 + 8, y0 + y, c);
  }
  for (int x = 1; x <= 7; x++)
    put_px(buf, bw, bh, x0 + x, y0 + 9, c);
  for (int y = 10; y <= 12; y++)
    put_px(buf, bw, bh, x0 + 4, y0 + y, c);
  for (int x = 1; x <= 7; x++)
    put_px(buf, bw, bh, x0 + x, y0 + 12, c);
}

static void draw_speaker_icon(uint16_t *buf, int bw, int bh, int x0, int y0,
                              uint16_t c, bool muted) {
  for (int y = 3; y <= 7; y++) {
    put_px(buf, bw, bh, x0 + 0, y0 + y, c);
    put_px(buf, bw, bh, x0 + 1, y0 + y, c);
    put_px(buf, bw, bh, x0 + 2, y0 + y, c);
  }
  for (int y = 2; y <= 8; y++)
    put_px(buf, bw, bh, x0 + 3, y0 + y, c);
  for (int y = 1; y <= 9; y++)
    put_px(buf, bw, bh, x0 + 4, y0 + y, c);
  for (int y = 0; y <= 10; y++)
    put_px(buf, bw, bh, x0 + 5, y0 + y, c);
  if (muted) {
    for (int i = 0; i < 5; i++) {
      put_px(buf, bw, bh, x0 + 7 + i, y0 + 3 + i, CORAL);
      put_px(buf, bw, bh, x0 + 11 - i, y0 + 3 + i, CORAL);
    }
  } else {
    for (int y = 3; y <= 7; y++)
      put_px(buf, bw, bh, x0 + 8, y0 + y, c);
    put_px(buf, bw, bh, x0 + 10, y0 + 2, c);
    put_px(buf, bw, bh, x0 + 11, y0 + 4, c);
    put_px(buf, bw, bh, x0 + 11, y0 + 5, c);
    put_px(buf, bw, bh, x0 + 11, y0 + 6, c);
    put_px(buf, bw, bh, x0 + 10, y0 + 8, c);
  }
}

static void draw_play_icon(uint16_t *buf, int bw, int bh, int x0, int y0,
                           uint16_t c) {
  for (int i = 0; i < 6; i++)
    for (int y = i; y <= 10 - i; y++)
      put_px(buf, bw, bh, x0 + i, y0 + y, c);
}

static void draw_pause_icon(uint16_t *buf, int bw, int bh, int x0, int y0,
                            uint16_t c) {
  for (int y = 1; y <= 9; y++) {
    put_px(buf, bw, bh, x0 + 0, y0 + y, c);
    put_px(buf, bw, bh, x0 + 1, y0 + y, c);
    put_px(buf, bw, bh, x0 + 4, y0 + y, c);
    put_px(buf, bw, bh, x0 + 5, y0 + y, c);
  }
}

static void draw_wifi_bars(uint16_t *buf, int bw, int bh, int x0, int y0,
                           int bars) {
  for (int b = 0; b < 4; b++) {
    int h = 4 + b * 3;
    uint16_t col = b < bars ? (bars >= 3 ? CYAN : WHITE) : FAINT;
    for (int y = y0 + 13 - h; y <= y0 + 13; y++)
      for (int x = x0 + b * 4; x < x0 + 3 + b * 4; x++)
        put_px(buf, bw, bh, x, y, col);
  }
}

// Render voice wake overlay / normal bottom dock into any buffer (240 or 320 wide) at (0, y0)
static void draw_bottom_into(uint16_t *buf, int bw, int bh, int y0, int screen,
                             int voice, int64_t ms, int64_t listen_start_ms,
                             int64_t notice_until, const char *notice,
                             const player_info_t *p, int bars, unsigned anim) {
  int card_w = bw - 16;
  if (voice == 2) {
    fill_rrect_glass(buf, bw, bh, 8, y0 + 1, card_w, 40, 13, 0x0B88, 0x08E5,
                     240, EMERALD, 2);
    int wave_x = (bw > 260) ? 44 : 20;
    for (int i = 0; i < 5; i++) {
      float wave = 0.5f + 0.5f * sinf(anim * 0.6f + i * 0.95f);
      int bar_h = 4 + (int)(16.0f * wave);
      int top = y0 + 18 - bar_h / 2;
      uint16_t bc = (i == 2) ? WHITE : (i & 1) ? CYAN : EMERALD;
      for (int y = top; y < top + bar_h; y++) {
        put_px(buf, bw, bh, wave_x + i * 6, y, bc);
        put_px(buf, bw, bh, wave_x + 1 + i * 6, y, bc);
        put_px(buf, bw, bh, wave_x + 2 + i * 6, y, bc);
      }
    }
    lcd_buf_text_utf8(buf, bw, bh, wave_x + 38, y0 + 9, "小爱在听，请说指令", 1,
                      WHITE, bw - wave_x - 48);
    int64_t elapsed = ms - listen_start_ms;
    if (elapsed < 0)
      elapsed = 0;
    int bar_w = bw - 48;
    int rem_w = elapsed >= 6000 ? 0 : (int)((int64_t)bar_w * (6000 - elapsed) / 6000);
    for (int y = y0 + 33; y <= y0 + 35; y++)
      for (int x = 0; x < bar_w; x++)
        put_px(buf, bw, bh, 24 + x, y, x < rem_w ? CYAN : 0x1206);
  } else if (ms < notice_until && notice[0]) {
    bool warn = strstr(notice, "未听清") || strstr(notice, "失败");
    fill_rrect_glass(buf, bw, bh, 8, y0 + 2, card_w, 36, 13,
                     warn ? AMBER_BG : EMERALD_BG, warn ? 0x20E0 : 0x0964, 240,
                     warn ? AMBER : EMERALD, 2);
    int nw = (int)lcd_text_width(notice);
    int nx = (bw - nw) / 2;
    if (nx < 16)
      nx = 16;
    lcd_buf_text_utf8(buf, bw, bh, nx, y0 + 12, notice, 1, WHITE, bw - 32);
  } else if (screen == UI_HOME) {
    bool has_media =
        p && *p->title &&
        (p->state == PLAYER_PLAYING || p->state == PLAYER_BUFFERING ||
         p->state == PLAYER_PAUSED);
    if (has_media) {
      bool playing = (p->state == PLAYER_PLAYING);
      bool buffering = (p->state == PLAYER_BUFFERING);
      uint16_t bdr = playing ? EMERALD : buffering ? CYAN : AMBER;
      fill_rrect_glass(buf, bw, bh, 8, y0 + 1, card_w, 39, 13, 0x0D06, 0x0863,
                       225, bdr, 1);
      if (playing || buffering)
        draw_play_icon(buf, bw, bh, 20, y0 + 10, playing ? EMERALD : CYAN);
      else
        draw_pause_icon(buf, bw, bh, 20, y0 + 10, AMBER);

      const int tx = 34, tw = bw - 54;
      int title_w = (int)lcd_text_width(p->title);
      if (title_w <= tw) {
        lcd_buf_text_utf8_clip(buf, bw, bh, tx, y0 + 7, tw, p->title, WHITE, 0);
      } else {
        int period = title_w + 40;
        int shift = (int)((ms / 38) % period);
        lcd_buf_text_utf8_clip(buf, bw, bh, tx, y0 + 7, tw, p->title, WHITE,
                               shift);
        if (shift > title_w - tw)
          lcd_buf_text_utf8_clip(buf, bw, bh, tx, y0 + 7, tw, p->title, WHITE,
                                 shift - period);
      }

      const int bx0 = 20, bw_bar = bw - 40;
      int fill_w = 0;
      if (p->duration_ms > 0) {
        uint32_t pos = p->position_ms > p->duration_ms ? p->duration_ms
                                                       : p->position_ms;
        fill_w = (int)((uint64_t)bw_bar * pos / p->duration_ms);
      } else if (buffering) {
        fill_w = (int)((ms / 15) % bw_bar);
      }
      for (int y = y0 + 30; y <= y0 + 32; y++)
        for (int x = 0; x < bw_bar; x++)
          put_px(buf, bw, bh, bx0 + x, y,
                 x < fill_w ? (playing ? CYAN : AMBER) : 0x18E4);
    } else if (bars <= 0) {
      fill_rrect_glass(buf, bw, bh, 10, y0 + 4, bw - 20, 32, 16, AMBER_BG,
                       0x20A0, 220, AMBER, 1);
      const char *warn = "Wi-Fi 未连接 · 正在重连";
      int ww = (int)lcd_text_width(warn);
      lcd_buf_text_utf8(buf, bw, bh, (bw - ww) / 2, y0 + 12, warn, 1, AMBER,
                        bw - 32);
    } else {
      fill_rrect_glass(buf, bw, bh, 10, y0 + 4, bw - 20, 32, 16, 0x0CC5, 0x0843,
                       215, CARD_LINE, 1);
      const char *tip = (bw > 260) ? "K1/K2 选卡   K0 进入   K3 帮助"
                                   : "K1/K2选  K0进  K3帮助";
      int tw = (int)lcd_text_width(tip);
      lcd_buf_text_utf8(buf, bw, bh, (bw - tw) / 2, y0 + 12, tip, 1, SOFT,
                        bw - 32);
    }
  } else {
    const char *tip = screen == UI_LEVEL ? "K0校准  K1锁  K2肤  K3容差"
                    : (bw > 260)         ? "K0播/进  K1+  K2-  K3静/退  长按BOOT帮助"
                                         : "K0播/进 K1+ K2- K3退 BOOT帮";
    int tw = (int)lcd_text_width(tip);
    lcd_buf_text_utf8(buf, bw, bh, (bw - tw) / 2, y0 + 15, tip, 1, MID, bw - 8);
  }
}

// ---- Full-Screen Modern Glassmorphic Home Renderer (240 x 320 -> 1 DMA) ----
static esp_err_t render_home_full(int bars, const char *ip_str, bool ap_mode,
                                  int voice, const player_info_t *p, int sel,
                                  bool sensor_ok, float pitch, float roll,
                                  float tol_deg, int64_t ms,
                                  int64_t listen_start_ms, int64_t notice_until,
                                  const char *notice, unsigned anim) {
  for (int y = 0; y < SCR_H; y++) {
    uint16_t row = lerp565(BG_TOP, BG, y, SCR_H - 1);
    for (int x = 0; x < SCR_W; x++)
      canvas[y * SCR_W + x] = row;
  }

  // Subtle, refined ambient glows (high contrast on 2.4" IPS LCD)
  add_radial_glow(canvas, SCR_W, SCR_H, 120, 56, 86,
                  sel == 0 ? 0x120A : 0x0A46, 34);
  add_radial_glow(canvas, SCR_W, SCR_H, sel == 0 ? 63 : 177, 184, 84,
                  sel == 0 ? CYAN : EMERALD, 38);

  // Clean Top Status Row: Wi-Fi bars + IP (192.168.4.1 when unprovisioned) on left; Mic + Speaker + Vol on right
  draw_wifi_bars(canvas, SCR_W, SCR_H, 6, 6, bars);
  lcd_buf_text_utf8(canvas, SCR_W, SCR_H, 24, 5, ip_str, 1,
                    bars > 0 ? SOFT : AMBER, 120);

  bool muted = (p->mute || p->volume == 0);
  fill_rrect_glass(canvas, SCR_W, SCR_H, 146, 4, 88, 21, 10, 0x0CE6, 0x0863,
                   215, voice == 2 ? EMERALD : CARD_LINE, 1);
  uint16_t mic_c = voice == 2 ? ((anim & 4) ? WHITE : EMERALD)
                 : voice == 1 ? CYAN
                              : FAINT;
  draw_mic_icon(canvas, SCR_W, SCR_H, 152, 8, mic_c);
  draw_speaker_icon(canvas, SCR_W, SCR_H, 166, 9, muted ? AMBER : SOFT, muted);
  char vol_str[16];
  if (muted)
    strcpy(vol_str, "静音");
  else
    snprintf(vol_str, sizeof vol_str, "%u%%", (unsigned)p->volume);
  int vw = (int)lcd_text_width(vol_str);
  lcd_buf_text_utf8(canvas, SCR_W, SCR_H, 230 - vw, 6, vol_str, 1,
                    muted ? AMBER : WHITE, 48);
  int vbar_w = muted ? 0 : (int)(50u * p->volume / 100u);
  for (int x = 0; x < 50; x++) {
    uint16_t vc = x < vbar_w ? (p->volume >= 85 ? AMBER : CYAN) : 0x18E4;
    put_px(canvas, SCR_W, SCR_H, 180 + x, 22, vc);
  }

  // Hero Digital Clock (SNTP) or Brand Header
  time_t now_sec = time(NULL);
  struct tm tm_now;
  localtime_r(&now_sec, &tm_now);
  if (tm_now.tm_year + 1900 >= 2024) {
    int h = tm_now.tm_hour, m = tm_now.tm_min;
    int cx0 = 43, cy0 = 34;
    draw_big_digit(canvas, SCR_W, SCR_H, cx0 + 0, cy0, h / 10, WHITE, ICE);
    draw_big_digit(canvas, SCR_W, SCR_H, cx0 + 38, cy0, h % 10, WHITE, ICE);
    uint16_t col_c = (tm_now.tm_sec & 1) ? CYAN : CYAN_DIM;
    fill_circle_buf(canvas, SCR_W, SCR_H, 120, cy0 + 14, 3, col_c);
    fill_circle_buf(canvas, SCR_W, SCR_H, 120, cy0 + 32, 3, col_c);
    draw_big_digit(canvas, SCR_W, SCR_H, cx0 + 86, cy0, m / 10, WHITE, ICE);
    draw_big_digit(canvas, SCR_W, SCR_H, cx0 + 124, cy0, m % 10, WHITE, ICE);

    static const char *wk[] = {"日", "一", "二", "三", "四", "五", "六"};
    char date_str[48];
    snprintf(date_str, sizeof date_str, "%d月%d日 周%s  ·  %s",
             tm_now.tm_mon + 1, tm_now.tm_mday, wk[tm_now.tm_wday % 7],
             voice ? "小爱同学" : "DLNA");
    int dw = (int)lcd_text_width(date_str);
    lcd_buf_text_utf8(canvas, SCR_W, SCR_H, (SCR_W - dw) / 2, 90, date_str, 1,
                      MID, 224);
  } else {
    const char *brand = "小爱音箱";
    int bw_px = (int)lcd_text_width(brand) * 2;
    lcd_buf_text_utf8(canvas, SCR_W, SCR_H, (SCR_W - bw_px) / 2, 40, brand, 2,
                      WHITE, 224);
    const char *sub = (ap_mode && bars == 0) ? "热点: " WIFI_AP_SSID
                    : voice                  ? "小爱同学 · 随时唤醒"
                                             : "DLNA 智能桌面终端";
    int sw = (int)lcd_text_width(sub);
    fill_rrect_glass(canvas, SCR_W, SCR_H, (SCR_W - sw - 20) / 2, 84, sw + 20,
                     22, 11, 0x0CC5, 0x0843, 210,
                     (ap_mode && bars == 0) ? AMBER : CYAN_DIM, 1);
    lcd_buf_text_utf8(canvas, SCR_W, SCR_H, (SCR_W - sw) / 2, 87, sub, 1,
                      (ap_mode && bars == 0) ? AMBER : SOFT, 220);
  }

  // ---- Left Tile: Music Player (x=10, y=118, 106x140) ----
  {
    bool act = (sel == 0);
    int tx = 10, ty = 118, tw = 106, th = 140;
    fill_rrect_glass(canvas, SCR_W, SCR_H, tx, ty, tw, th, 18,
                     act ? 0x0E09 : CARD_TOP, act ? 0x08A5 : CARD_BOT, 225,
                     act ? CYAN : CARD_LINE, act ? 2 : 1);
    int cx = tx + 53, cy = ty + 44;
    if (act)
      add_radial_glow(canvas, SCR_W, SCR_H, cx, cy, 33, CYAN, 42);
    fill_circle_buf(canvas, SCR_W, SCR_H, cx, cy, 27, 0x0843);
    draw_circle_buf(canvas, SCR_W, SCR_H, cx, cy, 27, act ? CYAN : 0x3A8C);
    draw_circle_buf(canvas, SCR_W, SCR_H, cx, cy, 22, 0x1947);
    draw_circle_buf(canvas, SCR_W, SCR_H, cx, cy, 17, 0x1947);
    float spin = (p->state == PLAYER_PLAYING)
                     ? (float)(ms % 3600) * 0.0017453f
                     : 2.356f;
    for (int side = 0; side < 2; side++) {
      float base_a = spin + side * 3.1415926f;
      for (int k = -2; k <= 2; k++) {
        float a = base_a + k * 0.11f;
        int sx = cx + lroundf(19.5f * cosf(a));
        int sy = cy + lroundf(19.5f * sinf(a));
        uint8_t al = (uint8_t)(200 - abs(k) * 45);
        blend_px(canvas, SCR_W, SCR_H, sx, sy, WHITE, al);
        blend_px(canvas, SCR_W, SCR_H, cx + lroundf(20.5f * cosf(a)),
                 cy + lroundf(20.5f * sinf(a)), ICE, al / 2);
      }
    }
    fill_circle_buf(canvas, SCR_W, SCR_H, cx, cy, 11, act ? CYAN : 0x238E);
    fill_circle_buf(canvas, SCR_W, SCR_H, cx + lroundf(7.0f * cosf(spin)),
                    cy + lroundf(7.0f * sinf(spin)), 1, WHITE);
    fill_circle_buf(canvas, SCR_W, SCR_H, cx, cy, 4, 0x0842);
    if (p->state == PLAYER_PLAYING) {
      for (int i = 0; i < 4; i++) {
        int h = 4 + (int)(6.0f * (1.0f + sinf(anim * 0.55f + i * 1.2f)));
        int bx = cx - 9 + i * 5;
        for (int y = cy + 25 - h; y <= cy + 25; y++) {
          put_px(canvas, SCR_W, SCR_H, bx, y, EMERALD);
          put_px(canvas, SCR_W, SCR_H, bx + 1, y, EMERALD);
          put_px(canvas, SCR_W, SCR_H, bx + 2, y, EMERALD);
        }
      }
    }
    const char *label = "音乐播放";
    int lw = (int)lcd_text_width(label);
    lcd_buf_text_utf8(canvas, SCR_W, SCR_H, tx + (tw - lw) / 2, ty + 81, label,
                      1, act ? WHITE : SOFT, tw - 8);
    const char *sub = p->state == PLAYER_PLAYING   ? "正在播放"
                    : p->state == PLAYER_BUFFERING ? "正在缓冲"
                    : p->state == PLAYER_PAUSED    ? "已暂停"
                                                   : "DLNA 音箱";
    uint16_t p_bg = p->state == PLAYER_PLAYING ? EMERALD_BG
                  : p->state == PLAYER_PAUSED  ? AMBER_BG
                                               : 0x0CE6;
    uint16_t p_fg = p->state == PLAYER_PLAYING ? EMERALD
                  : p->state == PLAYER_PAUSED  ? AMBER
                                               : (act ? CYAN : MID);
    fill_rrect_glass(canvas, SCR_W, SCR_H, tx + 10, ty + 106, tw - 20, 22, 11,
                     p_bg, p_bg, 225, act ? p_fg : CARD_LINE, 1);
    int sw = (int)lcd_text_width(sub);
    lcd_buf_text_utf8(canvas, SCR_W, SCR_H, tx + (tw - sw) / 2, ty + 109, sub,
                      1, p_fg, tw - 24);
  }

  // ---- Right Tile: Spirit Level (x=124, y=118, 106x140) ----
  {
    bool act = (sel == 1);
    int tx = 124, ty = 118, tw = 106, th = 140;
    bool flat = sensor_ok && fabsf(pitch) <= tol_deg && fabsf(roll) <= tol_deg;
    bool steep = sensor_ok && (fabsf(pitch) > 15.0f || fabsf(roll) > 15.0f);
    uint16_t state_fg = !sensor_ok ? MID
                      : flat       ? EMERALD
                      : steep      ? CORAL
                                   : AMBER;
    uint16_t state_bg = !sensor_ok ? 0x18E3
                      : flat       ? EMERALD_BG
                      : steep      ? CORAL_BG
                                   : AMBER_BG;
    fill_rrect_glass(canvas, SCR_W, SCR_H, tx, ty, tw, th, 18,
                     act ? 0x09C5 : CARD_TOP, act ? 0x0863 : CARD_BOT, 225,
                     act ? (steep ? CORAL : EMERALD) : CARD_LINE, act ? 2 : 1);
    int cx = tx + 53, cy = ty + 44;
    if (act)
      add_radial_glow(canvas, SCR_W, SCR_H, cx, cy, 33, state_fg, 38);
    fill_circle_buf(canvas, SCR_W, SCR_H, cx, cy, 27, 0x0884);
    draw_circle_buf(canvas, SCR_W, SCR_H, cx, cy, 27,
                    act ? state_fg : (flat ? EMERALD : 0x3A8C));
    draw_circle_buf(canvas, SCR_W, SCR_H, cx, cy, 17, 0x1A08);
    for (int d = -23; d <= 23; d++) {
      put_px(canvas, SCR_W, SCR_H, cx + d, cy, 0x2249);
      put_px(canvas, SCR_W, SCR_H, cx, cy + d, 0x2249);
    }
    for (int i = 0; i < 12; i++) {
      float a = i * 0.5235988f;
      int x1 = cx + lroundf(22.f * cosf(a)), y1 = cy + lroundf(22.f * sinf(a));
      int x2 = cx + lroundf(25.f * cosf(a)), y2 = cy + lroundf(25.f * sinf(a));
      put_px(canvas, SCR_W, SCR_H, x1, y1, SOFT);
      put_px(canvas, SCR_W, SCR_H, x2, y2, SOFT);
    }
    draw_circle_buf(canvas, SCR_W, SCR_H, cx, cy, 8, flat ? EMERALD : CYAN_DIM);
    if (sensor_ok) {
      float bx = roll * 0.72f, by = -pitch * 0.72f;
      float dist = sqrtf(bx * bx + by * by);
      if (dist > 16.0f) {
        bx *= 16.0f / dist;
        by *= 16.0f / dist;
      }
      int px = cx + lroundf(bx), py = cy + lroundf(by);
      fill_circle_buf(canvas, SCR_W, SCR_H, px, py, 6, state_fg);
      put_px(canvas, SCR_W, SCR_H, px - 2, py - 2, WHITE);
      put_px(canvas, SCR_W, SCR_H, px - 1, py - 2, WHITE);
      put_px(canvas, SCR_W, SCR_H, px - 2, py - 1, WHITE);
    }
    const char *label = "水平仪";
    int lw = (int)lcd_text_width(label);
    lcd_buf_text_utf8(canvas, SCR_W, SCR_H, tx + (tw - lw) / 2, ty + 81, label,
                      1, act ? WHITE : SOFT, tw - 8);
    char ang[24];
    if (!sensor_ok)
      strcpy(ang, "未连接");
    else if (flat)
      strcpy(ang, "已水平");
    else
      snprintf(ang, sizeof ang, "%+.0f°/%+.0f°", pitch, roll);
    fill_rrect_glass(canvas, SCR_W, SCR_H, tx + 10, ty + 106, tw - 20, 22, 11,
                     state_bg, state_bg, 225, act ? state_fg : CARD_LINE, 1);
    int sw = (int)lcd_text_width(ang);
    lcd_buf_text_utf8(canvas, SCR_W, SCR_H, tx + (tw - sw) / 2, ty + 109, ang,
                      1, state_fg, tw - 22);
  }

  draw_bottom_into(canvas, SCR_W, SCR_H, 272, UI_HOME, voice, ms,
                   listen_start_ms, notice_until, notice, p, bars, anim);

  return ESP_OK;
}

// ---- Landscape 320x240 Modern Smart-Display Home Renderer ----
static esp_err_t render_home_land(int bars, const char *ip_str, bool ap_mode,
                                  int voice, const player_info_t *p, int sel,
                                  bool sensor_ok, float pitch, float roll,
                                  float tol_deg, int64_t ms,
                                  int64_t listen_start_ms, int64_t notice_until,
                                  const char *notice, unsigned anim) {
  const int W = 320, H = 240;
  for (int y = 0; y < H; y++) {
    uint16_t row = lerp565(BG_TOP, BG, y, H - 1);
    for (int x = 0; x < W; x++)
      canvas[y * W + x] = row;
  }
  add_radial_glow(canvas, W, H, 98, 95, 92, sel == 0 ? 0x120A : 0x0A46, 32);
  add_radial_glow(canvas, W, H, 252, sel == 0 ? 68 : 150, 74,
                  sel == 0 ? CYAN : EMERALD, 36);

  // Top Status Bar (y=4..24): Show STA IP or Setup AP IP clearly on top-left
  draw_wifi_bars(canvas, W, H, 10, 6, bars);
  char top_lbl[36];
  if (bars > 0)
    snprintf(top_lbl, sizeof top_lbl, "%s", ip_str);
  else if (ap_mode)
    snprintf(top_lbl, sizeof top_lbl, "配网 %s", ip_str);
  else
    snprintf(top_lbl, sizeof top_lbl, "%s", ip_str);
  lcd_buf_text_utf8(canvas, W, H, 30, 5, top_lbl, 1, bars > 0 ? SOFT : AMBER,
                    176);

  bool muted = (p->mute || p->volume == 0);
  fill_rrect_glass(canvas, W, H, 212, 3, 100, 21, 10, 0x0CE6, 0x0863, 215,
                   voice == 2 ? EMERALD : CARD_LINE, 1);
  uint16_t mic_c = voice == 2 ? ((anim & 4) ? WHITE : EMERALD)
                 : voice == 1 ? CYAN
                              : FAINT;
  draw_mic_icon(canvas, W, H, 220, 7, mic_c);
  draw_speaker_icon(canvas, W, H, 236, 8, muted ? AMBER : SOFT, muted);
  char vol_str[16];
  if (muted)
    strcpy(vol_str, "静音");
  else
    snprintf(vol_str, sizeof vol_str, "%u%%", (unsigned)p->volume);
  int vw = (int)lcd_text_width(vol_str);
  lcd_buf_text_utf8(canvas, W, H, 306 - vw, 5, vol_str, 1,
                    muted ? AMBER : WHITE, 54);
  int vbar_w = muted ? 0 : (int)(52u * p->volume / 100u);
  for (int x = 0; x < 52; x++) {
    uint16_t vc = x < vbar_w ? (p->volume >= 85 ? AMBER : CYAN) : 0x18E4;
    put_px(canvas, W, H, 252 + x, 21, vc);
  }

  // Left Hero Clock Card (x=10, y=30, w=178, h=158)
  fill_rrect_glass(canvas, W, H, 10, 30, 178, 158, 16, CARD_TOP, CARD_BOT, 220,
                   CARD_LINE, 1);
  time_t now_sec = time(NULL);
  struct tm tm_now;
  localtime_r(&now_sec, &tm_now);
  if (tm_now.tm_year + 1900 >= 2024) {
    int h = tm_now.tm_hour, m = tm_now.tm_min;
    int cx0 = 20, cy0 = 46;
    draw_big_digit(canvas, W, H, cx0 + 0, cy0, h / 10, WHITE, ICE);
    draw_big_digit(canvas, W, H, cx0 + 36, cy0, h % 10, WHITE, ICE);
    uint16_t col_c = (tm_now.tm_sec & 1) ? CYAN : CYAN_DIM;
    fill_circle_buf(canvas, W, H, 99, cy0 + 14, 3, col_c);
    fill_circle_buf(canvas, W, H, 99, cy0 + 32, 3, col_c);
    draw_big_digit(canvas, W, H, cx0 + 90, cy0, m / 10, WHITE, ICE);
    draw_big_digit(canvas, W, H, cx0 + 126, cy0, m % 10, WHITE, ICE);

    static const char *wk[] = {"日", "一", "二", "三", "四", "五", "六"};
    char date_str[40];
    snprintf(date_str, sizeof date_str, "%d月%d日  周%s", tm_now.tm_mon + 1,
             tm_now.tm_mday, wk[tm_now.tm_wday % 7]);
    int dw = (int)lcd_text_width(date_str);
    lcd_buf_text_utf8(canvas, W, H, 10 + (178 - dw) / 2, 106, date_str, 1, SOFT,
                      166);
  } else {
    const char *brand = "小爱音箱";
    int bw_px = (int)lcd_text_width(brand) * 2;
    lcd_buf_text_utf8(canvas, W, H, 10 + (178 - bw_px) / 2, 56, brand, 2, WHITE,
                      168);
  }
  // Wake word or AP setup pill inside lower hero card
  const char *wake_tip = (ap_mode && bars == 0) ? "热点 " WIFI_AP_SSID
                       : voice                  ? "喊“小爱同学”随时唤醒"
                                                : "DLNA 智能桌面终端";
  int wtw = (int)lcd_text_width(wake_tip);
  fill_rrect_glass(canvas, W, H, 14, 144, 170, 28, 12, 0x09C5, 0x0843, 220,
                   (ap_mode && bars == 0) ? AMBER : CYAN_DIM, 1);
  lcd_buf_text_utf8(canvas, W, H, 10 + (178 - wtw) / 2, 150, wake_tip, 1,
                    (ap_mode && bars == 0) ? AMBER : CYAN, 162);

  // Right Stacked Card 1: Music Player (x=196, y=30, w=114, h=76)
  {
    bool act = (sel == 0);
    int tx = 196, ty = 30, tw = 114, th = 76;
    fill_rrect_glass(canvas, W, H, tx, ty, tw, th, 15,
                     act ? 0x0E09 : CARD_TOP, act ? 0x08A5 : CARD_BOT, 225,
                     act ? CYAN : CARD_LINE, act ? 2 : 1);
    int cx = tx + 27, cy = ty + 38;
    fill_circle_buf(canvas, W, H, cx, cy, 19, 0x0843);
    draw_circle_buf(canvas, W, H, cx, cy, 19, act ? CYAN : 0x3A8C);
    draw_circle_buf(canvas, W, H, cx, cy, 14, 0x1947);
    float spin = (p->state == PLAYER_PLAYING)
                     ? (float)(ms % 3600) * 0.0017453f
                     : 2.356f;
    blend_px(canvas, W, H, cx + lroundf(13.f * cosf(spin)),
             cy + lroundf(13.f * sinf(spin)), WHITE, 220);
    blend_px(canvas, W, H, cx - lroundf(13.f * cosf(spin)),
             cy - lroundf(13.f * sinf(spin)), WHITE, 180);
    fill_circle_buf(canvas, W, H, cx, cy, 8, act ? CYAN : 0x238E);
    fill_circle_buf(canvas, W, H, cx, cy, 3, 0x0842);

    lcd_buf_text_utf8(canvas, W, H, tx + 52, ty + 14, "音乐", 1,
                      act ? WHITE : SOFT, 56);
    const char *sub = p->state == PLAYER_PLAYING   ? "播放中"
                    : p->state == PLAYER_BUFFERING ? "缓冲中"
                    : p->state == PLAYER_PAUSED    ? "已暂停"
                                                   : "DLNA";
    uint16_t fg = p->state == PLAYER_PLAYING ? EMERALD
                : p->state == PLAYER_PAUSED  ? AMBER
                                             : (act ? CYAN : MID);
    lcd_buf_text_utf8(canvas, W, H, tx + 52, ty + 42, sub, 1, fg, 58);
  }

  // Right Stacked Card 2: Spirit Level (x=196, y=112, w=114, h=76)
  {
    bool act = (sel == 1);
    int tx = 196, ty = 112, tw = 114, th = 76;
    bool flat = sensor_ok && fabsf(pitch) <= tol_deg && fabsf(roll) <= tol_deg;
    bool steep = sensor_ok && (fabsf(pitch) > 15.0f || fabsf(roll) > 15.0f);
    uint16_t fg = !sensor_ok ? MID : flat ? EMERALD : steep ? CORAL : AMBER;
    fill_rrect_glass(canvas, W, H, tx, ty, tw, th, 15,
                     act ? 0x09C5 : CARD_TOP, act ? 0x0863 : CARD_BOT, 225,
                     act ? (steep ? CORAL : EMERALD) : CARD_LINE, act ? 2 : 1);
    int cx = tx + 27, cy = ty + 38;
    fill_circle_buf(canvas, W, H, cx, cy, 19, 0x0884);
    draw_circle_buf(canvas, W, H, cx, cy, 19, act ? fg : 0x3A8C);
    for (int d = -15; d <= 15; d++) {
      put_px(canvas, W, H, cx + d, cy, 0x2249);
      put_px(canvas, W, H, cx, cy + d, 0x2249);
    }
    if (sensor_ok) {
      float bx = roll * 0.48f, by = -pitch * 0.48f;
      float dist = sqrtf(bx * bx + by * by);
      if (dist > 11.0f) {
        bx *= 11.0f / dist;
        by *= 11.0f / dist;
      }
      fill_circle_buf(canvas, W, H, cx + lroundf(bx), cy + lroundf(by), 4, fg);
    }
    lcd_buf_text_utf8(canvas, W, H, tx + 52, ty + 14, "水平仪", 1,
                      act ? WHITE : SOFT, 58);
    char ang[20];
    if (!sensor_ok)
      strcpy(ang, "未连接");
    else if (flat)
      strcpy(ang, "已水平");
    else
      snprintf(ang, sizeof ang, "%+.0f°", roll);
    lcd_buf_text_utf8(canvas, W, H, tx + 52, ty + 42, ang, 1, fg, 58);
  }

  // Wide Floating Bottom Dock (y=194..236)
  draw_bottom_into(canvas, W, H, 194, UI_HOME, voice, ms, listen_start_ms,
                   notice_until, notice, p, bars, anim);
  return ESP_OK;
}

// ---- Landscape 320x240 Full-Framebuffer Widescreen Music Player ----
static esp_err_t render_music_land(int bars, const char *ip_str, int voice,
                                   const player_info_t *p,
                                   const lyric_lines *view, bool have_lrc,
                                   const char *fmt, int64_t ms,
                                   int64_t listen_start_ms,
                                   int64_t notice_until, const char *notice,
                                   unsigned anim) {
  const int W = 320, H = 240;
  for (int y = 0; y < H; y++) {
    uint16_t row = lerp565(BG_TOP, BG, y, H - 1);
    for (int x = 0; x < W; x++)
      canvas[y * W + x] = row;
  }
  add_radial_glow(canvas, W, H, 58, 92, 74,
                  p->state == PLAYER_PLAYING ? CYAN : 0x120A, 38);

  // Top Bar (y=0..24)
  for (int y = 0; y < 24; y++) {
    uint16_t c = (y == 23) ? TOP_LINE : TOP_BG;
    for (int x = 0; x < W; x++)
      canvas[y * W + x] = c;
  }
  draw_wifi_bars(canvas, W, H, 8, 5, bars);
  lcd_buf_text_utf8(canvas, W, H, 28, 4, ip_str, 1, SOFT, 150);
  uint16_t mic_c = voice == 2 ? ((anim & 4) ? WHITE : EMERALD)
                 : voice == 1 ? CYAN
                              : FAINT;
  bool muted = (p->mute || p->volume == 0);
  draw_mic_icon(canvas, W, H, 226, 5, mic_c);
  draw_speaker_icon(canvas, W, H, 242, 6, muted ? AMBER : SOFT, muted);
  char vbuf[16];
  if (muted)
    strcpy(vbuf, "静音");
  else
    snprintf(vbuf, sizeof vbuf, "%u%%", (unsigned)p->volume);
  int vw = (int)lcd_text_width(vbuf);
  lcd_buf_text_utf8(canvas, W, H, 312 - vw, 4, vbuf, 1, muted ? AMBER : WHITE,
                    56);

  // Left Vinyl Panel (x=10, y=30, w=98, h=144)
  fill_rrect_glass(canvas, W, H, 10, 30, 98, 144, 14, CARD_TOP, CARD_BOT, 225,
                   p->state == PLAYER_PLAYING ? CYAN : CARD_LINE, 1);
  int cx = 59, cy = 84;
  fill_circle_buf(canvas, W, H, cx, cy, 36, 0x0843);
  draw_circle_buf(canvas, W, H, cx, cy, 36,
                  p->state == PLAYER_PLAYING ? CYAN : 0x3A8C);
  draw_circle_buf(canvas, W, H, cx, cy, 29, 0x1947);
  draw_circle_buf(canvas, W, H, cx, cy, 22, 0x1947);
  float spin = (p->state == PLAYER_PLAYING)
                   ? (float)(ms % 3600) * 0.0017453f
                   : 2.356f;
  for (int side = 0; side < 2; side++) {
    float base_a = spin + side * 3.1415926f;
    for (int k = -2; k <= 2; k++) {
      float a = base_a + k * 0.10f;
      uint8_t al = (uint8_t)(200 - abs(k) * 45);
      blend_px(canvas, W, H, cx + lroundf(25.5f * cosf(a)),
               cy + lroundf(25.5f * sinf(a)), WHITE, al);
    }
  }
  fill_circle_buf(canvas, W, H, cx, cy, 13,
                  p->state == PLAYER_PLAYING ? CYAN : 0x238E);
  fill_circle_buf(canvas, W, H, cx + lroundf(8.f * cosf(spin)),
                  cy + lroundf(8.f * sinf(spin)), 1, WHITE);
  fill_circle_buf(canvas, W, H, cx, cy, 4, 0x0842);
  if (p->state == PLAYER_PLAYING) {
    for (int i = 0; i < 5; i++) {
      int h = 4 + (int)(7.0f * (1.0f + sinf(anim * 0.55f + i * 1.15f)));
      int bx = cx - 12 + i * 6;
      for (int y = 142 - h; y <= 142; y++) {
        put_px(canvas, W, H, bx, y, EMERALD);
        put_px(canvas, W, H, bx + 1, y, EMERALD);
        put_px(canvas, W, H, bx + 2, y, EMERALD);
      }
    }
  }
  int fw = (int)lcd_text_width(fmt);
  lcd_buf_text_utf8(canvas, W, H, 10 + (98 - fw) / 2, 150, fmt, 1, MID, 90);

  // Right Info + Synchronized Lyrics Panel (x=116, y=30, w=194, h=144)
  const char *title = *p->title ? p->title : "小爱智能音箱";
  int tw = (int)lcd_text_width(title);
  if (tw <= 190) {
    lcd_buf_text_utf8_clip(canvas, W, H, 118, 32, 190, title, WHITE, 0);
  } else {
    int period = tw + 40;
    int shift = (int)((ms / 38) % period);
    lcd_buf_text_utf8_clip(canvas, W, H, 118, 32, 190, title, WHITE, shift);
    if (shift > tw - 190)
      lcd_buf_text_utf8_clip(canvas, W, H, 118, 32, 190, title, WHITE,
                             shift - period);
  }
  lcd_buf_text_utf8_clip(canvas, W, H, 118, 52, 190,
                         *p->artist ? p->artist : "Wi-Fi / DLNA 投屏", MID, 0);
  for (int x = 118; x < 308; x++)
    put_px(canvas, W, H, x, 72, CARD_LINE);

  if (have_lrc && view) {
    lcd_buf_text_utf8_clip(canvas, W, H, 118, 82, 190, view->line[1], MID, 0);
    // Active current lyric line with horizontal pan if wide
    int lw = (int)lcd_text_width(view->full);
    int pan = 0;
    if (lw > 190 && view->end > view->begin) {
      uint32_t span = view->end - view->begin;
      uint32_t passed = p->position_ms >= view->end
                            ? span
                            : (p->position_ms > view->begin
                                   ? p->position_ms - view->begin
                                   : 0);
      pan = (int)((uint64_t)(lw - 190) * passed / span);
    }
    fill_rrect_glass(canvas, W, H, 114, 106, 198, 26, 8, 0x0CE6, 0x0843, 210,
                     CYAN_DIM, 1);
    lcd_buf_text_utf8_clip(canvas, W, H, 118, 111, 190, view->full, WHITE, pan);
    lcd_buf_text_utf8_clip(canvas, W, H, 118, 142, 190, view->line[3], MID, 0);
  } else if (view) {
    lcd_buf_text_utf8_clip(canvas, W, H, 118, 86, 190, view->line[1], MID, 0);
    lcd_buf_text_utf8_clip(canvas, W, H, 118, 112, 190, view->line[2], WHITE,
                           0);
    lcd_buf_text_utf8_clip(canvas, W, H, 118, 138, 190, view->line[3], SOFT, 0);
  }

  // Progress Bar Row (y=179..195)
  char t1[16], t2[16];
  unsigned s1 = p->position_ms / 1000;
  snprintf(t1, sizeof t1, "%02u:%02u", s1 / 60, s1 % 60);
  if (p->duration_ms) {
    unsigned s2 = p->duration_ms / 1000;
    snprintf(t2, sizeof t2, "%02u:%02u", s2 / 60, s2 % 60);
  } else {
    strcpy(t2, "--:--");
  }
  lcd_buf_text_utf8(canvas, W, H, 10, 178, t1, 1, SOFT, 48);
  lcd_buf_text_utf8(canvas, W, H, 268, 178, t2, 1, SOFT, 48);
  const int px0 = 58, pw = 204;
  int dot_x = px0;
  if (p->duration_ms > 0) {
    uint32_t pos = p->position_ms > p->duration_ms ? p->duration_ms
                                                   : p->position_ms;
    dot_x = px0 + (int)((uint64_t)pw * pos / p->duration_ms);
  }
  for (int y = 185; y <= 187; y++)
    for (int x = px0; x <= px0 + pw; x++)
      put_px(canvas, W, H, x, y, x <= dot_x ? CYAN : 0x1947);
  fill_circle_buf(canvas, W, H, dot_x, 186, 4, WHITE);

  // Bottom Hint / Voice Overlay (y=198..238)
  draw_bottom_into(canvas, W, H, 198, UI_MUSIC, voice, ms, listen_start_ms,
                   notice_until, notice, p, bars, anim);
  return ESP_OK;
}

// Floating stepless volume OSD card drawn onto current fb_gfx canvas
static void draw_vol_osd_on_canvas(uint8_t volume, bool mute) {
  int sw = fb_width();
  const int ow = 192, oh = 48;
  const int ox = (sw - ow) / 2, oy = 38;
  fb_fill_rrect_alpha(ox, oy, ow, oh, 12, fb_rgb(10, 18, 30), 235);
  uint16_t border = (mute || volume == 0) ? CORAL : CYAN;
  fb_draw_rrect(ox, oy, ow, oh, 12, border);

  char vtxt[24];
  if (mute || volume == 0)
    strcpy(vtxt, "已静音  0%");
  else
    snprintf(vtxt, sizeof vtxt, "音量  %u%%", (unsigned)volume);
  fb_draw_text_utf8(ox + 14, oy + 7, vtxt, 1, WHITE);

  const int bx = ox + 14, by = oy + 30, bw = ow - 28, bh = 9;
  fb_fill_rrect(bx, by, bw, bh, 4, fb_rgb(28, 42, 62));
  int fill_w = (mute || volume == 0) ? 0 : (bw * (int)volume) / 100;
  if (fill_w > 0) {
    uint16_t bar_col = volume >= 85 ? AMBER : EMERALD;
    fb_fill_rrect(bx, by, fill_w < 8 ? 8 : fill_w, bh, 4, bar_col);
  }
}

// Dedicated Volume OSD strip push for partial-rendered UI_MUSIC page.
// Spans full lyric width (x=4..235) at y=98..143 (oh=46) so it sits cleanly
// between lyric row 0 (y=82..97) and active lyric row 2 (y=146..161), and
// cleanly masks row 1 (y=114..129) with no leftover text peeking at the edges.
static esp_err_t draw_music_vol_osd(uint8_t volume, bool mute) {
  const int sw = 232, oh = 46;
  const int cw = 192, cx = (sw - cw) / 2;
  for (int i = 0; i < sw * oh; i++)
    canvas[i] = BG;
  fill_rrect_glass(canvas, sw, oh, cx, 0, cw, oh, 12, 0x0CE6, 0x0843, 240,
                   (mute || volume == 0) ? CORAL : CYAN, 2);
  char vtxt[24];
  if (mute || volume == 0)
    strcpy(vtxt, "已静音  0%");
  else
    snprintf(vtxt, sizeof vtxt, "音量  %u%%", (unsigned)volume);
  lcd_buf_text_utf8(canvas, sw, oh, cx + 14, 7, vtxt, 1, WHITE, cw - 28);
  const int bx = cx + 14, by = 29, bw = cw - 28, bh = 9;
  int fill_w = (mute || volume == 0) ? 0 : (bw * (int)volume) / 100;
  uint16_t bar_col = volume >= 85 ? AMBER : EMERALD;
  for (int y = by; y < by + bh; y++)
    for (int x = 0; x < bw; x++)
      put_px(canvas, sw, oh, bx + x, y, x < fill_w ? bar_col : 0x1947);
  return lcd_gfx_draw_bitmap(4, 98, sw, oh, canvas, sw * oh);
}

// Full-screen per-page 2-tab Help Modal (adaptive Portrait 240x320 & Landscape 320x240)
static esp_err_t render_help_modal(int screen, int tab) {
  int W = fb_width(), H = fb_height();
  bool land = (W > H);
  fb_fill_vgrad(0, 0, W, H, BG_TOP, BG);
  uint16_t accent = screen == UI_LEVEL ? EMERALD : CYAN;
  fb_fill_radial_glow(W / 2, 24, 90, accent, 30);

  const char *title = screen == UI_HOME  ? "主页 · 帮助"
                    : screen == UI_MUSIC ? "音乐 · 帮助"
                                         : "水平仪 · 帮助";
  fb_draw_text_utf8(12, land ? 7 : 10, title, 1, WHITE);

  int t1x = W - 104, t2x = W - 54, ty = land ? 4 : 7;
  fb_fill_rrect(t1x, ty, 44, 22, 11, tab == 0 ? accent : fb_rgb(18, 30, 46));
  fb_draw_text_utf8(t1x + 6, ty + 3, "按键", 1, tab == 0 ? BG : SOFT);
  fb_fill_rrect(t2x, ty, 44, 22, 11, tab == 1 ? accent : fb_rgb(18, 30, 46));
  fb_draw_text_utf8(t2x + 6, ty + 3, "语音", 1, tab == 1 ? BG : SOFT);
  fb_draw_hline(10, land ? 30 : 35, W - 20, CARD_LINE);

  if (tab == 0) {
    typedef struct {
      const char *key;
      const char *line1;
      const char *line2;
      uint16_t col;
    } key_row_t;
    static const key_row_t home_rows[5] = {
        {"K0", "短按：进入选中", "音乐 / 水平仪", CYAN},
        {"K1", "短按：选音乐", "长按：无极音量-", CYAN},
        {"K2", "短按：选水平仪", "长按：无极音量+", EMERALD},
        {"K3", "短按：打开帮助", "长按：开关屏幕", AMBER},
        {"BOOT", "短按：进入功能", "长按：随时帮助", SOFT},
    };
    static const key_row_t music_rows[5] = {
        {"K0", "播停 / 双击下首", "长按：快进+15秒", CYAN},
        {"K1", "短按：音量 +1%", "长按：无极音量+", EMERALD},
        {"K2", "短按：音量 -1%", "长按：无极音量-", EMERALD},
        {"K3", "静音 / 双击上首", "长按：快退-15秒", AMBER},
        {"BOOT", "短按：返回主页", "长按：随时帮助", SOFT},
    };
    static const key_row_t level_rows[5] = {
        {"K0", "短按：归零校准", "长按：清除零点", EMERALD},
        {"K1", "短按：锁定读数", "长按：无极音量-", CYAN},
        {"K2", "短按：切换皮肤", "长按：无极音量+", CYAN},
        {"K3", "短按：切换容差", "长按：开关屏幕", AMBER},
        {"BOOT", "短按：返回主页", "长按：随时帮助", SOFT},
    };
    const key_row_t *rows = screen == UI_HOME  ? home_rows
                          : screen == UI_MUSIC ? music_rows
                                               : level_rows;
    if (land) {
      // 2-column compact cards on 320x240
      for (int i = 0; i < 5; i++) {
        int col = i / 3;
        int row = i % 3;
        int rx = col == 0 ? 8 : 162;
        int ry = 36 + row * 54;
        int rw = 150, rh = 49;
        fb_fill_rrect(rx, ry, rw, rh, 9, fb_rgb(12, 22, 36));
        fb_draw_rrect(rx, ry, rw, rh, 9, CARD_LINE);
        fb_fill_rrect(rx + 4, ry + 13, 30, 22, 6, fb_rgb(20, 38, 56));
        fb_draw_rrect(rx + 4, ry + 13, 30, 22, 6, rows[i].col);
        const char *kshort = (i == 4) ? "BT" : rows[i].key;
        int kw = (int)strlen(kshort) * 6;
        fb_draw_text_small(rx + 4 + (30 - kw) / 2, ry + 21, kshort, 1,
                           rows[i].col);
        fb_draw_text_utf8(rx + 38, ry + 6, rows[i].line1, 1, WHITE);
        fb_draw_text_utf8(rx + 38, ry + 26, rows[i].line2, 1, MID);
      }
      // 6th slot shows auto-rotate tip
      fb_fill_rrect(162, 144, 150, 49, 9, EMERALD_BG);
      fb_draw_rrect(162, 144, 150, 49, 9, EMERALD);
      fb_draw_text_utf8(172, 151, "重力自动横竖屏", 1, EMERALD);
      fb_draw_text_utf8(172, 170, "旋转机身即可切换", 1, SOFT);
    } else {
      for (int i = 0; i < 5; i++) {
        int ry = 43 + i * 47;
        fb_fill_rrect(10, ry, 220, 42, 10, fb_rgb(12, 22, 36));
        fb_draw_rrect(10, ry, 220, 42, 10, CARD_LINE);
        fb_fill_rrect(16, ry + 10, 40, 22, 7, fb_rgb(20, 38, 56));
        fb_draw_rrect(16, ry + 10, 40, 22, 7, rows[i].col);
        int kw = (int)strlen(rows[i].key) * 6;
        fb_draw_text_small(16 + (40 - kw) / 2, ry + 18, rows[i].key, 1,
                           rows[i].col);
        fb_draw_text_utf8(64, ry + 4, rows[i].line1, 1, WHITE);
        fb_draw_text_utf8(64, ry + 22, rows[i].line2, 1, MID);
      }
    }
  } else {
    int banner_y = land ? 35 : 42;
    fb_fill_rrect(10, banner_y, W - 20, 24, 9, EMERALD_BG);
    fb_draw_rrect(10, banner_y, W - 20, 24, 9, EMERALD);
    fb_draw_text_utf8(22, banner_y + 4, "唤醒词：小爱同学 -> 我在", 1, EMERALD);

    static const char *home_v[6] = {
        "打开音乐 / 返回主页",
        "开始测量 / 水平仪",
        "播放 / 暂停 / 下一首",
        "大声 / 小声 / 静音",
        "快进 / 快退 / 读角度",
        "关屏 / 亮屏 / 帮助",
    };
    static const char *music_v[6] = {
        "播放音乐 / 继续",
        "暂停 / 停止播放",
        "下一首 / 上一首",
        "快进 / 快退 ±15秒",
        "大声 / 小声一点",
        "静音 / 取消 / 主页",
    };
    static const char *level_v[6] = {
        "开始测量 / 水平仪",
        "校准 / 归零",
        "播报角度 / 读一下",
        "切换容差 0.5/1/2",
        "换肤 / 切换皮肤",
        "锁定 / 解锁 / 主页",
    };
    const char **vlines = screen == UI_HOME  ? home_v
                        : screen == UI_MUSIC ? music_v
                                             : level_v;
    if (land) {
      for (int i = 0; i < 6; i++) {
        int col = i / 3, row = i % 3;
        int rx = col == 0 ? 8 : 162;
        int ry = 66 + row * 44;
        fb_fill_rrect(rx, ry, 150, 38, 8, fb_rgb(12, 22, 36));
        fb_draw_rrect(rx, ry, 150, 38, 8, CARD_LINE);
        fb_fill_circle(rx + 10, ry + 19, 3, accent);
        fb_draw_text_utf8(rx + 18, ry + 11, vlines[i], 1, SOFT);
      }
    } else {
      for (int i = 0; i < 6; i++) {
        int ry = 76 + i * 33;
        fb_fill_rrect(10, ry, 220, 28, 8, fb_rgb(12, 22, 36));
        fb_draw_rrect(10, ry, 220, 28, 8, CARD_LINE);
        fb_fill_circle(21, ry + 14, 3, accent);
        fb_draw_text_utf8(30, ry + 6, vlines[i], 1, SOFT);
      }
    }
  }

  int foot_y = H - 34;
  fb_fill_rrect(10, foot_y, W - 20, 26, 13, fb_rgb(16, 28, 44));
  fb_draw_rrect(10, foot_y, W - 20, 26, 13, accent);
  const char *ft = "K1/K2 切页   K0/BOOT 关闭";
  int ftw = (int)lcd_text_width(ft);
  fb_draw_text_utf8((W - ftw) / 2, foot_y + 5, ft, 1, WHITE);

  return fb_present();
}

// ---- Sub-page Top Bar (240 x 26) for Music / Spirit Level ----
static esp_err_t draw_sub_top_bar(int bars, const char *ip_str, int voice,
                                  uint8_t volume, bool mute, unsigned anim) {
  const int bw = 240, bh = 26;
  for (int y = 0; y < bh; y++) {
    uint16_t c = (y == bh - 1) ? TOP_LINE : TOP_BG;
    for (int x = 0; x < bw; x++)
      canvas[y * bw + x] = c;
  }
  draw_wifi_bars(canvas, bw, bh, 8, 6, bars);
  lcd_buf_text_utf8(canvas, bw, bh, 28, 5, ip_str, 1, SOFT, 122);
  uint16_t mic_c = voice == 2 ? ((anim & 4) ? WHITE : EMERALD)
                 : voice == 1 ? CYAN
                              : FAINT;
  draw_mic_icon(canvas, bw, bh, 154, 6, mic_c);
  char vol_str[16];
  if (mute || volume == 0)
    strcpy(vol_str, "静音");
  else
    snprintf(vol_str, sizeof vol_str, "音%u%%", (unsigned)volume);
  int vw = (int)lcd_text_width(vol_str);
  int vx = 234 - vw;
  if (vx < 168)
    vx = 168;
  lcd_buf_text_utf8(canvas, bw, bh, vx, 5, vol_str, 1,
                    (mute || volume == 0) ? AMBER : WHITE, 66);
  return lcd_gfx_draw_bitmap(0, 0, bw, bh, canvas, bw * bh);
}

static esp_err_t draw_sub_bottom(int screen, int voice, int64_t ms,
                                 int64_t listen_start_ms, int64_t notice_until,
                                 const char *notice, unsigned anim) {
  const int bw = 240, bh = 44;
  for (int i = 0; i < bw * bh; i++)
    canvas[i] = BG;
  draw_bottom_into(canvas, bw, bh, 0, screen, voice, ms, listen_start_ms,
                   notice_until, notice, NULL, 1, anim);
  return lcd_gfx_draw_bitmap(0, 274, bw, bh, canvas, bw * bh);
}

// ---- Spirit Level Trail Helper (adaptive Portrait / Landscape center) ----
static void record_planet_trail(level_ui_state_t *st, bool land) {
  float dx = st->roll * 2.1f;
  float dy = st->pitch * 2.1f;
  float max_d = land ? 58.0f : 62.0f;
  float dist = sqrtf(dx * dx + dy * dy);
  if (dist > max_d) {
    dx *= max_d / dist;
    dy *= max_d / dist;
  }
  int cx = land ? 104 : 120;
  int cy = land ? 118 : 124;
  int16_t px = (int16_t)(cx + (int)lroundf(dx));
  int16_t py = (int16_t)(cy + (int)lroundf(dy));
  st->trail_x[st->trail_head] = px;
  st->trail_y[st->trail_head] = py;
  st->trail_head = (uint8_t)((st->trail_head + 1) % LEVEL_TRAIL_LEN);
  if (st->trail_count < LEVEL_TRAIL_LEN)
    st->trail_count++;
}

// Gravity-based automatic Portrait (240x320) <-> Landscape (320x240) detection
static int detect_target_rot(int cur_rot, int screen, const level_t *v) {
  float ax = v->ax_g, ay = v->ay_g, az = v->az_g;
  // Lying flat on a desk -> hold current orientation without jitter
  if (fabsf(az) > 0.65f)
    return cur_rot;
  // While actively measuring slopes on Spirit Level, only auto-rotate when held
  // clearly upright vertically so tilting to measure does not spin the screen.
  if (screen == UI_LEVEL && fabsf(az) > 0.40f)
    return cur_rot;
  float abs_x = fabsf(ax), abs_y = fabsf(ay);
  if (abs_y > 0.64f && abs_y > abs_x + 0.22f)
    return ay > 0.0f ? 1 : 3; // +y = left edge down -> rot=1; -y = right edge down -> rot=3
  if (abs_x > 0.64f && abs_x > abs_y + 0.22f)
    return ax < 0.0f ? 0 : 2; // -x = upright portrait -> rot=0; +x = upside-down -> rot=2
  return cur_rot;
}

static esp_err_t progress(int old, int current) {
  static uint16_t *buf;
  if (!buf)
    buf = heap_caps_malloc(240 * 9 * 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!buf)
    return ESP_ERR_NO_MEM;
  int l = old < 0 ? 8 : (old < current ? old : current) - 4,
      r = old < 0 ? 231 : (old > current ? old : current) + 4, w = r - l + 1;
  for (int y = -4; y <= 4; y++)
    for (int x = l; x <= r; x++) {
      int dx = x - current;
      uint16_t c = BG;
      if (x >= 12 && x <= 227 && y >= -1 && y <= 0)
        c = x <= current ? WHITE : FAINT;
      if (dx * dx + y * y <= 16)
        c = WHITE;
      buf[(y + 4) * w + x - l] = c;
    }
  return lcd_gfx_draw_bitmap(l, 242, w, 9, buf, w * 9);
}

static void clock_text(char *str, uint32_t ms) {
  unsigned sec = ms / 1000;
  snprintf(str, 16, "%02u:%02u", sec / 60, sec % 60);
}

static void ui(void *arg) {
  static player_info_t p, old;
  lyric_lines *view = arg;
  static char before[5][112];
  unsigned width = 0, old_cut = 0, old_pan = 0;
  uint32_t line_track = 0;
  int line_idx = -2;
  static wifi_ap_record_t ap;
  static const char *labels[] = {"等待投屏", "正在缓冲", "播放中",
                                 "已暂停",   "已停止",   "播放失败"};
  static const uint16_t colors[] = {FAINT, MID, WHITE, MID, FAINT};
  esp_err_t init;
  while ((init = lcd_panel_init()) != ESP_OK) {
    ESP_LOGE("UI", "panel init: %s", esp_err_to_name(init));
    vTaskDelay(pdMS_TO_TICKS(3000));
  }
  while ((init = lcd_gfx_init()) != ESP_OK) {
    ESP_LOGE("UI", "graphics init: %s", esp_err_to_name(init));
    vTaskDelay(pdMS_TO_TICKS(3000));
  }
  bool retry = true, lit = true, was = false;
  int screen = -1, selected = -1, last_voice = -1, voice = 0;
  bool had_sensor = false, last_banner = false;
  char last_angles[64] = {0}, notice[80] = {0}, last_ip_str[24] = "连接热点中";
  int64_t until = 0, listen_start = 0, lvl_toast_until = 0, vol_osd_until = 0;
  int last_toast_seq = 0;
  bool last_help_open = false, last_vol_osd = false;
  int last_help_tab = -1;
  int cur_rot = 0, cand_rot = 0;
  int64_t rot_cand_ms = 0, last_ori_poll_ms = 0;
  level_t ori_v = {0};
  bool ori_ok = false;
  time_t last_clock_sec = 0;
  unsigned seen = 0, anim = 0;
  level_skin_t lvl_skin = LEVEL_SKIN_HUD;
  level_ui_state_t lvl = {.g_mag = 1.0f};
  fb_bind(canvas, SCR_W, SCR_H);
  int dot = -1, bars = -1;
  uint32_t addr = 0;
  int64_t last_poll = -2000, start = 0;
  unsigned shift = 0, cycle = 0, loops = 0;
  for (;;) {
    bool redraw = retry;
    retry = false;
    anim++;
    TickType_t tick = xTaskGetTickCount();
    int64_t ms = esp_timer_get_time() / 1000;
    stream_player_snapshot(&p);
    if (p.state == PLAYER_PLAYING && p.track != seen) {
      seen = p.track;
      if (ui_page() == UI_HOME)
        ui_open(UI_MUSIC);
    }
    voice_msg msg;
    bool voice_changed = false;
    if (xQueueReceive(messages, &msg, 0) == pdTRUE) {
      voice = msg.listening ? 2 : 1;
      voice_changed = true;
      until = 0;
      if (msg.listening) {
        listen_start = ms;
        notice[0] = 0;
      } else if (msg.name) {
        if (!strcmp(msg.name, "未听清"))
          strcpy(notice, "未听清，请再说一次");
        else
          snprintf(notice, sizeof notice, "已执行：%s", msg.name);
        until = ms + 1600;
      }
    }
    if (player_rate_limited(&p) &&
        (!player_rate_limited(&old) || old.track != p.track)) {
      strlcpy(notice, PLAYER_RATE_HINT, sizeof notice);
      until = ms + 8000;
      voice_changed = true;
    } else if (!player_rate_limited(&p) && !strcmp(notice, PLAYER_RATE_HINT)) {
      until = 0;
      notice[0] = 0;
      voice_changed = true;
    }
    int cur_toast = atomic_load(&toast_seq);
    if (cur_toast != last_toast_seq) {
      last_toast_seq = cur_toast;
      portENTER_CRITICAL(&disp_mux);
      strlcpy(notice, toast_buf, sizeof notice);
      portEXIT_CRITICAL(&disp_mux);
      until = ms + 1400;
      voice_changed = true;
    }
    if (atomic_exchange(&level_vol_osd_req, 0))
      vol_osd_until = ms + 1500;
    bool show_vol_osd = (ms < vol_osd_until);
    bool vol_osd_changed = (show_vol_osd != last_vol_osd);
    if (vol_osd_changed && !show_vol_osd && screen == UI_MUSIC)
      redraw = true;
    last_vol_osd = show_vol_osd;

    bool requested = atomic_load(&light);
    if (lit != requested) {
      lit = requested;
      redraw = true;
    }
    if (!lit) {
      if (redraw)
        DRAW(lcd_panel_set_backlight(false));
      vTaskDelay(pdMS_TO_TICKS(75));
      continue;
    }
    int current = ui_page();
    if (current != screen) {
      screen = current;
      redraw = true;
      ESP_LOGI("UI", "page %d", screen);
    }

    // ---- Automatic Portrait (240x320) <-> Landscape (320x240) via QMA6100P ----
    if (screen != UI_LEVEL || ms - last_ori_poll_ms >= 100) {
      if (screen != UI_LEVEL && ms - last_ori_poll_ms >= 90) {
        ori_ok = (qma_sample(&ori_v) == ESP_OK);
        last_ori_poll_ms = ms;
      }
      if (ori_ok) {
        int want_rot = detect_target_rot(cur_rot, screen, &ori_v);
        if (want_rot != cur_rot) {
          if (want_rot != cand_rot) {
            cand_rot = want_rot;
            rot_cand_ms = ms;
          } else if (ms - rot_cand_ms >= 450) {
            if (lcd_panel_set_rotation(want_rot) == ESP_OK) {
              cur_rot = want_rot;
              fb_bind(canvas, lcd_panel_width(), lcd_panel_height());
              lvl.trail_count = 0;
              redraw = true;
              ESP_LOGI("UI", "auto-rotate -> rot=%d (%dx%d) g=(%.2f,%.2f,%.2f)",
                       cur_rot, lcd_panel_width(), lcd_panel_height(),
                       ori_v.ax_g, ori_v.ay_g, ori_v.az_g);
            }
          }
        } else {
          cand_rot = cur_rot;
        }
      }
    }
    bool is_land = (cur_rot == 1 || cur_rot == 3);

    // ==================== HELP MODAL OVERLAY (ALL PAGES) ====================
    bool h_open = atomic_load(&help_open) != 0;
    int h_tab = atomic_load(&help_tab);
    if (h_open != last_help_open) {
      last_help_open = h_open;
      last_help_tab = -1;
      if (!h_open)
        redraw = true;
    }
    if (h_open) {
      if (redraw || h_tab != last_help_tab) {
        DRAW(render_help_modal(screen, h_tab));
        last_help_tab = h_tab;
      }
      if (redraw && !retry)
        DRAW(lcd_panel_set_backlight(true));
      vTaskDelay(pdMS_TO_TICKS(50));
      continue;
    }

    // Wi-Fi RSSI / IP / AP Setup poll
    esp_netif_ip_info_t ip = wifi_manager_ip();
    bool ap_on = wifi_manager_ap_active();
    static bool last_ap_on = false;
    bool wifi_dirty = false;
    if (redraw || ms - last_poll >= 1500 || addr != ip.ip.addr ||
        last_ap_on != ap_on) {
      int n = 0;
      if (ip.ip.addr && !esp_wifi_sta_get_ap_info(&ap))
        n = 1 + (ap.rssi >= -80) + (ap.rssi >= -70) + (ap.rssi >= -58);
      if (n != bars || addr != ip.ip.addr || last_ap_on != ap_on)
        wifi_dirty = true;
      bars = n;
      addr = ip.ip.addr;
      last_ap_on = ap_on;
      if (addr) {
        snprintf(last_ip_str, sizeof last_ip_str, IPSTR, IP2STR(&ip.ip));
      } else if (ap_on) {
        esp_netif_ip_info_t ap_ip = wifi_manager_ap_ip();
        if (ap_ip.ip.addr)
          snprintf(last_ip_str, sizeof last_ip_str, IPSTR, IP2STR(&ap_ip.ip));
        else
          strcpy(last_ip_str, "192.168.4.1");
      } else {
        strcpy(last_ip_str, "连接WiFi中");
      }
      last_poll = ms;
    }

    bool banner = (voice == 2) || (ms < until);

    // ==================== PAGE 0: MODERN FULL-FB HOME ====================
    if (screen == UI_HOME) {
      level_t v = ori_v;
      bool ok = ori_ok;
      char ang_key[32];
      if (!ok)
        strcpy(ang_key, "off");
      else
        snprintf(ang_key, sizeof ang_key, "%+.1f/%+.1f", v.pitch, v.roll);
      int sel = choice;
      float tol_now = qma_tolerance();
      static float last_home_tol = -1.f;
      if (ok) {
        bool lv = fabsf(v.roll) <= tol_now && fabsf(v.pitch) <= tol_now;
        portENTER_CRITICAL(&disp_mux);
        disp_roll = v.roll;
        disp_pitch = v.pitch;
        disp_is_level = lv;
        disp_valid = true;
        portEXIT_CRITICAL(&disp_mux);
      }
      time_t sec_now = time(NULL);
      static int64_t last_home_draw;
      int title_clip = is_land ? 266 : 186;
      bool scroll_active = *p.title &&
                           (p.state == PLAYER_PLAYING ||
                            p.state == PLAYER_BUFFERING ||
                            p.state == PLAYER_PAUSED) &&
                           (int)lcd_text_width(p.title) > title_clip;
      int min_anim_ms = (voice == 2)  ? 110
                      : scroll_active ? 160
                                      : 220;
      bool anim_tick = (voice == 2 || p.state == PLAYER_PLAYING ||
                        p.state == PLAYER_BUFFERING || scroll_active) &&
                       (ms - last_home_draw >= min_anim_ms);
      bool home_dirty = redraw || wifi_dirty || voice_changed ||
                        vol_osd_changed || show_vol_osd ||
                        banner != last_banner || sel != selected ||
                        old.mute != p.mute || old.volume != p.volume ||
                        old.state != p.state || old.track != p.track ||
                        strcmp(old.title, p.title) || ok != had_sensor ||
                        strcmp(ang_key, last_angles) ||
                        sec_now != last_clock_sec || tol_now != last_home_tol ||
                        anim_tick;
      if (home_dirty) {
        if (is_land)
          DRAW(render_home_land(bars < 0 ? 0 : bars, last_ip_str, ap_on, voice,
                                &p, sel, ok, v.pitch, v.roll, tol_now, ms,
                                listen_start, until, notice, anim));
        else
          DRAW(render_home_full(bars < 0 ? 0 : bars, last_ip_str, ap_on, voice,
                                &p, sel, ok, v.pitch, v.roll, tol_now, ms,
                                listen_start, until, notice, anim));
        if (show_vol_osd)
          draw_vol_osd_on_canvas(p.volume, p.mute);
        DRAW(fb_present());
        last_home_draw = ms;
        last_home_tol = tol_now;
        selected = sel;
        had_sensor = ok;
        strcpy(last_angles, ang_key);
        last_clock_sec = sec_now;
        last_voice = voice;
        last_banner = banner;
      }
      if (redraw && !retry)
        DRAW(lcd_panel_set_backlight(true));
      old = p;
      if (++loops == 100)
        ESP_LOGI("UI", "minimum stack %u",
                 (unsigned)uxTaskGetStackHighWaterMark(NULL));
      int delay_ms = (voice == 2 || p.state == PLAYER_PLAYING) ? 70 : 90;
      if (retry)
        vTaskDelay(pdMS_TO_TICKS(350));
      else if (!xTaskDelayUntil(&tick, pdMS_TO_TICKS(delay_ms)))
        vTaskDelay(1);
      continue;
    }

    // ==================== PAGE 2: SPIRIT LEVEL (E:\esp\spirit_level SKINS) ====================
    if (screen == UI_LEVEL) {
      static const char *tol_toasts[3] = {"0.5度", "1.0度", "2.0度"};
      static bool f5_rearmed = false;
      static int64_t f5_enter_ms = 0, last_angle_log_ms = 0;

      int lock_n = atomic_exchange(&level_lock_req, 0);
      if (lock_n & 1) {
        lvl.is_locked = !lvl.is_locked;
        lvl.toast = NULL;
      }
      int skin_n = atomic_exchange(&level_skin_req, 0);
      if (skin_n > 0) {
        lvl_skin = (level_skin_t)((lvl_skin + skin_n) % LEVEL_SKIN_COUNT);
        lvl.trail_count = 0;
        lvl.toast = NULL;
        ESP_LOGI("UI", "level skin -> %s", level_skin_name(lvl_skin));
      }
      int tol_n = atomic_exchange(&level_tol_req, 0);
      if (tol_n > 0) {
        int idx = qma_tolerance_index();
        for (int i = 0; i < tol_n; i++)
          idx = qma_cycle_tolerance();
        lvl.toast = tol_toasts[idx];
        lvl_toast_until = ms + 1400;
      }
      int ext_tol = atomic_exchange(&level_tol_toast_idx, 0);
      if (ext_tol >= 1 && ext_tol <= 3) {
        lvl.toast = tol_toasts[ext_tol - 1];
        lvl_toast_until = ms + 1400;
      }

      int request = atomic_exchange(&calibrate, 0);
      if (request) {
        bool done = !qma_zero(request == 2);
        lvl.is_locked = false;
        f5_rearmed = false; // avoid immediate duplicate "已水平" right after calibration reply
        lvl.toast = done ? (request == 2 ? "已清零" : "已归零") : "校准失败";
        lvl_toast_until = ms + 1200;
      }
      if (lvl.toast && ms >= lvl_toast_until)
        lvl.toast = NULL;

      float tol_deg = qma_tolerance();
      lvl.tol_deg = tol_deg;

      if (!lvl.is_locked) {
        level_t v = {0};
        bool ok = (qma_sample(&v) == ESP_OK);
        ori_ok = ok;
        if (ok)
          ori_v = v;
        lvl.sensor_ok = ok;
        if (ok) {
          lvl.roll = v.roll;
          lvl.pitch = v.pitch;
          lvl.g_mag = v.g_mag > 0.05f ? v.g_mag : 1.0f;
          lvl.total_tilt = sqrtf(v.roll * v.roll + v.pitch * v.pitch);
          lvl.is_level = (fabsf(v.roll) <= tol_deg && fabsf(v.pitch) <= tol_deg);

          // F5: Auto "已水平" trigger with hysteresis & 250ms debounce
          float exit_tol = tol_deg + 0.35f;
          if (fabsf(v.roll) > exit_tol || fabsf(v.pitch) > exit_tol) {
            f5_rearmed = true;
            f5_enter_ms = 0;
          } else if (lvl.is_level && f5_rearmed) {
            if (!f5_enter_ms)
              f5_enter_ms = ms;
            else if (ms - f5_enter_ms >= 250) {
              f5_rearmed = false;
              f5_enter_ms = 0;
              atomic_store(&level_reached_flag, 1);
            }
          } else if (!lvl.is_level) {
            f5_enter_ms = 0;
          }

          // F6: 1 Hz serial telemetry log of dual-axis angles
          if (ms - last_angle_log_ms >= 1000) {
            ESP_LOGI("LEVEL", "X(roll)=%+.1f deg  Y(pitch)=%+.1f deg  tol=+/-%.1f  level=%s",
                     v.roll, v.pitch, tol_deg, lvl.is_level ? "YES" : "NO");
            last_angle_log_ms = ms;
          }
        }
        lvl.anim_phase += 0.18f;
        if (lvl.anim_phase > 628.3f)
          lvl.anim_phase -= 628.3f;
        float target_boat = lvl.roll * 1.4f;
        if (target_boat > 38.0f)
          target_boat = 38.0f;
        if (target_boat < -38.0f)
          target_boat = -38.0f;
        lvl.boat_offset += 0.20f * (target_boat - lvl.boat_offset);
        record_planet_trail(&lvl, is_land);
      } else {
        lvl.is_level =
            lvl.sensor_ok &&
            (fabsf(lvl.roll) <= tol_deg && fabsf(lvl.pitch) <= tol_deg);
      }

      if (lvl.sensor_ok) {
        portENTER_CRITICAL(&disp_mux);
        disp_roll = lvl.roll;
        disp_pitch = lvl.pitch;
        disp_is_level = lvl.is_level;
        disp_valid = true;
        portEXIT_CRITICAL(&disp_mux);
      }

      lvl.is_muted = p.mute;
      lvl.volume_pct = p.volume;
      lvl.show_vol_osd = show_vol_osd;
      lvl.alarm_pulse = false;

      level_skin_render(lvl_skin, &lvl);
      if (voice == 2 || (ms < until && notice[0])) {
        draw_bottom_into(canvas, fb_width(), fb_height(),
                         is_land ? 196 : 272, UI_LEVEL, voice, ms, listen_start,
                         until, notice, &p, bars, anim);
      }
      DRAW(fb_present());
      if (redraw && !retry)
        DRAW(lcd_panel_set_backlight(true));
      old = p;
      last_voice = voice;
      last_banner = banner;
      if (++loops == 100)
        ESP_LOGI("UI", "minimum stack %u",
                 (unsigned)uxTaskGetStackHighWaterMark(NULL));
      // Smooth 25 FPS when idle, 12 FPS when DLNA music plays so SPI never
      // competes with audio DMA.
      int delay_ms = (p.state == PLAYER_PLAYING) ? 85 : 40;
      if (retry)
        vTaskDelay(pdMS_TO_TICKS(350));
      else if (!xTaskDelayUntil(&tick, pdMS_TO_TICKS(delay_ms)))
        vTaskDelay(1);
      continue;
    }

    // ==================== PAGE 1: MUSIC PLAYER ====================
    if (is_land) {
      char fmt[40];
      if (p.rate)
        snprintf(fmt, sizeof fmt, "%s %u.%uk", p.protocol,
                 (unsigned)p.rate / 1000, (unsigned)p.rate % 1000 / 100);
      else
        strcpy(fmt, "DLNA");
      bool have = !player_rate_limited(&p) && lyrics_view(&p, view);
      if (!have) {
        view->cached = false;
        memset(view->line, 0, sizeof view->line);
        strlcpy(view->line[1], *p.album ? p.album : "Wi-Fi  /  DLNA",
                sizeof view->line[1]);
        strlcpy(view->line[2], player_rate_limited(&p) ? PLAYER_RATE_HINT
                                                       : labels[p.state],
                sizeof view->line[2]);
        strlcpy(view->line[3], p.rate ? fmt : "选择音箱开始播放",
                sizeof view->line[3]);
      }
      static int64_t last_mland_draw;
      int min_ms = (voice == 2 || show_vol_osd) ? 80 : 180;
      bool m_dirty = redraw || wifi_dirty || voice_changed || vol_osd_changed ||
                     show_vol_osd || banner != last_banner ||
                     old.mute != p.mute || old.volume != p.volume ||
                     old.state != p.state || old.track != p.track ||
                     old.position_ms / 1000 != p.position_ms / 1000 ||
                     (ms - last_mland_draw >= min_ms &&
                      (p.state == PLAYER_PLAYING || voice == 2));
      if (m_dirty) {
        DRAW(render_music_land(bars < 0 ? 0 : bars, last_ip_str, voice, &p,
                               view, have, fmt, ms, listen_start, until, notice,
                               anim));
        if (show_vol_osd)
          draw_vol_osd_on_canvas(p.volume, p.mute);
        DRAW(fb_present());
        last_mland_draw = ms;
        last_voice = voice;
        last_banner = banner;
      }
      if (redraw && !retry)
        DRAW(lcd_panel_set_backlight(true));
      old = p;
      if (++loops == 100)
        ESP_LOGI("UI", "minimum stack %u",
                 (unsigned)uxTaskGetStackHighWaterMark(NULL));
      if (retry)
        vTaskDelay(pdMS_TO_TICKS(350));
      else if (!xTaskDelayUntil(&tick, pdMS_TO_TICKS(70)))
        vTaskDelay(1);
      continue;
    }

    if (redraw)
      DRAW(lcd_gfx_fill(BG));

    bool top_dirty = redraw || wifi_dirty || old.mute != p.mute ||
                     old.volume != p.volume || last_voice != voice ||
                     voice == 2;
    if (top_dirty) {
      DRAW(draw_sub_top_bar(bars < 0 ? 0 : bars, last_ip_str, voice, p.volume,
                            p.mute, anim));
      last_voice = voice;
    }

    char str[48], fmt[40];
    {
      bool title = redraw || p.track != old.track || strcmp(old.title, p.title);
      if (title) {
        cycle = 0;
        start = ms;
      }
      unsigned next =
          cycle && ms > start + 1000 ? ((ms - start - 1000) / 40) % cycle : 0;
      if (title || next != shift) {
        shift = next;
        DRAW(lcd_strip(4, 29, 232, *p.title ? p.title : "ESP32-S3 智能音箱",
                       WHITE, WHITE, BG, 1000, shift, &cycle));
      }
      if (redraw || strcmp(old.artist, p.artist))
        DRAW(ROW(51, p.artist, MID));
      if (p.rate)
        snprintf(fmt, sizeof fmt, "%s %u.%uk", p.protocol,
                 (unsigned)p.rate / 1000, (unsigned)p.rate % 1000 / 100);
      else
        strcpy(fmt, "DLNA");
      bool have = !player_rate_limited(&p) && lyrics_view(&p, view);
      if (!have) {
        view->cached = false;
        memset(view->line, 0, sizeof view->line);
        strlcpy(view->line[1], *p.album ? p.album : "Wi-Fi  /  DLNA",
                sizeof view->line[1]);
        strlcpy(view->line[2], player_rate_limited(&p) ? PLAYER_RATE_HINT
                                                       : labels[p.state],
                sizeof view->line[2]);
        strlcpy(view->line[3], p.rate ? fmt : "选择音箱开始播放",
                sizeof view->line[3]);
      }
      for (int i = 0; i < 5; i++) {
        bool dirty = redraw || was != have || strcmp(view->line[i], before[i]);
        if (i == 2 && have) {
          dirty = dirty || line_track != p.track || line_idx != view->index;
          if (dirty) {
            width = lcd_text_width(view->full);
            line_track = p.track;
            line_idx = view->index;
          }
          uint32_t span = view->end - view->begin;
          uint32_t passed =
              p.position_ms >= view->end ? span : p.position_ms - view->begin;
          unsigned edge = (uint64_t)width * passed / span;
          unsigned pan =
              width > 232 ? (uint64_t)(width - 232) * passed / span : 0;
          if (dirty || edge != old_cut || pan != old_pan)
            DRAW(lcd_lyric_strip(4, 146, 232, view->full, WHITE, SOFT, BG, edge,
                                 pan));
          old_cut = edge;
          old_pan = pan;
        } else if (dirty) {
          // Keep Volume OSD strictly topmost: row 1 (y=114..129) lies behind
          // the OSD (y=98..143) and is cleanly restored via redraw on OSD hide.
          if (!(show_vol_osd && i == 1))
            DRAW(ROW(82 + 32 * i, view->line[i], colors[i]));
        }
      }
      memcpy(before, view->line, sizeof before);
      was = have;
      int pos =
          12 + (p.duration_ms
                    ? (p.position_ms >= p.duration_ms
                           ? 215
                           : (int)(215ULL * p.position_ms / p.duration_ms))
                    : 0);
      if (redraw || dot != pos)
        DRAW(progress(redraw ? -1 : dot, pos));
      dot = pos;
      if (redraw || old.position_ms / 1000 != p.position_ms / 1000) {
        clock_text(str, p.position_ms);
        DRAW(lcd_strip(0, 256, 60, str, SOFT, SOFT, BG, 0, 0, NULL));
      }
      if (redraw || old.duration_ms != p.duration_ms) {
        if (p.duration_ms)
          clock_text(str, p.duration_ms);
        else
          strcpy(str, "--:--");
        DRAW(lcd_strip(180, 256, 60, str, SOFT, SOFT, BG, 0, 0, NULL));
      }
      if (redraw || old.rate != p.rate || strcmp(p.protocol, old.protocol))
        DRAW(lcd_strip(60, 256, 120, fmt, MID, MID, BG, 0, 0, NULL));
    }

    if (show_vol_osd &&
        (redraw || vol_osd_changed || old.volume != p.volume ||
         old.mute != p.mute)) {
      DRAW(draw_music_vol_osd(p.volume, p.mute));
    }

    if (redraw || voice_changed || voice == 2 || banner != last_banner) {
      DRAW(draw_sub_bottom(screen, voice, ms, listen_start, until, notice,
                           anim));
      last_banner = banner;
    }

    if (redraw && !retry)
      DRAW(lcd_panel_set_backlight(true));
    old = p;
    if (++loops == 100)
      ESP_LOGI("UI", "minimum stack %u",
               (unsigned)uxTaskGetStackHighWaterMark(NULL));
    int delay_ms = (voice == 2 || screen == UI_MUSIC) ? 45 : 50;
    if (retry)
      vTaskDelay(pdMS_TO_TICKS(350));
    else if (!xTaskDelayUntil(&tick, pdMS_TO_TICKS(delay_ms)))
      vTaskDelay(1);
  }
}

esp_err_t ui_player_start(void) {
  lyric_lines *view =
      heap_caps_calloc(1, sizeof(*view), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  canvas =
      heap_caps_malloc(2 * SCR_W * SCR_H, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  messages = xQueueCreate(1, sizeof(voice_msg));
  if (!view || !canvas || !messages)
    return ESP_ERR_NO_MEM;
  if (lyrics_start() != ESP_OK)
    ESP_LOGW("UI", "lyrics unavailable");
  return xTaskCreatePinnedToCore(ui, "ui", 6144, view, 3, NULL, 1) == pdPASS
             ? ESP_OK
             : ESP_ERR_NO_MEM;
}

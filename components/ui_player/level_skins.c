#include "level_skins.h"
#include "fb_gfx.h"
#include <math.h>
#include <stdio.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846f
#endif

static inline float clampf(float v, float lo, float hi) {
  if (v < lo)
    return lo;
  if (v > hi)
    return hi;
  return v;
}

static void rot_pt(float cx, float cy, float x, float y, float c, float s,
                   int *ox, int *oy) {
  *ox = (int)lroundf(cx + x * c - y * s);
  *oy = (int)lroundf(cy + x * s + y * c);
}

static void draw_key_bar(uint16_t bg, uint16_t div_col, uint16_t key_col,
                         uint16_t txt_col, bool is_muted) {
  (void)is_muted;
  int w = fb_width(), h = fb_height();
  bool land = (w > h);
  int bar_h = land ? 24 : 26;
  int y0 = h - bar_h;
  fb_fill_rect(0, y0, w, bar_h, bg);
  fb_draw_hline(0, y0, w, div_col);

  static const char *ks[4] = {"K0", "K1", "K2", "K3"};
  static const char *ls[4] = {"校准", "锁定", "换肤", "容差"};
  int step = w / 4;
  int pad = land ? 10 : 4;
  for (int i = 0; i < 4; ++i) {
    int x = pad + i * step;
    fb_draw_text_small(x, y0 + (bar_h - 7) / 2, ks[i], 1, key_col);
    fb_draw_text_utf8(x + 14, y0 + (bar_h - 16) / 2, ls[i], 1, txt_col);
  }
}

static void draw_status_pill(int x, int y, int w, int h, uint16_t fill,
                             uint16_t border, uint16_t fg, const char *cn_text,
                             const char *ascii_text) {
  fb_fill_rrect(x, y, w, h, h / 2, fill);
  fb_draw_rrect(x, y, w, h, h / 2, border);
  if (cn_text) {
    fb_fill_circle(x + 9, y + h / 2, 3, fg);
    fb_draw_text_utf8(x + 16, y + (h - 16) / 2, cn_text, 1, fg);
  } else if (ascii_text) {
    fb_draw_text_small(x + 9, y + (h - 7) / 2, ascii_text, 1, fg);
  }
}

const char *level_skin_name(level_skin_t skin) {
  switch (skin) {
  case LEVEL_SKIN_HUD:
    return "战机HUD";
  case LEVEL_SKIN_LIQUID:
    return "玻璃水球";
  case LEVEL_SKIN_SPACE:
    return "赛博星轨";
  default:
    return "未知";
  }
}

// =========================================================================
// 方案 A：战机 HUD 人工地平线（自适应竖屏 240x320 & 横屏 320x240）
// =========================================================================
static void render_skin_hud(const level_ui_state_t *st) {
  int w = fb_width(), h = fb_height();
  bool land = (w > h);
  uint16_t bg_col = fb_rgb(6, 14, 16);
  uint16_t mint = fb_rgb(72, 255, 182);
  uint16_t mint_dim = fb_rgb(40, 128, 100);
  uint16_t yellow = fb_rgb(255, 218, 68);
  uint16_t amber = fb_rgb(255, 182, 74);
  uint16_t card_bg = fb_rgb(12, 26, 28);

  fb_clear(bg_col);

  int pill_x = w - 84, pill_y = land ? 3 : 5, pill_h = land ? 20 : 22;
  fb_draw_text_utf8(10, land ? 5 : 8, "HUD 地平仪", 1, mint);
  {
    char tbuf[16];
    snprintf(tbuf, sizeof(tbuf), "+/-%.1f°", st->tol_deg);
    fb_draw_text_small(100, land ? 10 : 13, tbuf, 1, fb_rgb(120, 200, 175));
  }
  if (st->toast) {
    draw_status_pill(pill_x, pill_y, 74, pill_h, fb_rgb(56, 46, 14), yellow,
                     yellow, st->toast, NULL);
  } else if (st->is_locked) {
    draw_status_pill(pill_x, pill_y, 74, pill_h, fb_rgb(14, 46, 62),
                     fb_rgb(72, 225, 255), fb_rgb(72, 225, 255), "已锁定",
                     NULL);
  } else if (st->is_level) {
    draw_status_pill(pill_x, pill_y, 74, pill_h, fb_rgb(14, 58, 42), mint, mint,
                     "已水平", NULL);
  } else if (!st->sensor_ok) {
    draw_status_pill(pill_x, pill_y, 74, pill_h, fb_rgb(62, 18, 18),
                     fb_rgb(255, 92, 92), fb_rgb(255, 92, 92), "无传感", NULL);
  } else if (st->is_muted) {
    draw_status_pill(pill_x, pill_y, 74, pill_h, fb_rgb(46, 28, 34),
                     fb_rgb(220, 110, 120), fb_rgb(235, 130, 140), "已静音",
                     NULL);
  } else {
    draw_status_pill(pill_x, pill_y, 74, pill_h, fb_rgb(54, 38, 14), amber,
                     amber, "倾斜中", NULL);
  }

  const int vx = 10;
  const int vy = land ? 28 : 32;
  const int vw = land ? 194 : 220;
  const int vh = land ? 182 : 192;
  const float cx = (float)(vx + vw / 2);
  const float cy = (float)(vy + vh / 2);
  fb_set_clip(vx, vy, vw, vh);

  float roll_clamped = clampf(st->roll, -75.0f, 75.0f);
  float pitch_clamped = clampf(st->pitch, -32.0f, 32.0f);
  float rad = -roll_clamped * (M_PI / 180.0f);
  float c = cosf(rad), s = sinf(rad);
  float py_off = pitch_clamped * (land ? 2.3f : 2.5f);

  int sx0, sy0, sx1, sy1, sx2, sy2, sx3, sy3;
  rot_pt(cx, cy, -220, -220, c, s, &sx0, &sy0);
  rot_pt(cx, cy, 220, -220, c, s, &sx1, &sy1);
  rot_pt(cx, cy, 220, py_off, c, s, &sx2, &sy2);
  rot_pt(cx, cy, -220, py_off, c, s, &sx3, &sy3);
  fb_fill_quad(sx0, sy0, sx1, sy1, sx2, sy2, sx3, sy3, fb_rgb(14, 68, 104));

  int gx0, gy0, gx1, gy1, gx2, gy2, gx3, gy3;
  rot_pt(cx, cy, -220, py_off, c, s, &gx0, &gy0);
  rot_pt(cx, cy, 220, py_off, c, s, &gx1, &gy1);
  rot_pt(cx, cy, 220, 220, c, s, &gx2, &gy2);
  rot_pt(cx, cy, -220, 220, c, s, &gx3, &gy3);
  fb_fill_quad(gx0, gy0, gx1, gy1, gx2, gy2, gx3, gy3, fb_rgb(52, 36, 20));

  uint16_t grid_col = fb_rgb(112, 76, 38);
  for (int i = -4; i <= 4; ++i) {
    int x0, y0, x1, y1;
    rot_pt(cx, cy, (float)(i * 22), py_off, c, s, &x0, &y0);
    rot_pt(cx, cy, (float)(i * 56), py_off + 140.0f, c, s, &x1, &y1);
    fb_draw_line_alpha(x0, y0, x1, y1, grid_col, 130);
  }

  int hx0, hy0, hx1, hy1;
  rot_pt(cx, cy, -180, py_off, c, s, &hx0, &hy0);
  rot_pt(cx, cy, 180, py_off, c, s, &hx1, &hy1);
  uint16_t hor_col = st->is_level ? fb_rgb(46, 255, 168) : mint;
  fb_draw_thick_line(hx0, hy0, hx1, hy1, 3, hor_col);

  static const int degs[4] = {20, 10, -10, -20};
  for (int i = 0; i < 4; ++i) {
    int d = degs[i];
    float ly = py_off - (float)d * (land ? 2.3f : 2.5f);
    float hw = (d == 10 || d == -10) ? 30.0f : 20.0f;
    float tick = (d > 0) ? 5.0f : -5.0f;
    uint16_t lcol = (d > 0) ? mint : amber;

    int lx0, ly0, lx1, ly1, lt0, lyt0;
    int rx0, ry0, rx1, ry1, rt0, ryt0;
    rot_pt(cx, cy, -hw, ly, c, s, &lx0, &ly0);
    rot_pt(cx, cy, -10, ly, c, s, &lx1, &ly1);
    rot_pt(cx, cy, -hw, ly + tick, c, s, &lt0, &lyt0);

    rot_pt(cx, cy, 10, ly, c, s, &rx0, &ry0);
    rot_pt(cx, cy, hw, ly, c, s, &rx1, &ry1);
    rot_pt(cx, cy, hw, ly + tick, c, s, &rt0, &ryt0);

    if (d > 0) {
      fb_draw_line(lx0, ly0, lx1, ly1, lcol);
      fb_draw_line(rx0, ry0, rx1, ry1, lcol);
    } else {
      fb_draw_dashed_line(lx0, ly0, lx1, ly1, 4, 3, lcol, 220);
      fb_draw_dashed_line(rx0, ry0, rx1, ry1, 4, 3, lcol, 220);
    }
    fb_draw_line(lx0, ly0, lt0, lyt0, lcol);
    fb_draw_line(rx1, ry1, rt0, ryt0, lcol);

    int tx, ty;
    rot_pt(cx, cy, hw + 5.0f, ly - 3.0f, c, s, &tx, &ty);
    char lbl[8];
    snprintf(lbl, sizeof(lbl), "%+d", d);
    fb_draw_text_small(tx, ty, lbl, 1, lcol);
  }

  int arc_r = land ? 76 : 82;
  fb_draw_arc((int)cx, (int)cy, arc_r, 225.0f, 315.0f, 1, mint, 170);
  for (int a = -45; a <= 45; a += 15) {
    float ar = (float)(a - 90) * (M_PI / 180.0f);
    int r0 = (a == 0) ? arc_r - 8 : arc_r - 5;
    int x0 = (int)lroundf(cx + cosf(ar) * r0);
    int y0 = (int)lroundf(cy + sinf(ar) * r0);
    int x1 = (int)lroundf(cx + cosf(ar) * (arc_r + 1));
    int y1 = (int)lroundf(cy + sinf(ar) * (arc_r + 1));
    fb_draw_line(x0, y0, x1, y1, (a == 0) ? yellow : mint);
  }
  float ptr_deg = clampf(-st->roll, -45.0f, 45.0f);
  float ptr_rad = (ptr_deg - 90.0f) * (M_PI / 180.0f);
  int px = (int)lroundf(cx + cosf(ptr_rad) * (arc_r - 10));
  int py = (int)lroundf(cy + sinf(ptr_rad) * (arc_r - 10));
  fb_fill_circle(px, py, 4, yellow);

  int icx = (int)cx, icy = (int)cy;
  uint16_t ret_col = st->is_level ? fb_rgb(64, 255, 160) : yellow;
  fb_fill_rect(icx - 32, icy - 1, 22, 3, ret_col);
  fb_fill_rect(icx - 12, icy, 3, 7, ret_col);
  fb_fill_rect(icx + 11, icy - 1, 22, 3, ret_col);
  fb_fill_rect(icx + 10, icy, 3, 7, ret_col);
  fb_fill_circle(icx, icy, 3, ret_col);

  fb_draw_hline(vx + 6, vy + 6, 12, mint);
  fb_draw_vline(vx + 6, vy + 6, 12, mint);
  fb_draw_hline(vx + vw - 18, vy + 6, 12, mint);
  fb_draw_vline(vx + vw - 7, vy + 6, 12, mint);
  fb_draw_hline(vx + 6, vy + vh - 7, 12, mint);
  fb_draw_vline(vx + 6, vy + vh - 18, 12, mint);
  fb_draw_hline(vx + vw - 18, vy + vh - 7, 12, mint);
  fb_draw_vline(vx + vw - 7, vy + vh - 18, 12, mint);

  fb_reset_clip();
  fb_draw_rrect(vx, vy, vw, vh, 10, st->is_level ? mint : mint_dim);

  char rbuf[16], pbuf[16], tbuf[16];
  snprintf(rbuf, sizeof(rbuf), "%+5.1f°", st->roll);
  snprintf(pbuf, sizeof(pbuf), "%+5.1f°", st->pitch);
  snprintf(tbuf, sizeof(tbuf), "%4.1f°", st->total_tilt);

  if (land) {
    // Right telemetry column (x=212..310)
    fb_fill_rrect(212, 28, 98, 56, 8, card_bg);
    fb_draw_rrect(212, 28, 98, 56, 8, mint_dim);
    fb_draw_text_small(220, 36, "X / ROLL", 1, fb_rgb(104, 176, 154));
    fb_draw_digits(218, 53, rbuf, 1, fabsf(st->roll) <= st->tol_deg ? mint : yellow);

    fb_fill_rrect(212, 91, 98, 56, 8, card_bg);
    fb_draw_rrect(212, 91, 98, 56, 8, mint_dim);
    fb_draw_text_small(220, 99, "Y / PITCH", 1, fb_rgb(104, 176, 154));
    fb_draw_digits(218, 116, pbuf, 1,
                   fabsf(st->pitch) <= st->tol_deg ? mint : fb_rgb(80, 230, 255));

    fb_fill_rrect(212, 154, 98, 56, 8, card_bg);
    fb_draw_rrect(212, 154, 98, 56, 8, st->is_level ? mint : mint_dim);
    fb_draw_text_small(220, 162, "TOTAL", 1, fb_rgb(104, 176, 154));
    fb_draw_digits(224, 179, tbuf, 1, st->is_level ? mint : amber);
  } else {
    fb_fill_rrect(10, 232, 106, 54, 8, card_bg);
    fb_draw_rrect(10, 232, 106, 54, 8, mint_dim);
    fb_fill_rrect(124, 232, 106, 54, 8, card_bg);
    fb_draw_rrect(124, 232, 106, 54, 8, mint_dim);
    fb_draw_text_small(18, 239, "ROLL", 1, fb_rgb(104, 176, 154));
    fb_draw_text_small(132, 239, "PITCH", 1, fb_rgb(104, 176, 154));
    fb_draw_digits(16, 256, rbuf, 1, fabsf(st->roll) <= st->tol_deg ? mint : yellow);
    fb_draw_digits(130, 256, pbuf, 1,
                   fabsf(st->pitch) <= st->tol_deg ? mint : fb_rgb(80, 230, 255));
  }

  draw_key_bar(fb_rgb(8, 18, 20), fb_rgb(28, 84, 68), mint,
               fb_rgb(186, 224, 212), st->is_muted);
}

// =========================================================================
// 方案 B：玻璃水球 · 液面小船（自适应竖屏 & 横屏）
// =========================================================================
static void render_skin_liquid(const level_ui_state_t *st) {
  int w = fb_width(), h = fb_height();
  bool land = (w > h);
  uint16_t cyan = fb_rgb(64, 240, 220);
  uint16_t emerald = fb_rgb(46, 245, 165);
  uint16_t gold = fb_rgb(255, 214, 84);
  uint16_t white = fb_rgb(240, 248, 255);

  fb_fill_vgrad(0, 0, w, h - (land ? 24 : 26), fb_rgb(12, 20, 38),
                fb_rgb(8, 28, 46));

  int pill_x = w - 84, pill_y = land ? 3 : 5, pill_h = land ? 20 : 22;
  fb_draw_text_utf8(10, land ? 5 : 8, "液面水平仪", 1, white);
  {
    char tbuf[16];
    snprintf(tbuf, sizeof(tbuf), "+/-%.1f°", st->tol_deg);
    fb_draw_text_small(100, land ? 10 : 13, tbuf, 1, fb_rgb(140, 210, 230));
  }
  if (st->toast) {
    draw_status_pill(pill_x, pill_y, 74, pill_h, fb_rgb(56, 46, 14), gold, gold,
                     st->toast, NULL);
  } else if (st->is_locked) {
    draw_status_pill(pill_x, pill_y, 74, pill_h, fb_rgb(16, 46, 70),
                     fb_rgb(90, 210, 255), fb_rgb(90, 210, 255), "已锁定",
                     NULL);
  } else if (st->is_level) {
    draw_status_pill(pill_x, pill_y, 74, pill_h, fb_rgb(12, 62, 48), emerald,
                     emerald, "已水平", NULL);
  } else {
    char ptxt[16];
    snprintf(ptxt, sizeof(ptxt), "%4.1f°", fabsf(st->roll));
    draw_status_pill(w - 76, pill_y, 66, pill_h, fb_rgb(14, 54, 66), cyan, cyan,
                     NULL, ptxt);
  }

  const int cx = land ? 104 : 120;
  const int cy = land ? 118 : 124;
  const int R = land ? 76 : 78;
  fb_fill_radial_glow(cx, cy, R + 12,
                      st->is_level ? emerald : fb_rgb(32, 195, 220), 65);

  fb_set_circle_clip(cx, cy, R - 1);
  fb_fill_vgrad(cx - R, cy - R, R * 2, R * 2, fb_rgb(16, 32, 58),
                fb_rgb(8, 18, 34));
  fb_draw_dashed_line(cx - R, cy, cx + R, cy, 4, 4, white, 75);

  float tilt_deg = clampf(st->roll, -55.0f, 55.0f);
  float tilt_rad = tilt_deg * (M_PI / 180.0f);
  float slope = tanf(tilt_rad);
  float pitch_shift = clampf(st->pitch * 1.1f, -26.0f, 26.0f);
  float ph = st->anim_phase;

  uint16_t back_col =
      st->is_level ? fb_rgb(18, 152, 126) : fb_rgb(14, 138, 168);
  uint16_t wave_top =
      st->is_level ? fb_rgb(48, 240, 175) : fb_rgb(44, 232, 210);
  uint16_t wave_bot = st->is_level ? fb_rgb(12, 108, 92) : fb_rgb(12, 92, 146);
  uint16_t foam_col = fb_rgb(205, 255, 248);

  for (int x = cx - R; x <= cx + R; ++x) {
    float dx = (float)(x - cx);
    float base_y = (float)cy + pitch_shift + dx * slope;
    int yb = (int)lroundf(base_y - 2.0f + 4.0f * sinf(dx * 0.062f + ph * 0.85f));
    int yf = (int)lroundf(base_y + 2.0f + 3.5f * sinf(dx * 0.078f - ph));

    if (yb < cy + R) {
      int top_b = yb < (cy - R) ? (cy - R) : yb;
      int end_b = yf < (cy + R) ? yf : (cy + R);
      if (end_b > top_b)
        fb_draw_vline(x, top_b, end_b - top_b, back_col);
    }
    if (yf < cy + R) {
      int top_f = yf < (cy - R) ? (cy - R) : yf;
      int h_f = (cy + R) - top_f;
      if (h_f > 0) {
        int mid = h_f / 2;
        if (mid > 0)
          fb_draw_vline(x, top_f, mid, wave_top);
        fb_draw_vline(x, top_f + mid, h_f - mid, wave_bot);
        if (yf >= cy - R && yf <= cy + R) {
          fb_put_pixel(x, yf, foam_col);
          fb_put_pixel(x, yf + 1, foam_col);
        }
      }
    }
  }

  static const struct {
    float ox, depth;
    int r;
    float spd;
  } bubbles[5] = {
      {-34.0f, 22.0f, 4, 0.7f}, {-10.0f, 44.0f, 3, 1.0f},
      {20.0f, 32.0f, 5, 0.6f},  {42.0f, 18.0f, 3, 1.1f},
      {4.0f, 56.0f, 4, 0.8f},
  };
  for (int i = 0; i < 5; ++i) {
    float bx = (float)cx + bubbles[i].ox;
    float surf_y = (float)cy + pitch_shift + bubbles[i].ox * slope + 8.0f;
    float cycle = fmodf(ph * 6.0f * bubbles[i].spd + bubbles[i].depth, 54.0f);
    float by = (float)(cy + R - 8) - cycle;
    if (by > surf_y + (float)bubbles[i].r) {
      fb_fill_circle_alpha((int)bx, (int)by, bubbles[i].r, foam_col, 55);
      fb_draw_circle_alpha((int)bx, (int)by, bubbles[i].r, foam_col, 160);
    }
  }

  float b_dx = clampf(st->boat_offset, -40.0f, 40.0f);
  float boat_cx = (float)cx + b_dx;
  float boat_cy = (float)cy + pitch_shift + b_dx * slope + 2.0f +
                  3.5f * sinf(b_dx * 0.078f - ph);
  float bc = cosf(tilt_rad), bs = sinf(tilt_rad);

  int h0x, h0y, h1x, h1y, h2x, h2y, h3x, h3y;
  rot_pt(boat_cx, boat_cy, -18, -1, bc, bs, &h0x, &h0y);
  rot_pt(boat_cx, boat_cy, 18, -1, bc, bs, &h1x, &h1y);
  rot_pt(boat_cx, boat_cy, 12, 8, bc, bs, &h2x, &h2y);
  rot_pt(boat_cx, boat_cy, -12, 8, bc, bs, &h3x, &h3y);

  int s0x, s0y, s1x, s1y, s2x, s2y, smx, smy;
  rot_pt(boat_cx, boat_cy, -10, -1, bc, bs, &s0x, &s0y);
  rot_pt(boat_cx, boat_cy, 0, -21, bc, bs, &s1x, &s1y);
  rot_pt(boat_cx, boat_cy, 11, -1, bc, bs, &s2x, &s2y);
  rot_pt(boat_cx, boat_cy, 0, -1, bc, bs, &smx, &smy);

  fb_fill_triangle(s0x, s0y, s1x, s1y, smx, smy, fb_rgb(255, 246, 210));
  fb_fill_triangle(smx, smy, s1x, s1y, s2x, s2y, fb_rgb(240, 212, 130));
  fb_fill_quad(h0x, h0y, h1x, h1y, h2x, h2y, h3x, h3y, fb_rgb(255, 198, 66));

  uint16_t boat_edge = fb_rgb(122, 74, 24);
  fb_draw_line(s0x, s0y, s1x, s1y, boat_edge);
  fb_draw_line(s1x, s1y, s2x, s2y, boat_edge);
  fb_draw_line(h0x, h0y, h1x, h1y, boat_edge);
  fb_draw_line(h1x, h1y, h2x, h2y, boat_edge);
  fb_draw_line(h2x, h2y, h3x, h3y, boat_edge);
  fb_draw_line(h3x, h3y, h0x, h0y, boat_edge);

  fb_draw_arc(cx, cy, R - 10, 200.0f, 250.0f, 3, white, 95);
  fb_clear_circle_clip();

  uint16_t rim_col = st->is_level ? emerald : fb_rgb(108, 214, 240);
  fb_draw_circle(cx, cy, R, rim_col);
  fb_draw_circle_alpha(cx, cy, R - 1, rim_col, 160);
  fb_fill_rect(cx - R - 7, cy - 1, 11, 3, gold);
  fb_fill_rect(cx + R - 3, cy - 1, 11, 3, gold);

  char rbuf[16], pbuf[16];
  snprintf(rbuf, sizeof(rbuf), "%+5.1f°", st->roll);
  snprintf(pbuf, sizeof(pbuf), "%+5.1f°", st->pitch);

  if (land) {
    fb_fill_rrect(200, 34, 110, 82, 12, fb_rgb(16, 36, 58));
    fb_draw_rrect(200, 34, 110, 82, 12,
                  st->is_level ? emerald : fb_rgb(46, 118, 152));
    fb_draw_text_utf8(214, 44, "横滚 X 轴", 1, fb_rgb(142, 190, 216));
    fb_draw_digits(214, 76, rbuf, 1, st->is_level ? emerald : cyan);

    fb_fill_rrect(200, 124, 110, 82, 12, fb_rgb(16, 36, 58));
    fb_draw_rrect(200, 124, 110, 82, 12,
                  st->is_level ? emerald : fb_rgb(46, 118, 152));
    fb_draw_text_utf8(214, 134, "俯仰 Y 轴", 1, fb_rgb(142, 190, 216));
    fb_draw_digits(214, 166, pbuf, 1, st->is_level ? emerald : gold);
  } else {
    fb_fill_rrect(12, 218, 216, 66, 12, fb_rgb(16, 36, 58));
    fb_draw_rrect(12, 218, 216, 66, 12,
                  st->is_level ? emerald : fb_rgb(46, 118, 152));
    fb_draw_digits(20, 237, rbuf, 2, st->is_level ? emerald : cyan);
    fb_draw_text_utf8(152, 227, "横滚倾角", 1, fb_rgb(142, 190, 216));
    char ybuf[20];
    snprintf(ybuf, sizeof(ybuf), "Y:%+4.1f°", st->pitch);
    fb_draw_text_small(152, 254, ybuf, 1, gold);
  }

  draw_key_bar(fb_rgb(8, 22, 38), fb_rgb(34, 86, 114), cyan,
               fb_rgb(188, 218, 238), st->is_muted);
}

// =========================================================================
// 方案 C：赛博星轨 · 引力水平仪（自适应竖屏 & 横屏）
// =========================================================================
static void render_skin_space(const level_ui_state_t *st) {
  int w = fb_width(), h = fb_height();
  bool land = (w > h);
  uint16_t purple = fb_rgb(188, 120, 255);
  uint16_t cyan = fb_rgb(76, 242, 255);
  uint16_t pink = fb_rgb(255, 100, 198);
  uint16_t emerald = fb_rgb(50, 245, 168);
  uint16_t white = fb_rgb(242, 238, 255);

  fb_fill_vgrad(0, 0, w, h - (land ? 24 : 26), fb_rgb(12, 10, 28),
                fb_rgb(22, 14, 48));

  static const struct {
    int x, y, r;
    float phase;
  } stars[12] = {
      {22, 42, 1, 0.0f},  {54, 66, 1, 1.2f},  {206, 48, 2, 2.1f},
      {188, 82, 1, 0.6f}, {28, 182, 1, 3.0f}, {214, 194, 2, 1.8f},
      {44, 196, 1, 2.7f}, {196, 198, 1, 0.9f},{154, 44, 1, 2.4f},
      {86, 38, 1, 1.5f},  {18, 118, 1, 3.3f}, {222, 124, 1, 0.3f},
  };
  for (int i = 0; i < 12; ++i) {
    uint8_t a =
        (uint8_t)(115 + (int)(110.0f * (0.5f + 0.5f * sinf(st->anim_phase * 0.9f +
                                                           stars[i].phase))));
    fb_fill_circle_alpha(stars[i].x, stars[i].y, stars[i].r, white, a);
  }

  int pill_x = w - 84, pill_y = land ? 3 : 5, pill_h = land ? 20 : 22;
  fb_draw_text_utf8(10, land ? 5 : 8, "引力星轨仪", 1, white);
  {
    char tbuf[16];
    snprintf(tbuf, sizeof(tbuf), "+/-%.1f°", st->tol_deg);
    fb_draw_text_small(100, land ? 10 : 13, tbuf, 1, fb_rgb(190, 165, 240));
  }
  if (st->toast) {
    draw_status_pill(pill_x, pill_y, 74, pill_h, fb_rgb(56, 46, 14),
                     fb_rgb(255, 220, 80), fb_rgb(255, 220, 80), st->toast,
                     NULL);
  } else if (st->is_locked) {
    draw_status_pill(pill_x, pill_y, 74, pill_h, fb_rgb(18, 44, 72), cyan, cyan,
                     "已锁定", NULL);
  } else if (st->is_level) {
    draw_status_pill(pill_x, pill_y, 74, pill_h, fb_rgb(16, 60, 48), emerald,
                     emerald, "已水平", NULL);
  } else {
    char gbuf[16];
    snprintf(gbuf, sizeof(gbuf), "G %4.2f", st->g_mag);
    draw_status_pill(w - 76, pill_y, 66, pill_h, fb_rgb(44, 24, 80), purple,
                     fb_rgb(214, 162, 255), NULL, gbuf);
  }

  const int cx = land ? 104 : 120;
  const int cy = land ? 118 : 124;
  int r_out = land ? 74 : 78;
  fb_fill_radial_glow(cx, cy, r_out + 2,
                      st->is_level ? fb_rgb(38, 180, 140) : fb_rgb(126, 58, 225),
                      75);

  fb_draw_circle_alpha(cx, cy, r_out, fb_rgb(128, 96, 206), 115);
  fb_draw_circle_alpha(cx, cy, (r_out * 64) / 100, fb_rgb(162, 114, 245), 165);
  fb_draw_circle(cx, cy, 22, st->is_level ? emerald : cyan);

  fb_draw_line_alpha(cx - r_out - 4, cy, cx + r_out + 4, cy,
                     fb_rgb(132, 102, 210), 75);
  fb_draw_line_alpha(cx, cy - r_out - 4, cx, cy + r_out + 4,
                     fb_rgb(132, 102, 210), 75);
  fb_fill_circle(cx, cy, 4, st->is_level ? emerald : cyan);

  uint16_t orb_col = st->is_level ? emerald : pink;
  if (st->trail_count > 1) {
    int cnt = st->trail_count;
    for (int i = 0; i < cnt - 1; ++i) {
      int idx = (st->trail_head + LEVEL_TRAIL_LEN - cnt + i) % LEVEL_TRAIL_LEN;
      int r = 3 + (i * 6) / cnt;
      uint8_t a = (uint8_t)(35 + (i * 125) / cnt);
      fb_fill_circle_alpha(st->trail_x[idx], st->trail_y[idx], r, orb_col, a);
    }
  }

  float dx = st->roll * 2.1f;
  float dy = st->pitch * 2.1f;
  float max_d = land ? 58.0f : 62.0f;
  float dist = sqrtf(dx * dx + dy * dy);
  if (dist > max_d) {
    dx = dx * (max_d / dist);
    dy = dy * (max_d / dist);
  }
  int px = cx + (int)lroundf(dx);
  int py = cy + (int)lroundf(dy);

  fb_fill_radial_glow(px, py, 24, orb_col, 130);

  const float r_cos = 0.9135f, r_sin = -0.4067f;
  uint16_t ring_col = st->is_level ? fb_rgb(160, 255, 220) : cyan;
  for (int deg = 180; deg <= 360; deg += 4) {
    float a = (float)deg * (M_PI / 180.0f);
    float ex = cosf(a) * 21.0f, ey = sinf(a) * 6.5f;
    int rx = px + (int)lroundf(ex * r_cos - ey * r_sin);
    int ry = py + (int)lroundf(ex * r_sin + ey * r_cos);
    fb_fill_circle(rx, ry, 1, ring_col);
  }

  fb_fill_circle(px, py, 12,
                 st->is_level ? fb_rgb(24, 210, 136) : fb_rgb(228, 60, 172));
  fb_fill_circle_alpha(px - 3, py - 3, 7, fb_rgb(255, 215, 242), 140);
  fb_fill_circle(px - 4, py - 4, 3, white);

  for (int deg = 0; deg <= 180; deg += 4) {
    float a = (float)deg * (M_PI / 180.0f);
    float ex = cosf(a) * 21.0f, ey = sinf(a) * 6.5f;
    int rx = px + (int)lroundf(ex * r_cos - ey * r_sin);
    int ry = py + (int)lroundf(ex * r_sin + ey * r_cos);
    fb_fill_circle(rx, ry, 1, ring_col);
  }

  uint16_t lbl_col = fb_rgb(164, 152, 206);
  char xb[16], yb[16], tb[16];
  snprintf(xb, sizeof(xb), "%+4.1f°", st->roll);
  snprintf(yb, sizeof(yb), "%+4.1f°", st->pitch);
  snprintf(tb, sizeof(tb), "%4.1f°", st->total_tilt);

  if (land) {
    fb_fill_rrect_alpha(200, 30, 110, 178, 12, fb_rgb(36, 24, 72), 215);
    fb_draw_rrect(200, 30, 110, 178, 12,
                  st->is_level ? emerald : fb_rgb(142, 96, 232));
    fb_draw_hline(212, 89, 86, fb_rgb(96, 68, 162));
    fb_draw_hline(212, 148, 86, fb_rgb(96, 68, 162));

    fb_draw_text_small(214, 40, "X-TILT", 1, lbl_col);
    fb_draw_digits(214, 58, xb, 1, st->is_level ? emerald : pink);

    fb_draw_text_small(214, 98, "Y-TILT", 1, lbl_col);
    fb_draw_digits(214, 116, yb, 1, st->is_level ? emerald : cyan);

    fb_draw_text_small(214, 156, "TOTAL", 1, lbl_col);
    fb_draw_digits(220, 174, tb, 1,
                   st->is_level ? emerald : fb_rgb(218, 168, 255));
  } else {
    fb_fill_rrect_alpha(8, 224, 224, 60, 12, fb_rgb(36, 24, 72), 215);
    fb_draw_rrect(8, 224, 224, 60, 12,
                  st->is_level ? emerald : fb_rgb(142, 96, 232));
    fb_draw_vline(83, 234, 40, fb_rgb(96, 68, 162));
    fb_draw_vline(157, 234, 40, fb_rgb(96, 68, 162));
    fb_draw_text_small(22, 234, "X-TILT", 1, lbl_col);
    fb_draw_text_small(96, 234, "Y-TILT", 1, lbl_col);
    fb_draw_text_small(174, 234, "TOTAL", 1, lbl_col);
    fb_draw_digits(14, 254, xb, 1, st->is_level ? emerald : pink);
    fb_draw_digits(88, 254, yb, 1, st->is_level ? emerald : cyan);
    fb_draw_digits(166, 254, tb, 1,
                   st->is_level ? emerald : fb_rgb(218, 168, 255));
  }

  draw_key_bar(fb_rgb(14, 10, 32), fb_rgb(72, 48, 128), fb_rgb(214, 150, 255),
               fb_rgb(198, 192, 232), st->is_muted);
}

static void draw_volume_osd(const level_ui_state_t *st) {
  if (!st->show_vol_osd)
    return;

  int w = fb_width();
  const int ow = 184, oh = 44;
  const int ox = (w - ow) / 2, oy = 42;
  fb_fill_rrect_alpha(ox, oy, ow, oh, 10, fb_rgb(10, 18, 30), 230);
  uint16_t border = st->is_muted ? fb_rgb(255, 96, 96) : fb_rgb(72, 235, 255);
  fb_draw_rrect(ox, oy, ow, oh, 10, border);

  char vtxt[24];
  snprintf(vtxt, sizeof(vtxt), "音量 %3u%%", (unsigned)st->volume_pct);
  fb_draw_text_utf8(ox + 12, oy + 6, vtxt, 1, fb_rgb(240, 248, 255));

  const int bx = ox + 12, by = oy + 27, bw = ow - 24, bh = 9;
  fb_fill_rrect(bx, by, bw, bh, 4, fb_rgb(32, 46, 68));
  int fill_w = (bw * (int)st->volume_pct) / 100;
  if (fill_w > 0) {
    uint16_t bar_col =
        (st->volume_pct == 0 || st->is_muted)
            ? fb_rgb(255, 96, 96)
            : (st->volume_pct >= 80 ? fb_rgb(255, 190, 64)
                                    : fb_rgb(56, 238, 178));
    fb_fill_rrect(bx, by, fill_w < 8 ? 8 : fill_w, bh, 4, bar_col);
  }
}

void level_skin_render(level_skin_t skin, const level_ui_state_t *st) {
  if (!st)
    return;
  switch (skin) {
  case LEVEL_SKIN_HUD:
    render_skin_hud(st);
    break;
  case LEVEL_SKIN_LIQUID:
    render_skin_liquid(st);
    break;
  case LEVEL_SKIN_SPACE:
    render_skin_space(st);
    break;
  default:
    render_skin_hud(st);
    break;
  }
  draw_volume_osd(st);
}

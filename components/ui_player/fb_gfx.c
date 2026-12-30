#include "fb_gfx.h"
#include "lcd_gfx.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846f
#endif

static uint16_t *s_fb;
static int s_w;
static int s_h;
static int s_clip_x0, s_clip_y0, s_clip_x1, s_clip_y1;
static bool s_circle_clip;
static int s_cc_x, s_cc_y, s_cc_r2;

static inline uint16_t blend565(uint16_t dst, uint16_t src, uint8_t alpha) {
  if (alpha >= 250)
    return src;
  if (alpha <= 4)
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
  return blend565(c0, c1, (uint8_t)((num * 255) / den));
}

static inline bool point_in_clip(int x, int y) {
  if (x < s_clip_x0 || x >= s_clip_x1 || y < s_clip_y0 || y >= s_clip_y1)
    return false;
  if (s_circle_clip) {
    int dx = x - s_cc_x;
    int dy = y - s_cc_y;
    if (dx * dx + dy * dy > s_cc_r2)
      return false;
  }
  return true;
}

void fb_bind(uint16_t *buf, int w, int h) {
  s_fb = buf;
  s_w = w;
  s_h = h;
  fb_reset_clip();
  fb_clear_circle_clip();
}

int fb_width(void) { return s_w; }
int fb_height(void) { return s_h; }

esp_err_t fb_present(void) {
  if (!s_fb)
    return ESP_ERR_INVALID_STATE;
  return lcd_gfx_draw_bitmap(0, 0, s_w, s_h, s_fb, (size_t)s_w * (size_t)s_h);
}

void fb_set_clip(int x, int y, int w, int h) {
  s_clip_x0 = x < 0 ? 0 : x;
  s_clip_y0 = y < 0 ? 0 : y;
  s_clip_x1 = (x + w) > s_w ? s_w : (x + w);
  s_clip_y1 = (y + h) > s_h ? s_h : (y + h);
  if (s_clip_x1 < s_clip_x0)
    s_clip_x1 = s_clip_x0;
  if (s_clip_y1 < s_clip_y0)
    s_clip_y1 = s_clip_y0;
}

void fb_reset_clip(void) {
  s_clip_x0 = 0;
  s_clip_y0 = 0;
  s_clip_x1 = s_w;
  s_clip_y1 = s_h;
}

void fb_set_circle_clip(int cx, int cy, int r) {
  s_circle_clip = true;
  s_cc_x = cx;
  s_cc_y = cy;
  s_cc_r2 = r * r;
}

void fb_clear_circle_clip(void) { s_circle_clip = false; }

void fb_clear(uint16_t color) {
  size_t n = (size_t)s_w * (size_t)s_h;
  for (size_t i = 0; i < n; ++i)
    s_fb[i] = color;
}

void fb_put_pixel(int x, int y, uint16_t color) {
  if (!point_in_clip(x, y))
    return;
  s_fb[y * s_w + x] = color;
}

void fb_blend_pixel(int x, int y, uint16_t color, uint8_t alpha) {
  if (!point_in_clip(x, y))
    return;
  if (alpha >= 250) {
    s_fb[y * s_w + x] = color;
    return;
  }
  if (alpha <= 4)
    return;
  s_fb[y * s_w + x] = blend565(s_fb[y * s_w + x], color, alpha);
}

void fb_draw_hline(int x, int y, int len, uint16_t color) {
  if (len <= 0 || y < s_clip_y0 || y >= s_clip_y1)
    return;
  int x0 = x < s_clip_x0 ? s_clip_x0 : x;
  int x1 = (x + len) > s_clip_x1 ? s_clip_x1 : (x + len);
  if (x0 >= x1)
    return;
  uint16_t *row = s_fb + y * s_w;
  if (!s_circle_clip) {
    for (int xi = x0; xi < x1; ++xi)
      row[xi] = color;
  } else {
    int dy = y - s_cc_y;
    int dy2 = dy * dy;
    for (int xi = x0; xi < x1; ++xi) {
      int dx = xi - s_cc_x;
      if (dx * dx + dy2 <= s_cc_r2)
        row[xi] = color;
    }
  }
}

void fb_draw_vline(int x, int y, int len, uint16_t color) {
  if (len <= 0 || x < s_clip_x0 || x >= s_clip_x1)
    return;
  int y0 = y < s_clip_y0 ? s_clip_y0 : y;
  int y1 = (y + len) > s_clip_y1 ? s_clip_y1 : (y + len);
  for (int yi = y0; yi < y1; ++yi)
    fb_put_pixel(x, yi, color);
}

void fb_fill_rect(int x, int y, int w, int h, uint16_t color) {
  if (w <= 0 || h <= 0)
    return;
  int y0 = y < s_clip_y0 ? s_clip_y0 : y;
  int y1 = (y + h) > s_clip_y1 ? s_clip_y1 : (y + h);
  for (int yi = y0; yi < y1; ++yi)
    fb_draw_hline(x, yi, w, color);
}

void fb_fill_rect_alpha(int x, int y, int w, int h, uint16_t color,
                        uint8_t alpha) {
  if (w <= 0 || h <= 0 || alpha <= 4)
    return;
  int x0 = x < s_clip_x0 ? s_clip_x0 : x;
  int x1 = (x + w) > s_clip_x1 ? s_clip_x1 : (x + w);
  int y0 = y < s_clip_y0 ? s_clip_y0 : y;
  int y1 = (y + h) > s_clip_y1 ? s_clip_y1 : (y + h);
  for (int yi = y0; yi < y1; ++yi)
    for (int xi = x0; xi < x1; ++xi)
      fb_blend_pixel(xi, yi, color, alpha);
}

void fb_fill_vgrad(int x, int y, int w, int h, uint16_t c_top, uint16_t c_bot) {
  if (w <= 0 || h <= 0)
    return;
  int y0 = y < s_clip_y0 ? s_clip_y0 : y;
  int y1 = (y + h) > s_clip_y1 ? s_clip_y1 : (y + h);
  int den = h > 1 ? h - 1 : 1;
  for (int yi = y0; yi < y1; ++yi)
    fb_draw_hline(x, yi, w, lerp565(c_top, c_bot, yi - y, den));
}

static bool in_rrect(int dx, int dy, int w, int h, int r) {
  if (dx < 0 || dy < 0 || dx >= w || dy >= h)
    return false;
  if (r <= 0)
    return true;
  int cx = -1, cy = -1;
  if (dx < r && dy < r) {
    cx = r;
    cy = r;
  } else if (dx >= w - r && dy < r) {
    cx = w - r - 1;
    cy = r;
  } else if (dx < r && dy >= h - r) {
    cx = r;
    cy = h - r - 1;
  } else if (dx >= w - r && dy >= h - r) {
    cx = w - r - 1;
    cy = h - r - 1;
  }
  if (cx < 0)
    return true;
  int rx = dx - cx, ry = dy - cy;
  return (rx * rx + ry * ry) <= r * r;
}

void fb_fill_rrect(int x, int y, int w, int h, int r, uint16_t color) {
  if (w <= 0 || h <= 0)
    return;
  if (r * 2 > w)
    r = w / 2;
  if (r * 2 > h)
    r = h / 2;
  for (int dy = 0; dy < h; ++dy) {
    if (dy >= r && dy < h - r) {
      fb_draw_hline(x, y + dy, w, color);
    } else {
      int cy = (dy < r) ? r : (h - r - 1);
      int oy = dy - cy;
      int span = (int)sqrtf((float)(r * r - oy * oy));
      int x0 = r - span;
      int len = w - 2 * x0;
      if (len > 0)
        fb_draw_hline(x + x0, y + dy, len, color);
    }
  }
}

void fb_fill_rrect_alpha(int x, int y, int w, int h, int r, uint16_t color,
                         uint8_t alpha) {
  if (w <= 0 || h <= 0)
    return;
  if (r * 2 > w)
    r = w / 2;
  if (r * 2 > h)
    r = h / 2;
  for (int dy = 0; dy < h; ++dy) {
    int x0 = 0;
    if (dy < r || dy >= h - r) {
      int cy = (dy < r) ? r : (h - r - 1);
      int oy = dy - cy;
      int span = (int)sqrtf((float)(r * r - oy * oy));
      x0 = r - span;
    }
    int x1 = w - x0;
    for (int dx = x0; dx < x1; ++dx)
      fb_blend_pixel(x + dx, y + dy, color, alpha);
  }
}

void fb_draw_rrect(int x, int y, int w, int h, int r, uint16_t color) {
  if (w <= 0 || h <= 0)
    return;
  if (r * 2 > w)
    r = w / 2;
  if (r * 2 > h)
    r = h / 2;
  for (int dy = 0; dy < h; ++dy) {
    for (int dx = 0; dx < w; ++dx) {
      if (!in_rrect(dx, dy, w, h, r))
        continue;
      if (!in_rrect(dx - 1, dy, w, h, r) || !in_rrect(dx + 1, dy, w, h, r) ||
          !in_rrect(dx, dy - 1, w, h, r) || !in_rrect(dx, dy + 1, w, h, r))
        fb_put_pixel(x + dx, y + dy, color);
    }
  }
}

void fb_draw_line_alpha(int x0, int y0, int x1, int y1, uint16_t color,
                        uint8_t alpha) {
  int dx = abs(x1 - x0), sx = x0 < x1 ? 1 : -1;
  int dy = -abs(y1 - y0), sy = y0 < y1 ? 1 : -1;
  int err = dx + dy;
  for (;;) {
    fb_blend_pixel(x0, y0, color, alpha);
    if (x0 == x1 && y0 == y1)
      break;
    int e2 = 2 * err;
    if (e2 >= dy) {
      err += dy;
      x0 += sx;
    }
    if (e2 <= dx) {
      err += dx;
      y0 += sy;
    }
  }
}

void fb_draw_line(int x0, int y0, int x1, int y1, uint16_t color) {
  fb_draw_line_alpha(x0, y0, x1, y1, color, 255);
}

void fb_draw_thick_line(int x0, int y0, int x1, int y1, int thickness,
                        uint16_t color) {
  if (thickness <= 1) {
    fb_draw_line(x0, y0, x1, y1, color);
    return;
  }
  int r = thickness / 2;
  int dx = abs(x1 - x0), sx = x0 < x1 ? 1 : -1;
  int dy = -abs(y1 - y0), sy = y0 < y1 ? 1 : -1;
  int err = dx + dy;
  for (;;) {
    fb_fill_circle(x0, y0, r, color);
    if (x0 == x1 && y0 == y1)
      break;
    int e2 = 2 * err;
    if (e2 >= dy) {
      err += dy;
      x0 += sx;
    }
    if (e2 <= dx) {
      err += dx;
      y0 += sy;
    }
  }
}

void fb_draw_dashed_line(int x0, int y0, int x1, int y1, int dash, int gap,
                         uint16_t color, uint8_t alpha) {
  int dx = abs(x1 - x0), sx = x0 < x1 ? 1 : -1;
  int dy = -abs(y1 - y0), sy = y0 < y1 ? 1 : -1;
  int err = dx + dy;
  int period = dash + gap;
  int step = 0;
  for (;;) {
    if (period <= 0 || (step % period) < dash)
      fb_blend_pixel(x0, y0, color, alpha);
    step++;
    if (x0 == x1 && y0 == y1)
      break;
    int e2 = 2 * err;
    if (e2 >= dy) {
      err += dy;
      x0 += sx;
    }
    if (e2 <= dx) {
      err += dx;
      y0 += sy;
    }
  }
}

void fb_fill_circle(int cx, int cy, int r, uint16_t color) {
  if (r < 0)
    return;
  if (r == 0) {
    fb_put_pixel(cx, cy, color);
    return;
  }
  int r2 = r * r;
  for (int dy = -r; dy <= r; ++dy) {
    int span = (int)sqrtf((float)(r2 - dy * dy));
    fb_draw_hline(cx - span, cy + dy, span * 2 + 1, color);
  }
}

void fb_fill_circle_alpha(int cx, int cy, int r, uint16_t color,
                          uint8_t alpha) {
  if (r < 0 || alpha <= 4)
    return;
  int r2 = r * r;
  for (int dy = -r; dy <= r; ++dy) {
    int span = (int)sqrtf((float)(r2 - dy * dy));
    for (int dx = -span; dx <= span; ++dx)
      fb_blend_pixel(cx + dx, cy + dy, color, alpha);
  }
}

void fb_fill_radial_glow(int cx, int cy, int r, uint16_t color,
                         uint8_t max_alpha) {
  if (r <= 0 || max_alpha <= 4)
    return;
  int r2 = r * r;
  for (int dy = -r; dy <= r; ++dy) {
    int y = cy + dy;
    if (y < s_clip_y0 || y >= s_clip_y1)
      continue;
    int dy2 = dy * dy;
    int span = (int)sqrtf((float)(r2 - dy2));
    for (int dx = -span; dx <= span; ++dx) {
      int d2 = dx * dx + dy2;
      int falloff = 255 - (d2 * 255) / r2;
      uint8_t a = (uint8_t)((falloff * (int)max_alpha) / 255);
      if (a > 4)
        fb_blend_pixel(cx + dx, y, color, a);
    }
  }
}

void fb_draw_circle_alpha(int cx, int cy, int r, uint16_t color,
                          uint8_t alpha) {
  if (r <= 0)
    return;
  int x = r, y = 0, err = 1 - r;
  while (x >= y) {
    fb_blend_pixel(cx + x, cy + y, color, alpha);
    fb_blend_pixel(cx + y, cy + x, color, alpha);
    fb_blend_pixel(cx - y, cy + x, color, alpha);
    fb_blend_pixel(cx - x, cy + y, color, alpha);
    fb_blend_pixel(cx - x, cy - y, color, alpha);
    fb_blend_pixel(cx - y, cy - x, color, alpha);
    fb_blend_pixel(cx + y, cy - x, color, alpha);
    fb_blend_pixel(cx + x, cy - y, color, alpha);
    y++;
    if (err < 0)
      err += 2 * y + 1;
    else {
      x--;
      err += 2 * (y - x + 1);
    }
  }
}

void fb_draw_circle(int cx, int cy, int r, uint16_t color) {
  fb_draw_circle_alpha(cx, cy, r, color, 255);
}

void fb_draw_arc(int cx, int cy, int r, float deg_start, float deg_end,
                 int thickness, uint16_t color, uint8_t alpha) {
  if (r <= 0)
    return;
  float step = 40.0f / (float)r;
  if (step < 0.6f)
    step = 0.6f;
  if (step > 3.0f)
    step = 3.0f;
  int half = thickness > 1 ? thickness / 2 : 0;
  for (float deg = deg_start; deg <= deg_end; deg += step) {
    float rad = deg * (M_PI / 180.0f);
    float c = cosf(rad), s = sinf(rad);
    for (int dr = -half; dr <= half; ++dr) {
      int px = cx + (int)lroundf(c * (r + dr));
      int py = cy + (int)lroundf(s * (r + dr));
      fb_blend_pixel(px, py, color, alpha);
    }
  }
}

static void swap_int(int *a, int *b) {
  int t = *a;
  *a = *b;
  *b = t;
}

void fb_fill_triangle(int x0, int y0, int x1, int y1, int x2, int y2,
                      uint16_t color) {
  if (y0 > y1) {
    swap_int(&y0, &y1);
    swap_int(&x0, &x1);
  }
  if (y1 > y2) {
    swap_int(&y1, &y2);
    swap_int(&x1, &x2);
  }
  if (y0 > y1) {
    swap_int(&y0, &y1);
    swap_int(&x0, &x1);
  }
  if (y0 == y2)
    return;

  int total_h = y2 - y0;
  for (int y = y0; y <= y2; ++y) {
    if (y < s_clip_y0 || y >= s_clip_y1)
      continue;
    bool second_half = (y > y1) || (y1 == y0);
    int seg_h = second_half ? (y2 - y1) : (y1 - y0);
    if (seg_h == 0)
      continue;
    int ax = x0 + (x2 - x0) * (y - y0) / total_h;
    int bx = second_half ? (x1 + (x2 - x1) * (y - y1) / seg_h)
                         : (x0 + (x1 - x0) * (y - y0) / seg_h);
    if (ax > bx)
      swap_int(&ax, &bx);
    fb_draw_hline(ax, y, bx - ax + 1, color);
  }
}

void fb_fill_quad(int x0, int y0, int x1, int y1, int x2, int y2, int x3,
                  int y3, uint16_t color) {
  fb_fill_triangle(x0, y0, x1, y1, x2, y2, color);
  fb_fill_triangle(x0, y0, x2, y2, x3, y3, color);
}

void fb_draw_text_utf8(int x, int y, const char *text, int scale,
                       uint16_t color) {
  if (!s_fb || !text || scale < 1)
    return;
  (void)lcd_buf_text_utf8(s_fb, s_w, s_h, x, y, text, scale, color, 0);
}

static const uint8_t *tiny5x7(char c) {
  if (c >= 'a' && c <= 'z')
    c = (char)(c - 'a' + 'A');
  static const struct {
    char ch;
    uint8_t r[7];
  } tbl[] = {
      {'0', {0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E}},
      {'1', {0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E}},
      {'2', {0x0E, 0x11, 0x01, 0x06, 0x08, 0x10, 0x1F}},
      {'3', {0x1F, 0x02, 0x04, 0x06, 0x01, 0x11, 0x0E}},
      {'4', {0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02}},
      {'5', {0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E}},
      {'6', {0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E}},
      {'7', {0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08}},
      {'8', {0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E}},
      {'9', {0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C}},
      {'A', {0x0E, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11}},
      {'B', {0x1E, 0x11, 0x11, 0x1E, 0x11, 0x11, 0x1E}},
      {'C', {0x0E, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0E}},
      {'D', {0x1C, 0x12, 0x11, 0x11, 0x11, 0x12, 0x1C}},
      {'E', {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F}},
      {'F', {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x10}},
      {'G', {0x0E, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0F}},
      {'H', {0x11, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11}},
      {'I', {0x0E, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0E}},
      {'K', {0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11}},
      {'L', {0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1F}},
      {'M', {0x11, 0x1B, 0x15, 0x15, 0x11, 0x11, 0x11}},
      {'N', {0x11, 0x19, 0x15, 0x13, 0x11, 0x11, 0x11}},
      {'O', {0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E}},
      {'P', {0x1E, 0x11, 0x11, 0x1E, 0x10, 0x10, 0x10}},
      {'R', {0x1E, 0x11, 0x11, 0x1E, 0x14, 0x12, 0x11}},
      {'S', {0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E}},
      {'T', {0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04}},
      {'U', {0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E}},
      {'V', {0x11, 0x11, 0x11, 0x11, 0x11, 0x0A, 0x04}},
      {'W', {0x11, 0x11, 0x11, 0x15, 0x15, 0x1B, 0x11}},
      {'X', {0x11, 0x11, 0x0A, 0x04, 0x0A, 0x11, 0x11}},
      {'Y', {0x11, 0x11, 0x0A, 0x04, 0x04, 0x04, 0x04}},
      {'Z', {0x1F, 0x01, 0x02, 0x04, 0x08, 0x10, 0x1F}},
      {'+', {0x00, 0x04, 0x04, 0x1F, 0x04, 0x04, 0x00}},
      {'-', {0x00, 0x00, 0x00, 0x1F, 0x00, 0x00, 0x00}},
      {'.', {0x00, 0x00, 0x00, 0x00, 0x00, 0x0C, 0x0C}},
      {':', {0x00, 0x0C, 0x0C, 0x00, 0x0C, 0x0C, 0x00}},
      {'/', {0x01, 0x02, 0x02, 0x04, 0x08, 0x08, 0x10}},
      {'*', {0x00, 0x00, 0x04, 0x0E, 0x04, 0x00, 0x00}},
      {' ', {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}},
  };
  for (size_t i = 0; i < sizeof(tbl) / sizeof(tbl[0]); ++i)
    if (tbl[i].ch == c)
      return tbl[i].r;
  return tbl[sizeof(tbl) / sizeof(tbl[0]) - 1].r;
}

void fb_draw_text_small(int x, int y, const char *text, int scale,
                        uint16_t color) {
  if (!text || scale < 1)
    return;
  int cx = x;
  while (*text) {
    if (*text == '\xC2' && *(text + 1) == '\xB0') {
      fb_draw_circle(cx + 2 * scale, y + 1 * scale, scale, color);
      cx += 6 * scale;
      text += 2;
      continue;
    }
    const uint8_t *rows = tiny5x7(*text++);
    for (int ry = 0; ry < 7; ++ry) {
      uint8_t bits = rows[ry];
      for (int rx = 0; rx < 5; ++rx)
        if (bits & (1u << (4 - rx)))
          fb_fill_rect(cx + rx * scale, y + ry * scale, scale, scale, color);
    }
    cx += 6 * scale;
  }
}

static const uint8_t *big_digit_rows(char c) {
  static const uint8_t d0[14] = {0x3C, 0x7E, 0xE7, 0xC3, 0xC3, 0xC3, 0xC3,
                                 0xC3, 0xC3, 0xC3, 0xC3, 0xE7, 0x7E, 0x3C};
  static const uint8_t d1[14] = {0x18, 0x38, 0x78, 0x18, 0x18, 0x18, 0x18,
                                 0x18, 0x18, 0x18, 0x18, 0x18, 0x7E, 0x7E};
  static const uint8_t d2[14] = {0x3C, 0x7E, 0xE7, 0xC3, 0x03, 0x06, 0x0C,
                                 0x18, 0x30, 0x60, 0xC0, 0xC3, 0xFF, 0xFF};
  static const uint8_t d3[14] = {0x3C, 0x7E, 0xE7, 0x03, 0x03, 0x0E, 0x1C,
                                 0x0E, 0x03, 0x03, 0xC3, 0xE7, 0x7E, 0x3C};
  static const uint8_t d4[14] = {0x06, 0x0E, 0x1E, 0x36, 0x66, 0xC6, 0xC6,
                                 0xFF, 0xFF, 0x06, 0x06, 0x06, 0x06, 0x06};
  static const uint8_t d5[14] = {0xFF, 0xFF, 0xC0, 0xC0, 0xFC, 0xFE, 0x07,
                                 0x03, 0x03, 0x03, 0xC3, 0xE7, 0x7E, 0x3C};
  static const uint8_t d6[14] = {0x3C, 0x7E, 0xE3, 0xC0, 0xC0, 0xFC, 0xFE,
                                 0xE7, 0xC3, 0xC3, 0xC3, 0xE7, 0x7E, 0x3C};
  static const uint8_t d7[14] = {0xFF, 0xFF, 0x03, 0x06, 0x06, 0x0C, 0x0C,
                                 0x18, 0x18, 0x30, 0x30, 0x30, 0x30, 0x30};
  static const uint8_t d8[14] = {0x3C, 0x7E, 0xE7, 0xC3, 0xC3, 0x7E, 0x3C,
                                 0x7E, 0xC3, 0xC3, 0xC3, 0xE7, 0x7E, 0x3C};
  static const uint8_t d9[14] = {0x3C, 0x7E, 0xE7, 0xC3, 0xC3, 0xE7, 0x7F,
                                 0x3F, 0x03, 0x03, 0x03, 0xC7, 0x7E, 0x3C};
  static const uint8_t dp[14] = {0x00, 0x00, 0x00, 0x18, 0x18, 0x7E, 0x7E,
                                 0x18, 0x18, 0x00, 0x00, 0x00, 0x00, 0x00};
  static const uint8_t dm[14] = {0x00, 0x00, 0x00, 0x00, 0x00, 0x7E, 0x7E,
                                 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
  static const uint8_t dd[14] = {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                                 0x00, 0x00, 0x00, 0x00, 0x38, 0x38, 0x38};
  static const uint8_t sp[14] = {0};
  switch (c) {
  case '0': return d0;
  case '1': return d1;
  case '2': return d2;
  case '3': return d3;
  case '4': return d4;
  case '5': return d5;
  case '6': return d6;
  case '7': return d7;
  case '8': return d8;
  case '9': return d9;
  case '+': return dp;
  case '-': return dm;
  case '.': return dd;
  default: return sp;
  }
}

void fb_draw_digits(int x, int y, const char *text, int scale, uint16_t color) {
  if (!text || scale < 1)
    return;
  int cx = x;
  while (*text) {
    if (*text == '\xC2' && *(text + 1) == '\xB0') {
      int r = 2 * scale;
      fb_draw_circle(cx + r + scale, y + r + scale, r, color);
      if (scale >= 2)
        fb_draw_circle(cx + r + scale, y + r + scale, r - 1, color);
      cx += (r * 2 + 3 * scale);
      text += 2;
      continue;
    }
    char ch = *text++;
    const uint8_t *rows = big_digit_rows(ch);
    int adv = (ch == '.') ? 6 : 10;
    for (int ry = 0; ry < 14; ++ry) {
      uint8_t bits = rows[ry];
      if (!bits)
        continue;
      for (int rx = 0; rx < 8; ++rx)
        if (bits & (0x80u >> rx))
          fb_fill_rect(cx + rx * scale, y + ry * scale, scale, scale, color);
    }
    cx += adv * scale;
  }
}

#pragma once
#include "esp_err.h"
#include <stdbool.h>
#include <stdint.h>

static inline uint16_t fb_rgb(uint8_t r, uint8_t g, uint8_t b) {
  return (uint16_t)(((uint16_t)(r & 0xF8) << 8) | ((uint16_t)(g & 0xFC) << 3) |
                    (b >> 3));
}

void fb_bind(uint16_t *buf, int w, int h);
int fb_width(void);
int fb_height(void);
esp_err_t fb_present(void);

void fb_set_clip(int x, int y, int w, int h);
void fb_reset_clip(void);
void fb_set_circle_clip(int cx, int cy, int r);
void fb_clear_circle_clip(void);

void fb_clear(uint16_t color);
void fb_put_pixel(int x, int y, uint16_t color);
void fb_blend_pixel(int x, int y, uint16_t color, uint8_t alpha);
void fb_fill_rect(int x, int y, int w, int h, uint16_t color);
void fb_fill_rect_alpha(int x, int y, int w, int h, uint16_t color,
                        uint8_t alpha);
void fb_fill_vgrad(int x, int y, int w, int h, uint16_t c_top, uint16_t c_bot);
void fb_fill_rrect(int x, int y, int w, int h, int r, uint16_t color);
void fb_fill_rrect_alpha(int x, int y, int w, int h, int r, uint16_t color,
                         uint8_t alpha);
void fb_draw_rrect(int x, int y, int w, int h, int r, uint16_t color);

void fb_draw_hline(int x, int y, int len, uint16_t color);
void fb_draw_vline(int x, int y, int len, uint16_t color);
void fb_draw_line(int x0, int y0, int x1, int y1, uint16_t color);
void fb_draw_line_alpha(int x0, int y0, int x1, int y1, uint16_t color,
                        uint8_t alpha);
void fb_draw_thick_line(int x0, int y0, int x1, int y1, int thickness,
                        uint16_t color);
void fb_draw_dashed_line(int x0, int y0, int x1, int y1, int dash, int gap,
                         uint16_t color, uint8_t alpha);

void fb_fill_circle(int cx, int cy, int r, uint16_t color);
void fb_fill_circle_alpha(int cx, int cy, int r, uint16_t color, uint8_t alpha);
void fb_fill_radial_glow(int cx, int cy, int r, uint16_t color,
                         uint8_t max_alpha);
void fb_draw_circle(int cx, int cy, int r, uint16_t color);
void fb_draw_circle_alpha(int cx, int cy, int r, uint16_t color, uint8_t alpha);
void fb_draw_arc(int cx, int cy, int r, float deg_start, float deg_end,
                 int thickness, uint16_t color, uint8_t alpha);
void fb_fill_triangle(int x0, int y0, int x1, int y1, int x2, int y2,
                      uint16_t color);
void fb_fill_quad(int x0, int y0, int x1, int y1, int x2, int y2, int x3,
                  int y3, uint16_t color);

void fb_draw_text_utf8(int x, int y, const char *text, int scale,
                       uint16_t color);
void fb_draw_text_small(int x, int y, const char *text, int scale,
                        uint16_t color);
void fb_draw_digits(int x, int y, const char *text, int scale, uint16_t color);

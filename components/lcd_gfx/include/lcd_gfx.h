#pragma once
#include "esp_err.h"
#include <stddef.h>
#include <stdint.h>

// 第 4 层：绘图。只生成 RGB565 像素并调用 Panel 写矩形。
// 常量是正常的 RGB565 数值，不要求应用层手动交换字节。
#define LCD_BLACK UINT16_C(0x0000)
#define LCD_WHITE UINT16_C(0xFFFF)
#define LCD_RED UINT16_C(0xF800)
#define LCD_GREEN UINT16_C(0x07E0)
#define LCD_BLUE UINT16_C(0x001F)
#define LCD_YELLOW UINT16_C(0xFFE0)
#define LCD_CYAN UINT16_C(0x07FF)

static inline uint16_t lcd_rgb565(uint8_t r, uint8_t g, uint8_t b) {
  return (uint16_t)(((uint16_t)(r & 0xF8) << 8) | ((uint16_t)(g & 0xFC) << 3) |
                    (b >> 3));
}

// panel_init 先执行，再创建一块 DMA 内存（约 19.2 KB）。
esp_err_t lcd_gfx_init(void);
esp_err_t lcd_gfx_deinit(void);
esp_err_t lcd_gfx_fill(uint16_t color);
esp_err_t lcd_gfx_fill_rect(int x, int y, int w, int h, uint16_t color);
// 源图每行紧密排列，共 w*h 个 RGB565 uint16_t；由本层完成大端转换。
esp_err_t lcd_gfx_draw_bitmap(int x, int y, int w, int h,
                              const uint16_t *rgb565, size_t pixel_count);
// 小型 5x7 ASCII 字库，支持大写、数字、空格及 - : . ? /，小写转大写。
// 文字区域背景为 bg，不自动换行。scale = 1..4。
esp_err_t lcd_gfx_text(int x, int y, const char *text, int scale, uint16_t fg,
                       uint16_t bg);

// 新增 UTF-8 中文/ASCII 混排接口：中文字形 16×16，ASCII 8×16，
// scale=1..4；支持 '\n' 显式换行，不自动折行。未收录字符显示方框。
// 严格检查 UTF-8、边界和缓冲容量，输入不合法时不会先绘制一半。
esp_err_t lcd_gfx_text_utf8(int x, int y, const char *text, int scale,
                            uint16_t fg, uint16_t bg);

esp_err_t lcd_strip(int, int, int, const char *, uint16_t, uint16_t, uint16_t,
                    unsigned, unsigned, unsigned *);

// Pixel coordinates refer to the entire line, not just its visible portion.
unsigned lcd_text_width(const char *s);
esp_err_t lcd_lyric_strip(int x, int y, int width, const char *s, uint16_t fg,
                          uint16_t rest, uint16_t bg, unsigned cut,
                          unsigned shift);

// Render transparent UTF-8 text into a host-endian RGB565 buffer.
// Stops cleanly at max_w pixels if max_w > 0; returns drawn pixel width.
int lcd_buf_text_utf8(uint16_t *buf, int bw, int bh, int x, int y,
                      const char *s, int scale, uint16_t fg, int max_w);

// Render transparent UTF-8 text clipped to [clip_x, clip_x + clip_w) with
// horizontal pixel scroll offset (for smooth marquee scrolling).
void lcd_buf_text_utf8_clip(uint16_t *buf, int bw, int bh, int clip_x, int y,
                            int clip_w, const char *s, uint16_t fg,
                            int scroll_px);

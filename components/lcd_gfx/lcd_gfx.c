#include "lcd_gfx.h"
#include "esp_heap_caps.h"
#include "font16.h"
#include "font5x7.h"
#include "lcd_panel.h"
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

// 一块可复用的 DMA 内存。应用只传普通 uint16_t RGB565 值。
// 单任务同步刷新，未加多任务锁；多个任务请在更上层串行化调用。
static uint8_t *s_buf;
static size_t s_capacity; // 以像素计数
static bool s_faulted;

// 重点：ESP32-S3 是小端处理器，ST7789 本例配置大端 RGB565。
// 不直接将 uint16_t 数组作为线上的字节；手工拆成高/低字节。
static inline void put_pixel(size_t i, uint16_t color) {
  s_buf[i * 2] = (uint8_t)(color >> 8);
  s_buf[i * 2 + 1] = (uint8_t)color;
}

static bool in_bounds(int x, int y, int w, int h) {
  int sw = lcd_panel_width(), sh = lcd_panel_height();
  return x >= 0 && y >= 0 && w > 0 && h > 0 && x < sw && y < sh &&
         w <= sw - x && h <= sh - y;
}

static esp_err_t push_rect(int x, int y, int w, int h) {
  esp_err_t err = lcd_panel_write_rect(x, y, w, h, s_buf, (size_t)w * h * 2);
  // 遇到底层错误时不再复用或释放可能仍在被 DMA 读取的 buffer。
  if (err != ESP_OK)
    s_faulted = true;
  return err;
}

esp_err_t lcd_gfx_init(void) {
  if (s_buf || s_faulted)
    return ESP_ERR_INVALID_STATE;
  s_capacity = lcd_panel_max_pixels();
  if (!s_capacity)
    return ESP_ERR_INVALID_STATE;
  s_buf =
      heap_caps_malloc(s_capacity * 2, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
  return s_buf ? ESP_OK : ESP_ERR_NO_MEM;
}

esp_err_t lcd_gfx_deinit(void) {
  if (s_faulted)
    return ESP_ERR_INVALID_STATE;
  free(s_buf);
  s_buf = NULL;
  s_capacity = 0;
  return ESP_OK;
}

esp_err_t lcd_gfx_fill(uint16_t color) {
  return lcd_gfx_fill_rect(0, 0, lcd_panel_width(), lcd_panel_height(), color);
}

esp_err_t lcd_gfx_fill_rect(int x, int y, int w, int h, uint16_t color) {
  if (!s_buf || s_faulted)
    return ESP_ERR_INVALID_STATE;
  if (!in_bounds(x, y, w, h))
    return ESP_ERR_INVALID_ARG;
  size_t max_lines = s_capacity / (size_t)w;
  if (!max_lines)
    return ESP_ERR_INVALID_SIZE;
  // 一次只填充并发送 max_lines 行；最后一块可能不足整块。
  for (int row = 0; row < h;) {
    int lines = (size_t)(h - row) > max_lines ? (int)max_lines : h - row;
    for (size_t i = 0; i < (size_t)w * lines; ++i)
      put_pixel(i, color);
    esp_err_t err = push_rect(x, y + row, w, lines);
    if (err != ESP_OK)
      return err;
    // push_rect 内已经等到 DMA 完成，此刻才可改写 s_buf。
    row += lines;
  }
  return ESP_OK;
}

esp_err_t lcd_gfx_draw_bitmap(int x, int y, int w, int h, const uint16_t *src,
                              size_t pixel_count) {
  if (!s_buf || s_faulted)
    return ESP_ERR_INVALID_STATE;
  if (!src || !in_bounds(x, y, w, h))
    return ESP_ERR_INVALID_ARG;
  if (pixel_count != (size_t)w * h)
    return ESP_ERR_INVALID_SIZE;
  size_t max_lines = s_capacity / (size_t)w;
  if (!max_lines)
    return ESP_ERR_INVALID_SIZE;
  for (int row = 0; row < h;) {
    int lines = (size_t)(h - row) > max_lines ? (int)max_lines : h - row;
    for (size_t i = 0; i < (size_t)w * lines; ++i) {
      put_pixel(i, src[(size_t)row * w + i]);
    }
    esp_err_t err = push_rect(x, y + row, w, lines);
    if (err != ESP_OK)
      return err;
    row += lines;
  }
  return ESP_OK;
}

esp_err_t lcd_gfx_text(int x, int y, const char *text, int scale, uint16_t fg,
                       uint16_t bg) {
  if (!s_buf || s_faulted)
    return ESP_ERR_INVALID_STATE;
  if (!text || scale < 1 || scale > 4 || x < 0 || y < 0) {
    return ESP_ERR_INVALID_ARG;
  }
  // 字形 5×7 plus 一列、一行空白；字符窗口有自己的背景。
  int gw = 6 * scale, gh = 8 * scale;
  size_t n = strlen(text);
  if (!n)
    return ESP_OK;
  int sw = lcd_panel_width(), sh = lcd_panel_height();
  if (x >= sw || y >= sh || gh > sh - y || n > (size_t)(sw - x) / gw) {
    return ESP_ERR_INVALID_ARG;
  }
  if ((size_t)gw * gh > s_capacity)
    return ESP_ERR_INVALID_SIZE;
  for (size_t j = 0; j < n; ++j) {
    const uint8_t *rows = font5x7_rows(text[j]);
    for (int yy = 0; yy < gh; ++yy) {
      for (int xx = 0; xx < gw; ++xx) {
        int gx = xx / scale, gy = yy / scale;
        bool ink = gx < 5 && gy < 7 && (rows[gy] & (1U << (4 - gx)));
        put_pixel((size_t)yy * gw + xx, ink ? fg : bg);
      }
    }
    esp_err_t err = push_rect(x + (int)j * gw, y, gw, gh);
    if (err != ESP_OK)
      return err;
  }
  return ESP_OK;
}

// ---------------- 中文点阵与 UTF-8 混排 ----------------

// 解码一个 UTF-8 字符（1~4 字节），拒绝非法首字节、无效续字节、
// 非最短编码、UTF-16 代理区及超出 Unicode 上限的数据。
static bool utf8_next(const unsigned char **cursor, uint32_t *codepoint) {
  const unsigned char *p = *cursor;
  uint32_t cp, min;
  unsigned remaining;
  unsigned c = *p++;
  if (c < 0x80) {
    cp = c;
    min = 0;
    remaining = 0;
  } else if (c >= 0xC2 && c <= 0xDF) {
    cp = c & 0x1F;
    min = 0x80;
    remaining = 1;
  } else if (c >= 0xE0 && c <= 0xEF) {
    cp = c & 0x0F;
    min = 0x800;
    remaining = 2;
  } else if (c >= 0xF0 && c <= 0xF4) {
    cp = c & 0x07;
    min = 0x10000;
    remaining = 3;
  } else
    return false;

  while (remaining--) {
    unsigned b = *p;
    // 遇到字符串结尾立即返回，不越过结束符读内存。
    if (b < 0x80 || b > 0xBF)
      return false;
    ++p;
    cp = (cp << 6) | (b & 0x3F);
  }
  if (cp < min || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF))
    return false;
  *cursor = p;
  *codepoint = cp;
  return true;
}

static esp_err_t text_utf8_pass(int x, int y, const char *text, int scale,
                                uint16_t fg, uint16_t bg, bool render) {
  const unsigned char *p = (const unsigned char *)text;
  int cx = x, cy = y;
  int gh = 16 * scale;
  int screen_h = lcd_panel_height();
  while (*p) {
    uint32_t cp;
    if (!utf8_next(&p, &cp))
      return ESP_ERR_INVALID_ARG;
    if (cp == '\n') {
      cx = x;
      if (cy > screen_h - gh)
        return ESP_ERR_INVALID_ARG;
      cy += gh;
      if (*p && cy >= screen_h)
        return ESP_ERR_INVALID_ARG;
      continue;
    }
    // 除换行外不接受控制字符，避免把看不见的字节当字形。
    if (cp < 32 || (cp >= 127 && cp < 160))
      return ESP_ERR_INVALID_ARG;
    int glyph_width;
    const uint16_t *rows = font16_lookup(cp, &glyph_width);
    int gw = glyph_width * scale;
    if (!in_bounds(cx, cy, gw, gh))
      return ESP_ERR_INVALID_ARG;
    if ((size_t)gw * gh > s_capacity)
      return ESP_ERR_INVALID_SIZE;
    if (render) {
      // 对字形每一个 bit 展开为前景或背景 RGB565。
      // 放大是整数倍近邻缩放，复用已有 DMA buffer 的字节序处理。
      for (int yy = 0; yy < gh; yy++) {
        uint16_t bits = rows[yy / scale];
        for (int xx = 0; xx < gw; xx++) {
          bool ink = (bits & (UINT16_C(0x8000) >> (xx / scale))) != 0;
          put_pixel((size_t)yy * gw + xx, ink ? fg : bg);
        }
      }
      esp_err_t err = push_rect(cx, cy, gw, gh);
      if (err != ESP_OK)
        return err;
    }
    cx += gw;
  }
  return ESP_OK;
}

esp_err_t lcd_gfx_text_utf8(int x, int y, const char *text, int scale,
                            uint16_t fg, uint16_t bg) {
  if (!s_buf || s_faulted)
    return ESP_ERR_INVALID_STATE;
  if (!text || scale < 1 || scale > 4 || x < 0 || y < 0 ||
      x >= lcd_panel_width() || y >= lcd_panel_height()) {
    return ESP_ERR_INVALID_ARG;
  }
  // 先校验整段字符串和绘制范围，再逐字符发送。
  esp_err_t err = text_utf8_pass(x, y, text, scale, fg, bg, false);
  return err == ESP_OK ? text_utf8_pass(x, y, text, scale, fg, bg, true) : err;
}

static uint32_t next_valid(const unsigned char **p) {
  uint32_t cp;
  if (!utf8_next(p, &cp)) {
    (*p)++;
    return '?';
  }
  return cp < 32 || (cp >= 127 && cp < 160) ? '?' : cp;
}
// A single opaque strip replaces all old glyphs. The title wraps; other rows
// stop at a glyph boundary. sweep is a per-mille fraction of visible ink width.
static esp_err_t render_strip(bool lyric, int x, int y, int w, const char *s,
                              uint16_t fg, uint16_t rest, uint16_t bg,
                              unsigned sweep, unsigned offset,
                              unsigned *cycle) {
  static uint16_t *buf;
  if (!buf)
    buf = heap_caps_malloc(240 * 16 * 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!buf)
    return ESP_ERR_NO_MEM;
  if (w < 1 || x < 0 || x + w > 240 || y < 0 || y + 16 > 320)
    return ESP_ERR_INVALID_ARG;
  const unsigned char *start = (const unsigned char *)s, *p = start,
                      *end = start;
  int width = 0;
  while (*p) {
    uint32_t cp = next_valid(&p);
    int gw = cp <= 126 ? 8 : 16;
    if (!lyric && !cycle && width + gw > w)
      break;
    width += gw;
    end = p;
  }
  bool scroll = cycle && width > w;
  if (cycle)
    *cycle = scroll ? width + 24 : 0;
  for (int i = 0; i < w * 16; i++)
    buf[i] = bg;
  int left = scroll ? -(int)(offset % *cycle) : (w - width) / 2;
  if (lyric && width > w)
    left = -(int)offset;
  int cut = left + (lyric ? (int)sweep : (int)((width * sweep + 500) / 1000));
  for (int pass = 0; pass < (scroll ? 2 : 1); pass++) {
    p = start;
    int at = left + pass * (width + 24);
    while (p < end && at < w) {
      uint32_t cp = next_valid(&p);
      int gw;
      const uint16_t *g = font16_lookup(cp, &gw);
      if (at + gw > 0)
        for (int r = 0; r < 16; r++)
          for (int c = 0; c < gw; c++) {
            int j = at + c;
            if (j >= 0 && j < w && (g[r] & (0x8000u >> c)))
              buf[r * w + j] = j < cut ? fg : rest;
          }
      at += gw;
    }
  }
  return lcd_gfx_draw_bitmap(x, y, w, 16, buf, w * 16);
}

unsigned lcd_text_width(const char *s) {
  const unsigned char *q = (const unsigned char *)s;
  unsigned width = 0;
  while (*q)
    width += next_valid(&q) <= 126 ? 8 : 16;
  return width;
}
esp_err_t lcd_strip(int x, int y, int w, const char *s, uint16_t fg,
                    uint16_t rest, uint16_t bg, unsigned sweep, unsigned offset,
                    unsigned *cycle) {
  return render_strip(false, x, y, w, s, fg, rest, bg, sweep, offset, cycle);
}
esp_err_t lcd_lyric_strip(int x, int y, int w, const char *s, uint16_t fg,
                          uint16_t rest, uint16_t bg, unsigned cut,
                          unsigned shift) {
  return render_strip(true, x, y, w, s, fg, rest, bg, cut, shift, NULL);
}

int lcd_buf_text_utf8(uint16_t *buf, int bw, int bh, int x, int y,
                      const char *s, int scale, uint16_t fg, int max_w) {
  if (!buf || !s || bw <= 0 || bh <= 0 || scale < 1 || scale > 4)
    return 0;
  const unsigned char *p = (const unsigned char *)s;
  int drawn = 0;
  while (*p) {
    uint32_t cp = next_valid(&p);
    int gw = 0;
    const uint16_t *g = font16_lookup(cp, &gw);
    int sw = gw * scale;
    int sh = 16 * scale;
    if (max_w > 0 && drawn + sw > max_w)
      break;
    for (int r = 0; r < sh; r++) {
      int py = y + r;
      if (py < 0 || py >= bh)
        continue;
      uint16_t bits = g[r / scale];
      for (int c = 0; c < sw; c++) {
        int px = x + drawn + c;
        if (px < 0 || px >= bw)
          continue;
        if (bits & (0x8000u >> (c / scale)))
          buf[py * bw + px] = fg;
      }
    }
    drawn += sw;
  }
  return drawn;
}

void lcd_buf_text_utf8_clip(uint16_t *buf, int bw, int bh, int clip_x, int y,
                            int clip_w, const char *s, uint16_t fg,
                            int scroll_px) {
  if (!buf || !s || bw <= 0 || bh <= 0 || clip_w <= 0)
    return;
  int x_min = clip_x < 0 ? 0 : clip_x;
  int x_max = clip_x + clip_w > bw ? bw : clip_x + clip_w;
  if (x_min >= x_max)
    return;
  const unsigned char *p = (const unsigned char *)s;
  int pen = clip_x - scroll_px;
  while (*p && pen < x_max) {
    uint32_t cp = next_valid(&p);
    int gw = 0;
    const uint16_t *g = font16_lookup(cp, &gw);
    if (pen + gw > x_min) {
      for (int r = 0; r < 16; r++) {
        int py = y + r;
        if (py < 0 || py >= bh)
          continue;
        uint16_t bits = g[r];
        if (!bits)
          continue;
        for (int c = 0; c < gw; c++) {
          int px = pen + c;
          if (px >= x_min && px < x_max && (bits & (0x8000u >> c)))
            buf[py * bw + px] = fg;
        }
      }
    }
    pen += gw;
  }
}

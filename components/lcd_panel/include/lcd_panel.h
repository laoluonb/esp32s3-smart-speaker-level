#pragma once
#include "esp_err.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// 第 3 层：Panel 控制器。隐藏 ST7789 句柄及寄存器命令。
esp_err_t lcd_panel_init(void);
esp_err_t lcd_panel_set_backlight(bool on);
// Runtime rotation: 0=Portrait(240x320), 1=Landscape-CCW(320x240), 3=Landscape-CW(320x240)
esp_err_t lcd_panel_set_rotation(int rot);
int lcd_panel_rotation(void);
int lcd_panel_width(void);
int lcd_panel_height(void);
size_t lcd_panel_max_pixels(void);

// 写矩形：x/y 是左上角，w/h 是宽高，禁止超出屏幕。
// pixels 是连续大端 RGB565 字节（高字节在前），长度必须等于 w*h*2。
// 调用者须提供 DMA 可访问的缓冲区。函数等待 DMA 结束才成功返回。
// 发生传输错误时视为故障，不应再继续重用该 buffer 或刷新。
esp_err_t lcd_panel_write_rect(int x, int y, int w, int h,
                               const uint8_t *pixels, size_t bytes);
esp_err_t lcd_panel_deinit(void);

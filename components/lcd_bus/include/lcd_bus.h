#pragma once
#include "board_lcd.h"
#include "esp_lcd_panel_io.h"

// 第 2 层：SPI Bus + LCD Panel IO，仅管理通信，不知道 ST7789 的寄存器。
esp_err_t lcd_bus_init(const board_lcd_config_t *cfg);
esp_lcd_panel_io_handle_t lcd_bus_io(void);
esp_err_t lcd_bus_wait_color_done(void);
esp_err_t lcd_bus_deinit(void);

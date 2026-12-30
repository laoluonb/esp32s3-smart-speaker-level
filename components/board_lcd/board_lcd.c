#include "board_lcd.h"
#include "board_xl9555.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"
static const board_lcd_config_t s_board = {
    .spi_host = SPI2_HOST,
    .sclk = 12,
    .mosi = 11,
    .miso = -1, // 原理图中的 SPI_MISO GPIO13 是共享 SPI 信号；本 LCD 仅写
    .cs = 21,
    .dc = 40,  // 必须用跳线帽连接 P5 的 IO_SEL 与 LCD_DC（GPIO40）
    .rst = -1, // XL9555 RST，不是 ESP32 GPIO，因此必须为 -1
    .bl = -1,  // XL9555 SLCD_PWR，不是 ESP32 GPIO
    .pclk_hz = CONFIG_SPEAKER_SPI_MHZ * 1000000,
    .width = 240,
    .height = 320,
    .stripe_lines = 40, // 屏幕的分别率大小
    .x_gap = 0,
    .y_gap = 0,
    .bl_active_high = true, // 屏幕背光灯的有效电平(点亮屏幕)
    .bgr = false,
    .invert_color = true, // 2.4 寸的反相预设；以真实模组为准
    .swap_xy = false,
    .mirror_x = false,
    .mirror_y = false, // 镜像
};

static bool s_initialized;

const board_lcd_config_t *board_lcd_config(void) { return &s_board; }

esp_err_t board_lcd_init(void) {
  if (s_initialized)
    return ESP_ERR_INVALID_STATE;
  s_initialized = true;
  return ESP_OK;
}
esp_err_t board_lcd_hard_reset(void) {
  esp_err_t e = xl_output(XL_SLCD_RST, false);
  if (e)
    return e;
  vTaskDelay(pdMS_TO_TICKS(21));
  e = xl_output(XL_SLCD_RST, true);
  vTaskDelay(pdMS_TO_TICKS(121));
  return e;
}
esp_err_t board_lcd_backlight_set(bool on) {
  return xl_output(XL_SLCD_PWR, on);
}
esp_err_t board_lcd_deinit(void) {
  s_initialized = false;
  return board_lcd_backlight_set(false);
}

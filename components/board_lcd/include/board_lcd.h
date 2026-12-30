#pragma once
#include "driver/spi_master.h"
#include "esp_err.h"
#include <stdbool.h>
#include <stdint.h>

// BSP：正点原子 DNESP32S3，SPI LCD 插在 WIRELESS 接口。
// 低速 RST/BL 使用 XL9555 扩展口，SPI/DC 由 ESP32-S3 直接驱动。
typedef struct {
  spi_host_device_t spi_host;
  int sclk, mosi, miso, cs, dc;
  int rst; // 给 esp_lcd 的 ESP32 GPIO；本板通过 XL9555，必须为 -1
  int bl;  // ESP32 直连背光 GPIO；本板通过 XL9555，必须为 -1
  int pclk_hz;
  uint16_t width, height, stripe_lines;
  int x_gap, y_gap;
  bool bl_active_high;
  bool bgr, invert_color, swap_xy, mirror_x, mirror_y;
} board_lcd_config_t;

const board_lcd_config_t *board_lcd_config(void);
// 初始化 I2C + XL9555，只配置 SLCD_RST/PWR，背光关闭。
esp_err_t board_lcd_init(void);
// 通过 XL9555 P1.2 对控制器发出硬件复位，低有效。
esp_err_t board_lcd_hard_reset(void);
// 通过 XL9555 P1.3 (SLCD_PWR) 控制 SPI LCD 背光。
esp_err_t board_lcd_backlight_set(bool on);
// 关闭背光并释放本独立示例创建的 I2C 资源。
esp_err_t board_lcd_deinit(void);

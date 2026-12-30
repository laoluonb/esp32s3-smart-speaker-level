#include "lcd_panel.h"
#include "board_lcd.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_vendor.h"
#include "lcd_bus.h"

static esp_lcd_panel_handle_t s_panel;
static const board_lcd_config_t *s_cfg;
static bool s_ready;
static bool s_faulted;
static int s_rot;
static int s_cur_w, s_cur_h;

esp_err_t lcd_panel_init(void) {
  if (s_panel || s_ready || s_faulted)
    return ESP_ERR_INVALID_STATE;
  s_cfg = board_lcd_config();
  if (!s_cfg->width || !s_cfg->height || !s_cfg->stripe_lines) {
    return ESP_ERR_INVALID_ARG;
  }
  esp_err_t err = board_lcd_init();
  if (err != ESP_OK)
    return err;

  // SPI总线初始化
  err = lcd_bus_init(s_cfg);
  if (err != ESP_OK)
    goto fail;

  // 本板 RST 接在 XL9555 上，不能用 esp_lcd 的 GPIO 控制。
  err = board_lcd_hard_reset();
  if (err != ESP_OK)
    goto fail;

  // A. 创建 ST7789 Panel。这里定义的是控制器及像素格式，不是 SPI 引脚。
  const esp_lcd_panel_dev_config_t panel_cfg = {
      .reset_gpio_num = s_cfg->rst, // -1：实际硬件复位交给 BSP
      .rgb_ele_order =
          s_cfg->bgr ? LCD_RGB_ELEMENT_ORDER_BGR : LCD_RGB_ELEMENT_ORDER_RGB,
      .data_endian = LCD_RGB_DATA_ENDIAN_BIG,
      .bits_per_pixel = 16,
  };

  // 确定屏幕类型为ST7789
  err = esp_lcd_new_panel_st7789(lcd_bus_io(), &panel_cfg, &s_panel);
  if (err != ESP_OK)
    goto fail;

  // B. 复位、初始化、方向及模组配置。
  // RST 已由 BSP 硬件复位；reset_gpio_num=-1 时下面是软件复位。
  // 再由驱动发送 SLPOUT、MADCTL、COLMOD 等基础初始化命令。
  err = esp_lcd_panel_reset(s_panel);
  if (err != ESP_OK)
    goto fail;
  err = esp_lcd_panel_init(s_panel);
  if (err != ESP_OK)
    goto fail;
  err = esp_lcd_panel_swap_xy(s_panel, s_cfg->swap_xy);
  if (err != ESP_OK)
    goto fail;
  err = esp_lcd_panel_mirror(s_panel, s_cfg->mirror_x, s_cfg->mirror_y);
  if (err != ESP_OK)
    goto fail;
  err = esp_lcd_panel_set_gap(s_panel, s_cfg->x_gap, s_cfg->y_gap);
  if (err != ESP_OK)
    goto fail;
  err = esp_lcd_panel_invert_color(s_panel, s_cfg->invert_color);
  if (err != ESP_OK)
    goto fail;

  // C. 打开控制器的显示输出，但背光还保持关闭。
  err = esp_lcd_panel_disp_on_off(s_panel, true);
  if (err != ESP_OK)
    goto fail;
  s_rot = 0;
  s_cur_w = s_cfg->width;
  s_cur_h = s_cfg->height;
  s_ready = true;
  return ESP_OK;

fail:
  (void)lcd_panel_deinit();
  return err;
}

esp_err_t lcd_panel_set_rotation(int rot) {
  if (!s_ready || s_faulted)
    return ESP_ERR_INVALID_STATE;
  rot &= 3;
  if (rot == s_rot)
    return ESP_OK;
  bool swap_xy = false, mx = false, my = false;
  switch (rot) {
  case 0: // Portrait 240x320
    swap_xy = s_cfg->swap_xy;
    mx = s_cfg->mirror_x;
    my = s_cfg->mirror_y;
    break;
  case 1: // Landscape 320x240 (rotated 90 deg CCW)
    swap_xy = !s_cfg->swap_xy;
    mx = !s_cfg->mirror_x;
    my = s_cfg->mirror_y;
    break;
  case 2: // Portrait 180 deg
    swap_xy = s_cfg->swap_xy;
    mx = !s_cfg->mirror_x;
    my = !s_cfg->mirror_y;
    break;
  case 3: // Landscape 320x240 (rotated 90 deg CW)
    swap_xy = !s_cfg->swap_xy;
    mx = s_cfg->mirror_x;
    my = !s_cfg->mirror_y;
    break;
  }
  esp_err_t err = esp_lcd_panel_swap_xy(s_panel, swap_xy);
  if (err == ESP_OK)
    err = esp_lcd_panel_mirror(s_panel, mx, my);
  if (err == ESP_OK) {
    bool land = (rot == 1 || rot == 3);
    err = esp_lcd_panel_set_gap(s_panel, land ? s_cfg->y_gap : s_cfg->x_gap,
                                land ? s_cfg->x_gap : s_cfg->y_gap);
  }
  if (err == ESP_OK) {
    s_rot = rot;
    s_cur_w = (rot == 1 || rot == 3) ? s_cfg->height : s_cfg->width;
    s_cur_h = (rot == 1 || rot == 3) ? s_cfg->width : s_cfg->height;
  }
  return err;
}

int lcd_panel_rotation(void) { return s_rot; }
int lcd_panel_width(void) { return s_ready ? s_cur_w : 0; }
int lcd_panel_height(void) { return s_ready ? s_cur_h : 0; }
size_t lcd_panel_max_pixels(void) {
  return s_ready ? (size_t)s_cfg->width * s_cfg->stripe_lines : 0;
}

esp_err_t lcd_panel_set_backlight(bool on) {
  if (!s_ready || s_faulted)
    return ESP_ERR_INVALID_STATE;
  return board_lcd_backlight_set(on);
}

esp_err_t lcd_panel_write_rect(int x, int y, int w, int h,
                               const uint8_t *pixels, size_t bytes) {
  if (!s_ready || s_faulted)
    return ESP_ERR_INVALID_STATE;
  if (!pixels || x < 0 || y < 0 || w <= 0 || h <= 0 || x >= s_cur_w ||
      y >= s_cur_h || w > s_cur_w - x || h > s_cur_h - y) {
    return ESP_ERR_INVALID_ARG;
  }
  size_t count = (size_t)w * h;
  if (count > lcd_panel_max_pixels() || bytes != count * 2) {
    return ESP_ERR_INVALID_SIZE;
  }
  // ESP-IDF 的结束坐标不包含。由 ST7789 驱动产生：
  // CASET(0x2A) → RASET(0x2B) → RAMWR(0x2C) + RGB565 数据。
  esp_err_t err =
      esp_lcd_panel_draw_bitmap(s_panel, x, y, x + w, y + h, pixels);
  if (err == ESP_OK)
    err = lcd_bus_wait_color_done();
  // 如果提交或等待失败，冻结驱动，避免在事务状态不明时复用 buffer。
  if (err != ESP_OK)
    s_faulted = true;
  return err;
}

esp_err_t lcd_panel_deinit(void) {
  // 本示例只允许单任务调用，正常成功的 write_rect 已经等完 DMA。
  if (s_faulted)
    return ESP_ERR_INVALID_STATE;
  esp_err_t err;
  (void)board_lcd_backlight_set(false);
  s_ready = false;
  if (s_panel) {
    err = esp_lcd_panel_del(s_panel);
    if (err != ESP_OK)
      return err;
    s_panel = NULL;
  }
  err = lcd_bus_deinit();
  if (err != ESP_OK)
    return err;
  return board_lcd_deinit();
}

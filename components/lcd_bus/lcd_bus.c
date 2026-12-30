#include "lcd_bus.h"
#include "esp_lcd_io_spi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

static esp_lcd_panel_io_handle_t s_io;
static SemaphoreHandle_t s_done;
static spi_host_device_t s_host;
static bool s_spi_started;

// SPI 色彩事务发送结束时由驱动调用（ISR 上下文）。
// 这里只发信号，不绘制、不延时、不做打印。
static bool color_trans_done(esp_lcd_panel_io_handle_t io,
                             esp_lcd_panel_io_event_data_t *event,
                             void *user_ctx) {
  (void)io;
  (void)event;
  SemaphoreHandle_t sem = (SemaphoreHandle_t)user_ctx;
  BaseType_t higher_priority_woken = pdFALSE;
  xSemaphoreGiveFromISR(sem, &higher_priority_woken);
  // esp_lcd 依据返回值处理 ISR 中的任务切换。
  return higher_priority_woken == pdTRUE;
}

esp_err_t lcd_bus_init(const board_lcd_config_t *cfg) {
  if (!cfg || cfg->width == 0 || cfg->stripe_lines == 0) {
    return ESP_ERR_INVALID_ARG;
  }
  if (s_io || s_done || s_spi_started)
    return ESP_ERR_INVALID_STATE;
  s_host = cfg->spi_host;
  s_done = xSemaphoreCreateBinary();
  if (!s_done)
    return ESP_ERR_NO_MEM;

  // A. spi_bus_initialize：配置 ESP32-S3 SPI 外设和 DMA。
  // 最多一次发送 40 行 RGB565，240 * 40 * 2 = 19200 字节。
  spi_bus_config_t bus_cfg = {
      .sclk_io_num = cfg->sclk, // sclk引脚编号
      .mosi_io_num = cfg->mosi, // mosi引脚编号
      .miso_io_num = cfg->miso, // miso引脚
      .quadwp_io_num = -1,
      .quadhd_io_num = -1,
      .data4_io_num = -1,
      .data5_io_num = -1,
      .data6_io_num = -1,
      .data7_io_num = -1,
      .max_transfer_sz =
          (int)cfg->width * cfg->stripe_lines * 2, // 发送的数据量
  };
  esp_err_t err = spi_bus_initialize(s_host, &bus_cfg, SPI_DMA_CH_AUTO);
  if (err != ESP_OK)
    goto fail;
  s_spi_started = true;

  // B. esp_lcd_new_panel_io_spi：挂载 LCD 设备。
  // D/C 默认：低电平=命令，高电平=参数或颜色；CS 用于设备选择。
  esp_lcd_panel_io_spi_config_t io_cfg = {
      .dc_gpio_num = cfg->dc,
      .cs_gpio_num = cfg->cs,
      .pclk_hz = cfg->pclk_hz,
      .spi_mode = 0,
      .lcd_cmd_bits = 8,
      .lcd_param_bits = 8,
      .trans_queue_depth = 4,
  };
  err = esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)s_host, &io_cfg,
                                 &s_io);
  if (err != ESP_OK)
    goto fail;

  // C. 完成通知：上层等待此信号，才能安全复用颜色缓冲区。
  esp_lcd_panel_io_callbacks_t callbacks = {
      .on_color_trans_done = color_trans_done,
  };
  err = esp_lcd_panel_io_register_event_callbacks(s_io, &callbacks, s_done);
  if (err != ESP_OK)
    goto fail;
  return ESP_OK;

fail:
  // 失败时按创建顺序的反方向释放资源。
  (void)lcd_bus_deinit();
  return err;
}

esp_lcd_panel_io_handle_t lcd_bus_io(void) { return s_io; }

esp_err_t lcd_bus_wait_color_done(void) {
  if (!s_done)
    return ESP_ERR_INVALID_STATE;
  // 教学工程一次只提交一个色彩块，等待后才提交下一块。
  return xSemaphoreTake(s_done, portMAX_DELAY) == pdTRUE ? ESP_OK : ESP_FAIL;
}

esp_err_t lcd_bus_deinit(void) {
  // 调用方必须保证没有在途像素传输、且 Panel 已释放。
  esp_err_t err;
  if (s_io) {
    err = esp_lcd_panel_io_del(s_io);
    if (err != ESP_OK)
      return err;
    s_io = NULL;
  }
  if (s_spi_started) {
    err = spi_bus_free(s_host);
    if (err != ESP_OK)
      return err;
    s_spi_started = false;
  }
  if (s_done) {
    vSemaphoreDelete(s_done);
    s_done = NULL;
  }
  return ESP_OK;
}

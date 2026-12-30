#include "board_xl9555.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include <stdbool.h>
static SemaphoreHandle_t mutex;
static i2c_master_dev_handle_t dev;
// Read the output latch (2/3), never copy an input sample into an output.
static esp_err_t update(uint8_t reg, uint8_t mask, uint8_t bits) {
  uint8_t b[2] = {reg, 0};
  xSemaphoreTake(mutex, portMAX_DELAY);
  esp_err_t e = i2c_master_transmit_receive(dev, b, 1, b + 1, 1, 60);
  if (!e) {
    uint8_t next = (b[1] & ~mask) | (bits & mask);
    if (next != b[1]) {
      b[1] = next;
      e = i2c_master_transmit(dev, b, 2, 60);
    }
  }
  xSemaphoreGive(mutex);
  return e;
}
esp_err_t xl_output(uint16_t mask, bool high) {
  if (!dev)
    return ESP_ERR_INVALID_STATE;
  if (mask != XL_SPK_EN && mask != XL_SLCD_PWR && mask != XL_SLCD_RST)
    return ESP_ERR_INVALID_ARG;
  return update(mask > 255 ? 3 : 2, mask > 255 ? mask >> 8 : mask,
                high ? 255 : 0);
}
esp_err_t xl_keys(uint8_t *pressed) {
  uint8_t reg = 1, p;
  xSemaphoreTake(mutex, portMAX_DELAY);
  esp_err_t e = i2c_master_transmit_receive(dev, &reg, 1, &p, 1, 60);
  xSemaphoreGive(mutex);
  if (!e)
    *pressed = (~p) & (XL_KEYS >> 8);
  return e;
}
esp_err_t board_xl9555_init(void) {
  if (dev)
    return ESP_ERR_INVALID_STATE;
  mutex = xSemaphoreCreateMutex();
  if (!mutex)
    return ESP_ERR_NO_MEM;
  i2c_device_config_t cfg = {.dev_addr_length = I2C_ADDR_BIT_LEN_7,
                             .device_address = 0x20,
                             .scl_speed_hz = 400000};
  esp_err_t e = i2c_master_bus_add_device(board_i2c_bus(), &cfg, &dev);
  if (!e)
    e = xl_output(XL_SPK_EN, true);
  if (!e)
    e = update(3, 0x0c, 0x04);
  if (!e)
    e = update(6, 0x04, 0);
  if (!e)
    e = update(7, 0xfc, 0xf0);
  if (!e)
    e = update(5, 0xf0, 0);
  return e;
}

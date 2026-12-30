#include "board_qma6100p.h"
#include "board_i2c.h"
#include "esp_check.h"
#include "freertos/FreeRTOS.h"
#include "freertos/portmacro.h"
#include "freertos/task.h"
#include "nvs.h"
#include <math.h>

#define TAG "QMA6100P"

static i2c_master_dev_handle_t dev;
static level_t zero, filtered, latest;
static bool ready, valid;
static int tol_idx = 1; // Default +/-1.0 deg (F5/F8)
static const float tol_table[3] = {0.5f, 1.0f, 2.0f};
static portMUX_TYPE snap_mux = portMUX_INITIALIZER_UNLOCKED;

static esp_err_t wr(uint8_t r, uint8_t v) {
  uint8_t data[] = {r, v};
  return i2c_master_transmit(dev, data, 2, 40);
}
static esp_err_t rd(uint8_t r, uint8_t *data, size_t n) {
  return i2c_master_transmit_receive(dev, &r, 1, data, n, 40);
}

esp_err_t qma_init(void) {
  i2c_device_config_t config = {.dev_addr_length = I2C_ADDR_BIT_LEN_7,
                                .device_address = 0x12,
                                .scl_speed_hz = 100000};
  ESP_RETURN_ON_ERROR(i2c_master_bus_add_device(board_i2c_bus(), &config, &dev),
                      TAG, "bus");
  ESP_RETURN_ON_ERROR(wr(0x36, 0xb6), TAG, "reset");
  vTaskDelay(pdMS_TO_TICKS(5));
  ESP_RETURN_ON_ERROR(wr(0x36, 0), TAG, "release");
  vTaskDelay(pdMS_TO_TICKS(10));
  uint8_t id;
  ESP_RETURN_ON_ERROR(rd(0, &id, 1), TAG, "read id");
  ESP_RETURN_ON_FALSE((id & 0xf0) == 0x90, ESP_ERR_NOT_FOUND, TAG,
                      "bad ID %02x", id);
  static const uint8_t seq[][3] = {
      {0x11, 0x80, 0}, {0x11, 0x84, 0}, {0x4a, 0x20, 0},
      {0x56, 1, 0},    {0x5f, 0x80, 1}, {0x5f, 0, 10},
      {0x0f, 1, 0},    {0x10, 5, 0},    {0x11, 0x84, 10}};
  for (int i = 0; i < (int)(sizeof seq / sizeof *seq); i++) {
    ESP_RETURN_ON_ERROR(wr(seq[i][0], seq[i][1]), TAG, "write %02x", seq[i][0]);
    if (seq[i][2])
      vTaskDelay(pdMS_TO_TICKS(seq[i][2]));
  }
  nvs_handle_t h;
  if (nvs_open("level", NVS_READONLY, &h) == ESP_OK) {
    size_t len = sizeof zero;
    if (nvs_get_blob(h, "offset", &zero, &len) || len != sizeof zero ||
        !(fabsf(zero.pitch) <= 90 && fabsf(zero.roll) <= 90))
      zero = (level_t){0};
    uint8_t saved_tol = 1;
    if (nvs_get_u8(h, "tol_idx", &saved_tol) == ESP_OK && saved_tol < 3)
      tol_idx = (int)saved_tol;
    nvs_close(h);
  }
  ready = true;
  ESP_LOGI(TAG, "ID=0x%02x +/-2g 100Hz tol=+/-%.1f deg zero=(%.2f,%.2f)", id,
           tol_table[tol_idx], zero.pitch, zero.roll);
  return ESP_OK;
}

static int16_t axis(const uint8_t *p) {
  return ((int16_t)(((uint16_t)p[1] << 8) | p[0])) >> 2;
}

// Owned by UI task after initialization; other tasks read qma_last().
esp_err_t qma_sample(level_t *out) {
  if (!ready)
    return ESP_ERR_INVALID_STATE;
  uint8_t raw[6];
  esp_err_t e = rd(1, raw, 6);
  if (e)
    return e;
  float x = axis(raw), y = axis(raw + 2), z = axis(raw + 4);
  float mag_raw = sqrtf(x * x + y * y + z * z);
  if (mag_raw < 1.f)
    return ESP_ERR_INVALID_RESPONSE;
  // Symmetric dual-axis pitch & roll covering full -90..+90 deg cleanly (F6)
  float p = atan2f(-x, sqrtf(y * y + z * z)) * 57.29578f;
  float r = atan2f(y, sqrtf(x * x + z * z)) * 57.29578f;
  float ax = x / 4096.f, ay = y / 4096.f, az = z / 4096.f;
  float g = mag_raw / 4096.f;
  if (!valid) {
    filtered = (level_t){p, r, g, ax, ay, az};
    valid = true;
    ESP_LOGI(TAG, "xyz %.0f %.0f %.0f pitch %.1f roll %.1f g %.2f", x, y, z, p,
             r, g);
  } else {
    filtered.pitch += 0.24f * (p - filtered.pitch);
    filtered.roll += 0.24f * (r - filtered.roll);
    filtered.g_mag += 0.24f * (g - filtered.g_mag);
    filtered.ax_g += 0.20f * (ax - filtered.ax_g);
    filtered.ay_g += 0.20f * (ay - filtered.ay_g);
    filtered.az_g += 0.20f * (az - filtered.az_g);
  }
  level_t cal = {filtered.pitch - zero.pitch, filtered.roll - zero.roll,
                 filtered.g_mag, filtered.ax_g, filtered.ay_g, filtered.az_g};
  if (cal.pitch > 90.f)
    cal.pitch = 90.f;
  if (cal.pitch < -90.f)
    cal.pitch = -90.f;
  if (cal.roll > 90.f)
    cal.roll = 90.f;
  if (cal.roll < -90.f)
    cal.roll = -90.f;
  portENTER_CRITICAL(&snap_mux);
  latest = cal;
  portEXIT_CRITICAL(&snap_mux);
  *out = cal;
  return ESP_OK;
}

bool qma_last(level_t *out) {
  if (!valid || !out)
    return false;
  portENTER_CRITICAL(&snap_mux);
  *out = latest;
  portEXIT_CRITICAL(&snap_mux);
  return true;
}

esp_err_t qma_zero(bool reset) {
  if (!valid)
    return ESP_ERR_INVALID_STATE;
  level_t next = reset ? (level_t){0} : filtered;
  nvs_handle_t h;
  ESP_RETURN_ON_ERROR(nvs_open("level", NVS_READWRITE, &h), TAG, "nvs");
  esp_err_t e = nvs_set_blob(h, "offset", &next, sizeof next);
  if (!e)
    e = nvs_commit(h);
  nvs_close(h);
  if (!e) {
    zero = next;
    level_t cal = {filtered.pitch - zero.pitch, filtered.roll - zero.roll,
                   filtered.g_mag, filtered.ax_g, filtered.ay_g, filtered.az_g};
    portENTER_CRITICAL(&snap_mux);
    latest = cal;
    portEXIT_CRITICAL(&snap_mux);
    ESP_LOGI(TAG, "zero %s: offset=(pitch=%.2f, roll=%.2f)",
             reset ? "cleared" : "saved", zero.pitch, zero.roll);
  }
  return e;
}

float qma_tolerance(void) { return tol_table[tol_idx]; }
int qma_tolerance_index(void) { return tol_idx; }

int qma_set_tolerance_index(int idx) {
  if (idx < 0)
    idx = 0;
  if (idx > 2)
    idx = 2;
  tol_idx = idx;
  nvs_handle_t h;
  if (nvs_open("level", NVS_READWRITE, &h) == ESP_OK) {
    (void)nvs_set_u8(h, "tol_idx", (uint8_t)tol_idx);
    (void)nvs_commit(h);
    nvs_close(h);
  }
  ESP_LOGI(TAG, "tolerance -> +/-%.1f deg", tol_table[tol_idx]);
  return tol_idx;
}

int qma_cycle_tolerance(void) {
  return qma_set_tolerance_index((tol_idx + 1) % 3);
}

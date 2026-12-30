#include "audio_bus.h"
#include "esp_check.h"
#include <stdatomic.h>
static atomic_bool rx_pause;
#include "esp_log.h"

static const char *TAG = "audio_bus";
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
static i2s_chan_handle_t s_tx, s_rx;
// One gate per direction: never serialize normal TX and RX transfers.
// A clock change always acquires both in TX -> RX order.
static SemaphoreHandle_t tx_gate, rx_gate;
static _Atomic uint32_t s_rate;
#include "freertos/queue.h"
#include <string.h>
// Capture actual DMA completion, not the writer (which can lead by 6 buffers).
static QueueHandle_t reference;
static atomic_bool reference_on;
void audio_bus_reference(bool enabled) { atomic_store(&reference_on, enabled); }
static bool IRAM_ATTR sent(i2s_chan_handle_t h, i2s_event_data_t *event,
                           void *ctx) {
  BaseType_t wake = pdFALSE;
  if (event->size == 2048 && atomic_load(&reference_on)) {
    xQueueOverwriteFromISR(reference, event->dma_buf, &wake);
  }
  return wake == pdTRUE;
}
void audio_bus_read_reference(int16_t *dst) {
  if (!atomic_load(&reference_on) || xQueueReceive(reference, dst, 0) != pdTRUE)
    memset(dst, 0, 2048);
}
static bool s_started;

static i2s_std_config_t std_cfg(uint32_t rate) {
  i2s_std_config_t cfg = {
      .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(rate),
      .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT,
                                                      I2S_SLOT_MODE_STEREO),
      .gpio_cfg =
          {
              .mclk = AUDIO_BUS_MCLK_GPIO,
              .bclk = AUDIO_BUS_BCLK_GPIO,
              .ws = AUDIO_BUS_WS_GPIO,
              .dout = AUDIO_BUS_DOUT_GPIO,
              .din = AUDIO_BUS_DIN_GPIO,
              .invert_flags = {.mclk_inv = false,
                               .bclk_inv = false,
                               .ws_inv = false},
          },
  };
  /* S3 PLL clock; 16-bit stereo, 32 BCLK and 256 MCLK per frame. */
  cfg.clk_cfg.clk_src = I2S_CLK_SRC_DEFAULT;
  cfg.clk_cfg.mclk_multiple = I2S_MCLK_MULTIPLE_256;
  return cfg;
}

esp_err_t audio_bus_init(uint32_t rate) {
  if (s_tx)
    return ESP_ERR_INVALID_STATE;
  tx_gate = xSemaphoreCreateMutex();
  rx_gate = xSemaphoreCreateMutex();
  if (!tx_gate || !rx_gate)
    return ESP_ERR_NO_MEM;
  i2s_chan_config_t pair =
      I2S_CHANNEL_DEFAULT_CONFIG(AUDIO_BUS_I2S_PORT, I2S_ROLE_MASTER);
  pair.dma_desc_num = 6;
  pair.dma_frame_num = 512;
  pair.auto_clear_after_cb = true;
  reference = xQueueCreate(1, 2048);
  if (!reference)
    return ESP_ERR_NO_MEM;
  ESP_RETURN_ON_ERROR(i2s_new_channel(&pair, &s_tx, &s_rx), TAG, "duplex");
  i2s_std_config_t cfg = std_cfg(rate);
  ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(s_tx, &cfg), TAG, "tx");
  ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(s_rx, &cfg), TAG, "rx");
  const i2s_event_callbacks_t cb = {.on_sent = sent};
  ESP_RETURN_ON_ERROR(i2s_channel_register_event_callback(s_tx, &cb, NULL), TAG,
                      "reference");
  ESP_RETURN_ON_ERROR(i2s_channel_enable(s_tx), TAG, "tx");
  ESP_RETURN_ON_ERROR(i2s_channel_enable(s_rx), TAG, "rx");
  s_started = true;
  s_rate = rate;
  ESP_LOGI(TAG, "I2S0 duplex 6 x 512 stereo per direction, %u Hz",
           (unsigned)rate);
  return ESP_OK;
}
static esp_err_t configure(uint32_t hz) {
  i2s_std_clk_config_t clk = I2S_STD_CLK_DEFAULT_CONFIG(hz);
  clk.clk_src = I2S_CLK_SRC_DEFAULT;
  clk.mclk_multiple = I2S_MCLK_MULTIPLE_256;
  ESP_RETURN_ON_ERROR(i2s_channel_reconfig_std_clock(s_tx, &clk), TAG,
                      "TX clock");
  ESP_RETURN_ON_ERROR(i2s_channel_reconfig_std_clock(s_rx, &clk), TAG,
                      "RX clock");
  ESP_RETURN_ON_ERROR(i2s_channel_enable(s_tx), TAG, "TX start");
  esp_err_t e = i2s_channel_enable(s_rx);
  if (e)
    i2s_channel_disable(s_tx);
  return e;
}
esp_err_t audio_bus_set_sample_rate(uint32_t rate) {
  if (!rate || !s_tx)
    return ESP_ERR_INVALID_ARG;
  xSemaphoreTake(tx_gate, portMAX_DELAY);
  esp_err_t e = ESP_OK;
  if (rate != s_rate || !s_started) {
    rx_pause = true;
    xSemaphoreTake(rx_gate, portMAX_DELAY);
    if (s_started) {
      e = i2s_channel_disable(s_rx);
      if (!e) {
        e = i2s_channel_disable(s_tx);
        if (e)
          i2s_channel_enable(s_rx);
      }
    }
    if (!e) {
      xQueueReset(reference);
      e = configure(rate);
      if (e)
        s_started = configure(s_rate) == ESP_OK;
      else {
        s_started = true;
        s_rate = rate;
        ESP_LOGI(TAG, "duplex clock %u Hz", (unsigned)rate);
      }
    }
    xSemaphoreGive(rx_gate);
    rx_pause = false;
  }
  xSemaphoreGive(tx_gate);
  return e;
}
esp_err_t audio_bus_read(int16_t *samples, size_t bytes, size_t *got,
                         uint32_t *hz) {
  while (rx_pause)
    vTaskDelay(1);
  xSemaphoreTake(rx_gate, portMAX_DELAY);
  *hz = s_rate;
  *got = 0;
  esp_err_t e = s_started ? i2s_channel_read(s_rx, samples, bytes, got, 60)
                          : ESP_ERR_INVALID_STATE;
  xSemaphoreGive(rx_gate);
  return e;
}
// Reserve TX under the player lock; release the player lock before waiting
// for DMA. Clock changes take TX first; completion never needs the player lock.
void audio_bus_begin_write(void) { xSemaphoreTake(tx_gate, portMAX_DELAY); }
uint32_t audio_bus_sample_rate(void) { return s_rate ? s_rate : 16000; }
esp_err_t audio_bus_finish_write(const void *data, size_t bytes,
                                 size_t *written, uint32_t timeout_ms) {
  esp_err_t e = s_started
                    ? i2s_channel_write(s_tx, data, bytes, written, timeout_ms)
                    : ESP_ERR_INVALID_STATE;
  xSemaphoreGive(tx_gate);
  return e;
}

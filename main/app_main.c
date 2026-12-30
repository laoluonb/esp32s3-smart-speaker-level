#include "board_keys.h"
#include "board_qma6100p.h"
#include "board_xl9555.h"
#include "dmr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "stream_player.h"
#include "ui_player.h"
#include "voice_sr.h"
#include "web_portal.h"
#include "wifi_manager.h"
void app_main(void) {
  ESP_ERROR_CHECK(board_i2c_init());
  ESP_ERROR_CHECK(board_xl9555_init());
  ESP_ERROR_CHECK(stream_player_init());
  ESP_ERROR_CHECK(wifi_manager_init());
  if (qma_init() != ESP_OK)
    ESP_LOGW("speaker", "level unavailable");
  ESP_ERROR_CHECK(ui_player_start());
  ESP_ERROR_CHECK(board_keys_start());
  ESP_ERROR_CHECK(dmr_start());
  if (web_portal_start() != ESP_OK)
    ESP_LOGW("speaker", "web portal unavailable");
  esp_err_t sr = voice_sr_start();
  if (sr)
    ESP_LOGW("speaker", "offline voice disabled: %s; check model at 0x410000",
             esp_err_to_name(sr));
  ESP_LOGI(
      "speaker", "heap free internal=%u psram=%u",
      (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
      (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
  ESP_LOGI("speaker", "DMR :8080 started");
}

#include "wifi_manager.h"
#include "esp_check.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_sntp.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "freertos/timers.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "sdkconfig.h"
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define TAG "wifi"
#define NVS_NS "wifi_cfg"
#define MAX_SCAN_CACHE 20

enum {
  BIT_RETRY = (1u << 0),
  BIT_CONNECT = (1u << 1),
  BIT_FALLBACK_AP = (1u << 2),
  BIT_STOP_AP = (1u << 3),
  BIT_RESET = (1u << 4),
  BIT_SCAN = (1u << 5),
};

static esp_netif_t *sta_netif;
static esp_netif_t *ap_netif;
static SemaphoreHandle_t wifi_mux;
static SemaphoreHandle_t scan_mux;
static TaskHandle_t mgmt_task;
static TimerHandle_t retry_timer;
static TimerHandle_t ap_fallback_timer;
static TimerHandle_t ap_stop_timer;
static TimerHandle_t prescan_timer;

static atomic_bool connected;
static atomic_bool ap_active;
static atomic_bool configured;
static atomic_bool scanning;
static atomic_int last_reason;

static char cfg_ssid[33];
static char cfg_pass[65];

static wifi_scan_item_t *scan_cache;
static int scan_count;

static bool is_valid_default_ssid(const char *s) {
  return s && s[0] != '\0' && strcmp(s, "YOUR_WIFI_SSID") != 0;
}

static void apply_ap_config(void) {
  wifi_config_t ap = {0};
  strlcpy((char *)ap.ap.ssid, WIFI_AP_SSID, sizeof(ap.ap.ssid));
  ap.ap.ssid_len = (uint8_t)strlen(WIFI_AP_SSID);
  ap.ap.channel = 1;
  ap.ap.max_connection = 4;
  ap.ap.authmode = WIFI_AUTH_OPEN;
  ap.ap.ssid_hidden = 0;
  ap.ap.beacon_interval = 100;
  ap.ap.csa_count = 3;
  ap.ap.dtim_period = 1;
  ap.ap.pmf_cfg.required = false;
  esp_err_t err = esp_wifi_set_config(WIFI_IF_AP, &ap);
  if (err != ESP_OK)
    ESP_LOGE(TAG, "set AP config failed: %s", esp_err_to_name(err));
  else
    ESP_LOGI(TAG, "AP configured: SSID='%s' ch=%d open", WIFI_AP_SSID,
             ap.ap.channel);
}

static void apply_sta_config_locked(void) {
  wifi_config_t sta = {0};
  strlcpy((char *)sta.sta.ssid, cfg_ssid, sizeof(sta.sta.ssid));
  strlcpy((char *)sta.sta.password, cfg_pass, sizeof(sta.sta.password));
  sta.sta.threshold.authmode =
      cfg_pass[0] ? WIFI_AUTH_WPA_PSK : WIFI_AUTH_OPEN;
  sta.sta.pmf_cfg.capable = true;
  sta.sta.pmf_cfg.required = false;
  esp_wifi_set_config(WIFI_IF_STA, &sta);
}

static void notify_mgmt(uint32_t bit) {
  if (mgmt_task)
    xTaskNotify(mgmt_task, bit, eSetBits);
}

static void timer_cb(TimerHandle_t t) {
  uint32_t bit = (uint32_t)(uintptr_t)pvTimerGetTimerID(t);
  notify_mgmt(bit);
}

static int cmp_scan_item(const void *a, const void *b) {
  const wifi_scan_item_t *x = (const wifi_scan_item_t *)a;
  const wifi_scan_item_t *y = (const wifi_scan_item_t *)b;
  return (int)y->rssi - (int)x->rssi;
}

static void run_scan_job(void) {
  xSemaphoreTake(wifi_mux, portMAX_DELAY);
  atomic_store(&scanning, true);
  xTimerStop(retry_timer, 0);

  if (!atomic_load(&connected)) {
    esp_wifi_disconnect();
    vTaskDelay(pdMS_TO_TICKS(100));
  }

  // AP-friendly active scan: home_chan_dwell_time returns to SoftAP/STA home
  // channel between every scanned channel so phone connections stay rock-solid.
  wifi_scan_config_t sc = {
      .show_hidden = false,
      .scan_type = WIFI_SCAN_TYPE_ACTIVE,
      .scan_time.active.min = 35,
      .scan_time.active.max = 80,
      .home_chan_dwell_time = 60,
      .max_scan_ap_num = 24,
  };
  esp_err_t err = esp_wifi_scan_start(&sc, true);
  wifi_scan_item_t *tmp = heap_caps_calloc(
      MAX_SCAN_CACHE, sizeof(*tmp), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  int count = 0;

  if (err == ESP_OK && tmp) {
    uint16_t ap_num = 0;
    esp_wifi_scan_get_ap_num(&ap_num);
    if (ap_num > 24)
      ap_num = 24;
    if (ap_num > 0) {
      wifi_ap_record_t *recs = heap_caps_malloc(
          ap_num * sizeof(wifi_ap_record_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
      if (recs) {
        if (esp_wifi_scan_get_ap_records(&ap_num, recs) == ESP_OK) {
          for (uint16_t i = 0; i < ap_num; i++) {
            const char *s = (const char *)recs[i].ssid;
            if (!s[0])
              continue;
            int dup = -1;
            for (int j = 0; j < count; j++) {
              if (strcmp(tmp[j].ssid, s) == 0) {
                dup = j;
                break;
              }
            }
            if (dup >= 0) {
              if (recs[i].rssi > tmp[dup].rssi) {
                tmp[dup].rssi = recs[i].rssi;
                tmp[dup].authmode = (uint8_t)recs[i].authmode;
                tmp[dup].channel = recs[i].primary;
              }
            } else if (count < MAX_SCAN_CACHE) {
              strlcpy(tmp[count].ssid, s, sizeof(tmp[count].ssid));
              tmp[count].rssi = recs[i].rssi;
              tmp[count].authmode = (uint8_t)recs[i].authmode;
              tmp[count].channel = recs[i].primary;
              count++;
            }
          }
          if (count > 1)
            qsort(tmp, count, sizeof(wifi_scan_item_t), cmp_scan_item);
        }
        free(recs);
      }
    }
    xSemaphoreTake(scan_mux, portMAX_DELAY);
    if (scan_cache) {
      memcpy(scan_cache, tmp, (size_t)count * sizeof(*tmp));
      scan_count = count;
    }
    xSemaphoreGive(scan_mux);
    ESP_LOGI(TAG, "scan done: found %d networks", count);
  } else {
    ESP_LOGW(TAG, "scan failed: %s", esp_err_to_name(err));
  }
  free(tmp);

  atomic_store(&scanning, false);
  if (atomic_load(&configured) && !atomic_load(&connected))
    xTimerChangePeriod(retry_timer, pdMS_TO_TICKS(6000), 0);
  xSemaphoreGive(wifi_mux);
}

static void wifi_mgmt_loop(void *arg) {
  (void)arg;
  for (;;) {
    uint32_t bits = 0;
    xTaskNotifyWait(0, UINT32_MAX, &bits, portMAX_DELAY);

    if (bits & BIT_RESET) {
      xTimerStop(retry_timer, 0);
      xTimerStop(ap_fallback_timer, 0);
      xTimerStop(ap_stop_timer, 0);
      xSemaphoreTake(wifi_mux, portMAX_DELAY);
      atomic_store(&connected, false);
      atomic_store(&configured, false);
      atomic_store(&last_reason, 0);
      cfg_ssid[0] = '\0';
      cfg_pass[0] = '\0';
      esp_wifi_disconnect();
      esp_wifi_set_mode(WIFI_MODE_APSTA);
      apply_ap_config();
      atomic_store(&ap_active, true);
      xSemaphoreGive(wifi_mux);
      ESP_LOGI(TAG, "Wi-Fi config reset; AP '%s' active @ 192.168.4.1",
               WIFI_AP_SSID);
      xTimerReset(prescan_timer, 0);
      continue;
    }

    if (bits & BIT_CONNECT) {
      xTimerStop(retry_timer, 0);
      xTimerStop(ap_stop_timer, 0);
      xSemaphoreTake(wifi_mux, portMAX_DELAY);
      atomic_store(&connected, false);
      atomic_store(&last_reason, 0);
      esp_wifi_disconnect();
      vTaskDelay(pdMS_TO_TICKS(100));
      apply_sta_config_locked();
      esp_err_t e = esp_wifi_connect();
      bool ap_on = atomic_load(&ap_active);
      xSemaphoreGive(wifi_mux);
      if (e != ESP_OK)
        ESP_LOGW(TAG, "connect trigger failed: %s", esp_err_to_name(e));
      if (!ap_on)
        xTimerReset(ap_fallback_timer, 0);
      ESP_LOGI(TAG, "connecting to SSID '%s'...", cfg_ssid);
    }

    if (bits & BIT_FALLBACK_AP) {
      if (!atomic_load(&connected) && !atomic_load(&ap_active)) {
        xSemaphoreTake(wifi_mux, portMAX_DELAY);
        if (!atomic_load(&connected) && !atomic_load(&ap_active)) {
          esp_wifi_set_mode(WIFI_MODE_APSTA);
          apply_ap_config();
          atomic_store(&ap_active, true);
          ESP_LOGW(TAG,
                   "STA connect timeout; enabled setup AP '%s' @ 192.168.4.1",
                   WIFI_AP_SSID);
        }
        xSemaphoreGive(wifi_mux);
        xTimerReset(prescan_timer, 0);
      }
    }

    if (bits & BIT_STOP_AP) {
      if (atomic_load(&connected) && atomic_load(&ap_active) &&
          !atomic_load(&scanning)) {
        xSemaphoreTake(wifi_mux, portMAX_DELAY);
        if (atomic_load(&connected) && atomic_load(&ap_active)) {
          esp_wifi_set_mode(WIFI_MODE_STA);
          atomic_store(&ap_active, false);
          ESP_LOGI(TAG, "STA online; setup AP '%s' closed to save RAM",
                   WIFI_AP_SSID);
        }
        xSemaphoreGive(wifi_mux);
      }
    }

    if (bits & BIT_SCAN) {
      run_scan_job();
    }

    if (bits & BIT_RETRY) {
      if (atomic_load(&configured) && !atomic_load(&connected) &&
          !atomic_load(&scanning)) {
        xSemaphoreTake(wifi_mux, portMAX_DELAY);
        if (atomic_load(&configured) && !atomic_load(&connected) &&
            !atomic_load(&scanning)) {
          if (esp_wifi_connect() != ESP_OK)
            xTimerReset(retry_timer, 0);
        }
        xSemaphoreGive(wifi_mux);
      }
    }
  }
}

static void event(void *arg, esp_event_base_t base, int32_t id, void *data) {
  (void)arg;
  if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
    if (atomic_load(&configured))
      esp_wifi_connect();
  } else if (base == WIFI_EVENT && id == WIFI_EVENT_AP_START) {
    ESP_LOGI(TAG, "SoftAP '%s' started on 192.168.4.1", WIFI_AP_SSID);
    // Pre-scan once 1.5s after SoftAP starts so nearby Wi-Fi list is instant!
    xTimerReset(prescan_timer, 0);
  } else if (base == WIFI_EVENT && id == WIFI_EVENT_AP_STACONNECTED) {
    wifi_event_ap_staconnected_t *ev = (wifi_event_ap_staconnected_t *)data;
    ESP_LOGI(TAG, "AP client joined: " MACSTR " (aid=%d)", MAC2STR(ev->mac),
             ev->aid);
  } else if (base == WIFI_EVENT && id == WIFI_EVENT_AP_STADISCONNECTED) {
    wifi_event_ap_stadisconnected_t *ev =
        (wifi_event_ap_stadisconnected_t *)data;
    ESP_LOGI(TAG, "AP client left: " MACSTR " (aid=%d)", MAC2STR(ev->mac),
             ev->aid);
  } else if (base == IP_EVENT && id == IP_EVENT_AP_STAIPASSIGNED) {
    ip_event_ap_staipassigned_t *ev = (ip_event_ap_staipassigned_t *)data;
    ESP_LOGI(TAG, "AP DHCP assigned IP: " IPSTR, IP2STR(&ev->ip));
  } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
    wifi_event_sta_disconnected_t *ev = (wifi_event_sta_disconnected_t *)data;
    atomic_store(&connected, false);
    atomic_store(&last_reason, ev ? (int)ev->reason : -1);
    if (atomic_load(&configured) && !atomic_load(&scanning)) {
      int delay_ms = atomic_load(&ap_active) ? 8000 : 2000;
      ESP_LOGW(TAG, "disconnect reason=%d, retry in %d ms",
               ev ? ev->reason : -1, delay_ms);
      xTimerChangePeriod(retry_timer, pdMS_TO_TICKS(delay_ms), 0);
      if (!atomic_load(&ap_active) && !xTimerIsTimerActive(ap_fallback_timer))
        xTimerReset(ap_fallback_timer, 0);
    }
  } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
    atomic_store(&connected, true);
    atomic_store(&last_reason, 0);
    xTimerStop(retry_timer, 0);
    xTimerStop(ap_fallback_timer, 0);
    ip_event_got_ip_t *e = (ip_event_got_ip_t *)data;
    ESP_LOGI(TAG, "IPv4: " IPSTR, IP2STR(&e->ip_info.ip));
    if (atomic_load(&ap_active))
      xTimerReset(ap_stop_timer, 0);
    if (!esp_sntp_enabled()) {
      setenv("TZ", "CST-8", 1);
      tzset();
      esp_sntp_setoperatingmode(ESP_SNTP_OPMODE_POLL);
      esp_sntp_setservername(0, "ntp.aliyun.com");
      esp_sntp_setservername(1, "ntp.tencent.com");
      esp_sntp_setservername(2, "cn.pool.ntp.org");
      esp_sntp_init();
      ESP_LOGI(TAG, "SNTP time sync started (CST-8)");
    }
  }
}

static bool load_saved_creds(void) {
  nvs_handle_t h;
  uint8_t cleared = 0;
  if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
    size_t slen = sizeof(cfg_ssid);
    size_t plen = sizeof(cfg_pass);
    esp_err_t es = nvs_get_str(h, "ssid", cfg_ssid, &slen);
    if (nvs_get_str(h, "pass", cfg_pass, &plen) != ESP_OK)
      cfg_pass[0] = '\0';
    nvs_get_u8(h, "cleared", &cleared);
    nvs_close(h);
    if (es == ESP_OK && cfg_ssid[0] != '\0') {
      ESP_LOGI(TAG, "loaded NVS Wi-Fi SSID '%s'", cfg_ssid);
      return true;
    }
  }
  cfg_ssid[0] = '\0';
  cfg_pass[0] = '\0';
  if (!cleared && is_valid_default_ssid(CONFIG_SPEAKER_SSID)) {
    strlcpy(cfg_ssid, CONFIG_SPEAKER_SSID, sizeof(cfg_ssid));
    strlcpy(cfg_pass, CONFIG_SPEAKER_PASSWORD, sizeof(cfg_pass));
    ESP_LOGI(TAG, "using compiled default Wi-Fi SSID '%s'", cfg_ssid);
    return true;
  }
  ESP_LOGI(TAG, "no Wi-Fi credentials configured; starting AP setup mode");
  return false;
}

esp_err_t wifi_manager_init(void) {
  wifi_mux = xSemaphoreCreateMutex();
  scan_mux = xSemaphoreCreateMutex();
  scan_cache = heap_caps_calloc(MAX_SCAN_CACHE, sizeof(*scan_cache),
                                MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  retry_timer = xTimerCreate("sta_re", pdMS_TO_TICKS(2000), pdFALSE,
                             (void *)(uintptr_t)BIT_RETRY, timer_cb);
  ap_fallback_timer = xTimerCreate("ap_fb", pdMS_TO_TICKS(15000), pdFALSE,
                                   (void *)(uintptr_t)BIT_FALLBACK_AP,
                                   timer_cb);
  ap_stop_timer = xTimerCreate("ap_off", pdMS_TO_TICKS(10000), pdFALSE,
                               (void *)(uintptr_t)BIT_STOP_AP, timer_cb);
  prescan_timer = xTimerCreate("ap_scn", pdMS_TO_TICKS(1500), pdFALSE,
                               (void *)(uintptr_t)BIT_SCAN, timer_cb);
  if (!wifi_mux || !scan_mux || !scan_cache || !retry_timer ||
      !ap_fallback_timer || !ap_stop_timer || !prescan_timer)
    return ESP_ERR_NO_MEM;
  if (xTaskCreatePinnedToCore(wifi_mgmt_loop, "wifi_mgmt", 3584, NULL, 4,
                              &mgmt_task, 0) != pdPASS)
    return ESP_ERR_NO_MEM;

  esp_err_t e = nvs_flash_init();
  if (e == ESP_ERR_NVS_NO_FREE_PAGES || e == ESP_ERR_NVS_NEW_VERSION_FOUND) {
    ESP_RETURN_ON_ERROR(nvs_flash_erase(), TAG, "erase nvs");
    ESP_RETURN_ON_ERROR(nvs_flash_init(), TAG, "init nvs");
  } else if (e != ESP_OK) {
    return e;
  }

  ESP_RETURN_ON_ERROR(esp_netif_init(), TAG, "netif");
  ESP_RETURN_ON_ERROR(esp_event_loop_create_default(), TAG, "event loop");
  sta_netif = esp_netif_create_default_wifi_sta();
  ap_netif = esp_netif_create_default_wifi_ap();

  wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
  ESP_RETURN_ON_ERROR(esp_wifi_init(&init), TAG, "init");
  ESP_RETURN_ON_ERROR(
      esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, event, NULL),
      TAG, "handler");
  ESP_RETURN_ON_ERROR(
      esp_event_handler_register(IP_EVENT, ESP_EVENT_ANY_ID, event, NULL), TAG,
      "ip handler");

  bool has_creds = load_saved_creds();
  atomic_store(&configured, has_creds);
  if (has_creds) {
    atomic_store(&ap_active, false);
    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_STA), TAG, "mode sta");
    apply_sta_config_locked();
    xTimerStart(ap_fallback_timer, 0);
  } else {
    atomic_store(&ap_active, true);
    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_APSTA), TAG, "mode apsta");
    apply_ap_config();
  }
  ESP_RETURN_ON_ERROR(esp_wifi_set_ps(WIFI_PS_NONE), TAG, "power save");
  return esp_wifi_start();
}

bool wifi_manager_connected(void) { return atomic_load(&connected); }
bool wifi_manager_ap_active(void) { return atomic_load(&ap_active); }
bool wifi_manager_configured(void) { return atomic_load(&configured); }
int wifi_manager_last_reason(void) { return atomic_load(&last_reason); }

esp_netif_ip_info_t wifi_manager_ip(void) {
  esp_netif_ip_info_t i = {0};
  if (atomic_load(&connected) && sta_netif)
    esp_netif_get_ip_info(sta_netif, &i);
  return i;
}

esp_netif_ip_info_t wifi_manager_ap_ip(void) {
  esp_netif_ip_info_t i = {0};
  if (atomic_load(&ap_active) && ap_netif)
    esp_netif_get_ip_info(ap_netif, &i);
  return i;
}

void wifi_manager_get_ssid(char *buf, size_t len) {
  if (!buf || !len)
    return;
  xSemaphoreTake(wifi_mux, portMAX_DELAY);
  strlcpy(buf, cfg_ssid, len);
  xSemaphoreGive(wifi_mux);
}

int wifi_manager_rssi(void) {
  wifi_ap_record_t ap;
  if (atomic_load(&connected) && esp_wifi_sta_get_ap_info(&ap) == ESP_OK)
    return ap.rssi;
  return 0;
}

esp_err_t wifi_manager_scan_start(void) {
  if (atomic_load(&scanning))
    return ESP_OK;
  atomic_store(&scanning, true);
  notify_mgmt(BIT_SCAN);
  return ESP_OK;
}

bool wifi_manager_scan_running(void) { return atomic_load(&scanning); }

int wifi_manager_scan_get(wifi_scan_item_t *out, int max_items) {
  if (!out || max_items <= 0 || !scan_cache)
    return 0;
  xSemaphoreTake(scan_mux, portMAX_DELAY);
  int n = scan_count < max_items ? scan_count : max_items;
  if (n > 0)
    memcpy(out, scan_cache, (size_t)n * sizeof(*out));
  xSemaphoreGive(scan_mux);
  return n;
}

esp_err_t wifi_manager_connect_and_save(const char *ssid,
                                        const char *password) {
  if (!ssid || ssid[0] == '\0' || strlen(ssid) > 32)
    return ESP_ERR_INVALID_ARG;
  if (!password)
    password = "";
  if (strlen(password) > 64)
    return ESP_ERR_INVALID_ARG;

  nvs_handle_t h;
  ESP_RETURN_ON_ERROR(nvs_open(NVS_NS, NVS_READWRITE, &h), TAG, "nvs open");
  esp_err_t e1 = nvs_set_str(h, "ssid", ssid);
  esp_err_t e2 = nvs_set_str(h, "pass", password);
  esp_err_t e3 = nvs_set_u8(h, "cleared", 0);
  esp_err_t e4 = nvs_commit(h);
  nvs_close(h);
  if (e1 || e2 || e3 || e4)
    return ESP_FAIL;

  xSemaphoreTake(wifi_mux, portMAX_DELAY);
  strlcpy(cfg_ssid, ssid, sizeof(cfg_ssid));
  strlcpy(cfg_pass, password, sizeof(cfg_pass));
  atomic_store(&configured, true);
  xSemaphoreGive(wifi_mux);

  notify_mgmt(BIT_CONNECT);
  return ESP_OK;
}

esp_err_t wifi_manager_reset_config(void) {
  nvs_handle_t h;
  if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
    nvs_set_str(h, "ssid", "");
    nvs_set_str(h, "pass", "");
    nvs_set_u8(h, "cleared", 1);
    nvs_commit(h);
    nvs_close(h);
  }
  notify_mgmt(BIT_RESET);
  return ESP_OK;
}

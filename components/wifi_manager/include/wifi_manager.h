#pragma once
#include "esp_err.h"
#include "esp_netif.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define WIFI_AP_SSID "ESP32-S3-Setup"

typedef struct {
  char ssid[33];
  int8_t rssi;
  uint8_t authmode;
  uint8_t channel;
} wifi_scan_item_t;

esp_err_t wifi_manager_init(void);
bool wifi_manager_connected(void);
bool wifi_manager_ap_active(void);
bool wifi_manager_configured(void);
esp_netif_ip_info_t wifi_manager_ip(void);
esp_netif_ip_info_t wifi_manager_ap_ip(void);
void wifi_manager_get_ssid(char *buf, size_t len);
int wifi_manager_rssi(void);
int wifi_manager_last_reason(void);

// Trigger an asynchronous, AP-friendly 2.4 GHz Wi-Fi scan in wifi_mgmt task.
esp_err_t wifi_manager_scan_start(void);
bool wifi_manager_scan_running(void);
// Copy cached scan results (deduplicated & sorted by RSSI descending).
int wifi_manager_scan_get(wifi_scan_item_t *out, int max_items);

// Persist SSID + password in NVS and immediately attempt STA connection.
esp_err_t wifi_manager_connect_and_save(const char *ssid, const char *password);

// Clear saved Wi-Fi credentials from NVS and enter AP setup mode.
esp_err_t wifi_manager_reset_config(void);

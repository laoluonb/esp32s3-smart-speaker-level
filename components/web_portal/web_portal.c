#include "web_portal.h"
#include "board_qma6100p.h"
#include "cJSON.h"
#include "esp_check.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "stream_player.h"
#include "ui_player.h"
#include "wifi_manager.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

#define TAG "web_portal"

extern const uint8_t index_html_start[] asm("_binary_index_html_start");
extern const uint8_t index_html_end[] asm("_binary_index_html_end");

static esp_err_t send_json(httpd_req_t *req, cJSON *root) {
  char *s = cJSON_PrintUnformatted(root);
  cJSON_Delete(root);
  if (!s)
    return httpd_resp_send_500(req);
  httpd_resp_set_type(req, "application/json; charset=utf-8");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  esp_err_t e = httpd_resp_sendstr(req, s);
  free(s);
  return e;
}

static char *read_body(httpd_req_t *req, size_t max_len) {
  if (req->content_len <= 0 || (size_t)req->content_len > max_len)
    return NULL;
  char *buf = malloc((size_t)req->content_len + 1);
  if (!buf)
    return NULL;
  size_t got = 0;
  while (got < (size_t)req->content_len) {
    int n = httpd_req_recv(req, buf + got, (size_t)req->content_len - got);
    if (n <= 0) {
      if (n == HTTPD_SOCK_ERR_TIMEOUT)
        continue;
      free(buf);
      return NULL;
    }
    got += (size_t)n;
  }
  buf[got] = '\0';
  return buf;
}

static esp_err_t handle_index(httpd_req_t *req) {
  httpd_resp_set_type(req, "text/html; charset=utf-8");
  httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
  size_t len = (size_t)(index_html_end - index_html_start);
  if (len > 0 && index_html_start[len - 1] == '\0')
    len--;
  return httpd_resp_send(req, (const char *)index_html_start, (ssize_t)len);
}

static esp_err_t handle_status(httpd_req_t *req) {
  static const char *state_names[] = {"待机",   "缓冲中", "播放中",
                                      "已暂停", "已停止", "播放出错"};
  cJSON *root = cJSON_CreateObject();
  if (!root)
    return httpd_resp_send_500(req);

  // Wi-Fi status
  cJSON *wf = cJSON_AddObjectToObject(root, "wifi");
  bool conn = wifi_manager_connected();
  bool ap_on = wifi_manager_ap_active();
  char ssid[33] = {0}, sta_ip[20] = {0}, ap_ip[20] = {0};
  wifi_manager_get_ssid(ssid, sizeof(ssid));
  esp_netif_ip_info_t ip = wifi_manager_ip();
  if (ip.ip.addr)
    snprintf(sta_ip, sizeof(sta_ip), IPSTR, IP2STR(&ip.ip));
  esp_netif_ip_info_t aip = wifi_manager_ap_ip();
  if (aip.ip.addr)
    snprintf(ap_ip, sizeof(ap_ip), IPSTR, IP2STR(&aip.ip));
  cJSON_AddBoolToObject(wf, "connected", conn);
  cJSON_AddBoolToObject(wf, "ap_active", ap_on);
  cJSON_AddBoolToObject(wf, "configured", wifi_manager_configured());
  cJSON_AddStringToObject(wf, "ssid", ssid);
  cJSON_AddStringToObject(wf, "sta_ip", sta_ip);
  cJSON_AddStringToObject(wf, "ap_ip", ap_ip[0] ? ap_ip : "192.168.4.1");
  cJSON_AddStringToObject(wf, "ap_ssid", WIFI_AP_SSID);
  cJSON_AddNumberToObject(wf, "rssi", wifi_manager_rssi());
  cJSON_AddNumberToObject(wf, "reason", wifi_manager_last_reason());

  // UI status
  cJSON *ui = cJSON_AddObjectToObject(root, "ui");
  cJSON_AddNumberToObject(ui, "page", (int)ui_page());
  cJSON_AddBoolToObject(ui, "backlight", ui_is_lit());
  cJSON_AddBoolToObject(ui, "help_open", ui_help_is_open());

  // Player status
  player_info_t *p = calloc(1, sizeof(*p));
  if (p) {
    stream_player_snapshot(p);
    cJSON *pl = cJSON_AddObjectToObject(root, "player");
    int st = (p->state >= 0 && p->state <= PLAYER_ERROR) ? (int)p->state : 0;
    cJSON_AddNumberToObject(pl, "state", st);
    cJSON_AddStringToObject(pl, "state_name", state_names[st]);
    cJSON_AddStringToObject(pl, "title", p->title);
    cJSON_AddStringToObject(pl, "artist", p->artist);
    cJSON_AddStringToObject(pl, "album", p->album);
    cJSON_AddStringToObject(pl, "protocol", p->protocol);
    cJSON_AddNumberToObject(pl, "volume", p->volume);
    cJSON_AddBoolToObject(pl, "mute", p->mute);
    cJSON_AddNumberToObject(pl, "position_ms", p->position_ms);
    cJSON_AddNumberToObject(pl, "duration_ms", p->duration_ms);
    cJSON_AddNumberToObject(pl, "rate", p->rate);
    free(p);
  }

  // Spirit level status
  cJSON *lv = cJSON_AddObjectToObject(root, "level");
  float x = 0.f, y = 0.f;
  bool is_lvl = false;
  bool valid = ui_level_display_angles(&x, &y, &is_lvl);
  if (!valid) {
    level_t s = {0};
    if (qma_last(&s)) {
      x = s.roll;
      y = s.pitch;
      float tol = qma_tolerance();
      is_lvl = (fabsf(x) <= tol && fabsf(y) <= tol);
      valid = true;
    }
  }
  cJSON_AddBoolToObject(lv, "valid", valid);
  cJSON_AddNumberToObject(lv, "x", roundf(x * 10.f) / 10.f);
  cJSON_AddNumberToObject(lv, "y", roundf(y * 10.f) / 10.f);
  cJSON_AddBoolToObject(lv, "is_level", is_lvl);
  cJSON_AddNumberToObject(lv, "tol", roundf(qma_tolerance() * 10.f) / 10.f);

  return send_json(req, root);
}

static esp_err_t handle_wifi_scan(httpd_req_t *req) {
  wifi_scan_item_t *list = calloc(20, sizeof(*list));
  if (!list)
    return httpd_resp_send_500(req);
  int n = wifi_manager_scan(list, 20);

  cJSON *root = cJSON_CreateObject();
  cJSON_AddBoolToObject(root, "ok", n >= 0);
  cJSON *arr = cJSON_AddArrayToObject(root, "networks");
  for (int i = 0; i < n; i++) {
    cJSON *it = cJSON_CreateObject();
    cJSON_AddStringToObject(it, "ssid", list[i].ssid);
    cJSON_AddNumberToObject(it, "rssi", list[i].rssi);
    cJSON_AddNumberToObject(it, "auth", list[i].authmode);
    cJSON_AddBoolToObject(it, "open", list[i].authmode == 0);
    cJSON_AddNumberToObject(it, "ch", list[i].channel);
    cJSON_AddItemToArray(arr, it);
  }
  free(list);
  return send_json(req, root);
}

static esp_err_t handle_wifi_connect(httpd_req_t *req) {
  char *body = read_body(req, 512);
  cJSON *root = cJSON_CreateObject();
  if (!body) {
    cJSON_AddBoolToObject(root, "ok", false);
    cJSON_AddStringToObject(root, "msg", "请求内容为空或过长");
    return send_json(req, root);
  }
  cJSON *j = cJSON_Parse(body);
  free(body);
  if (!j) {
    cJSON_AddBoolToObject(root, "ok", false);
    cJSON_AddStringToObject(root, "msg", "JSON 格式错误");
    return send_json(req, root);
  }
  const cJSON *j_ssid = cJSON_GetObjectItem(j, "ssid");
  const cJSON *j_pass = cJSON_GetObjectItem(j, "password");
  const char *ssid = cJSON_IsString(j_ssid) ? j_ssid->valuestring : "";
  const char *pass = cJSON_IsString(j_pass) ? j_pass->valuestring : "";

  esp_err_t err = wifi_manager_connect_and_save(ssid, pass);
  cJSON_Delete(j);
  if (err == ESP_OK) {
    ui_toast("正在连接新WiFi");
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddStringToObject(root, "msg", "已保存并开始连接 Wi-Fi...");
  } else {
    cJSON_AddBoolToObject(root, "ok", false);
    cJSON_AddStringToObject(root, "msg", "Wi-Fi 名称不能为空且不超过 32 字符");
  }
  return send_json(req, root);
}

static esp_err_t handle_wifi_reset(httpd_req_t *req) {
  wifi_manager_reset_config();
  ui_toast("已进入配网模式");
  cJSON *root = cJSON_CreateObject();
  cJSON_AddBoolToObject(root, "ok", true);
  cJSON_AddStringToObject(root, "msg", "已清除 Wi-Fi 配置并开启配网热点 ESP32-S3-Setup");
  return send_json(req, root);
}

static esp_err_t handle_control(httpd_req_t *req) {
  char *body = read_body(req, 512);
  cJSON *root = cJSON_CreateObject();
  if (!body) {
    cJSON_AddBoolToObject(root, "ok", false);
    cJSON_AddStringToObject(root, "msg", "无效请求");
    return send_json(req, root);
  }
  cJSON *j = cJSON_Parse(body);
  free(body);
  if (!j) {
    cJSON_AddBoolToObject(root, "ok", false);
    cJSON_AddStringToObject(root, "msg", "JSON 解析失败");
    return send_json(req, root);
  }

  const cJSON *jc = cJSON_GetObjectItem(j, "cmd");
  const cJSON *jv = cJSON_GetObjectItem(j, "val");
  const char *cmd = cJSON_IsString(jc) ? jc->valuestring : "";
  int val = cJSON_IsNumber(jv) ? jv->valueint : 0;
  bool ok = true;

  if (!strcmp(cmd, "play")) {
    stream_player_play();
  } else if (!strcmp(cmd, "pause")) {
    stream_player_pause();
  } else if (!strcmp(cmd, "toggle_play")) {
    player_info_t *p = calloc(1, sizeof(*p));
    if (p) {
      stream_player_snapshot(p);
      if (p->state == PLAYER_PLAYING || p->state == PLAYER_BUFFERING)
        stream_player_pause();
      else
        stream_player_play();
      free(p);
    }
  } else if (!strcmp(cmd, "stop")) {
    stream_player_stop();
  } else if (!strcmp(cmd, "next")) {
    stream_player_next();
  } else if (!strcmp(cmd, "prev")) {
    stream_player_prev();
  } else if (!strcmp(cmd, "seek_rel")) {
    if (stream_player_seek_rel(val) == ESP_OK)
      ui_toast(val >= 0 ? "快进 +15秒" : "快退 -15秒");
  } else if (!strcmp(cmd, "volume")) {
    if (val < 0)
      val = 0;
    if (val > 100)
      val = 100;
    if (val > 0)
      stream_player_mute(false);
    stream_player_volume((uint8_t)val);
    ui_show_vol_osd();
  } else if (!strcmp(cmd, "mute")) {
    player_info_t *p = calloc(1, sizeof(*p));
    if (p) {
      stream_player_snapshot(p);
      bool next_m = (cJSON_IsNumber(jv)) ? (val != 0) : !p->mute;
      stream_player_mute(next_m);
      ui_show_vol_osd();
      free(p);
    }
  } else if (!strcmp(cmd, "page")) {
    if (val >= UI_HOME && val <= UI_LEVEL) {
      ui_help_close();
      ui_open((ui_page_t)val);
    } else {
      ok = false;
    }
  } else if (!strcmp(cmd, "backlight")) {
    if (cJSON_IsNumber(jv))
      ui_light(val != 0);
    else
      ui_toggle();
  } else if (!strcmp(cmd, "help")) {
    ui_help_toggle();
  } else if (!strcmp(cmd, "calibrate")) {
    ui_calibrate(val != 0);
    ui_toast(val ? "已清除校准" : "水平已校零");
  } else if (!strcmp(cmd, "lock")) {
    ui_level_lock_toggle();
  } else if (!strcmp(cmd, "next_skin")) {
    ui_level_next_skin();
  } else if (!strcmp(cmd, "cycle_tol")) {
    ui_level_cycle_tolerance();
  } else if (!strcmp(cmd, "speak_angle")) {
    float x = 0.f, y = 0.f;
    bool lvl = false;
    if (!ui_level_display_angles(&x, &y, &lvl)) {
      level_t s = {0};
      if (qma_last(&s)) {
        x = s.roll;
        y = s.pitch;
        float tol = qma_tolerance();
        lvl = (fabsf(x) <= tol && fabsf(y) <= tol);
      }
    }
    stream_player_speak_angle(x, y, lvl);
  } else {
    ok = false;
  }

  cJSON_Delete(j);
  cJSON_AddBoolToObject(root, "ok", ok);
  return send_json(req, root);
}

// Redirect captive portal checks (Android / iOS / Windows) to http://192.168.4.1/
static esp_err_t handle_not_found(httpd_req_t *req, httpd_err_code_t err) {
  (void)err;
  if (wifi_manager_ap_active()) {
    httpd_resp_set_status(req, "302 Temporary Redirect");
    httpd_resp_set_hdr(req, "Location", "http://192.168.4.1/");
    return httpd_resp_send(req, NULL, 0);
  }
  httpd_resp_set_status(req, "404 Not Found");
  return httpd_resp_sendstr(req, "Not Found");
}

// Minimal Captive Portal DNS server (UDP:53) replying 192.168.4.1 while SoftAP is active
static void captive_dns_task(void *arg) {
  (void)arg;
  uint8_t buf[256];
  for (;;) {
    if (!wifi_manager_ap_active()) {
      vTaskDelay(pdMS_TO_TICKS(1000));
      continue;
    }
    int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (fd < 0) {
      vTaskDelay(pdMS_TO_TICKS(1000));
      continue;
    }
    int reuse = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    struct timeval tv = {.tv_sec = 1, .tv_usec = 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_port = htons(53),
        .sin_addr.s_addr = INADDR_ANY,
    };
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
      close(fd);
      vTaskDelay(pdMS_TO_TICKS(1000));
      continue;
    }
    while (wifi_manager_ap_active()) {
      struct sockaddr_in from;
      socklen_t flen = sizeof(from);
      int n = recvfrom(fd, buf, sizeof(buf) - 16, 0, (struct sockaddr *)&from,
                       &flen);
      if (n < 12)
        continue;
      // Only answer standard queries (QR == 0)
      if (buf[2] & 0x80)
        continue;
      esp_netif_ip_info_t ap_ip = wifi_manager_ap_ip();
      uint32_t ip_addr = ap_ip.ip.addr ? ap_ip.ip.addr : inet_addr("192.168.4.1");

      // Build minimal DNS A-record response pointing to 192.168.4.1
      buf[2] = 0x81; // Response, recursion desired
      buf[3] = 0x80; // Recursion available, no error
      buf[6] = 0x00;
      buf[7] = 0x01; // 1 Answer
      buf[8] = 0x00;
      buf[9] = 0x00;
      buf[10] = 0x00;
      buf[11] = 0x00;
      uint8_t *ans = buf + n;
      ans[0] = 0xC0;
      ans[1] = 0x0C; // Name pointer to question at offset 12
      ans[2] = 0x00;
      ans[3] = 0x01; // Type A
      ans[4] = 0x00;
      ans[5] = 0x01; // Class IN
      ans[6] = 0x00;
      ans[7] = 0x00;
      ans[8] = 0x00;
      ans[9] = 0x1E; // TTL 30s
      ans[10] = 0x00;
      ans[11] = 0x04; // RDLENGTH 4
      memcpy(ans + 12, &ip_addr, 4);
      sendto(fd, buf, n + 16, 0, (struct sockaddr *)&from, flen);
    }
    close(fd);
  }
}

esp_err_t web_portal_start(void) {
  httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
  cfg.core_id = 0;
  cfg.task_priority = 4;
  cfg.stack_size = 6144;
  cfg.server_port = 80;
  cfg.ctrl_port = 32769; // Distinct from DLNA DMR's default 32768
  cfg.max_open_sockets = 4;
  cfg.max_uri_handlers = 10;
  cfg.lru_purge_enable = true;

  httpd_handle_t srv = NULL;
  ESP_RETURN_ON_ERROR(httpd_start(&srv, &cfg), TAG, "start httpd");

  const httpd_uri_t routes[] = {
      {.uri = "/", .method = HTTP_GET, .handler = handle_index},
      {.uri = "/api/status", .method = HTTP_GET, .handler = handle_status},
      {.uri = "/api/wifi/scan",
       .method = HTTP_GET,
       .handler = handle_wifi_scan},
      {.uri = "/api/wifi/connect",
       .method = HTTP_POST,
       .handler = handle_wifi_connect},
      {.uri = "/api/wifi/reset",
       .method = HTTP_POST,
       .handler = handle_wifi_reset},
      {.uri = "/api/control", .method = HTTP_POST, .handler = handle_control},
  };
  for (size_t i = 0; i < sizeof(routes) / sizeof(routes[0]); i++) {
    ESP_RETURN_ON_ERROR(httpd_register_uri_handler(srv, &routes[i]), TAG,
                        "register route");
  }
  httpd_register_err_handler(srv, HTTPD_404_NOT_FOUND, handle_not_found);

  xTaskCreatePinnedToCore(captive_dns_task, "cap_dns", 2560, NULL, 3, NULL, 0);
  ESP_LOGI(TAG, "Web Portal started on :80 (AP setup http://192.168.4.1/)");
  return ESP_OK;
}

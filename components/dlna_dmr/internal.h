#pragma once
#include "esp_http_server.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "stream_player.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define URN "urn:schemas-upnp-org:service:"
#define DMR "urn:schemas-upnp-org:device:MediaRenderer:1"
#define PROTO                                                                  \
  "http-get:*:audio/aac:*,http-get:*:audio/mp4:*,http-get:*:audio/"            \
  "x-m4a:*,http-get:*:audio/mpeg:*,http-get:*:audio/mp3:*,http-get:*:audio/"   \
  "wav:*,http-get:*:audio/x-wav:*,http-get:*:audio/L16:*,http-get:*:audio/"    \
  "flac:*,http-get:*:audio/x-flac:*"
extern char uuid[48];
const char *transport(player_info_t *p);
void ssdp(void *);
void events(void *);
esp_err_t subscribe(httpd_req_t *r);
char *escape(const char *s);
int field(const char *xml, const char *name, char *out, size_t cap);
uint32_t parse_clock(const char *s);
void metadata(char *xml, player_info_t *info);

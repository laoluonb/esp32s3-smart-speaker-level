#pragma once
#include "board_i2c.h"
#define XL_SPK_EN 0x0004u
#define XL_SLCD_RST 0x0400u
#define XL_SLCD_PWR 0x0800u
#define XL_KEYS 0xf000u
esp_err_t board_xl9555_init(void);
esp_err_t xl_output(uint16_t mask, bool high);
esp_err_t xl_keys(uint8_t *pressed);

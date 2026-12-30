#pragma once
#include "board_i2c.h"
#define BOARD_AUDIO_I2C_HZ 400000
#define BOARD_AUDIO_ES8388_ADDR 0x10
#define board_audio_i2c_bus board_i2c_bus
esp_err_t board_audio_speaker_enable(bool enable);

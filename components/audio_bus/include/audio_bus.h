#pragma once
#include "driver/i2s_std.h"
#include "esp_err.h"
#include <stddef.h>
#include <stdint.h>

#define AUDIO_BUS_I2S_PORT I2S_NUM_0
#define AUDIO_BUS_MCLK_GPIO 3
#define AUDIO_BUS_BCLK_GPIO 46
#define AUDIO_BUS_WS_GPIO 9
#define AUDIO_BUS_DOUT_GPIO 10
#define AUDIO_BUS_DIN_GPIO 14
#define AUDIO_BUS_DEFAULT_RATE 16000
#define AUDIO_BUS_BITS 16

esp_err_t audio_bus_read(int16_t *, size_t, size_t *, uint32_t *);
esp_err_t audio_bus_init(uint32_t sample_rate);
esp_err_t audio_bus_set_sample_rate(uint32_t sample_rate);
uint32_t audio_bus_sample_rate(void);
void audio_bus_begin_write(void);
esp_err_t audio_bus_finish_write(const void *data, size_t bytes,
                                 size_t *written, uint32_t timeout_ms);

void audio_bus_reference(bool enabled);
void audio_bus_read_reference(int16_t *stereo512);

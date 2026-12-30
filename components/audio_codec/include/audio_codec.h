#pragma once
#include "esp_err.h"
#include <stdbool.h>
#include <stdint.h>
esp_err_t audio_codec_init(bool playback, bool capture);
esp_err_t audio_codec_set_output_volume(uint8_t percent);
esp_err_t audio_codec_set_mic_gain(uint8_t gain_index);
esp_err_t audio_codec_set_playback(bool enable);
esp_err_t audio_codec_set_capture(bool enable);
esp_err_t audio_codec_deinit(void);

esp_err_t audio_codec_mute(bool muted);

void audio_codec_duck(bool on);

#include "audio_codec.h"
#include "board_audio.h"
#include "esp_check.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"
#include <math.h>

static const char *TAG = "audio_codec";
static i2c_master_dev_handle_t s_dev;
static bool s_playback, s_capture, ducked;
void audio_codec_duck(bool on) { ducked = on; }

/* ES8388 register map. Address is 7-bit 0x10; old vendor code writes 0x20. */
#define R_CONTROL1 0x00
#define R_CONTROL2 0x01
#define R_CHIPPOWER 0x02
#define R_ADCPOWER 0x03
#define R_DACPOWER 0x04
#define R_MASTERMODE 0x08
#define R_ADCCONTROL1 0x09
#define R_ADCCONTROL2 0x0A
#define R_ADCCONTROL4 0x0C
#define R_ADCCONTROL5 0x0D
#define R_ADCVOL_L 0x10
#define R_ADCVOL_R 0x11
#define R_DACCONTROL1 0x17
#define R_DACCONTROL2 0x18
#define R_DACCONTROL3 0x19
// Soft-ramp mute/unmute (bits 7:5 = 001 -> 0.5 dB / 4 LRCK: 48 ms @ 16 kHz, 17 ms @ 44.1 kHz).
#define DAC_RAMP_MUTED 0x24
#define R_DACVOL_L 0x1A
#define R_DACVOL_R 0x1B
#define R_DACCONTROL7 0x1D
#define R_DACMIX_L 0x27
#define R_DACMIX_R 0x2A
#define R_LOUT1VOL 0x2E
#define R_ROUT1VOL 0x2F
#define R_LOUT2VOL 0x30
#define R_ROUT2VOL 0x31
#define R_DACCONTROL16 0x26
#define R_DACCONTROL17 0x27
#define R_DACCONTROL20 0x2A
#define R_DACCONTROL21 0x2B
#define R_DACCONTROL23 0x2D

static esp_err_t reg_write(uint8_t reg, uint8_t val) {
  uint8_t p[2] = {reg, val};
  return i2c_master_transmit(s_dev, p, sizeof(p), 100);
}

static esp_err_t reg_read(uint8_t reg, uint8_t *val) {
  return i2c_master_transmit_receive(s_dev, &reg, 1, val, 1, 100);
}

static esp_err_t codec_register_device(void) {
  i2c_device_config_t cfg = {
      .dev_addr_length = I2C_ADDR_BIT_LEN_7,
      .device_address = BOARD_AUDIO_ES8388_ADDR,
      .scl_speed_hz = BOARD_AUDIO_I2C_HZ,
  };
  return i2c_master_bus_add_device(board_audio_i2c_bus(), &cfg, &s_dev);
}

esp_err_t audio_codec_init(bool playback, bool capture) {
  if (s_dev)
    return ESP_ERR_INVALID_STATE;
  if (!board_audio_i2c_bus())
    return ESP_ERR_INVALID_STATE;
  ESP_RETURN_ON_ERROR(codec_register_device(), TAG, "add ES8388");
  esp_err_t ret =
      i2c_master_probe(board_audio_i2c_bus(), BOARD_AUDIO_ES8388_ADDR, 100);
  if (ret != ESP_OK)
    goto fail;
  uint8_t chip = 0;
  (void)reg_read(0x00, &chip);
  /* Match the DNESP32S3 30_music sequence: reset, clear reset, wait. */
  ESP_GOTO_ON_ERROR(reg_write(0x00, 0x80), fail, TAG, "reset");
  ESP_GOTO_ON_ERROR(reg_write(0x00, 0x00), fail, TAG, "reset clear");
  vTaskDelay(pdMS_TO_TICKS(100));
  ESP_GOTO_ON_ERROR(reg_write(R_CONTROL2, 0x58), fail, TAG, "control2 pre");
  ESP_GOTO_ON_ERROR(reg_write(R_CONTROL2, 0x50), fail, TAG, "control2");
  ESP_GOTO_ON_ERROR(reg_write(R_CHIPPOWER, 0xF3), fail, TAG, "chip power pre");
  ESP_GOTO_ON_ERROR(reg_write(R_CHIPPOWER, 0xF0), fail, TAG, "chip power");
  ESP_GOTO_ON_ERROR(reg_write(R_CONTROL1, 0x06), fail, TAG, "control1");
  ESP_GOTO_ON_ERROR(reg_write(R_MASTERMODE, 0x00), fail, TAG, "slave mode");
  ESP_GOTO_ON_ERROR(reg_write(R_DACCONTROL1, 0x18), fail, TAG, "DAC format");
  ESP_GOTO_ON_ERROR(reg_write(R_DACCONTROL2, 0x02), fail, TAG, "DAC ratio");
  /* DAC digital volume: 0x00 = 0 dB, do not leave reset defaults implicit. */
  ESP_GOTO_ON_ERROR(reg_write(R_DACVOL_L, 0x00), fail, TAG,
                    "DAC digital volume L");
  ESP_GOTO_ON_ERROR(reg_write(R_DACVOL_R, 0x00), fail, TAG,
                    "DAC digital volume R");
  /* Normal stereo output: disable zero-output and 3D processing. */
  ESP_GOTO_ON_ERROR(reg_write(R_DACCONTROL7, 0x00), fail, TAG,
                    "DAC normal output");
  /* DNESP32S3 official mixer values. 0x90 leaves the board output route
   * incomplete. */
  ESP_GOTO_ON_ERROR(reg_write(R_DACCONTROL17, 0xB8), fail, TAG, "DAC mixer L");
  ESP_GOTO_ON_ERROR(reg_write(R_DACCONTROL20, 0xB8), fail, TAG, "DAC mixer R");
  ESP_GOTO_ON_ERROR(reg_write(R_DACCONTROL21, 0x80), fail, TAG, "DAC LRCK");
  ESP_GOTO_ON_ERROR(reg_write(R_DACCONTROL23, 0x00), fail, TAG,
                    "DAC output resistance");
  ESP_GOTO_ON_ERROR(reg_write(R_DACCONTROL3, DAC_RAMP_MUTED), fail, TAG,
                    "DAC mute");
  ESP_GOTO_ON_ERROR(audio_codec_set_playback(playback), fail, TAG, "playback");
  ESP_GOTO_ON_ERROR(audio_codec_set_capture(capture), fail, TAG, "capture");
  /* Same bit construction as official es8388_adda_cfg(dacen, adcen). */
  uint8_t adda_power = (uint8_t)((!playback) | ((!capture) << 1) |
                                 ((!playback) << 2) | ((!capture) << 3));
  ESP_GOTO_ON_ERROR(reg_write(R_CHIPPOWER, adda_power), fail, TAG,
                    "ADDA power");
  ESP_GOTO_ON_ERROR(audio_codec_set_output_volume(0), fail, TAG, "volume");
  ESP_GOTO_ON_ERROR(audio_codec_set_mic_gain(CONFIG_SPEAKER_MIC_GAIN), fail,
                    TAG, "mic gain");

  s_playback = playback;
  s_capture = capture;
  ESP_LOGI(TAG, "ES8388 ready at 7-bit I2C address 0x%02X",
           BOARD_AUDIO_ES8388_ADDR);
  return ESP_OK;
fail:
  audio_codec_deinit();
  return ret;
}

esp_err_t audio_codec_set_playback(bool enable) {
  if (!s_dev)
    return ESP_ERR_INVALID_STATE;
  /* DACPOWER bits 1..5: keep DAC/LOUT/ROUT powered for board outputs. */
  esp_err_t err = reg_write(R_DACPOWER, enable ? 0x3C : 0xC0);
  if (err == ESP_OK) {
    s_playback = enable;
    if (!enable)
      (void)reg_write(R_DACCONTROL3, DAC_RAMP_MUTED);
  }
  return err;
}

esp_err_t audio_codec_set_capture(bool enable) {
  if (!s_dev)
    return ESP_ERR_INVALID_STATE;
  if (!enable) {
    s_capture = false;
    return reg_write(R_ADCPOWER, 0xFF);
  }
  /* Board MIC_P/MIC_N are ES8388 LIN1/RIN1 differential inputs. */
  ESP_RETURN_ON_ERROR(reg_write(R_ADCCONTROL1, 0x88), TAG, "ADC gain");
  ESP_RETURN_ON_ERROR(reg_write(R_ADCCONTROL2, 0xF0), TAG,
                      "differential ADC input");
  ESP_RETURN_ON_ERROR(reg_write(0x0B, 0x02), TAG, "LIN1/RIN1 pair");
  ESP_RETURN_ON_ERROR(reg_write(R_ADCCONTROL4, 0x0C), TAG, "ADC format");
  ESP_RETURN_ON_ERROR(reg_write(R_ADCCONTROL5, 0x02), TAG, "ADC ratio");
  ESP_RETURN_ON_ERROR(reg_write(R_ADCVOL_L, 0x00), TAG, "ADC volume L");
  ESP_RETURN_ON_ERROR(reg_write(R_ADCVOL_R, 0x00), TAG, "ADC volume R");
  s_capture = true;
  return reg_write(R_ADCPOWER, 0x00);
}

esp_err_t audio_codec_set_output_volume(uint8_t percent) {
  if (!s_dev)
    return ESP_ERR_INVALID_STATE;
  if (percent > 100)
    percent = 100;
  // Half-dB units. Logarithmic taper, with the configured analog ceiling.
  static int previous = -1;
  if (!percent) {
    return audio_codec_mute(true);
  }
  const int top = CONFIG_SPEAKER_MAX_GAIN;
  // Half-dB units: 1% = -30 dB (-60), 100% = top (0x1e -> 0 dB, pop-free on MD8002A).
  // 50% ~= -8.5 dB, 75% ~= -3 dB, 100% = 0 dB (zero analog overdrive clipping).
  const int top_half = 3 * (top - 30);
  int half = percent ? lroundf((60 + top_half) *
                               log1pf(3.f * (percent - 1) / 99.f) / logf(4.f)) -
                           60
                     : -90;
  int analog = 30 + (half > 0 ? (half + 2) / 3 : half / 3);
  if (analog > top)
    analog = top;
  if (analog < 0)
    analog = 0;
  int digital = 3 * (analog - 30) - half + (ducked ? 36 : 0);
  if (digital < 0)
    digital = 0;
  if (digital > 192)
    digital = 192;
  // Apply attenuation first, avoiding even a transient gain overshoot.
  if (analog > previous) {
    ESP_RETURN_ON_ERROR(reg_write(R_DACVOL_L, digital), TAG, "digital L");
    ESP_RETURN_ON_ERROR(reg_write(R_DACVOL_R, digital), TAG, "digital R");
  }
  if (analog != previous) {
    int pa = analog - CONFIG_SPEAKER_PA_TRIM;
    if (pa < 0)
      pa = 0;
    ESP_RETURN_ON_ERROR(reg_write(R_LOUT1VOL, analog), TAG, "phones L");
    ESP_RETURN_ON_ERROR(reg_write(R_ROUT1VOL, analog), TAG, "phones R");
    ESP_RETURN_ON_ERROR(reg_write(R_LOUT2VOL, pa), TAG, "speaker L");
    ESP_RETURN_ON_ERROR(reg_write(R_ROUT2VOL, pa), TAG, "speaker R");
    ESP_LOGI(TAG, "vol %u%% -> LOUT1=0x%02X LOUT2=0x%02X DACVOL=%d",
             (unsigned)percent, (unsigned)analog, (unsigned)pa, digital);
  }
  if (analog <= previous) {
    ESP_RETURN_ON_ERROR(reg_write(R_DACVOL_L, digital), TAG, "digital L");
    ESP_RETURN_ON_ERROR(reg_write(R_DACVOL_R, digital), TAG, "digital R");
  }
  previous = analog;
  // Only the player may release explicit mute or power up the PA.
  return ESP_OK;
}

esp_err_t audio_codec_set_mic_gain(uint8_t gain_index) {
  if (!s_dev)
    return ESP_ERR_INVALID_STATE;
  if (gain_index > 8)
    gain_index = 8;
  return reg_write(R_ADCCONTROL1, (uint8_t)((gain_index << 4) | gain_index));
}

esp_err_t audio_codec_deinit(void) {
  if (s_dev) {
    (void)reg_write(R_DACCONTROL3, DAC_RAMP_MUTED);
    (void)reg_write(R_DACPOWER, 0xFF);
    (void)reg_write(R_ADCPOWER, 0xFF);
    i2c_master_bus_rm_device(s_dev);
    s_dev = NULL;
  }
  s_playback = s_capture = false;
  return ESP_OK;
}

esp_err_t audio_codec_mute(bool muted) {
  if (!s_dev)
    return ESP_ERR_INVALID_STATE;
  // We own every bit in DACCONTROL3. Keep the configured ramp and avoid
  // an extra read transaction on the shared bus at every transition.
  uint8_t value = muted ? DAC_RAMP_MUTED : (DAC_RAMP_MUTED & ~4u);
  esp_err_t e = reg_write(R_DACCONTROL3, value);
  if (e != ESP_OK) {
    vTaskDelay(pdMS_TO_TICKS(2));
    e = reg_write(R_DACCONTROL3, value);
  }
  return e;
}

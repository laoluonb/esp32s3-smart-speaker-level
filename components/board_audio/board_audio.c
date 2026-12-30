#include "board_audio.h"
#include "board_xl9555.h"
esp_err_t board_audio_speaker_enable(bool enable) {
  return xl_output(XL_SPK_EN, !enable);
}

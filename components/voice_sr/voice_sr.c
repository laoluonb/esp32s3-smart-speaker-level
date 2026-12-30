#include "voice_sr.h"
#include "audio_bus.h"
#include "board_qma6100p.h"
#include "driver/gpio.h"
#include "esp_afe_sr_models.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_mn_models.h"
#include "esp_mn_speech_commands.h"
#include "esp_partition.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "model_path.h"
#include "sdkconfig.h"
#include "stream_player.h"
#include "ui_player.h"
#include "voice_port.h"
#include <math.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#define TAG "voice"
#define VOICE_LED_GPIO GPIO_NUM_1
static atomic_bool feed_paused;

static void voice_led_set(bool on) {
  // ATK-DNESP32S3 D1 red LED is active-low on GPIO1.
  gpio_set_level(VOICE_LED_GPIO, on ? 0 : 1);
}

// Single electret capsule. Remove DC and apply smooth far-field AGC with a
// noise-floor clamp so quiet room hiss is not pumped while 1-3 m speech reaches
// comfortable levels for WakeNet and MultiNet.
static void mic_condition(int16_t *pcm, int n) {
  static float prev, x1, env = 1200.f, gain = 1.f;
  float peak = 0.f;
  for (int i = 0; i < n; i++) {
    float x = (float)pcm[i];
    float y = x - prev + 0.973f * x1;
    prev = x;
    x1 = y;
    float a = fabsf(y);
    if (a > peak)
      peak = a;
    pcm[i] = (int16_t)fmaxf(-32768.f, fminf(32767.f, y));
  }
  env = fmaxf(peak, fmaxf(500.f, env * 0.95f));
  float g = fminf((float)CONFIG_SPEAKER_MIC_BOOST, 14000.f / env);
  if (g < 1.f)
    g = 1.f;
  if (g < gain)
    gain = g;
  for (int i = 0; i < n; i++) {
    gain += (g - gain) * 0.003f;
    float v = (float)pcm[i] * gain;
    if (v > 32767.f)
      v = 32767.f;
    else if (v < -32768.f)
      v = -32768.f;
    pcm[i] = (int16_t)v;
  }
}

static const esp_afe_sr_iface_t *afe;
static esp_afe_sr_data_t *front;
static const esp_mn_iface_t *mn;
static model_iface_data_t *net;
static int feed_n, cmd_n;
static int16_t *input, *command, *stereo, *mono;

static const struct {
  int id;
  const char *phrase;
} phrases[] = {
    {1, "bo fang yin yue"},
    {1, "kai shi bo fang"},
    {1, "bo fang"},
    {1, "ji xu bo fang"},
    {1, "ji xu"},
    {2, "zan ting bo fang"},
    {2, "zan ting yin yue"},
    {2, "zan ting"},
    {3, "ting zhi bo fang"},
    {3, "ting zhi"},
    {4, "xia yi shou"},
    {4, "huan yi shou"},
    {4, "qie ge"},
    {5, "shang yi shou"},
    {6, "zeng da yin liang"},
    {6, "sheng yin da yi dian"},
    {6, "da sheng yi dian"},
    {7, "jian xiao yin liang"},
    {7, "sheng yin xiao yi dian"},
    {7, "xiao sheng yi dian"},
    {8, "da kai jing yin"},
    {8, "jing yin"},
    {9, "qu xiao jing yin"},
    {10, "da kai shui ping yi"},
    {10, "shui ping yi"},
    {10, "jin ru shui ping yi"},
    {10, "kai shi ce liang"},
    {10, "ce liang"},
    {11, "da kai yin yue"},
    {12, "fan hui zhu ye"},
    {12, "hui zhu ye"},
    {13, "guan bi ping mu"},
    {13, "guan ping"},
    {14, "da kai ping mu"},
    {14, "liang ping"},
    {15, "gui ling xiao zhun"},
    {15, "shui ping xiao zhun"},
    {15, "yi jian xiao zhun"},
    {15, "xiao zhun"},
    {15, "gui ling"},
    {16, "bo bao jiao du"},
    {16, "du yi xia"},
    {16, "du jiao du"},
    {16, "xian zai ji du"},
    {17, "qie huan rong cha"},
    {17, "tiao zheng rong cha"},
    {17, "rong cha"},
    {18, "qie huan pi fu"},
    {18, "huan pi fu"},
    {18, "huan fu"},
    {19, "suo ding"},
    {19, "jie suo"},
    {20, "kuai jin"},
    {20, "kuai jin yi dian"},
    {20, "wang qian tiao"},
    {21, "kuai tui"},
    {21, "hou tui yi dian"},
    {21, "dao tui"},
    {22, "da kai bang zhu"},
    {22, "bang zhu"},
    {22, "an jian shuo ming"},
};

static const char *names[] = {
    "未听清",   "播放音乐", "暂停播放", "停止播放", "下一首",   "上一首",
    "增大音量", "减小音量", "静音",     "取消静音", "开始测量", "打开音乐",
    "返回主页", "关闭屏幕", "打开屏幕", "校准归零", "播报角度", "切换容差",
    "切换皮肤", "锁定读数", "快进15秒", "快退15秒", "功能帮助"};

static void execute_and_reply(int id) {
  player_info_t p;
  stream_player_snapshot(&p);
  switch (id) {
  case 1:
    if (ui_page() == UI_HOME)
      ui_open(UI_MUSIC);
    stream_player_duck(false);
    stream_player_play_prompt(PLAYER_PROMPT_PLAY);
    stream_player_play();
    break;
  case 2:
    stream_player_pause();
    stream_player_duck(false);
    stream_player_play_prompt(PLAYER_PROMPT_PAUSE);
    break;
  case 3:
    stream_player_stop();
    stream_player_duck(false);
    stream_player_play_prompt(PLAYER_PROMPT_STOP);
    break;
  case 4:
    stream_player_next();
    stream_player_duck(false);
    stream_player_play_prompt(PLAYER_PROMPT_NEXT);
    break;
  case 5:
    stream_player_prev();
    stream_player_duck(false);
    stream_player_play_prompt(PLAYER_PROMPT_PREV);
    break;
  case 6:
    stream_player_volume(p.volume >= 90 ? 100 : p.volume + 10);
    stream_player_duck(false);
    stream_player_play_prompt(PLAYER_PROMPT_VOL_UP);
    break;
  case 7:
    stream_player_volume(p.volume < 10 ? 0 : p.volume - 10);
    stream_player_duck(false);
    stream_player_play_prompt(PLAYER_PROMPT_VOL_DOWN);
    break;
  case 8:
    stream_player_duck(false);
    stream_player_play_prompt(PLAYER_PROMPT_MUTE);
    stream_player_mute(true);
    break;
  case 9:
    stream_player_mute(false);
    stream_player_duck(false);
    stream_player_play_prompt(PLAYER_PROMPT_UNMUTE);
    break;
  case 10:
    ui_open(UI_LEVEL);
    stream_player_duck(false);
    stream_player_play_prompt(PLAYER_PROMPT_LEVEL);
    break;
  case 11:
    ui_open(UI_MUSIC);
    stream_player_duck(false);
    stream_player_play_prompt(PLAYER_PROMPT_MUSIC);
    break;
  case 12:
    ui_open(UI_HOME);
    stream_player_duck(false);
    stream_player_play_prompt(PLAYER_PROMPT_HOME);
    break;
  case 13:
    ui_light(false);
    stream_player_duck(false);
    stream_player_play_prompt(PLAYER_PROMPT_SCREEN_OFF);
    break;
  case 14:
    ui_light(true);
    stream_player_duck(false);
    stream_player_play_prompt(PLAYER_PROMPT_SCREEN_ON);
    break;
  case 15:
    ui_open(UI_LEVEL);
    ui_calibrate(false);
    stream_player_duck(false);
    stream_player_play_prompt(PLAYER_PROMPT_CAL);
    break;
  case 16: {
    float xr = 0.f, yp = 0.f;
    bool lv = false;
    stream_player_duck(false);
    if (ui_level_display_angles(&xr, &yp, &lv)) {
      ESP_LOGI(TAG, "speak angle X=%.1f Y=%.1f level=%d", xr, yp, lv);
      stream_player_speak_angle(xr, yp, lv);
    } else {
      stream_player_play_prompt(PLAYER_PROMPT_TIMEOUT);
    }
    break;
  }
  case 17: {
    int idx = qma_cycle_tolerance();
    ui_level_notify_tol(qma_tolerance());
    stream_player_duck(false);
    stream_player_play_prompt(idx == 0   ? PLAYER_PROMPT_TOL_05
                              : idx == 1 ? PLAYER_PROMPT_TOL_10
                                         : PLAYER_PROMPT_TOL_20);
    break;
  }
  case 18:
    ui_open(UI_LEVEL);
    ui_level_next_skin();
    stream_player_duck(false);
    stream_player_play_prompt(PLAYER_PROMPT_SKIN);
    break;
  case 19:
    ui_open(UI_LEVEL);
    ui_level_lock_toggle();
    stream_player_duck(false);
    stream_player_play_prompt(PLAYER_PROMPT_LOCK);
    break;
  case 20:
    stream_player_seek_rel(+15000);
    stream_player_duck(false);
    stream_player_play_prompt(PLAYER_PROMPT_FF);
    break;
  case 21:
    stream_player_seek_rel(-15000);
    stream_player_duck(false);
    stream_player_play_prompt(PLAYER_PROMPT_RW);
    break;
  case 22:
    ui_help_toggle();
    stream_player_duck(false);
    stream_player_play_prompt(PLAYER_PROMPT_HELP);
    break;
  default:
    stream_player_duck(false);
    stream_player_play_prompt(PLAYER_PROMPT_TIMEOUT);
    break;
  }
}

static void feed_task(void *arg) {
  converter_t converter = {0}, ref_converter = {0};
  int16_t *ref = mono + 1024, *ref16 = ref + 1024;
  int fill = 0, peak_l = 0, peak_r = 0;
  unsigned elapsed = 0, logs = 0;
  for (;;) {
    uint32_t hz;
    size_t bytes;
    esp_err_t e = audio_bus_read(stereo, 512 * 4, &bytes, &hz);
    if (!bytes) {
      if (e)
        vTaskDelay(pdMS_TO_TICKS(20));
      continue;
    }
    if (converter.rate != hz) {
      fill = 0;
      elapsed = logs = peak_l = peak_r = 0;
    }
    size_t frames = bytes / 4;
    for (size_t i = 0; i < frames; i++) {
      int al = abs(stereo[2 * i]);
      int ar = abs(stereo[2 * i + 1]);
      if (al > peak_l)
        peak_l = al;
      if (ar > peak_r)
        peak_r = ar;
    }
    size_t count = voice_convert(&converter, hz, stereo, frames, mono);
    audio_bus_read_reference(ref);
    voice_convert(&ref_converter, hz, ref, frames, ref16);
    if (atomic_load(&feed_paused)) {
      fill = 0;
      continue;
    }
    for (size_t i = 0; i < count; i++) {
      input[fill] = mono[i];
      input[2 * feed_n + fill++] = ref16[i];
      if (fill == feed_n) {
        mic_condition(input, feed_n);
        for (int j = feed_n - 1; j >= 0; --j) {
          input[2 * j + 1] = input[2 * feed_n + j];
          input[2 * j] = input[j];
        }
        afe->feed(front, input);
        fill = 0;
      }
    }
    elapsed += count;
    if (elapsed >= 16000) {
      if (logs < 3 || logs % 60 == 0 || (peak_l > 1500 && logs % 5 == 0))
        ESP_LOGI(TAG, "RX %u->16k L=%d R=%d stack=%u heap=%u psram=%u",
                 (unsigned)hz, peak_l, peak_r,
                 (unsigned)uxTaskGetStackHighWaterMark(NULL),
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL |
                                                   MALLOC_CAP_8BIT),
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
      logs++;
      elapsed = peak_l = peak_r = 0;
    }
  }
}

static void detect_task(void *arg) {
  int64_t deadline = 0;
  int filled = 0, blocks = 0, cmd_peak = 0;
  uint32_t voiced = 0;
  for (;;) {
    afe_fetch_result_t *r = afe->fetch_with_delay(front, pdMS_TO_TICKS(100));
    bool good = r && r->ret_value != ESP_FAIL;
    static int64_t report;
    static int frames, speech, top;
    if (good && r->data && r->data_size >= 2) {
      frames++;
      speech += r->vad_state == VAD_SPEECH;
      uint64_t energy = 0;
      int n = r->data_size / 2;
      for (int i = 0; i < n; i++) {
        int x = r->data[i];
        energy += (uint32_t)(x * x);
        if (abs(x) > top)
          top = abs(x);
      }
      if (!deadline)
        voiced = (voiced << 1) | (r->vad_state == VAD_SPEECH &&
                                  energy >= (uint64_t)n * 80 * 80);
    } else {
      voiced = 0;
    }
    if (esp_timer_get_time() - report >= 2000000) {
      if (deadline || !frames || report == 0)
        ESP_LOGI(TAG, "AFE frames=%d speech=%d peak=%d detect stack=%u", frames,
                 speech, top, (unsigned)uxTaskGetStackHighWaterMark(NULL));
      report = esp_timer_get_time();
      frames = speech = top = 0;
    }
    if (!deadline) {
      // F5: Auto announce "已水平" when tilting into configured tolerance band.
      // Temporarily disables WakeNet and drains echo so F3 false-wake stays 0.
      if (ui_level_consume_reached()) {
        atomic_store(&feed_paused, true);
        afe->disable_wakenet(front);
        stream_player_play_prompt(PLAYER_PROMPT_LEVEL_OK);
        atomic_store(&feed_paused, false);
        int64_t drain_until = esp_timer_get_time() + 60000;
        while (esp_timer_get_time() < drain_until)
          (void)afe->fetch_with_delay(front, pdMS_TO_TICKS(15));
        voiced = 0;
        afe->enable_wakenet(front);
        ESP_LOGI(TAG, "auto prompt: level reached");
        continue;
      }
      if (good && (r->wakeup_state == WAKENET_DETECTED ||
                   r->wakeup_state == WAKENET_CHANNEL_VERIFIED)) {
        int voiced_frames = __builtin_popcount(voiced);
        if (voiced_frames < 4) {
          ESP_LOGD(TAG, "short/quiet wake ignored: %d voiced frames",
                   voiced_frames);
          continue;
        }
        voiced = 0;
        atomic_store(&feed_paused, true);
        afe->disable_wakenet(front);
        voice_led_set(true);
        ui_voice(true, NULL);
        stream_player_duck(true);
        // Spoken Chinese wake response ("我在")
        stream_player_play_prompt(PLAYER_PROMPT_WAKE);
        atomic_store(&feed_paused, false);
        // Drain brief tail so speaker echo does not pollute MultiNet.
        int64_t drain_until = esp_timer_get_time() + 70000;
        while (esp_timer_get_time() < drain_until)
          (void)afe->fetch_with_delay(front, pdMS_TO_TICKS(15));
        mn->clean(net);
        filled = 0;
        blocks = cmd_peak = 0;
        deadline = esp_timer_get_time() + 6000000;
        ESP_LOGI(TAG, "wake, listening 6s, voiced=%d word=%d state=%d",
                 voiced_frames, r->wake_word_index, r->wakeup_state);
      }
      continue;
    }
    int id = 0;
    bool done = esp_timer_get_time() >= deadline;
    if (good && r->data)
      for (int i = 0; !done && i < r->data_size / 2; i++) {
        int sample = r->data[i];
        if (abs(sample) > cmd_peak)
          cmd_peak = abs(sample);
        command[filled++] = (int16_t)sample;
        if (filled < cmd_n)
          continue;
        filled = 0;
        blocks++;
        esp_mn_state_t state = mn->detect(net, command);
        if (state == ESP_MN_STATE_DETECTED) {
          esp_mn_results_t *result = mn->get_results(net);
          if (result && result->num > 0) {
            id = result->command_id[0];
            ESP_LOGI(TAG, "MN id=%d confidence=%.3f", id, result->prob[0]);
          }
          done = true;
        } else if (state == ESP_MN_STATE_TIMEOUT)
          done = true;
        // With music playing, queued AFE frames can keep fetch() ready for
        // the entire command window. Give the keys, display and IDLE1 a turn.
        if (!done && blocks % 4 == 0)
          vTaskDelay(pdMS_TO_TICKS(4));
      }
    if (done) {
      if (id < 0 || id > 22)
        id = 0;
      ESP_LOGI(TAG, "MN frames=%d peak=%d", blocks, cmd_peak);
      voice_led_set(false);
      ui_voice(false, names[id]);
      atomic_store(&feed_paused, true);
      execute_and_reply(id);
      atomic_store(&feed_paused, false);
      // Drain brief tail so speaker audio cannot self-trigger WakeNet.
      int64_t drain_until = esp_timer_get_time() + 70000;
      while (esp_timer_get_time() < drain_until)
        (void)afe->fetch_with_delay(front, pdMS_TO_TICKS(15));
      voiced = 0;
      deadline = 0;
      afe->enable_wakenet(front);
      ESP_LOGI(TAG, "command %d %s, stack=%u", id, names[id],
               (unsigned)uxTaskGetStackHighWaterMark(NULL));
    }
  }
}

// ESP-SR maps the entire partition and trusts lengths in its directory.
// Reject missing/erased and malformed directories before invoking the loader.
static bool model_present(void) {
  const esp_partition_t *p = esp_partition_find_first(
      ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "model");
  uint32_t count;
  if (!p || esp_partition_read(p, 0, &count, 4) || !count || count > 12)
    return false;
  size_t pos = 4;
  for (unsigned i = 0; i < count; i++) {
    struct {
      char name[32];
      uint32_t files;
    } model;
    if (esp_partition_read(p, pos, &model, sizeof model) || !model.files ||
        model.files > 64)
      return false;
    pos += sizeof model;
    for (unsigned j = 0; j < model.files; j++) {
      struct {
        char name[32];
        uint32_t off, len;
      } file;
      if (esp_partition_read(p, pos, &file, sizeof file) ||
          file.off >= p->size || file.len > p->size - file.off ||
          !memchr(file.name, 0, 32))
        return false;
      pos += sizeof file;
    }
  }
  return true;
}

esp_err_t voice_sr_start(void) {
  gpio_config_t led_cfg = {
      .pin_bit_mask = 1ULL << VOICE_LED_GPIO,
      .mode = GPIO_MODE_OUTPUT,
      .pull_up_en = GPIO_PULLUP_DISABLE,
      .pull_down_en = GPIO_PULLDOWN_DISABLE,
      .intr_type = GPIO_INTR_DISABLE,
  };
  (void)gpio_config(&led_cfg);
  voice_led_set(false);

  ESP_RETURN_ON_FALSE(model_present(), ESP_ERR_NOT_FOUND, TAG,
                      "missing model: run idf.py flash");
  srmodel_list_t *models = esp_srmodel_init("model");
  if (!models)
    return ESP_ERR_NOT_FOUND;
  char *wn = esp_srmodel_filter(models, "wn", NULL),
       *name = esp_srmodel_filter(models, ESP_MN_PREFIX, ESP_MN_CHINESE);
  if (!wn || !name)
    return ESP_ERR_NOT_FOUND;
  afe_config_t *cfg =
      afe_config_init("MR", models, AFE_TYPE_SR, AFE_MODE_LOW_COST);
  if (!cfg)
    return ESP_ERR_NO_MEM;
  cfg->aec_init = true;
  cfg->aec_mode = AEC_MODE_SR_LOW_COST;
  cfg->wakenet_init = true;
  cfg->wakenet_model_name = wn;
  cfg->wakenet_mode = DET_MODE_90;
  cfg->memory_alloc_mode = AFE_MEMORY_ALLOC_MORE_PSRAM;
  cfg->afe_perferred_core = 0;
  cfg->afe_perferred_priority = 7;
  afe = esp_afe_handle_from_config(cfg);
  front = afe ? afe->create_from_config(cfg) : NULL;
  afe_config_free(cfg);
  if (!front)
    return ESP_ERR_NO_MEM;
  if (afe->set_wakenet_threshold)
    afe->set_wakenet_threshold(front, 1, CONFIG_SPEAKER_WAKE_THRESHOLD / 100.f);
  mn = esp_mn_handle_from_name(name);
  net = mn ? mn->create(name, 6000) : NULL;
  if (!net)
    return ESP_ERR_NO_MEM;
  ESP_RETURN_ON_ERROR(esp_mn_commands_alloc(mn, net), TAG, "commands");
  ESP_RETURN_ON_ERROR(esp_mn_commands_clear(), TAG, "clear");
  for (size_t i = 0; i < sizeof phrases / sizeof *phrases; i++)
    ESP_RETURN_ON_ERROR(esp_mn_commands_add(phrases[i].id, phrases[i].phrase),
                        TAG, "%s", phrases[i].phrase);
  if (esp_mn_commands_update())
    return ESP_ERR_INVALID_ARG;
  if (mn->set_det_threshold)
    mn->set_det_threshold(net, CONFIG_SPEAKER_CMD_THRESHOLD / 100.f);
  feed_n = afe->get_feed_chunksize(front);
  cmd_n = mn->get_samp_chunksize(net);
  if (feed_n <= 0 || cmd_n <= 0 || afe->get_feed_channel_num(front) != 2)
    return ESP_ERR_INVALID_SIZE;
  stereo = heap_caps_calloc(4096 + 3 * feed_n + cmd_n, 2,
                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!stereo)
    return ESP_ERR_NO_MEM;
  mono = stereo + 1024;
  input = mono + 3072;
  command = input + 3 * feed_n;
  TaskHandle_t detect = NULL;
  if (xTaskCreatePinnedToCore(detect_task, "sr_detect", 8192, NULL, 6, &detect,
                              1) != pdPASS)
    return ESP_ERR_NO_MEM;
  if (xTaskCreatePinnedToCore(feed_task, "sr_feed", 5120, NULL, 8, NULL, 0) !=
      pdPASS) {
    vTaskDelete(detect);
    return ESP_ERR_NO_MEM;
  }
  ui_voice(false, NULL);
  ESP_LOGI(TAG, "ready MR/AEC %s + %s, %u phrases, cmd_thr=%.2f feed=%d cmd=%d",
           wn, name, (unsigned)(sizeof phrases / sizeof *phrases),
           CONFIG_SPEAKER_CMD_THRESHOLD / 100.f, feed_n, cmd_n);
  return ESP_OK;
}

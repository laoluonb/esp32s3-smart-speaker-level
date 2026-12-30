#include "board_keys.h"
#include "board_xl9555.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "stream_player.h"
#include "ui_player.h"

static void vol_adjust(const player_info_t *p, int delta) {
  int next = (int)p->volume + delta;
  if (next > 100)
    next = 100;
  if (next < 0)
    next = 0;
  if (delta > 0 && p->mute && next > 0)
    stream_player_mute(false);
  stream_player_volume((uint8_t)next);
  ui_show_vol_osd();
}

static void press(int k, bool held, int repeat_cnt) {
  static player_info_t p;
  stream_player_snapshot(&p);
  if (!held || repeat_cnt == 0)
    ESP_LOGI("keys", "K%d %s", k, held ? "hold" : "tap");

  // While Help modal is open, K1/K2 flip pages and any other tap closes it.
  if (ui_help_is_open()) {
    if (!held) {
      if (k == 1 || k == 2)
        ui_help_flip();
      else
        ui_help_close();
    }
    return;
  }

  ui_page_t page = ui_page();

  // BOOT (K4): Tap = enter / home; Hold = universal per-page Help card!
  if (k == 4) {
    if (held) {
      if (repeat_cnt == 0)
        ui_help_toggle();
    } else {
      if (page == UI_HOME)
        ui_enter();
      else
        ui_open(UI_HOME);
    }
    return;
  }

  // K3 hold toggles backlight on Home & Spirit Level (on Music, K3 hold = Rewind).
  if (k == 3 && held && page != UI_MUSIC) {
    if (repeat_cnt == 0)
      ui_toggle();
    return;
  }

  // Stepless volume step: 1% smooth sweep, gently accelerating to 2% after ~0.9s
  int vstep = (repeat_cnt >= 20) ? 2 : 1;

  // ---- HOME PAGE ----
  if (page == UI_HOME) {
    if (k == 0 && !held) {
      ui_enter();
    } else if (k == 1) {
      if (held)
        vol_adjust(&p, -vstep);
      else
        ui_select(false);
    } else if (k == 2) {
      if (held)
        vol_adjust(&p, +vstep);
      else
        ui_select(true);
    } else if (k == 3 && !held) {
      // Dedicated one-click Help button on Home screen
      ui_help_toggle();
    }
    return;
  }

  // ---- SPIRIT LEVEL PAGE ----
  if (page == UI_LEVEL) {
    if (k == 0) {
      if (!held || repeat_cnt == 0)
        ui_calibrate(held);
    } else if (k == 1) {
      if (held)
        vol_adjust(&p, -vstep);
      else
        ui_level_lock_toggle();
    } else if (k == 2) {
      if (held)
        vol_adjust(&p, +vstep);
      else
        ui_level_next_skin();
    } else if (k == 3 && !held) {
      ui_level_cycle_tolerance();
    }
    return;
  }

  // ---- MUSIC PLAYER PAGE ----
  if (k == 0) {
    if (held) {
      if (stream_player_seek_rel(+15000) == ESP_OK)
        ui_toast("快进 +15秒");
    } else if (p.state == PLAYER_PLAYING || p.state == PLAYER_BUFFERING) {
      stream_player_pause();
    } else {
      stream_player_play();
    }
  } else if (k == 1) {
    vol_adjust(&p, held ? +vstep : +1);
  } else if (k == 2) {
    vol_adjust(&p, held ? -vstep : -1);
  } else if (k == 3) {
    if (held) {
      if (stream_player_seek_rel(-15000) == ESP_OK)
        ui_toast("快退 -15秒");
    } else {
      stream_player_mute(!p.mute);
    }
  }
}

static void keys(void *arg) {
  uint8_t prev = 0, stable = 0;
  int64_t due[5] = {0}, pending[5] = {0}, edge[5] = {0};
  bool held[5] = {0}, second[5] = {0};
  int rep[5] = {0};
  ui_page_t last = ui_page();
  bool last_help = false;

  for (;;) {
    vTaskDelay(pdMS_TO_TICKS(20));
    uint8_t raw;
    if (xl_keys(&raw))
      continue;
    if (!gpio_get_level(GPIO_NUM_0))
      raw |= 0x08;
    ui_page_t page = ui_page();
    bool help_open = ui_help_is_open();
    if (page != last || help_open != last_help) {
      for (int i = 0; i < 5; i++) {
        pending[i] = 0;
        second[i] = false;
        held[i] = true;
        rep[i] = 0;
        due[i] = INT64_MAX;
      }
      last = page;
      last_help = help_open;
    }
    int64_t now = esp_timer_get_time() / 1000;
    for (int k = 0; k < 5; k++) {
      uint8_t bit = 0x80 >> k;
      bool gesture = !help_open && page == UI_MUSIC && (k == 0 || k == 3);
      if ((raw ^ prev) & bit)
        edge[k] = now;
      if (pending[k] && now > pending[k] &&
          (!(raw & bit) || edge[k] > pending[k])) {
        pending[k] = 0;
        press(k, false, 0);
      }
      if ((raw ^ prev) & bit)
        continue;
      if ((raw ^ stable) & bit) {
        stable ^= bit;
        if (raw & bit) {
          second[k] = gesture && pending[k] != 0;
          pending[k] = 0;
          held[k] = false;
          rep[k] = 0;
          int hold_ms = (k == 1 || k == 2) ? 320
                      : (k == 4)           ? 550
                      : (page == UI_MUSIC && (k == 0 || k == 3)) ? 500
                      : (k == 0)           ? 1000
                                           : 1200;
          due[k] = now + hold_ms;
        } else if (!held[k]) {
          if (!gesture) {
            press(k, false, 0);
          } else if (second[k]) {
            if (k == 0)
              stream_player_next();
            else
              stream_player_prev();
          } else {
            pending[k] = edge[k] + 280;
          }
        }
      }
      bool can_repeat = !help_open &&
                        ((k == 1 || k == 2) ||
                         (page == UI_MUSIC && (k == 0 || k == 3)));
      if ((stable & bit) && now >= due[k] && (!held[k] || can_repeat)) {
        press(k, true, rep[k]);
        held[k] = true;
        rep[k]++;
        int rep_ms = (k == 1 || k == 2) ? 45 : 650;
        due[k] = now + rep_ms;
      }
    }
    prev = raw;
  }
}

esp_err_t board_keys_start(void) {
  gpio_config_t cfg = {.pin_bit_mask = 1ULL << GPIO_NUM_0,
                       .mode = GPIO_MODE_INPUT,
                       .pull_up_en = GPIO_PULLUP_ENABLE,
                       .intr_type = GPIO_INTR_DISABLE};
  esp_err_t e = gpio_config(&cfg);
  if (e)
    return e;
  return xTaskCreatePinnedToCore(keys, "keys", 3072, NULL, 4, NULL, 1) == pdPASS
             ? ESP_OK
             : ESP_ERR_NO_MEM;
}

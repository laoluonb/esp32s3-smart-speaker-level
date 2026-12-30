#pragma once
#include <stddef.h>
#include <stdint.h>

#define VOICE_PROMPT_SAMPLE_RATE 16000

typedef enum {
  PROMPT_WAKE, // 我在
  PROMPT_PLAY, // 好的，开始播放
  PROMPT_PAUSE, // 已暂停
  PROMPT_STOP, // 已停止播放
  PROMPT_NEXT, // 好的，下一首
  PROMPT_PREV, // 好的，上一首
  PROMPT_VOL_UP, // 音量已调大
  PROMPT_VOL_DOWN, // 音量已调小
  PROMPT_MUTE, // 已静音
  PROMPT_UNMUTE, // 已取消静音
  PROMPT_LEVEL, // 好的，开始测量
  PROMPT_MUSIC, // 好的，打开音乐
  PROMPT_HOME, // 已返回主页
  PROMPT_CAL, // 校准完成，已归零
  PROMPT_SCREEN_ON, // 已打开屏幕
  PROMPT_SCREEN_OFF, // 已关闭屏幕
  PROMPT_TIMEOUT, // 没听清，请再说一次
  PROMPT_LEVEL_OK, // 已水平
  PROMPT_TOL_05, // 容差已设为零点五度
  PROMPT_TOL_10, // 容差已设为一度
  PROMPT_TOL_20, // 容差已设为两度
  PROMPT_SKIN, // 好的，已切换皮肤
  PROMPT_LOCK, // 已切换锁定
  PROMPT_FF, // 已快进十五秒
  PROMPT_RW, // 已快退十五秒
  PROMPT_HELP, // 已打开帮助
  PROMPT_AXIS_X, // X轴
  PROMPT_AXIS_Y, // Y轴
  PROMPT_MINUS, // 负
  PROMPT_DOT, // 点
  PROMPT_DEG, // 度
  PROMPT_D0, // 零
  PROMPT_D1, // 一
  PROMPT_D2, // 二
  PROMPT_D3, // 三
  PROMPT_D4, // 四
  PROMPT_D5, // 五
  PROMPT_D6, // 六
  PROMPT_D7, // 七
  PROMPT_D8, // 八
  PROMPT_D9, // 九
  PROMPT_D10, // 十
  PROMPT_COUNT
} voice_prompt_id_t;

typedef struct {
  const uint8_t *data;
  uint32_t sample_count;
} voice_prompt_clip_t;

const voice_prompt_clip_t *voice_prompt_get(voice_prompt_id_t id);

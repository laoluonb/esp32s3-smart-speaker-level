#pragma once
#include <stdbool.h>
#include <stdint.h>
void dsp_process(int16_t *pcm, unsigned frames, unsigned rate, unsigned session, bool speaker);
void dsp_fade_in(void);

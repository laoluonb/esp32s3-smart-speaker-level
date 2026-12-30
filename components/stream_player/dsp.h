#pragma once
#include <stdbool.h>
#include <stdint.h>
void dsp_process(int16_t *pcm, unsigned frames, unsigned rate, unsigned session,
                 bool speaker);
void dsp_fade_in(void);

int16_t dsp_dither(int32_t);
unsigned dsp_resample(int16_t *, unsigned, unsigned, unsigned, bool);

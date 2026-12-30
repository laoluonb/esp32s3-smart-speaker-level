#include "voice_port.h"
#include <math.h>
static void setup(converter_t *c, uint32_t rate) {
  *c = (converter_t){.rate = rate};
  if (rate <= 16000)
    return;
  // Sixth-order Butterworth at 5.2 kHz, before downsampling.
  float k = tanf(3.14159265f * 5200.f / rate);
  for (int j = 0; j < 3; j++) {
    float d = 2.f * cosf((2 * j + 1) * 3.14159265f / 12.f) * k;
    float inv = 1.f / (1.f + d + k * k);
    c->sections[j] = (lowpass_t){.b = k * k * inv,
                                 .a1 = 2.f * (k * k - 1.f) * inv,
                                 .a2 = (1.f - d + k * k) * inv};
  }
}
size_t voice_convert(converter_t *c, uint32_t rate, const int16_t *src,
                     size_t frames, int16_t *dst) {
  if (rate < 8000 || rate > 48000)
    return 0;
  if (rate != c->rate)
    setup(c, rate);
  size_t n = 0;
  for (size_t i = 0; i < frames; i++) {
    // ATK V1.4 MIC_P/MIC_N -> LIN1/RIN1. With ES8388 0x0A=0xF0, 0x0B=0x02,
    // Left ADC already outputs the hardware differential signal (LIN1 - RIN1),
    // and Right ADC carries the same polarity. Subtracting L - R canceled out
    // the mic signal; use Left ADC directly for full hardware differential SNR.
    int32_t mono = (int32_t)src[2 * i];
    if (rate == 16000) {
      dst[n++] = (int16_t)mono;
      continue;
    }
    float x = mono;
    if (rate > 16000)
      for (int j = 0; j < 3; j++) {
        lowpass_t *f = &c->sections[j];
        float y = f->b * x + f->z1;
        f->z1 = 2 * f->b * x - f->a1 * y + f->z2;
        f->z2 = f->b * x - f->a2 * y;
        x = y;
      }
    // Phase in units of 1/16000 input sample, carried across DMA boundaries.
    c->phase += 16000;
    while (c->phase >= rate) {
      c->phase -= rate;
      float y = x + (c->prev - x) * (c->phase * (1.f / 16000.f));
      dst[n++] = (int16_t)fminf(32767.f, fmaxf(-32768.f, y));
    }
    c->prev = x;
  }
  return n;
}

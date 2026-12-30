#include <string.h>
#include "dsp.h"
#include <math.h>
#include <stdatomic.h>

static atomic_bool s_fade_req;
void dsp_fade_in(void) { atomic_store(&s_fade_req, true); }

// Decoder task owns the filter.
// 2nd-order Butterworth 260 Hz HPF + zero-THD envelope-following peak limiter
// tuned for the ATK-DNESP32S3 1W 8-ohm micro-speaker + MD8002A (5V BTL):
//  - 260 Hz HPF removes sub-resonance excursion & mechanical cone buzz.
//  - Smooth envelope gain riding (fast attack, ~60 ms release) eliminates the
//    harsh odd-harmonic "shasha" fuzz caused by per-sample waveshapers.
void dsp_process(int16_t *pcm, unsigned frames, unsigned rate, unsigned session,
                 bool speaker) {
  static unsigned last, hz, fade_pos;
  static float b, a1, a2, z1, z2, env, rel_a;
  if (!speaker) {
    if (hz || last != session || atomic_exchange(&s_fade_req, false))
      fade_pos = 0;
    last = session;
    unsigned len = rate / 100;
    for (unsigned j = 0; j < frames && fade_pos < len; j++, fade_pos++) {
      pcm[2 * j] = (int32_t)pcm[2 * j] * (int32_t)fade_pos / (int32_t)len;
      pcm[2 * j + 1] =
          (int32_t)pcm[2 * j + 1] * (int32_t)fade_pos / (int32_t)len;
    }
    hz = 0;
    return;
  }
  if (rate != hz || session != last) {
    float k = tanf(3.14159265f * 260.f / (float)rate);
    b = 1.f / (1.f + 1.41421356f * k + k * k);
    a1 = 2.f * (k * k - 1.f) * b;
    a2 = (1.f - 1.41421356f * k + k * k) * b;
    z1 = z2 = 0.f;
    env = 20000.f;
    // ~60 ms smooth release coefficient scaled to active sample rate
    rel_a = 1.f - expf(-1.f / (0.060f * (float)rate));
    hz = rate;
    last = session;
    fade_pos = 0;
  }
  if (atomic_exchange(&s_fade_req, false))
    fade_pos = 0;
  const unsigned fade_len = rate / 100; // 10 ms click-free start/resume fade-in
  const float ceil_lvl = 20500.f;       // ~-4.1 dBFS clean headroom, zero buzz
  for (unsigned i = 0; i < frames; ++i, pcm += 2) {
    float x = ((float)pcm[0] + (float)pcm[1]) * 0.5f;
    float y = b * x + z1;
    z1 = -2.f * b * x - a1 * y + z2;
    z2 = b * x - a2 * y;

    // Zero-THD envelope follower: instant attack, silky smooth release
    float mag = fabsf(y);
    if (mag > env)
      env += 0.35f * (mag - env);
    else
      env += rel_a * (mag - env);
    if (env > ceil_lvl)
      y *= (ceil_lvl / env);

    // Gentle safety clamp only for extreme 1-sample transients
    if (y > 26000.f)
      y = 26000.f;
    else if (y < -26000.f)
      y = -26000.f;

    if (fade_pos < fade_len) {
      y *= (float)fade_pos / (float)(fade_len ? fade_len : 1);
      fade_pos++;
    }

    int32_t out = (int32_t)lroundf(y);
    if (out > 32767)
      out = 32767;
    else if (out < -32768)
      out = -32768;
    pcm[0] = pcm[1] = (int16_t)out;
  }
}
// Signed full-scale 32-bit -> 16-bit with triangular dither (one LSB peak).
static uint32_t noise(void) {
  static uint32_t state = 0xf143b217;
  state ^= state << 13;
  state ^= state >> 17;
  state ^= state << 5;
  return state >> 16;
}
int16_t dsp_dither(int32_t sample) {
  int32_t a = noise(), b = noise();
  int32_t q = (sample >> 16) + (((sample & 65535) + 32768 + a - b) >> 16);
  return q > 32767 ? 32767 : q < -32768 ? -32768 : q;
}
// Blackman-windowed half-band FIR, Q15, 39 taps. Even offsets except
// the center and the two endpoints are zero. Evaluate only retained frames.
// The sum of absolute weights is 49692: full-scale PCM fits in int32_t.
typedef struct {
  int16_t history[2][80]; // duplicated to avoid wrap checks in the dot product
  unsigned pos;
} halfband;
static inline int16_t lowpass(const int16_t *x) {
  int32_t y = 16384 * x[0] + 10313 * (x[-1] + x[1])
              - 3141 * (x[-3] + x[3]) + 1569 * (x[-5] + x[5])
              - 844 * (x[-7] + x[7]) + 443 * (x[-9] + x[9])
              - 215 * (x[-11] + x[11]) + 92 * (x[-13] + x[13])
              - 31 * (x[-15] + x[15]) + 6 * (x[-17] + x[17]);
  y = (y + 16384) >> 15;
  return y > 32767 ? 32767 : y < -32768 ? -32768 : y;
}
unsigned dsp_resample(int16_t *pcm, unsigned frames, unsigned factor,
                      unsigned session, bool mono) {
  static halfband filters[2];
  static unsigned last, prev;
  static bool was_mono;
  if (factor == 1)
    return frames;
  if (last != session || prev != factor || was_mono != mono) {
    last = session;
    prev = factor;
    was_mono = mono;
    memset(filters, 0, sizeof filters);
  }
  for (unsigned m = 0; factor > 1; m++, factor /= 2) {
    halfband *f = &filters[m];
    unsigned n = 0, pos = f->pos;
    int16_t *l = f->history[0], *r = f->history[1];
    for (unsigned i = 0; i < frames; ++i) {
      int a = pcm[2*i], b = pcm[2*i+1];
      l[pos] = l[pos+40] = mono ? (a + b) >> 1 : a;
      if (!mono)
        r[pos] = r[pos+40] = b;
      if (pos & 1) {
        int16_t left = lowpass(l + pos + 21);
        pcm[2*n] = left;
        pcm[2*n+1] = mono ? left : lowpass(r + pos + 21);
        ++n;
      }
      if (++pos == 40)
        pos = 0;
    }
    f->pos = pos;
    frames = n;
  }
  return frames;
}

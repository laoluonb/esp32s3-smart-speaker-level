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
// Cascaded 2:1 decimators, each with an 8th-order Butterworth low-pass
// at 0.8 x the new Nyquist. Keep both filter history and phase across blocks.
typedef struct {
  float b, a1, a2, z1[2], z2[2];
} section;
unsigned dsp_decimate(int16_t *pcm, unsigned frames, unsigned factor,
                      unsigned session) {
  static section filters[2][4];
  static unsigned last, prev, phase[2];
  if (last != session || prev != factor) {
    last = session;
    prev = factor;
    float k = tanf(3.14159265f * .20f);
    for (int m = 0; m < 2; m++) {
      phase[m] = 0;
      for (int i = 0; i < 4; i++) {
        float d = 2.f * k * cosf((2 * i + 1) * 3.14159265f / 16.f);
        float h = 1.f / (1.f + d + k * k);
        filters[m][i] = (section){.b = k * k * h,
                                  .a1 = 2.f * (k * k - 1.f) * h,
                                  .a2 = (1.f - d + k * k) * h};
      }
    }
  }
  for (unsigned m = 0; factor > 1; m++, factor /= 2) {
    unsigned n = 0;
    for (unsigned i = 0; i < frames; i++) {
      for (int c = 0; c < 2; c++) {
        float x = pcm[2 * i + c];
        for (int j = 0; j < 4; j++) {
          section *s = &filters[m][j];
          float u = s->b * x, y = u + s->z1[c];
          s->z1[c] = 2 * u - s->a1 * y + s->z2[c];
          s->z2[c] = u - s->a2 * y;
          x = y;
        }
        if (phase[m])
          pcm[2 * n + c] = (int16_t)lroundf(fmaxf(-32768.f, fminf(32767.f, x)));
      }
      n += phase[m];
      phase[m] ^= 1;
    }
    frames = n;
  }
  return frames;
}

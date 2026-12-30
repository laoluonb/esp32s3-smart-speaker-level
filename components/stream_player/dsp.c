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

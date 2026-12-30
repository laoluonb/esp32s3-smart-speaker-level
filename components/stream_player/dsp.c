#include "dsp.h"
#include <math.h>
#include <stdatomic.h>

static atomic_bool s_fade_req;
void dsp_fade_in(void) { atomic_store(&s_fade_req, true); }

// Decoder task owns the filter. 2nd-order Butterworth 220 Hz HPF + smooth
// soft-knee limiter tuned for the ATK-DNESP32S3 1W onboard speaker + MD8002A:
// keeps vocals loud & full while eliminating low-bass cone excursion and
// supply-rail peak clipping pops.
void dsp_process(int16_t *pcm, unsigned frames, unsigned rate, unsigned session,
                 bool speaker) {
  static unsigned last, hz, fade_pos;
  static float b, a1, a2, z1, z2;
  if (!speaker) {
    hz = 0;
    return;
  }
  if (rate != hz || session != last) {
    float k = tanf(3.14159265f * 220.f / (float)rate);
    b = 1.f / (1.f + 1.41421356f * k + k * k);
    a1 = 2.f * (k * k - 1.f) * b;
    a2 = (1.f - 1.41421356f * k + k * k) * b;
    z1 = z2 = 0.f;
    hz = rate;
    last = session;
    fade_pos = 0;
  }
  if (atomic_exchange(&s_fade_req, false))
    fade_pos = 0;
  const unsigned fade_len = rate / 125; // 8 ms click-free start/resume fade-in
  for (unsigned i = 0; i < frames; ++i, pcm += 2) {
    float x = ((float)pcm[0] + (float)pcm[1]) * 0.5f;
    float y = b * x + z1;
    z1 = -2.f * b * x - a1 * y + z2;
    z2 = b * x - a2 * y;

    // Gentle +1.2 dB vocal presence lift before soft-knee peak limiting
    y *= 1.15f;

    // Smooth knee at 16000 (-6.2 dBFS), asymptotic ceiling at 23500 (-2.9 dBFS)
    // so MD8002A + 5V USB rail never clips on dynamic pop/drum transients.
    float mag = fabsf(y);
    if (mag > 16000.f) {
      float excess = mag - 16000.f;
      y = copysignf(16000.f + 7500.f * excess / (7500.f + excess), y);
    }

    if (fade_pos < fade_len) {
      y *= (float)fade_pos / (float)(fade_len ? fade_len : 1);
      fade_pos++;
    }

    int32_t out = (int32_t)y;
    if (out > 32767)
      out = 32767;
    else if (out < -32768)
      out = -32768;
    pcm[0] = pcm[1] = (int16_t)out;
  }
}

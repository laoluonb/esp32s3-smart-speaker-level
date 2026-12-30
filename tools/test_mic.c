#include "voice_port.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
static double run(int rate, int freq, int step) {
  converter_t c = {0};
  int16_t in[768], out[768];
  int total = 0;
  double e = 0;
  for (int i = 0; i < rate;) {
    int len = step;
    if (i + len > rate)
      len = rate - i;
    for (int j = 0; j < len; j++)
      in[2 * j] =
          -(in[2 * j + 1] = 16000 * sin(6.28318530718 * (i + j) * freq / rate));
    int n = voice_convert(&c, rate, in, len, out);
    for (int j = 0; j < n; j++) {
      if (total >= 8000)
        e += out[j] * out[j];
      total++;
    }
    i += len;
  }
  assert(total == 16000);
  return sqrt(e / 8000);
}
int main(void) {
  converter_t c = {0};
  int16_t input[] = {32767, -32768, -32768, 32767, 5000, 5000, 7000, -7000},
          out[4];
  assert(voice_convert(&c, 16000, input, 4, out) == 4);
  assert(out[0] == 32767 && out[1] == -32767 && out[2] == 0 && out[3] == 7000);
  int rates[] = {8000, 16000, 22050, 24000, 32000, 44100, 48000};
  for (int j = 0; j < 7; j++) {
    int r = rates[j];
    double a = run(r, 1000, 384);
    assert(a == run(r, 1000, 137));
    assert(a > 10000);
    printf("%d -> 16000, 1k rms=%.1f", r, a);
    if (r >= 22050) {
      double b = run(r, 10000, 137);
      printf(" 10k suppression %.1f dB", 20 * log10(a / b));
      assert(b < a / 20);
    }
    puts("");
  }
}

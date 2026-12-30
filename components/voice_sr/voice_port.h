#pragma once
#include <stddef.h>
#include <stdint.h>
typedef struct {
  float b, a1, a2, z1, z2;
} lowpass_t;
typedef struct {
  uint32_t rate, phase;
  float prev;
  lowpass_t sections[3];
} converter_t;
// Capacity must be >= 2 * frames (I2S rates 8..48 kHz).
size_t voice_convert(converter_t *, uint32_t, const int16_t *, size_t,
                     int16_t *);

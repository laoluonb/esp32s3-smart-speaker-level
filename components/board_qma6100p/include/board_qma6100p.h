#pragma once
#include "esp_err.h"
#include <stdbool.h>

typedef struct {
  float pitch, roll, g_mag;
  float ax_g, ay_g, az_g; // Filtered raw gravity vector in g (for auto-rotation)
} level_t;

esp_err_t qma_init(void);
esp_err_t qma_sample(level_t *out);
esp_err_t qma_zero(bool reset);

// Thread-safe snapshot of the most recent calibrated tilt sample.
bool qma_last(level_t *out);

// 3-tier level tolerance persisted in NVS: 0 -> +/-0.5, 1 -> +/-1.0 (default), 2 -> +/-2.0 deg.
float qma_tolerance(void);
int qma_tolerance_index(void);
int qma_set_tolerance_index(int idx);
int qma_cycle_tolerance(void);

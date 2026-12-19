#pragma once
#include <stdint.h>
#include "esp_err.h"
typedef struct { float input_range_v; uint8_t oversampling_ratio; } seismic_acquisition_snapshot_t;
esp_err_t seismic_acquisition_get_snapshot(seismic_acquisition_snapshot_t *out);

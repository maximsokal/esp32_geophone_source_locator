#pragma once

#include "esp_err.h"

typedef enum {
    SEISMIC_RECORDER_IDLE = 0,
    SEISMIC_RECORDER_RECORDING,
    SEISMIC_RECORDER_STOPPING,
} seismic_recorder_state_t;

typedef struct {
    seismic_recorder_state_t state;
} seismic_recorder_snapshot_t;

esp_err_t seismic_recorder_get_snapshot(seismic_recorder_snapshot_t *out);
esp_err_t seismic_recorder_stop(void);
esp_err_t seismic_recorder_wait_for_stop(void);

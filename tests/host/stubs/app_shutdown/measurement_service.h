#pragma once

#include <stdbool.h>
#include "esp_err.h"

typedef enum {
    MEASUREMENT_SERVICE_IDLE = 0,
    MEASUREMENT_SERVICE_STARTING,
    MEASUREMENT_SERVICE_RECORDING,
    MEASUREMENT_SERVICE_STOPPING,
    MEASUREMENT_SERVICE_DELETING,
} measurement_service_state_t;

typedef struct {
    bool busy;
    measurement_service_state_t state;
} measurement_service_snapshot_t;

esp_err_t measurement_service_get_snapshot(measurement_service_snapshot_t *out);
esp_err_t measurement_service_stop_async(void);
esp_err_t measurement_service_shutdown(void);

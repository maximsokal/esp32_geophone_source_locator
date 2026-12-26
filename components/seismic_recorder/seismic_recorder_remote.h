#pragma once

#include "pb2_storage_wire.h"
#include "pb2_preview.h"
#include "seismic_recorder.h"

typedef struct {
    uint32_t rate;
    uint32_t oversampling;
    uint32_t full_scale_mv;
    pb2_correction_t correction;
} pb2_record_start_settings_t;

typedef struct {
    uint32_t status;
    pb2_record_state_t state;
    uint32_t rate;
    uint64_t frames;
    uint32_t dropped;
    uint32_t epoch;
    char object_id[SEISMIC_RECORDER_OBJECT_ID_SIZE];
    char session_id[SEISMIC_RECORDER_SESSION_ID_SIZE];
} pb2_record_result_t;

esp_err_t pb2_record_command(uint8_t command,
                            const seismic_recorder_snapshot_t *target,
                            const pb2_record_start_settings_t *settings,
                            pb2_record_result_t *result);

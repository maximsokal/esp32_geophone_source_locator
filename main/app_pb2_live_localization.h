#pragma once

#include "localization_run_record.h"
#include "seismic_recorder.h"

bool pb2_live_session_active(const seismic_recorder_snapshot_t *snapshot);
bool pb2_live_session_matches(const char *object_id, const char *session_id, uint32_t epoch);
esp_err_t pb2_store_live_localization(localization_run_record_t *record, uint32_t epoch, uint32_t generation);

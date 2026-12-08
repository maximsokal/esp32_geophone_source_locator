#include "sdkconfig.h"

#if CONFIG_PB2_REMOTE_STORAGE
#include "app_pb2_live_localization.h"

#include <string.h>

#include "localization_run_store.h"
#include "pb2_uart_bridge.h"
#include "power_control.h"
#include "storage_manager.h"

static uint64_t s_last_result_ms;

bool pb2_live_session_active(const seismic_recorder_snapshot_t *snapshot)
{
    return snapshot->running && snapshot->state == SEISMIC_RECORDER_RECORDING &&
           !snapshot->remote_start_pending && snapshot->remote_session_epoch >= 2U &&
           snapshot->object_id[0] && snapshot->session_id[0];
}

bool pb2_live_session_matches(const char *object_id, const char *session_id, uint32_t epoch)
{
    seismic_recorder_snapshot_t snapshot;
    return seismic_recorder_get_snapshot(&snapshot) == ESP_OK && pb2_live_session_active(&snapshot) &&
           snapshot.remote_session_epoch == epoch &&
           strcmp(snapshot.object_id, object_id) == 0 && strcmp(snapshot.session_id, session_id) == 0;
}

static bool may_store_result(const localization_run_record_t *record, uint32_t epoch, uint32_t generation)
{
    return generation == pb2_uart_bridge_rpc_generation() && !power_control_is_shutdown_requested() &&
           pb2_live_session_matches(record->object_id, record->session_id, epoch);
}

esp_err_t pb2_store_live_localization(localization_run_record_t *record, uint32_t epoch, uint32_t generation)
{
    if (!may_store_result(record, epoch, generation)) return ESP_ERR_INVALID_STATE;
    /* A resumed recording can encounter results from the preceding ESP boot.
     * Resolve a millisecond collision without replacing a persisted result. */
    if (record->computed_at_ms <= s_last_result_ms) record->computed_at_ms = s_last_result_ms + 1U;
    for (size_t attempt = 0U; attempt < LOCALIZATION_RUN_STORE_MAX_RUNS_PER_SESSION; ++attempt) {
        char path[LOCALIZATION_RUN_STORE_PATH_MAX];
        esp_err_t err = localization_run_store_build_path(record->object_id, record->session_id, record,
                                                          path, sizeof(path));
        if (err != ESP_OK) return err;
        bool exists;
        err = storage_manager_path_status(path, &exists);
        if (err != ESP_OK) return err;
        if (exists) {
            ++record->computed_at_ms;
            continue;
        }
        /* The path probe crosses USB, so STOP may have arrived while waiting. */
        if (!may_store_result(record, epoch, generation)) return ESP_ERR_INVALID_STATE;
        s_last_result_ms = record->computed_at_ms;
        return localization_run_store_write(record->object_id, record->session_id, record);
    }
    return ESP_ERR_INVALID_STATE;
}
#endif

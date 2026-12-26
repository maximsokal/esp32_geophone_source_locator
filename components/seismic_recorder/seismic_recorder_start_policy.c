#include "seismic_recorder_start_policy.h"

#include <limits.h>
#include <stddef.h>

#include "esp_timer.h"


static uint64_t seismic_recorder_start_max_sample_age_us(
    uint32_t sample_rate_hz
)
{
    if (sample_rate_hz == 0U) {
        return 0U;
    }

    const uint64_t sample_period_us =
        (1000000ULL + (uint64_t)sample_rate_hz - 1ULL) /
        (uint64_t)sample_rate_hz;

    if (sample_period_us > UINT64_MAX /
        (uint64_t)SEISMIC_RECORDER_START_FRESH_SAMPLE_PERIODS) {
        return UINT64_MAX;
    }

    return sample_period_us *
        (uint64_t)SEISMIC_RECORDER_START_FRESH_SAMPLE_PERIODS;
}


esp_err_t seismic_recorder_start_validate_acquisition_at(
    const seismic_acquisition_snapshot_t *snapshot,
    int64_t now_us
)
{
    if (snapshot == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    if (!snapshot->running || snapshot->sample_rate_hz == 0U) {
        return ESP_ERR_INVALID_STATE;
    }

    if (
        !snapshot->latest_valid ||
        snapshot->samples == 0U ||
        snapshot->last_sample_timestamp_us < 0 ||
        now_us < 0 ||
        now_us < snapshot->last_sample_timestamp_us
    ) {
        return ESP_ERR_INVALID_STATE;
    }

    const uint64_t sample_age_us = (uint64_t)(
        now_us - snapshot->last_sample_timestamp_us
    );
    if (
        sample_age_us >
        seismic_recorder_start_max_sample_age_us(snapshot->sample_rate_hz)
    ) {
        return ESP_ERR_INVALID_STATE;
    }

    return ESP_OK;
}


esp_err_t seismic_recorder_start_validate_acquisition(
    const seismic_acquisition_snapshot_t *snapshot
)
{
    return seismic_recorder_start_validate_acquisition_at(
        snapshot,
        esp_timer_get_time()
    );
}


#if CONFIG_PB2_REMOTE_STORAGE
#include <string.h>
#include "pb2_uart_bridge.h"
#include "seismic_recorder_internal.h"
#include "seismic_recorder_remote.h"
#include "storage_manager.h"

#define PB2_RECORD_RPC_TIMEOUT_MS 1200U

esp_err_t pb2_record_command(uint8_t command,
                            const seismic_recorder_snapshot_t *target,
                            const pb2_record_start_settings_t *settings,
                            pb2_record_result_t *result)
{
    uint8_t request[PB2_RECORD_START_BYTES + PB2_RECORD_CAL_BYTES + SEISMIC_RECORDER_PATH_SIZE] = {0};
    uint16_t size = 0;
    if (result == NULL) return ESP_ERR_INVALID_ARG;
    if (command == PB2_MSG_START_ACQUISITION) {
        if (target == NULL || settings == NULL || settings->rate == 0U ||
            settings->oversampling == 0U || settings->oversampling > 64U ||
            (settings->oversampling & (settings->oversampling - 1U)) != 0U ||
            (settings->full_scale_mv != 5000U && settings->full_scale_mv != 10000U)) {
            return ESP_ERR_INVALID_ARG;
        }
        pb2_storage_put_u32(request, settings->rate);
        pb2_storage_put_u32(request + 4, settings->oversampling);
        pb2_storage_put_u32(request + 8, settings->full_scale_mv);
        size = PB2_RECORD_START_BYTES;
        if (settings->correction.valid) {
            if (settings->full_scale_mv != 5000U) return ESP_ERR_INVALID_ARG;
            _Static_assert(sizeof(float) == 4, "GC01 requires binary32");
            memcpy(request + size, PB2_RECORD_CAL_MAGIC, 4);
            for (unsigned i = 0; i < 4; ++i) {
                uint32_t scale, offset;
                memcpy(&scale, &settings->correction.scale[i], sizeof(scale));
                memcpy(&offset, &settings->correction.offset[i], sizeof(offset));
                pb2_storage_put_u32(request + size + 4 + i * 4, scale);
                pb2_storage_put_u32(request + size + 20 + i * 4, offset);
            }
            size += PB2_RECORD_CAL_BYTES;
        }
    }
    if (target != NULL) {
        char path[SEISMIC_RECORDER_PATH_SIZE];
        const esp_err_t err = seismic_recorder_fs_build_session_path(
            target->object_id, target->session_id, path, sizeof(path));
        if (err != ESP_OK) return err;
        const char *wire_path = path + sizeof(STORAGE_MANAGER_MOUNT_POINT) - 1U;
        const size_t path_size = strlen(wire_path) + 1U;
        memcpy(request + size, wire_path, path_size);
        size += (uint16_t)path_size;
    }

    uint8_t reply[PB2_RECORD_RESULT_BYTES + SEISMIC_RECORDER_PATH_SIZE];
    uint16_t reply_size = 0;
    const esp_err_t err = pb2_uart_bridge_rpc(command, PB2_MSG_RECORD_RESULT,
        request, size, reply, sizeof(reply), &reply_size, PB2_RECORD_RPC_TIMEOUT_MS);
    if (err != ESP_OK) return err;

    memset(result, 0, sizeof(*result));
    result->status = pb2_storage_get_u32(reply + 4);
    result->state = pb2_storage_get_u32(reply + 8);
    result->rate = pb2_storage_get_u32(reply + 12);
    result->frames = pb2_storage_get_u64(reply + 16);
    result->dropped = pb2_storage_get_u32(reply + 24);
    result->epoch = pb2_storage_get_u32(reply + PB2_RECORD_RESULT_EPOCH_OFFSET);
    if (result->status != PB2_FS_OK || result->state == PB2_RECORD_IDLE) return ESP_OK;

    const char *path = (const char *)reply + PB2_RECORD_RESULT_BYTES;
    const size_t path_size = reply_size - PB2_RECORD_RESULT_BYTES;
    if (path_size == 0U || memchr(path, '\0', path_size) != path + path_size - 1U ||
        result->state > PB2_RECORD_INTERRUPTED || result->rate == 0U ||
        (result->state == PB2_RECORD_ACTIVE && result->epoch < 2U) ||
        sscanf(path, "/geolocator/objects/%15[^/]/sessions/%15[^/]",
               result->object_id, result->session_id) != 2) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    char canonical[SEISMIC_RECORDER_PATH_SIZE];
    if (seismic_recorder_fs_build_session_path(result->object_id, result->session_id,
            canonical, sizeof(canonical)) != ESP_OK ||
        strcmp(canonical + sizeof(STORAGE_MANAGER_MOUNT_POINT) - 1U, path) != 0 ||
        (target != NULL && (strcmp(target->object_id, result->object_id) != 0 ||
                            strcmp(target->session_id, result->session_id) != 0))) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    return ESP_OK;
}

#endif

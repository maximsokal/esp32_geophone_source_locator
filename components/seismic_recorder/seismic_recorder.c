#include "seismic_recorder.h"
#include "seismic_recorder_search_volume.h"

#include "runtime_observability.h"

#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "app_task_config.h"
#include "app_stop_timeout_config.h"
#include "device_status.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#if defined(ESP_PLATFORM)
#include "freertos/idf_additions.h"
#endif

/*
 * The recorder task runs on a PSRAM stack. ESP-EMU recording scenario (S10): at 4 KB in internal RAM it had 372 bytes
 * free while recording and overflowed in STOP_STAGE metadata (session.json). Internal RAM has ~5 KB left at boot, so the
 * stack cannot grow there. The loop moves a few KB per second (50-500 Hz x 4 channels), so PSRAM latency does not matter.
 */
static BaseType_t seismic_recorder_task_create(
    TaskFunction_t function, const char *name, unsigned stack_bytes, void *argument,
    unsigned priority, TaskHandle_t *handle, int core)
{
#if defined(ESP_PLATFORM)
    return xTaskCreatePinnedToCoreWithCaps(
        function, name, stack_bytes, argument, priority, handle, core, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
#else
    return xTaskCreatePinnedToCore(function, name, stack_bytes, argument, priority, handle, core);
#endif
}
#include "nrf_cs_authority.h"
#include "nrf_cs_cycle_coordinator.h"
#include "nrf_geometry_solver.h"
#include "nrf_geometry_range_offset.h"
#include "nrf_topology_service.h"
#include "object_store.h"
#include "recording_gate.h"
#include "seismic_acquisition.h"
#include "seismic_buffer.h"
#include "seismic_recorder_cache.h"
#include "seismic_recorder_cadence.h"
#include "seismic_recorder_geometry_policy.h"
#include "seismic_recorder_internal.h"
#include "seismic_recorder_pacing.h"
#include "seismic_recorder_start_policy.h"
#include "storage_manager.h"

#ifdef ESP_PLATFORM
#include "sdkconfig.h"
#endif

#if CONFIG_PB2_REMOTE_STORAGE
#include "seismic_recorder_remote.h"
#include "pb2_remote_fs.h"
#include "power_control.h"
#define PB2_RECORD_POLL_MS 400U
#endif

#ifndef CONFIG_SEISMIC_RECORDER_PSRAM_CACHE_KB
#define CONFIG_SEISMIC_RECORDER_PSRAM_CACHE_KB 1024
#endif

#define SEISMIC_RECORDER_EVENT_STOPPED          BIT0
#define SEISMIC_RECORDER_WRITE_PERIOD_MS        500U
#define SEISMIC_RECORDER_MIN_WRITE_FRAMES         8U
#define SEISMIC_RECORDER_BATCH_WAIT_MS            10U

/* Keep the fallback cycle at the approved workflow ranging policy. */
#define SEISMIC_RECORDER_GEOMETRY_CS_PAIR_TIMEOUT_MS 2400U
#define SEISMIC_RECORDER_GEOMETRY_CS_MAX_ATTEMPTS       2U
#define SEISMIC_RECORDER_GEOMETRY_CS_MIN_CONFIDENCE   400U
#define SEISMIC_RECORDER_GEOMETRY_CS_POLL_MS            50U
/* MAX-206: accepted samples per pair (median + MAD outlier rejection)
 * instead of trusting one procedure; the cycle budget scales with it. */
#define SEISMIC_RECORDER_GEOMETRY_CS_SAMPLES_PER_PAIR    9U

#if defined(CONFIG_GEOLOCATOR_GEOMETRY_Z_POLICY_BAROMETRIC_RELATIVE)
#define SEISMIC_RECORDER_GEOMETRY_Z_POLICY SEISMIC_RECORDER_GEOMETRY_Z_BAROMETRIC_RELATIVE
#else
#define SEISMIC_RECORDER_GEOMETRY_Z_POLICY SEISMIC_RECORDER_GEOMETRY_Z_PLANAR
#endif


static const char *TAG = "SEISMIC_RECORDER";

static SemaphoreHandle_t s_mutex = NULL;
static EventGroupHandle_t s_events = NULL;
static TaskHandle_t s_task = NULL;

#if CONFIG_PB2_REMOTE_STORAGE
static SemaphoreHandle_t s_remote_record_mutex;
static pb2_record_start_settings_t s_remote_start_settings;
#endif

static FILE *s_samples_file = NULL;
static bool s_calibrating;
static object_store_profile_t s_profile;
static seismic_recorder_snapshot_t s_snapshot;
static seismic_recorder_cadence_t s_cadence_start;
static seismic_recorder_session_participation_t s_participation;

/*
 * Worker buffers live in PSRAM and are reused for acquisition ingestion and
 * one bounded write-behind flush. Source indexes travel beside the frames so
 * v2 blocks can preserve gaps without an additional internal-RAM staging
 * object.
 */
static seismic_frame_t *s_batch = NULL;
static uint64_t *s_batch_sample_indices = NULL;

/*
 * Write-behind cache: acquisition is acknowledged into this PSRAM ring first.
 * s_ingest_cursor is the source-frame frontier safely copied out of the small
 * realtime seismic_buffer. s_cursor remains the source-frame frontier already
 * handed to samples.bin. Keeping the two frontiers separate prevents a slow
 * SD operation from forcing the 4-second realtime ring to be the only backlog.
 */
static seismic_recorder_cache_t s_cache;
static seismic_recorder_cache_slot_t *s_cache_storage = NULL;
static size_t s_cache_capacity = 0U;
static uint64_t s_ingest_cursor = 0U;
static uint64_t s_cursor = 0U;

static uint64_t s_stop_target = 0U;
static int64_t s_started_us = 0;
static int64_t s_last_flush_us = 0;
static int64_t s_last_batch_log_us = 0;
static bool s_stop_requested = false;
static bool s_starting = false;
static seismic_recorder_search_volume_prepare_t s_prepare_search_volume;
static seismic_recorder_search_volume_t s_active_search_volume;
static esp_err_t s_active_search_volume_status = ESP_FAIL;


static void seismic_recorder_free_batch_buffers(void)
{
    if (s_batch_sample_indices != NULL) {
        heap_caps_free(s_batch_sample_indices);
        s_batch_sample_indices = NULL;
    }
    if (s_batch != NULL) {
        heap_caps_free(s_batch);
        s_batch = NULL;
    }
}


static void seismic_recorder_lock(void)
{
    xSemaphoreTake(s_mutex, portMAX_DELAY);
}


static void seismic_recorder_unlock(void)
{
    xSemaphoreGive(s_mutex);
}

bool seismic_recorder_calibration_reserve(void)
{
    if (!s_mutex) return false;
    seismic_recorder_lock();
    const bool available = !s_calibrating && !s_starting && !s_snapshot.running && !s_samples_file;
    if (available) s_calibrating = true;
    seismic_recorder_unlock();
    return available;
}

void seismic_recorder_calibration_release(void)
{
    if (!s_mutex) return;
    seismic_recorder_lock();
    s_calibrating = false;
    seismic_recorder_unlock();
}


static seismic_recorder_cadence_t seismic_recorder_cadence_snapshot(
    const seismic_acquisition_snapshot_t *acquisition
)
{
    seismic_recorder_cadence_t cadence = {0};
    if (acquisition == NULL || !acquisition->cadence_available) {
        return cadence;
    }

    cadence.available = true;
    cadence.timer_ticks = acquisition->timer_ticks;
    cadence.conversion_attempts = acquisition->conversion_attempts;
    cadence.collapsed_periods = acquisition->collapsed_periods;
    return cadence;
}


const char *seismic_recorder_stop_stage_name(
    seismic_recorder_stop_stage_t stage
)
{
    switch (stage) {
        case SEISMIC_RECORDER_STOP_STAGE_DRAIN:
            return "drain";
        case SEISMIC_RECORDER_STOP_STAGE_FLUSH:
            return "flush";
        case SEISMIC_RECORDER_STOP_STAGE_SYNC:
            return "sync";
        case SEISMIC_RECORDER_STOP_STAGE_CLOSE:
            return "close";
        case SEISMIC_RECORDER_STOP_STAGE_METADATA:
            return "metadata";
        case SEISMIC_RECORDER_STOP_STAGE_COMPLETE:
            return "complete";
        case SEISMIC_RECORDER_STOP_STAGE_ERROR:
            return "error";
        case SEISMIC_RECORDER_STOP_STAGE_NONE:
        default:
            return "none";
    }
}


static void seismic_recorder_set_stop_stage(
    seismic_recorder_stop_stage_t stage
)
{
    seismic_recorder_lock();
    s_snapshot.stop_stage = stage;
    seismic_recorder_unlock();

    ESP_LOGI(
        TAG,
        "STOP_STAGE stage=%s",
        seismic_recorder_stop_stage_name(stage)
    );
}


static void seismic_recorder_record_stop_error(
    seismic_recorder_stop_stage_t failed_stage,
    esp_err_t error,
    seismic_recorder_stop_stage_t next_stage
)
{
    if (error == ESP_OK) {
        return;
    }

    seismic_recorder_lock();
    if (s_snapshot.last_error == ESP_OK) {
        s_snapshot.last_error = error;
    }
    if (s_snapshot.stop_stage_error == ESP_OK) {
        s_snapshot.stop_stage_error = error;
        s_snapshot.stop_error_stage = failed_stage;
    }
    s_snapshot.state = SEISMIC_RECORDER_STOPPING;
    s_stop_requested = true;
    /* Error shutdown abandons any still-dirty PSRAM tail. Metadata keeps the
     * exact persisted sample count, never pretending RAM-only frames survived. */
    s_stop_target = s_cursor;
    s_snapshot.stop_stage = next_stage;
    seismic_recorder_unlock();

    ESP_LOGE(
        TAG,
        "STOP_STAGE failed=%s err=%s next=%s",
        seismic_recorder_stop_stage_name(failed_stage),
        esp_err_to_name(error),
        seismic_recorder_stop_stage_name(next_stage)
    );
}


/* Publish liveness only after the current bounded operation has returned. */
static void seismic_recorder_observe(void)
{
    uint64_t samples_written;
    bool running;
    seismic_recorder_state_t state;
    seismic_recorder_stop_stage_t stop_stage;

    seismic_recorder_lock();
    samples_written = s_snapshot.samples_written;
    running = s_snapshot.running;
    state = s_snapshot.state;
    stop_stage = s_snapshot.stop_stage;
    seismic_recorder_unlock();

    runtime_health_phase_t phase = RUNTIME_HEALTH_PHASE_IDLE;
    if (running && state == SEISMIC_RECORDER_STOPPING) {
        switch (stop_stage) {
            case SEISMIC_RECORDER_STOP_STAGE_DRAIN:
                phase = RUNTIME_HEALTH_PHASE_STOP_DRAIN;
                break;
            case SEISMIC_RECORDER_STOP_STAGE_FLUSH:
                phase = RUNTIME_HEALTH_PHASE_STOP_FLUSH;
                break;
            case SEISMIC_RECORDER_STOP_STAGE_SYNC:
                phase = RUNTIME_HEALTH_PHASE_STOP_SYNC;
                break;
            case SEISMIC_RECORDER_STOP_STAGE_CLOSE:
                phase = RUNTIME_HEALTH_PHASE_STOP_CLOSE;
                break;
            case SEISMIC_RECORDER_STOP_STAGE_METADATA:
                phase = RUNTIME_HEALTH_PHASE_STOP_METADATA;
                break;
            case SEISMIC_RECORDER_STOP_STAGE_NONE:
            case SEISMIC_RECORDER_STOP_STAGE_COMPLETE:
            case SEISMIC_RECORDER_STOP_STAGE_ERROR:
            default:
                phase = RUNTIME_HEALTH_PHASE_IDLE;
                break;
        }
    }
    else if (running) {
        phase = RUNTIME_HEALTH_PHASE_ACTIVE;
    }

    runtime_observability_set_health_phase(RUNTIME_TASK_RECORDER, phase);

    runtime_observability_beat(
        RUNTIME_TASK_RECORDER,
        samples_written
    );
}


static seismic_recorder_stop_stage_t seismic_recorder_next_health_stage(
    seismic_recorder_stop_stage_t stage
)
{
    switch (stage) {
        case SEISMIC_RECORDER_STOP_STAGE_FLUSH:
            return SEISMIC_RECORDER_STOP_STAGE_SYNC;
        case SEISMIC_RECORDER_STOP_STAGE_SYNC:
            return SEISMIC_RECORDER_STOP_STAGE_CLOSE;
        case SEISMIC_RECORDER_STOP_STAGE_CLOSE:
            return SEISMIC_RECORDER_STOP_STAGE_METADATA;
        case SEISMIC_RECORDER_STOP_STAGE_METADATA:
            return SEISMIC_RECORDER_STOP_STAGE_METADATA;
        case SEISMIC_RECORDER_STOP_STAGE_NONE:
        case SEISMIC_RECORDER_STOP_STAGE_DRAIN:
        case SEISMIC_RECORDER_STOP_STAGE_COMPLETE:
        case SEISMIC_RECORDER_STOP_STAGE_ERROR:
        default:
            return SEISMIC_RECORDER_STOP_STAGE_FLUSH;
    }
}


static bool seismic_recorder_apply_progress_health(
    seismic_recorder_stop_stage_t stage
)
{
    seismic_recorder_lock();
    const bool recording_incomplete = s_snapshot.last_error != ESP_OK;
    seismic_recorder_unlock();

    for (runtime_observability_task_t task = RUNTIME_TASK_ACQUISITION;
         task <= RUNTIME_TASK_RECORDER;
         task = (runtime_observability_task_t)(task + 1)) {
        if (runtime_observability_get_health_result(task) !=
            RUNTIME_HEALTH_DEADLINE_EXCEEDED || recording_incomplete) {
            continue;
        }

        ESP_LOGE(
            TAG,
            "RUNTIME_TASK_HEALTH task=%s result=DEADLINE_EXCEEDED action=MARK_INCOMPLETE",
            task == RUNTIME_TASK_ACQUISITION ? "acquisition" : "recorder"
        );
        seismic_recorder_record_stop_error(
            stage,
            ESP_ERR_TIMEOUT,
            seismic_recorder_next_health_stage(stage)
        );
        ESP_LOGW(TAG, "RUNTIME_TASK_HEALTH action=SAFE_STOP");
        return true;
    }
    return false;
}


static size_t seismic_recorder_target_batch_frames(
    uint32_t sample_rate_hz
)
{
    size_t target =
        (size_t)(((uint64_t)sample_rate_hz * SEISMIC_RECORDER_WRITE_PERIOD_MS) / 1000ULL);

    if (target < SEISMIC_RECORDER_MIN_WRITE_FRAMES) {
        target = SEISMIC_RECORDER_MIN_WRITE_FRAMES;
    }

    if (target > SEISMIC_RECORDER_BATCH_FRAMES) {
        target = SEISMIC_RECORDER_BATCH_FRAMES;
    }

    return target;
}


static uint64_t seismic_recorder_elapsed_ms_locked(void)
{
    if (s_started_us <= 0) {
        return s_snapshot.recording_ms;
    }

    const int64_t elapsed_us = esp_timer_get_time() - s_started_us;
    return elapsed_us > 0
        ? (uint64_t)(elapsed_us / 1000LL)
        : 0U;
}


static void seismic_recorder_copy_snapshot_locked(
    seismic_recorder_snapshot_t *snapshot
)
{
    *snapshot = s_snapshot;
#if !CONFIG_PB2_REMOTE_STORAGE
    if (s_snapshot.running) {
        snapshot->recording_ms = seismic_recorder_elapsed_ms_locked();
    }
#endif
}


static void seismic_recorder_set_start_error(
    esp_err_t error
)
{
    seismic_recorder_lock();
    s_starting = false;
    if (!s_snapshot.running && s_samples_file == NULL) {
        s_snapshot.last_error = error;
        s_snapshot.state = SEISMIC_RECORDER_ERROR;
    }
    seismic_recorder_unlock();
}


static void seismic_recorder_discard_uncommitted_session(
    const char *object_id,
    const char *session_id,
    FILE *file
)
{
    if (file != NULL) {
        const esp_err_t close_err = seismic_recorder_fs_close(file);
        if (close_err != ESP_OK) {
            ESP_LOGW(
                TAG,
                "Failed to close uncommitted session file: %s",
                esp_err_to_name(close_err)
            );
        }
    }

    if (
        object_id != NULL &&
        session_id != NULL &&
        session_id[0] != '\0'
    ) {
        const esp_err_t delete_err =
            seismic_recorder_fs_delete_session(
                object_id,
                session_id
            );

        if (
            delete_err != ESP_OK &&
            delete_err != ESP_ERR_NOT_FOUND
        ) {
            ESP_LOGW(
                TAG,
                "Failed to remove uncommitted session %s/%s: %s",
                object_id,
                session_id,
                esp_err_to_name(delete_err)
            );
        }
    }
}


static void seismic_recorder_stop_step(void)
{
    FILE *file = NULL;
    seismic_recorder_stop_stage_t stage;

    seismic_recorder_lock();
    file = s_samples_file;
    stage = s_snapshot.stop_stage;
    seismic_recorder_unlock();

    switch (stage) {
        case SEISMIC_RECORDER_STOP_STAGE_FLUSH: {
            const esp_err_t err =
                file == NULL
                    ? ESP_ERR_INVALID_STATE
                    : seismic_recorder_fs_flush(file, false);
            if (err != ESP_OK) {
                seismic_recorder_record_stop_error(
                    SEISMIC_RECORDER_STOP_STAGE_FLUSH,
                    err,
                    SEISMIC_RECORDER_STOP_STAGE_SYNC
                );
            }
            else {
                seismic_recorder_set_stop_stage(
                    SEISMIC_RECORDER_STOP_STAGE_SYNC
                );
            }
            break;
        }

        case SEISMIC_RECORDER_STOP_STAGE_SYNC: {
            const esp_err_t err =
                file == NULL
                    ? ESP_ERR_INVALID_STATE
                    : seismic_recorder_fs_sync(file);
            if (err != ESP_OK) {
                seismic_recorder_record_stop_error(
                    SEISMIC_RECORDER_STOP_STAGE_SYNC,
                    err,
                    SEISMIC_RECORDER_STOP_STAGE_CLOSE
                );
            }
            else {
                seismic_recorder_set_stop_stage(
                    SEISMIC_RECORDER_STOP_STAGE_CLOSE
                );
            }
            break;
        }

        case SEISMIC_RECORDER_STOP_STAGE_CLOSE: {
            const esp_err_t err =
                file == NULL
                    ? ESP_ERR_INVALID_STATE
                    : seismic_recorder_fs_close(file);

            seismic_recorder_lock();
            if (file == s_samples_file) {
                s_samples_file = NULL;
            }
            seismic_recorder_unlock();

            if (err != ESP_OK) {
                seismic_recorder_record_stop_error(
                    SEISMIC_RECORDER_STOP_STAGE_CLOSE,
                    err,
                    SEISMIC_RECORDER_STOP_STAGE_METADATA
                );
            }
            else {
                seismic_recorder_set_stop_stage(
                    SEISMIC_RECORDER_STOP_STAGE_METADATA
                );
            }
            break;
        }

        case SEISMIC_RECORDER_STOP_STAGE_METADATA: {
            seismic_recorder_snapshot_t final_snapshot;
            seismic_recorder_session_participation_t final_participation;

            seismic_recorder_lock();
            s_snapshot.recording_ms = seismic_recorder_elapsed_ms_locked();
            seismic_recorder_copy_snapshot_locked(&final_snapshot);
            final_participation = s_participation;
            final_snapshot.running = false;
            final_snapshot.state =
                final_snapshot.last_error == ESP_OK
                    ? SEISMIC_RECORDER_IDLE
                    : SEISMIC_RECORDER_ERROR;
            final_snapshot.stop_stage =
                SEISMIC_RECORDER_STOP_STAGE_METADATA;
            seismic_recorder_unlock();

            /* What the AD7606 looks like when the recording ends: shown to the operator, never blocking. */
            seismic_acquisition_snapshot_t stop_acquisition;
            if (final_participation.diagnostic.available &&
                seismic_acquisition_get_snapshot(&stop_acquisition) == ESP_OK) {
                final_participation.diagnostic.source_fault_at_stop =
                    stop_acquisition.serial_suspicious || !stop_acquisition.source_healthy;
            }

            const char *status =
                final_snapshot.last_error == ESP_OK
                    ? "complete"
                    : "error";
            const esp_err_t metadata_err =
                seismic_recorder_json_write_metadata(
                    &s_profile,
                    &final_snapshot,
                    status,
                    &final_participation
                );
            if (metadata_err != ESP_OK) {
                seismic_recorder_record_stop_error(
                    SEISMIC_RECORDER_STOP_STAGE_METADATA,
                    metadata_err,
                    SEISMIC_RECORDER_STOP_STAGE_ERROR
                );
            }

            seismic_recorder_lock();
            const bool complete = s_snapshot.last_error == ESP_OK;
            s_snapshot.running = false;
            s_snapshot.state =
                complete
                    ? SEISMIC_RECORDER_IDLE
                    : SEISMIC_RECORDER_ERROR;
            s_stop_requested = false;
            s_stop_target = s_cursor;
            s_snapshot.stop_stage =
                complete
                    ? SEISMIC_RECORDER_STOP_STAGE_COMPLETE
                    : SEISMIC_RECORDER_STOP_STAGE_ERROR;
            seismic_recorder_copy_snapshot_locked(&final_snapshot);
            seismic_recorder_unlock();

            ESP_LOGI(
                TAG,
                "STOP_COMPLETE stage=%s error_stage=%s stage_error=%s session=%s samples=%llu drops=%llu err=%s cadence_available=%u timer_ticks=%llu conversion_attempts=%llu collapsed_periods=%llu",
                seismic_recorder_stop_stage_name(final_snapshot.stop_stage),
                seismic_recorder_stop_stage_name(final_snapshot.stop_error_stage),
                esp_err_to_name(final_snapshot.stop_stage_error),
                final_snapshot.session_id,
                (unsigned long long)final_snapshot.samples_written,
                (unsigned long long)final_snapshot.dropped_frames,
                esp_err_to_name(final_snapshot.last_error),
                final_snapshot.cadence.available ? 1U : 0U,
                (unsigned long long)final_snapshot.cadence.timer_ticks,
                (unsigned long long)final_snapshot.cadence.conversion_attempts,
                (unsigned long long)final_snapshot.cadence.collapsed_periods
            );

            xEventGroupSetBits(
                s_events,
                SEISMIC_RECORDER_EVENT_STOPPED
            );
            break;
        }

        case SEISMIC_RECORDER_STOP_STAGE_NONE:
        case SEISMIC_RECORDER_STOP_STAGE_DRAIN:
        case SEISMIC_RECORDER_STOP_STAGE_COMPLETE:
        case SEISMIC_RECORDER_STOP_STAGE_ERROR:
        default:
            seismic_recorder_record_stop_error(
                stage,
                ESP_ERR_INVALID_STATE,
                SEISMIC_RECORDER_STOP_STAGE_FLUSH
            );
            break;
    }
}


static void seismic_recorder_flush_if_due(
    FILE *file
)
{
    const int64_t now_us = esp_timer_get_time();

    seismic_recorder_lock();
    const bool due =
        s_snapshot.running &&
        file == s_samples_file &&
        now_us - s_last_flush_us >= SEISMIC_RECORDER_FLUSH_INTERVAL_US;
    if (due) {
        s_last_flush_us = now_us;
    }
    seismic_recorder_unlock();

    if (!due) {
        return;
    }

    /* This is the bounded ~30 s durability checkpoint. Normal batch writes
     * remain asynchronous; only the periodic checkpoint forces media sync. */
    const esp_err_t err = seismic_recorder_fs_flush(file, true);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Periodic SD checkpoint failed: %s", esp_err_to_name(err));
        seismic_recorder_record_stop_error(
            SEISMIC_RECORDER_STOP_STAGE_FLUSH,
            err,
            SEISMIC_RECORDER_STOP_STAGE_SYNC
        );
    }
}


static esp_err_t seismic_recorder_cache_info_locked(
    seismic_recorder_cache_info_t *info
)
{
    return seismic_recorder_cache_get_info(&s_cache, info);
}


static esp_err_t seismic_recorder_flush_one_dirty_chunk(
    FILE *file,
    bool *did_work
)
{
    if (file == NULL || did_work == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    *did_work = false;

    size_t dirty_count = 0U;
    uint64_t first_session_frame = 0U;

    seismic_recorder_lock();
    esp_err_t err = seismic_recorder_cache_copy_dirty_with_source_indices(
        &s_cache,
        s_batch,
        s_batch_sample_indices,
        SEISMIC_RECORDER_WRITE_STAGING_FRAMES,
        &dirty_count,
        &first_session_frame
    );
    seismic_recorder_unlock();
    if (err != ESP_OK || dirty_count == 0U) {
        return err;
    }

    size_t frames_written = 0U;
    const esp_err_t write_err = seismic_recorder_fs_write_frames(
        file,
        s_batch,
        s_batch_sample_indices,
        dirty_count,
        &frames_written
    );

    uint64_t last_source_frame = 0U;
    if (frames_written > 0U) {
        seismic_recorder_lock();
        err = seismic_recorder_cache_mark_persisted(
            &s_cache,
            first_session_frame,
            frames_written,
            &last_source_frame
        );
        if (err == ESP_OK && s_snapshot.running && file == s_samples_file) {
            s_cursor = last_source_frame;
            s_snapshot.samples_written += frames_written;
        }
        seismic_recorder_unlock();
        if (err != ESP_OK) {
            return err;
        }
        *did_work = true;
    }

    if (write_err != ESP_OK) {
        return write_err;
    }
    if (frames_written != dirty_count) {
        return ESP_FAIL;
    }

    return ESP_OK;
}


#if CONFIG_PB2_REMOTE_STORAGE
static esp_err_t pb2_record_status(uint32_t status)
{
    switch (status) {
        case PB2_FS_OK: return ESP_OK;
        case PB2_FS_NOENT: return ESP_ERR_NOT_FOUND;
        case PB2_FS_NOSPC: return ESP_ERR_NO_MEM;
        case PB2_FS_BUSY: return ESP_ERR_INVALID_STATE;
        case PB2_FS_INVAL: return ESP_ERR_INVALID_ARG;
        default: return ESP_FAIL;
    }
}

/* The remote command mutex serializes START resolution, polling and reattachment.
 * No recorder snapshot or storage lock is held across a USB round trip. */
esp_err_t pb2_remote_record_recover_state(bool *active)
{
    if (active == NULL) return ESP_ERR_INVALID_ARG;
    if (s_remote_record_mutex == NULL) return ESP_ERR_INVALID_STATE;
    const uint32_t generation = pb2_remote_fs_generation();
    if (generation == 0U) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(s_remote_record_mutex, portMAX_DELAY);
    if (pb2_remote_fs_generation() != generation) {
        xSemaphoreGive(s_remote_record_mutex);
        return ESP_ERR_INVALID_STATE;
    }
    seismic_recorder_snapshot_t previous;
    seismic_recorder_lock();
    previous = s_snapshot;
    const bool starting = s_starting;
    const bool stopping = s_stop_requested;
    seismic_recorder_unlock();
    *active = previous.running || starting;
    if (starting) {
        xSemaphoreGive(s_remote_record_mutex);
        return ESP_OK;
    }

    pb2_record_result_t result;
    const seismic_recorder_snapshot_t *target = previous.running ? &previous : NULL;
    esp_err_t err = pb2_record_command(stopping ? PB2_MSG_STOP_ACQUISITION : PB2_MSG_RECORD_QUERY,
                                      target, NULL, &result);
    if (err == ESP_OK && result.status == PB2_FS_NOENT && previous.remote_start_pending && !stopping &&
        !power_control_is_shutdown_requested() && pb2_remote_fs_generation() == generation) {
        err = pb2_record_command(PB2_MSG_START_ACQUISITION, target, &s_remote_start_settings, &result);
    }
    if (err != ESP_OK || pb2_remote_fs_generation() != generation) {
        xSemaphoreGive(s_remote_record_mutex);
        return err != ESP_OK ? err : ESP_ERR_INVALID_STATE;
    }
    err = pb2_record_status(result.status);
    const bool running = err == ESP_OK && result.state == PB2_RECORD_ACTIVE;
    if (!previous.running && !running) {
        xSemaphoreGive(s_remote_record_mutex);
        return err;
    }
    /* An operation in flight on PB2 or a temporary storage fault can recover. */
    if (err != ESP_OK && result.status != PB2_FS_NOENT &&
        (!previous.remote_start_pending || result.status == PB2_FS_BUSY)) {
        xSemaphoreGive(s_remote_record_mutex);
        return err;
    }
    if (running && !previous.running) {
        err = seismic_recorder_lifetime_restore(result.object_id);
        if (err != ESP_OK) {
            *active = true;
            xSemaphoreGive(s_remote_record_mutex);
            return err;
        }
    }
    // RECORD_RESULT carries written frames only. Before releasing the recording
    // lifetime, reconcile the completed session with PB2's elapsed clock and gaps.
    seismic_recorder_session_summary_t terminal;
    const bool have_terminal = !running && err == ESP_OK && result.state == PB2_RECORD_COMPLETED &&
        seismic_recorder_json_read_summary_known_present(result.object_id, result.session_id, &terminal) == ESP_OK &&
        terminal.complete && terminal.samples_written == result.frames && terminal.sample_rate_hz == result.rate &&
        terminal.dropped_frames == result.dropped && pb2_remote_fs_generation() == generation;
    if (!running) {
        if (err == ESP_OK && result.state != PB2_RECORD_COMPLETED) err = ESP_FAIL;
        const esp_err_t release_err = seismic_recorder_lifetime_release();
        if (err == ESP_OK) err = release_err;
    }

    seismic_recorder_lock();
    if (result.status == PB2_FS_OK && result.state != PB2_RECORD_IDLE) {
        memcpy(s_snapshot.object_id, result.object_id, sizeof(s_snapshot.object_id));
        memcpy(s_snapshot.session_id, result.session_id, sizeof(s_snapshot.session_id));
        memcpy(s_snapshot.source_name, "AD7606", sizeof("AD7606"));
        s_snapshot.channel_count = SEISMIC_CHANNEL_COUNT;
        s_snapshot.format_version = SEISMIC_RECORDER_BINARY_VERSION_V2;
        s_snapshot.sample_rate_hz = result.rate;
        s_snapshot.samples_written = result.frames;
        s_snapshot.dropped_frames = result.dropped;
        s_snapshot.source_gap_samples = have_terminal ? terminal.source_gap_samples : 0U;
        s_snapshot.recording_ms = have_terminal && terminal.recording_ms_available
            ? terminal.recording_ms
            : result.frames / result.rate * 1000U + result.frames % result.rate * 1000U / result.rate;
    }
    s_snapshot.running = running;
    s_snapshot.remote_session_epoch = running ? result.epoch : 0U;
    s_snapshot.state = running ? (s_stop_requested ? SEISMIC_RECORDER_STOPPING : SEISMIC_RECORDER_RECORDING)
                               : (err == ESP_OK ? SEISMIC_RECORDER_IDLE : SEISMIC_RECORDER_ERROR);
    s_snapshot.last_error = err;
    s_snapshot.remote_start_pending = false;
    if (running) {
        xEventGroupClearBits(s_events, SEISMIC_RECORDER_EVENT_STOPPED);
    } else {
        s_snapshot.stop_stage = err == ESP_OK ? SEISMIC_RECORDER_STOP_STAGE_COMPLETE :
                                                SEISMIC_RECORDER_STOP_STAGE_ERROR;
        s_snapshot.stop_stage_error = err;
        s_stop_requested = false;
        xEventGroupSetBits(s_events, SEISMIC_RECORDER_EVENT_STOPPED);
    }
    seismic_recorder_unlock();
    *active = running;
    xSemaphoreGive(s_remote_record_mutex);
    return err;
}
#else
esp_err_t pb2_remote_record_recover_state(bool *active)
{
    if (active == NULL) return ESP_ERR_INVALID_ARG;
    *active = false;
    return ESP_ERR_NOT_SUPPORTED;
}
#endif

static void seismic_recorder_task(void *argument)
{
    (void)argument;

    for (;;) {
#if CONFIG_PB2_REMOTE_STORAGE
        seismic_recorder_lock();
        const bool poll_remote = s_snapshot.running;
        seismic_recorder_unlock();
        if (poll_remote) {
            bool active;
            (void)pb2_remote_record_recover_state(&active);
        }
        vTaskDelay(pdMS_TO_TICKS(PB2_RECORD_POLL_MS));
        continue;
#endif
        FILE *file = NULL;
        uint64_t persisted_cursor = 0U;
        uint64_t ingest_cursor = 0U;
        uint64_t stop_target = 0U;
        bool running = false;
        bool stop_requested = false;
        seismic_recorder_stop_stage_t stop_stage;
        seismic_recorder_cache_info_t cache_info = {0};

        seismic_recorder_lock();
        running = s_snapshot.running;
        file = s_samples_file;
        persisted_cursor = s_cursor;
        ingest_cursor = s_ingest_cursor;
        stop_requested = s_stop_requested;
        stop_target = s_stop_target;
        stop_stage = s_snapshot.stop_stage;
        const esp_err_t cache_info_err =
            seismic_recorder_cache_info_locked(&cache_info);
        seismic_recorder_unlock();

        if (running && seismic_recorder_apply_progress_health(stop_stage)) {
            seismic_recorder_observe();
            continue;
        }

        if (!running) {
            vTaskDelay(pdMS_TO_TICKS(SEISMIC_RECORDER_IDLE_DELAY_MS));
            seismic_recorder_observe();
            continue;
        }

        if (cache_info_err != ESP_OK) {
            seismic_recorder_record_stop_error(
                SEISMIC_RECORDER_STOP_STAGE_DRAIN,
                cache_info_err,
                SEISMIC_RECORDER_STOP_STAGE_FLUSH
            );
            seismic_recorder_observe();
            continue;
        }

        /* After drain completion execute one explicit finalization stage per
         * turn. Error shutdown may intentionally bypass dirty RAM data; normal
         * STOP reaches here only after dirty_frames is zero. */
        if (stop_requested && stop_stage != SEISMIC_RECORDER_STOP_STAGE_DRAIN) {
            seismic_recorder_stop_step();
            seismic_recorder_observe();
            taskYIELD();
            continue;
        }

        if (
            stop_requested &&
            ingest_cursor >= stop_target &&
            cache_info.dirty_frames == 0U
        ) {
            seismic_recorder_set_stop_stage(
                SEISMIC_RECORDER_STOP_STAGE_FLUSH
            );
            seismic_recorder_observe();
            taskYIELD();
            continue;
        }

        if (file == NULL) {
            seismic_recorder_record_stop_error(
                SEISMIC_RECORDER_STOP_STAGE_DRAIN,
                ESP_ERR_INVALID_STATE,
                SEISMIC_RECORDER_STOP_STAGE_FLUSH
            );
            seismic_recorder_observe();
            continue;
        }

        bool did_ingest = false;
        bool cache_full = false;
        size_t ingested_frames = 0U;
        seismic_buffer_info_t info = {0};
        uint64_t reported_dropped = 0U;

        /* First rescue new samples from the small realtime ring into PSRAM.
         * No SD/SPI2 operation happens on this path. */
        if (!stop_requested || ingest_cursor < stop_target) {
            uint64_t copy_cursor = ingest_cursor;
            size_t frame_count = 0U;
            uint64_t dropped = 0U;

            const esp_err_t read_err = seismic_buffer_copy_since_with_source_indices(
                &copy_cursor,
                s_batch,
                s_batch_sample_indices,
                SEISMIC_RECORDER_BATCH_FRAMES,
                &frame_count,
                &dropped,
                &info
            );

            if (read_err == ESP_ERR_TIMEOUT) {
                taskYIELD();
                seismic_recorder_observe();
                continue;
            }

            if (read_err != ESP_OK) {
                ESP_LOGE(
                    TAG,
                    "Recorder lost acquisition generation: %s",
                    esp_err_to_name(read_err)
                );
                seismic_recorder_record_stop_error(
                    SEISMIC_RECORDER_STOP_STAGE_DRAIN,
                    read_err,
                    SEISMIC_RECORDER_STOP_STAGE_FLUSH
                );
                seismic_recorder_observe();
                continue;
            }

            size_t allowed_count = frame_count;
            uint64_t effective_dropped = dropped;
            const uint64_t first_frame =
                frame_count > 0U
                    ? copy_cursor - (uint64_t)frame_count + 1U
                    : ingest_cursor + dropped + 1U;

            if (stop_requested) {
                const uint64_t remaining_to_target =
                    stop_target > ingest_cursor
                        ? stop_target - ingest_cursor
                        : 0U;

                if (effective_dropped > remaining_to_target) {
                    effective_dropped = remaining_to_target;
                }

                if (frame_count > 0U) {
                    if (first_frame > stop_target) {
                        allowed_count = 0U;
                    }
                    else {
                        const uint64_t permitted =
                            stop_target - first_frame + 1U;
                        if ((uint64_t)allowed_count > permitted) {
                            allowed_count = (size_t)permitted;
                        }
                    }
                }
            }

            esp_err_t append_err = ESP_OK;
            if (allowed_count > 0U) {
                seismic_recorder_lock();
                append_err = seismic_recorder_cache_append_with_source_indices(
                    &s_cache,
                    first_frame,
                    s_batch,
                    s_batch_sample_indices,
                    allowed_count,
                    effective_dropped
                );
                if (append_err == ESP_OK && s_snapshot.running) {
                    s_ingest_cursor =
                        first_frame + (uint64_t)allowed_count - 1U;
                    s_snapshot.dropped_frames += effective_dropped;
                    s_snapshot.source_gap_samples = s_cache.source_gap_samples;
                    did_ingest = true;
                    ingested_frames = allowed_count;
                }
                seismic_recorder_unlock();
            }
            else if (effective_dropped > 0U) {
                seismic_recorder_lock();
                if (s_snapshot.running) {
                    s_ingest_cursor += effective_dropped;
                    s_snapshot.dropped_frames += effective_dropped;
                    did_ingest = true;
                }
                seismic_recorder_unlock();
            }

            if (append_err == ESP_ERR_NO_MEM) {
                /* Never overwrite dirty data. Flush one old dirty chunk, then
                 * retry the realtime-ring copy from the unchanged cursor. */
                cache_full = true;
            }
            else if (append_err != ESP_OK) {
                seismic_recorder_record_stop_error(
                    SEISMIC_RECORDER_STOP_STAGE_DRAIN,
                    append_err,
                    SEISMIC_RECORDER_STOP_STAGE_FLUSH
                );
                seismic_recorder_observe();
                continue;
            }

            reported_dropped = dropped;
        }
        else {
            /* Still publish useful backlog diagnostics while flushing STOP. */
            seismic_frame_t scratch;
            size_t scratch_count = 0U;
            (void)seismic_buffer_copy_latest(
                &scratch,
                1U,
                &scratch_count,
                &info
            );
        }

        seismic_recorder_lock();
        persisted_cursor = s_cursor;
        ingest_cursor = s_ingest_cursor;
        esp_err_t current_cache_err =
            seismic_recorder_cache_info_locked(&cache_info);
        seismic_recorder_unlock();
        if (current_cache_err != ESP_OK) {
            seismic_recorder_record_stop_error(
                SEISMIC_RECORDER_STOP_STAGE_DRAIN,
                current_cache_err,
                SEISMIC_RECORDER_STOP_STAGE_FLUSH
            );
            seismic_recorder_observe();
            continue;
        }

        const size_t target_batch =
            seismic_recorder_target_batch_frames(
                info.sample_rate_hz > 0U
                    ? info.sample_rate_hz
                    : s_snapshot.sample_rate_hz
            );

        const bool near_capacity =
            cache_info.capacity_frames > SEISMIC_RECORDER_BATCH_FRAMES &&
            cache_info.dirty_frames >=
                cache_info.capacity_frames - SEISMIC_RECORDER_BATCH_FRAMES;
        const bool should_flush =
            cache_info.dirty_frames > 0U &&
            (
                stop_requested ||
                cache_full ||
                near_capacity ||
                cache_info.dirty_frames >= target_batch
            );

        bool did_write = false;
        esp_err_t write_err = ESP_OK;
        if (should_flush) {
            write_err = seismic_recorder_flush_one_dirty_chunk(
                file,
                &did_write
            );
            if (write_err != ESP_OK) {
                ESP_LOGE(
                    TAG,
                    "SD write-behind flush failed: %s",
                    esp_err_to_name(write_err)
                );
                seismic_recorder_record_stop_error(
                    SEISMIC_RECORDER_STOP_STAGE_DRAIN,
                    write_err,
                    SEISMIC_RECORDER_STOP_STAGE_FLUSH
                );
                seismic_recorder_observe();
                continue;
            }
        }

        if (did_write) {
            seismic_recorder_flush_if_due(file);
        }

        bool batch_log_due = false;
        uint64_t total_dropped = 0U;
        uint64_t samples_written = 0U;
        seismic_recorder_lock();
        persisted_cursor = s_cursor;
        ingest_cursor = s_ingest_cursor;
        total_dropped = s_snapshot.dropped_frames;
        samples_written = s_snapshot.samples_written;
        current_cache_err = seismic_recorder_cache_info_locked(&cache_info);
        const int64_t now_us = esp_timer_get_time();
        if (
            current_cache_err == ESP_OK &&
            (did_ingest || did_write || reported_dropped > 0U) &&
            (
                s_last_batch_log_us == 0 ||
                now_us - s_last_batch_log_us >= 1000000LL
            )
        ) {
            s_last_batch_log_us = now_us;
            batch_log_due = true;
        }
        seismic_recorder_unlock();

        if (current_cache_err != ESP_OK) {
            seismic_recorder_record_stop_error(
                SEISMIC_RECORDER_STOP_STAGE_DRAIN,
                current_cache_err,
                SEISMIC_RECORDER_STOP_STAGE_FLUSH
            );
            seismic_recorder_observe();
            continue;
        }

        if (batch_log_due) {
            const uint64_t producer_backlog =
                info.total_frames > ingest_cursor
                    ? info.total_frames - ingest_cursor
                    : 0U;
            ESP_LOGI(
                TAG,
                "RECORDER_CACHE persisted_cursor=%llu ingest_cursor=%llu producer_total=%llu producer_backlog=%llu resident=%u dirty=%u samples_written=%llu dropped_now=%llu total_dropped=%llu stop=%u",
                (unsigned long long)persisted_cursor,
                (unsigned long long)ingest_cursor,
                (unsigned long long)info.total_frames,
                (unsigned long long)producer_backlog,
                (unsigned)cache_info.resident_frames,
                (unsigned)cache_info.dirty_frames,
                (unsigned long long)samples_written,
                (unsigned long long)reported_dropped,
                (unsigned long long)total_dropped,
                stop_requested ? 1U : 0U
            );
        }

        if (did_ingest || did_write) {
            seismic_recorder_observe();
            /* See seismic_recorder_pacing.h: repeat at once only for a real backlog,
             * otherwise block for a tick so lower-priority service tasks and IDLE0 run. */
            if (seismic_recorder_pass_may_repeat_without_blocking(
                    stop_requested,
                    cache_full,
                    ingested_frames,
                    SEISMIC_RECORDER_BATCH_FRAMES,
                    cache_info.dirty_frames,
                    target_batch)) {
                taskYIELD();
            }
            else {
                vTaskDelay(1U);
            }
            continue;
        }

        vTaskDelay(pdMS_TO_TICKS(SEISMIC_RECORDER_BATCH_WAIT_MS));
        seismic_recorder_observe();
    }
}


esp_err_t seismic_recorder_init(void)
{
    if (s_mutex != NULL) {
        return ESP_OK;
    }

#if !CONFIG_PB2_REMOTE_STORAGE
    s_batch = heap_caps_malloc(
        sizeof(*s_batch) * SEISMIC_RECORDER_BATCH_FRAMES,
        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT
    );
    if (s_batch == NULL) {
        ESP_LOGE(
            TAG,
            "Unable to allocate %u-frame recorder batch in PSRAM",
            (unsigned)SEISMIC_RECORDER_BATCH_FRAMES
        );
        return ESP_ERR_NO_MEM;
    }

    s_batch_sample_indices = heap_caps_malloc(
        sizeof(*s_batch_sample_indices) * SEISMIC_RECORDER_BATCH_FRAMES,
        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT
    );
    if (s_batch_sample_indices == NULL) {
        seismic_recorder_free_batch_buffers();
        return ESP_ERR_NO_MEM;
    }

    const size_t requested_cache_bytes =
        (size_t)CONFIG_SEISMIC_RECORDER_PSRAM_CACHE_KB * 1024U;
    s_cache_capacity =
        requested_cache_bytes / sizeof(seismic_recorder_cache_slot_t);
    if (s_cache_capacity < SEISMIC_RECORDER_BATCH_FRAMES) {
        seismic_recorder_free_batch_buffers();
        return ESP_ERR_INVALID_SIZE;
    }

    s_cache_storage = heap_caps_malloc(
        s_cache_capacity * sizeof(*s_cache_storage),
        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT
    );
    if (s_cache_storage == NULL) {
        ESP_LOGE(
            TAG,
            "Unable to allocate recorder write-behind cache: requested=%u KiB",
            (unsigned)CONFIG_SEISMIC_RECORDER_PSRAM_CACHE_KB
        );
        seismic_recorder_free_batch_buffers();
        return ESP_ERR_NO_MEM;
    }

    esp_err_t err = seismic_recorder_cache_init(
        &s_cache,
        s_cache_storage,
        s_cache_capacity
    );
    if (err != ESP_OK) {
        heap_caps_free(s_cache_storage);
        seismic_recorder_free_batch_buffers();
        s_cache_storage = NULL;
        s_cache_capacity = 0U;
        return err;
    }

    if (!storage_manager_is_ready()) {
        heap_caps_free(s_cache_storage);
        seismic_recorder_free_batch_buffers();
        s_cache_storage = NULL;
        s_cache_capacity = 0U;
        return ESP_ERR_INVALID_STATE;
    }
#else
    /* The restore worker initializes the recorder before publishing the generation. */
    const esp_err_t admission = storage_manager_operation_begin();
    if (admission != ESP_OK) return admission;
    storage_manager_operation_end();
#endif

    s_mutex = xSemaphoreCreateMutex();
    if (s_mutex == NULL) {
        heap_caps_free(s_cache_storage);
        seismic_recorder_free_batch_buffers();
        s_cache_storage = NULL;
        s_cache_capacity = 0U;
        return ESP_ERR_NO_MEM;
    }

    s_events = xEventGroupCreate();
    if (s_events == NULL) {
        vSemaphoreDelete(s_mutex);
        s_mutex = NULL;
        heap_caps_free(s_cache_storage);
        seismic_recorder_free_batch_buffers();
        s_cache_storage = NULL;
        s_cache_capacity = 0U;
        return ESP_ERR_NO_MEM;
    }
#if CONFIG_PB2_REMOTE_STORAGE
    s_remote_record_mutex = xSemaphoreCreateMutex();
    if (s_remote_record_mutex == NULL) {
        vEventGroupDelete(s_events);
        vSemaphoreDelete(s_mutex);
        s_events = NULL;
        s_mutex = NULL;
        return ESP_ERR_NO_MEM;
    }
#endif

    memset(&s_profile, 0, sizeof(s_profile));
    memset(&s_snapshot, 0, sizeof(s_snapshot));
    memset(&s_cadence_start, 0, sizeof(s_cadence_start));
    memset(&s_participation, 0, sizeof(s_participation));
    s_snapshot.initialized = true;
    s_snapshot.state = SEISMIC_RECORDER_IDLE;
    s_snapshot.last_error = ESP_OK;
    s_starting = false;
    s_last_batch_log_us = 0;

    xEventGroupSetBits(s_events, SEISMIC_RECORDER_EVENT_STOPPED);

    BaseType_t created = seismic_recorder_task_create(
        seismic_recorder_task,
        "seismic_recorder",
        APP_TASK_STACK_SEISMIC_RECORDER,
        NULL,
        APP_TASK_PRIORITY_SEISMIC_RECORDER,
        &s_task,
        APP_TASK_CORE_SERVICES
    );

    if (created != pdPASS) {
#if CONFIG_PB2_REMOTE_STORAGE
        vSemaphoreDelete(s_remote_record_mutex);
        s_remote_record_mutex = NULL;
#endif
        vEventGroupDelete(s_events);
        vSemaphoreDelete(s_mutex);
        s_events = NULL;
        s_mutex = NULL;
        s_task = NULL;
        heap_caps_free(s_cache_storage);
        seismic_recorder_free_batch_buffers();
        s_cache_storage = NULL;
        s_cache_capacity = 0U;
        return ESP_ERR_NO_MEM;
    }

    ESP_LOGI(
        TAG,
        "Recorder ready on core %d; batch=%u frames, write-behind=%u frames/%u KiB, write threshold=%u ms",
        APP_TASK_CORE_SERVICES,
        (unsigned)SEISMIC_RECORDER_BATCH_FRAMES,
        (unsigned)s_cache_capacity,
        (unsigned)CONFIG_SEISMIC_RECORDER_PSRAM_CACHE_KB,
        (unsigned)SEISMIC_RECORDER_WRITE_PERIOD_MS
    );

    return ESP_OK;
}


/*
 * MAX-118/MAX-165/MAX-444: evaluate the Record-button gate
 * (recording_gate_evaluate(), MAX-165 -- at least 3 currently ASSIGNED
 * REMOTE pods, all reporting accepted/leveled orientation) allows it, then
 * run a completed Channel Sounding geometry cycle that places every one of
 * them in 3D relative to MAIN, and persist that geometry onto the object
 * being recorded. Exactly 3 assigned pods is allowed but planar/2D-only
 * (logged as a warning, matching the WebUI's required warning text); fewer
 * fewer than 3 or any assigned pod not yet level is reported in session
 * metadata. MAX-444 can bypass that admission requirement; see
 * recording_gate.h for the diagnostic decision table this reuses (shared with
 * MAX-170's post-recording method-availability policy, so both always
 * agree). See seismic_recorder_geometry_policy.h for the pure geometry
 * mapping logic and the documented MAIN-altitude-is-fixed-at-zero caveat.
 */
static esp_err_t seismic_recorder_prepare_geometry(
    const char *object_id,
    seismic_recorder_session_participation_t *participation,
    object_store_cs_pairs_t *session_cs_pairs,
    uint64_t start_uptime_ms,
    recording_gate_result_t *gate_result_out
)
{
    if (participation == NULL || session_cs_pairs == NULL || gate_result_out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    nrf_topology_leveling_summary_t leveling;
    esp_err_t err = nrf_topology_service_get_leveling_summary(&leveling);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "START rejected: topology leveling summary unavailable err=%s", esp_err_to_name(err));
        return ESP_ERR_INVALID_STATE;
    }

    const recording_gate_result_t gate =
        recording_gate_evaluate(leveling.assigned_count, leveling.accepted_count);
    *gate_result_out = gate;
    if (!gate.start_allowed) {
        ESP_LOGE(
            TAG,
            "START rejected: %s (assigned=%u accepted=%u)",
            recording_gate_decision_reason(gate.decision),
            (unsigned)leveling.assigned_count,
            (unsigned)leveling.accepted_count
        );
        return gate.decision == RECORDING_GATE_BLOCKED_INSUFFICIENT_REMOTES
            ? ESP_ERR_NOT_FOUND
            : ESP_ERR_INVALID_STATE;
    }
    if (gate.bypassed) {
        return ESP_OK;
    }
    if (gate.decision == RECORDING_GATE_ALLOWED_PLANAR_2D) {
        ESP_LOGW(TAG, "START: %s", recording_gate_planar_warning(gate.decision));
    }

    uint32_t limits[NRF_TOPOLOGY_REMOTE_COUNT] = {0};
    object_store_profile_t *cable_profile = malloc(sizeof(*cable_profile));
    if (cable_profile == NULL) return ESP_ERR_NO_MEM;
    err = object_store_get_profile(object_id, cable_profile);
    if (err == ESP_OK) {
        for (size_t i = 0U; i < OBJECT_STORE_POD_COUNT; ++i) {
            const float length = cable_profile->cable_lengths_m[i];
            if (!isfinite(length) || length <= 0.0f || length > (float)INT32_MAX / 1000.0f) {
                err = ESP_ERR_INVALID_ARG;
                break;
            }
            limits[i] = (uint32_t)((double)length * 1000.0 + 0.5);
        }
    }
    free(cable_profile);
    if (err != ESP_OK) return err;

    nrf_topology_snapshot_t topology;
    nrf_topology_ranging_result_t frozen_ranging = {0};
    nrf_cs_cycle_snapshot_t cycle;
    memset(&cycle, 0, sizeof(cycle));
    err = nrf_topology_service_get_snapshot(&topology);
    if (err != ESP_OK) return err;
    if (nrf_topology_service_get_accepted_ranging_result(
            object_id, &topology, start_uptime_ms, &frozen_ranging) != ESP_OK) {
        ESP_LOGE(TAG, "START rejected: confirmed geometry unavailable or changed");
        return ESP_ERR_INVALID_STATE;
    }
    if (frozen_ranging.pair_count > NRF_CS_MAX_PAIRS) {
        ESP_LOGE(TAG, "START rejected: confirmed geometry has %u pairs", (unsigned)frozen_ranging.pair_count);
        return ESP_ERR_INVALID_STATE;
    }
    const bool independent = frozen_ranging.layout_source == NRF_LAYOUT_MANUAL ||
        frozen_ranging.layout_source == NRF_LAYOUT_APRILTAG;
    cycle.complete = true;
    cycle.result = NRF_CS_AUTHORITY_COMPLETE;
    cycle.membership_generation = frozen_ranging.membership_generation;
    cycle.pair_count = frozen_ranging.pair_count;
    seismic_recorder_geometry_apply_cs_pairs(frozen_ranging.pairs, cycle.pair_count, session_cs_pairs);
    if (independent) {
        /* Keep raw observations in session_cs_pairs. They are not constraints on the accepted survey. */
        cycle.pair_count = 0U;
    } else if (frozen_ranging.geometry.range_offset_manual) {
        if (frozen_ranging.geometry.node_count == 0U || frozen_ranging.geometry.node_count > NRF_CS_MAX_NODES) {
            ESP_LOGE(TAG, "START rejected: range offset for %u nodes", (unsigned)frozen_ranging.geometry.node_count);
            return ESP_ERR_INVALID_STATE;
        }
        nrf_geometry_node_input_t offset_nodes[NRF_CS_MAX_NODES];
        for (size_t i = 0U; i < frozen_ranging.geometry.node_count; ++i) {
            offset_nodes[i] = (nrf_geometry_node_input_t){
                .node_id = frozen_ranging.geometry.nodes[i].node_id,
                .z_mm = frozen_ranging.geometry.nodes[i].z_mm,
            };
        }
        for (size_t i = 0U; i < cycle.pair_count; ++i) {
            if (frozen_ranging.pairs[i].state == NRF_CS_PAIR_CABLE_EXCEEDED)
                frozen_ranging.pairs[i].state = NRF_CS_PAIR_VALID;
        }
        if (!nrf_geometry_range_offset_apply(frozen_ranging.pairs, cycle.pair_count, offset_nodes,
                                              frozen_ranging.geometry.node_count,
                                              frozen_ranging.geometry.range_offset_mm, cycle.pairs)) {
            ESP_LOGE(TAG, "START rejected: range offset could not be applied");
            return ESP_ERR_INVALID_STATE;
        }
    } else {
        memcpy(cycle.pairs, frozen_ranging.pairs, cycle.pair_count * sizeof(cycle.pairs[0]));
    }

    /* With MAIN: every MAIN edge within its cable. Without MAIN (REMOTE_ONLY): every pair within the sum of its two cables. */
    if (!independent) err = seismic_recorder_geometry_check_cable_pairs(&topology, cycle.pairs, cycle.pair_count, limits);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "START rejected: a measured distance is longer than its cable err=0x%x", (unsigned)err);
        return err;
    }

    seismic_recorder_geometry_channel_status_t channels[NRF_TOPOLOGY_REMOTE_COUNT];
    memset(channels, 0, sizeof(channels));
    for (uint8_t channel = 0U; channel < NRF_TOPOLOGY_REMOTE_COUNT; ++channel) {
        if (topology.remotes[channel].state != NRF_TOPOLOGY_NODE_ASSIGNED) {
            continue;
        }
        nrf_remote_sensor_cache_t cache;
        if (nrf_topology_service_get_sensor_snapshot(channel, &cache) != ESP_OK) {
            continue;
        }
        if (!cache.response_valid || !cache.topology_current) {
            continue;
        }
        channels[channel].sensor_valid = true;
        channels[channel].height_reference_valid =
            cache.sensor.reference_state == NRF_UPSTREAM_REFERENCE_VALID;
        channels[channel].height_reference_generation = cache.sensor.reference_generation;
        channels[channel].relative_z_mm = cache.sensor.relative_z_mm;
        channels[channel].leveled =
            cache.sensor.orientation_state == NRF_UPSTREAM_ORIENTATION_STATE_ACCEPTED;
        channels[channel].source_sample_uptime_ms = cache.sensor.sample_complete_uptime_ms;
        channels[channel].esp_receipt_uptime_ms = cache.esp_receipt_uptime_ms;
    }

    device_status_snapshot_t device_status = {0};
    seismic_recorder_geometry_main_reference_t main_reference = {0};
    if (device_status_get_snapshot(&device_status) == ESP_OK) {
        main_reference.valid =
            device_status.main.height_reference.state == DEVICE_MAIN_HEIGHT_REFERENCE_VALID;
        main_reference.generation = device_status.main.height_reference.generation;
        main_reference.relative_z_mm = device_status.main.height_reference.relative_z_mm;
        main_reference.environment_valid = device_status.main.bmp280_valid;
        main_reference.pressure_pa = device_status.main.pressure_pa;
        main_reference.temperature_mc = device_status.main.temperature_mc;
    }
    if (frozen_ranging.main_height_reference_generation != 0U &&
        (!main_reference.valid || main_reference.generation != frozen_ranging.main_height_reference_generation)) {
        ESP_LOGE(TAG, "START rejected: confirmed height reference changed");
        return ESP_ERR_INVALID_STATE;
    }

    /* Z comes from the heights the placement step settled, where it settled them for this MAIN reference. */
    if (main_reference.valid) {
        for (uint8_t channel = 0U; channel < NRF_TOPOLOGY_REMOTE_COUNT; ++channel) {
            if (topology.remotes[channel].state != NRF_TOPOLOGY_NODE_ASSIGNED) continue;
            channels[channel].placement_height_valid = nrf_topology_service_get_placement_height_mm(
                topology.remotes[channel].node_id, main_reference.generation,
                &channels[channel].placement_height_mm);
        }
    }

    nrf_geometry_node_input_t inputs[NRF_GEOMETRY_MAX_NODES];
    size_t input_count = 0U;
    seismic_recorder_geometry_z_provenance_t z_provenance = {0};
    err = seismic_recorder_geometry_build_inputs(
        &topology, channels, &main_reference, SEISMIC_RECORDER_GEOMETRY_Z_POLICY,
        inputs, NRF_GEOMETRY_MAX_NODES, &input_count, &z_provenance
    );
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "START rejected: could not build geometry inputs err=%s", esp_err_to_name(err));
        return err;
    }
    if (z_provenance.fallback_reason[0] != '\0') {
        ESP_LOGW(TAG, "barometric-relative Z fell back to planar: %s", z_provenance.fallback_reason);
    }

    nrf_geometry_solution_t solution = {0};
    if (input_count != frozen_ranging.geometry.node_count || input_count > NRF_GEOMETRY_MAX_NODES) {
        ESP_LOGE(TAG, "START rejected: %u nodes present, confirmed geometry has %u", (unsigned)input_count,
            (unsigned)frozen_ranging.geometry.node_count);
        return ESP_ERR_INVALID_STATE;
    }
    solution.node_count = input_count;
    solution.max_residual_mm = frozen_ranging.geometry.max_residual_mm;
    solution.inconsistent_pair_count = frozen_ranging.geometry.inconsistent_pair_count;
    solution.refined = frozen_ranging.geometry.refined;
    solution.refine_iterations = frozen_ranging.geometry.refine_iterations;
    for (size_t i = 0U; i < input_count; ++i) {
        const nrf_topology_ranging_node_t *accepted = NULL;
        for (size_t j = 0U; j < frozen_ranging.geometry.node_count; ++j) {
            if (frozen_ranging.geometry.nodes[j].node_id == inputs[i].node_id) {
                if (accepted != NULL) {
                    ESP_LOGE(TAG, "START rejected: confirmed geometry lists node %u twice", (unsigned)inputs[i].node_id);
                    return ESP_ERR_INVALID_STATE;
                }
                accepted = &frozen_ranging.geometry.nodes[j];
            }
        }
        if (accepted == NULL) {
            ESP_LOGE(TAG, "START rejected: confirmed geometry has no node %u", (unsigned)inputs[i].node_id);
            return ESP_ERR_INVALID_STATE;
        }
        /*
         * The heights were settled at placement and frozen with the accepted ranging; they are not recomputed here.
         * A live difference is only reported (it never blocks a recording).
         */
        /* Planar input Z is a placeholder, including after barometer fallback. */
        if (z_provenance.effective_policy == SEISMIC_RECORDER_GEOMETRY_Z_BAROMETRIC_RELATIVE &&
            accepted->z_mm != inputs[i].z_mm) {
            ESP_LOGW(TAG, "START: node %u height differs from the confirmed one (confirmed=%" PRId32 " input=%" PRId32 " mm); using the confirmed height",
                     (unsigned)accepted->node_id, accepted->z_mm, inputs[i].z_mm);
        }
        solution.nodes[i] = (nrf_geometry_node_position_t){
            .node_id = accepted->node_id, .solved = accepted->solved,
            .x_mm = accepted->x_mm, .y_mm = accepted->y_mm, .z_mm = accepted->z_mm,
            .residual_mm = accepted->residual_mm, .uncertainty_mm = accepted->uncertainty_mm};
    }

    ESP_LOGI(
        TAG,
        "CS geometry: refined=%d iterations=%u max_residual_mm=%" PRId32,
        solution.refined ? 1 : 0,
        (unsigned)solution.refine_iterations,
        solution.max_residual_mm
    );

    const uint64_t computed_at_ms = frozen_ranging.accepted_revision_ms;
    object_store_geometry_t geometry;
    seismic_recorder_geometry_apply_solution(
        &solution, &topology, channels, computed_at_ms, &geometry);

    if (!seismic_recorder_geometry_all_assigned_pods_computed(&topology, &geometry)) {
        ESP_LOGE(TAG, "START rejected: geometry incomplete for one or more assigned pods");
        return ESP_ERR_INVALID_STATE;
    }

    if (!seismic_recorder_geometry_solution_consistent(&solution)) {
        for (size_t i = 0U; i < solution.node_count && i < NRF_GEOMETRY_MAX_NODES; ++i) {
            const nrf_geometry_node_position_t *node = &solution.nodes[i];
            if (node->solved && !nrf_geometry_position_uncertainty_acceptable(node->uncertainty_mm)) {
                ESP_LOGE(TAG, "START rejected: CS geometry uncertain node=%u uncertainty_mm=%" PRId32,
                    (unsigned)node->node_id, node->uncertainty_mm);
                return ESP_ERR_INVALID_STATE;
            }
        }
        ESP_LOGE(
            TAG,
            "START rejected: CS geometry inconsistent max_residual_mm=%" PRId32 " inconsistent_pairs=%u",
            solution.max_residual_mm,
            (unsigned)solution.inconsistent_pair_count
        );
        return ESP_ERR_INVALID_STATE;
    }

    /* Match ranging: the radius from MAIN is bounded by the cable; without MAIN the origin is a REMOTE and there is none. */
    nrf_cs_node_id_t cable_bad_node = 0U;
    err = seismic_recorder_geometry_check_cable_radius(
        &topology, &geometry, cycle.pairs, cycle.pair_count, limits, &cable_bad_node);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "START rejected: node %u is farther from MAIN than its cable err=0x%x",
            (unsigned)cable_bad_node, (unsigned)err);
        return err;
    }

    err = object_store_set_geometry(object_id, &geometry);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "START rejected: could not persist geometry err=%s", esp_err_to_name(err));
        return err;
    }

    err = seismic_recorder_geometry_build_participation(
        &topology,
        &geometry,
        &z_provenance,
        participation
    );
    if (err != ESP_OK) {
        return err;
    }

    seismic_recorder_geometry_provenance_t *solver_provenance =
        &participation->geometry_provenance;
    solver_provenance->available = true;
    solver_provenance->range_offset_mm = frozen_ranging.geometry.range_offset_mm;
    solver_provenance->range_offset_manual = frozen_ranging.geometry.range_offset_manual;
    snprintf(solver_provenance->solver, sizeof(solver_provenance->solver), "%s",
        independent ? "confirmed_xyz" : "nrf_geometry_solver");
    snprintf(
        solver_provenance->solver_version,
        sizeof(solver_provenance->solver_version),
        "%s",
        independent ? "1" : NRF_GEOMETRY_SOLVER_VERSION
    );
    solver_provenance->refined = solution.refined;
    solver_provenance->refine_iterations = solution.refine_iterations;
    const uint32_t ranging_topology_generation = frozen_ranging.topology_generation;
    solver_provenance->topology_generation = ranging_topology_generation;
    solver_provenance->cs_membership_generation = cycle.membership_generation;
    solver_provenance->main_height_reference_generation =
        main_reference.valid ? main_reference.generation : 0U;
    snprintf(
        solver_provenance->ranging_source,
        sizeof(solver_provenance->ranging_source),
        "%s", frozen_ranging.layout_source == NRF_LAYOUT_MANUAL ? "MANUAL_CAL" :
             frozen_ranging.layout_source == NRF_LAYOUT_APRILTAG ? "APRILTAG_LAYOUT" :
             frozen_ranging.layout_source == NRF_LAYOUT_CONFIRMED_CS ? "CHANNEL_SOUNDING" : "workflow_ranging"
    );
    /* Kept only for REMOTE_ONLY: a MAIN session is written exactly as before and reads as the old MAIN-origin geometry. */
    if (frozen_ranging.topology_mode == NRF_TOPOLOGY_MODE_REMOTE_ONLY) {
        snprintf(solver_provenance->topology_mode, sizeof(solver_provenance->topology_mode), "remote_only");
        solver_provenance->anchor_known = true;
        solver_provenance->anchor_node_id = frozen_ranging.anchor_node_id;
    }
    solver_provenance->start_uptime_ms = start_uptime_ms;
    const int setup_id_length = snprintf(
        solver_provenance->setup_id,
        sizeof(solver_provenance->setup_id),
        "%" PRIu64 "-%" PRIu32 "-%" PRIu32 "-%u",
        computed_at_ms,
        ranging_topology_generation,
        cycle.membership_generation,
        (unsigned)solver_provenance->main_height_reference_generation
    );
    if (setup_id_length < 0 || setup_id_length >= (int)sizeof(solver_provenance->setup_id)) {
        return ESP_ERR_INVALID_SIZE;
    }

    for (size_t pod_index = 0U; pod_index < OBJECT_STORE_POD_COUNT; ++pod_index) {
        seismic_recorder_pod_participation_t *pod = &participation->pods[pod_index];
        const seismic_recorder_geometry_channel_status_t *channel = &channels[pod_index];
        pod->source_sample_uptime_ms = channel->source_sample_uptime_ms;
        pod->esp_receipt_uptime_ms = channel->esp_receipt_uptime_ms;
        pod->height_reference_generation = channel->height_reference_generation;
        if (channel->sensor_valid && channel->esp_receipt_uptime_ms <= start_uptime_ms) {
            pod->source_age_at_start_known = true;
            pod->source_age_ms_at_start =
                start_uptime_ms - channel->esp_receipt_uptime_ms;
        }
    }

    /*
     * MAX-148: persist the raw CS pair evidence behind this same solve,
     * best-effort -- a WebUI placement-confidence view is strictly less
     * important than the recording itself, so a failure here logs and
     * continues rather than rejecting START (unlike the geometry write
     * above, which the recording gate's own admission promise depends on).
     */
    const esp_err_t cs_pairs_err = object_store_set_cs_pairs(object_id, session_cs_pairs);
    if (cs_pairs_err != ESP_OK) {
        ESP_LOGW(TAG, "Could not persist CS pair evidence err=%s", esp_err_to_name(cs_pairs_err));
    }

    /* Set last: seismic_recorder_geometry_build_participation() above starts from a clean struct.
     * A confirmed geometry may exclude pairs the solver did not need; the session says which (shown, never blocking). */
    participation->diagnostic.excluded_pair_count = 0U;
    for (size_t i = 0U; i < cycle.pair_count; ++i) {
        if (cycle.pairs[i].state == NRF_CS_PAIR_VALID ||
            participation->diagnostic.excluded_pair_count >= SEISMIC_RECORDER_DIAGNOSTIC_MAX_EXCLUDED_PAIRS) continue;
        participation->diagnostic.excluded_pairs[participation->diagnostic.excluded_pair_count][0] = cycle.pairs[i].node_a;
        participation->diagnostic.excluded_pairs[participation->diagnostic.excluded_pair_count][1] = cycle.pairs[i].node_b;
        ++participation->diagnostic.excluded_pair_count;
    }
    participation->diagnostic.partial_geometry = participation->diagnostic.excluded_pair_count > 0U;

    return ESP_OK;
}


#if CONFIG_PB2_REMOTE_STORAGE
/* Report wall time at each boundary, including failed RPCs. Never log payloads. */
static void log_record_start_stage(const char *stage, int64_t *previous_us, esp_err_t result)
{
    const int64_t now = esp_timer_get_time();
    const int64_t elapsed = now - *previous_us;
    *previous_us = now;
    ESP_LOGI(TAG, "START_STAGE stage=%s elapsed_us=%lld result=%d", stage, (long long)elapsed, (int)result);
}
#endif

esp_err_t seismic_recorder_start(
    const char *object_id
)
{
    if (object_id == NULL || object_id[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }
    const uint64_t start_uptime_ms = (uint64_t)(esp_timer_get_time() / 1000);

    if (s_mutex == NULL || s_events == NULL) {
        ESP_LOGE(
            TAG,
            "START rejected: recorder is not initialized mutex=%s events=%s",
            s_mutex != NULL ? "ready" : "missing",
            s_events != NULL ? "ready" : "missing"
        );
        return ESP_ERR_INVALID_STATE;
    }

    seismic_acquisition_snapshot_t acquisition;
    esp_err_t err = seismic_acquisition_get_snapshot(&acquisition);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "START rejected: acquisition snapshot failed err=%s", esp_err_to_name(err));
        return ESP_ERR_INVALID_STATE;
    }
#if CONFIG_PB2_REMOTE_STORAGE
    pb2_record_result_t remote;
    err = pb2_record_command(PB2_MSG_RECORD_QUERY, NULL, NULL, &remote);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "START rejected: PB2 did not answer err=%s", esp_err_to_name(err));
        return err;
    }
    if (remote.status != PB2_FS_OK) {
        ESP_LOGE(TAG, "START rejected: PB2 storage status=%u", (unsigned)remote.status);
        return pb2_record_status(remote.status);
    }
    if (remote.state == PB2_RECORD_ACTIVE) {
        ESP_LOGE(TAG, "START rejected: PB2 is already recording");
        return ESP_ERR_INVALID_STATE;
    }
#if CONFIG_PB2_ADC_OWNER_BEAGLE
    /* Latch the next recording rate once, including retries and metadata. */
    acquisition.sample_rate_hz = seismic_acquisition_get_sample_rate();
#endif
    if ((acquisition.input_range_v != 5.0f && acquisition.input_range_v != 10.0f) ||
        acquisition.sample_rate_hz == 0U || acquisition.oversampling_ratio == 0U) {
        ESP_LOGE(TAG, "START rejected: ADC settings rate=%u oversampling=%u range_mv=%u",
            (unsigned)acquisition.sample_rate_hz, (unsigned)acquisition.oversampling_ratio,
            (unsigned)(acquisition.input_range_v * 1000.0f));
        return ESP_ERR_INVALID_STATE;
    }
    pb2_record_start_settings_t requested_settings = {
        .rate = acquisition.sample_rate_hz,
        .oversampling = acquisition.oversampling_ratio,
        .full_scale_mv = (uint32_t)(acquisition.input_range_v * 1000.0f),
    };
    acquisition.source_name = "AD7606";
#else
    err = seismic_recorder_start_validate_acquisition(&acquisition);
    if (err != ESP_OK) {
        if (!acquisition.running) {
            ESP_LOGE(
                TAG,
                "START rejected: acquisition task is not running source=%s presence=%s serial=%s",
                acquisition.source_name != NULL ? acquisition.source_name : "UNKNOWN",
                acquisition.source_healthy ? "healthy" : "stale",
                acquisition.serial_suspicious ? "suspicious" : "not-suspicious"
            );
        }
        else if (acquisition.sample_rate_hz == 0U) {
            ESP_LOGE(
                TAG,
                "START rejected: acquisition task has zero sample rate source=%s",
                acquisition.source_name != NULL ? acquisition.source_name : "UNKNOWN"
            );
        }
        else if (!acquisition.latest_valid || acquisition.samples == 0U) {
            ESP_LOGE(
                TAG,
                "START rejected: no successful acquisition sample yet source=%s latest_valid=%s samples=%llu",
                acquisition.source_name != NULL ? acquisition.source_name : "UNKNOWN",
                acquisition.latest_valid ? "yes" : "no",
                (unsigned long long)acquisition.samples
            );
        }
        else {
            ESP_LOGE(
                TAG,
                "START rejected: acquisition sample is not fresh source=%s samples=%llu last_sample_us=%lld now_us=%lld",
                acquisition.source_name != NULL ? acquisition.source_name : "UNKNOWN",
                (unsigned long long)acquisition.samples,
                (long long)acquisition.last_sample_timestamp_us,
                (long long)esp_timer_get_time()
            );
        }
        return err;
    }
    if (!acquisition.source_healthy || acquisition.serial_suspicious) {
        ESP_LOGW(
            TAG,
            "START continuing with acquisition task running: presence=%s serial=%s pattern=%s",
            acquisition.source_healthy ? "healthy" : "stale",
            acquisition.serial_suspicious ? "suspicious" : "not-suspicious",
            acquisition.serial_pattern != NULL ? acquisition.serial_pattern : "UNKNOWN"
        );
    }
#endif

    object_store_profile_t *profile = malloc(sizeof(*profile));
    if (profile == NULL) {
        return ESP_ERR_NO_MEM;
    }

    /*
     * MAX-166: fetch the profile *after* the geometry solve, not before.
     * seismic_recorder_prepare_geometry() calls object_store_set_geometry()
     * internally; fetching the profile first would freeze the session's
     * metadata with the object's stale pre-solve geometry (or none at all)
     * instead of the geometry this exact recording actually solved.
     */
    seismic_recorder_session_participation_t participation = {0};
    object_store_cs_pairs_t session_cs_pairs = {0};
    recording_gate_result_t recording_gate = {0};
    err = seismic_recorder_prepare_geometry(
        object_id, &participation, &session_cs_pairs, start_uptime_ms,
        &recording_gate
    );
    if (err != ESP_OK) {
        free(profile);
        return err;
    }

#if !CONFIG_PB2_REMOTE_STORAGE
    participation.diagnostic.available = true;
    participation.diagnostic.source_suspicious = acquisition.serial_suspicious;
    participation.diagnostic.source_unhealthy = !acquisition.source_healthy;
#endif
    participation.recording_gate.available = true;
    participation.recording_gate.gate_bypassed = recording_gate.bypassed;
    participation.recording_gate.assigned_remote_count =
        (uint8_t)recording_gate.assigned_count;
    participation.recording_gate.accepted_remote_count =
        (uint8_t)recording_gate.accepted_count;
    participation.recording_gate.leveling_state =
        recording_gate.assigned_count == 0U
            ? SEISMIC_RECORDER_LEVELING_NO_REMOTES
            : recording_gate.accepted_count >= recording_gate.assigned_count
                ? SEISMIC_RECORDER_LEVELING_ALL_ACCEPTED
                : SEISMIC_RECORDER_LEVELING_INCOMPLETE;

    err = object_store_get_profile(object_id, profile);
    if (err != ESP_OK) {
        free(profile);
        return err;
    }
    /* Freeze the completed cycle in the session copy even if the best-effort
     * object-store write failed and the reloaded live profile is stale. */
    if (recording_gate.bypassed) {
        /* A prior object's solved geometry must not masquerade as this
         * session's geometry when the remote-count gate was bypassed. */
        memset(&profile->geometry, 0, sizeof(profile->geometry));
    }
    profile->cs_pairs = session_cs_pairs;
    seismic_recorder_lock();
    if (s_calibrating || s_starting || s_snapshot.running || s_samples_file != NULL) {
        ESP_LOGE(
            TAG,
            "START rejected: recorder busy starting=%s running=%s file=%s",
            s_starting ? "yes" : "no",
            s_snapshot.running ? "yes" : "no",
            s_samples_file != NULL ? "open" : "closed"
        );
        seismic_recorder_unlock();
        free(profile);
        return ESP_ERR_INVALID_STATE;
    }
#if CONFIG_PB2_REMOTE_STORAGE && CONFIG_APP_SPLIT_SENSOR_I2C && CONFIG_PB2_ADC_OWNER_BEAGLE && !CONFIG_APP_PB2_BENCH_WITHOUT_BOARD
    pb2_preview_get_correction(&requested_settings.correction);
    if (requested_settings.correction.valid && requested_settings.full_scale_mv != 5000U) {
        seismic_recorder_unlock();
        free(profile);
        return ESP_ERR_INVALID_STATE;
    }
#endif
    s_starting = true;
    seismic_recorder_unlock();

    char session_id[SEISMIC_RECORDER_SESSION_ID_SIZE] = "";
    FILE *file = NULL;
    uint16_t format_version = 0U;

    ESP_LOGI(TAG, "Preparing session for object=%s", object_id);

#if CONFIG_PB2_REMOTE_STORAGE
    int64_t stage_us = (int64_t)start_uptime_ms * 1000;
    log_record_start_stage("prepare", &stage_us, ESP_OK);
#endif
    err = seismic_recorder_fs_create_session(
        object_id,
        &acquisition,
        SEISMIC_CHANNEL_COUNT,
        session_id,
        &file,
        &format_version
    );
#if CONFIG_PB2_REMOTE_STORAGE
    log_record_start_stage("create_session", &stage_us, err);
#endif
    if (err != ESP_OK) {
        free(profile);
        seismic_recorder_set_start_error(err);
        return err;
    }

    seismic_recorder_snapshot_t initial_snapshot;
    memset(&initial_snapshot, 0, sizeof(initial_snapshot));
    initial_snapshot.initialized = true;
    initial_snapshot.running = true;
    initial_snapshot.state = SEISMIC_RECORDER_RECORDING;
    initial_snapshot.stop_stage = SEISMIC_RECORDER_STOP_STAGE_NONE;
    initial_snapshot.stop_error_stage = SEISMIC_RECORDER_STOP_STAGE_NONE;
    initial_snapshot.sample_rate_hz = acquisition.sample_rate_hz;
    initial_snapshot.channel_count = SEISMIC_CHANNEL_COUNT;
    initial_snapshot.format_version = format_version;
    initial_snapshot.last_error = ESP_OK;
    initial_snapshot.stop_stage_error = ESP_OK;

    snprintf(initial_snapshot.object_id, sizeof(initial_snapshot.object_id), "%s", object_id);
    snprintf(initial_snapshot.session_id, sizeof(initial_snapshot.session_id), "%s", session_id);
    snprintf(
        initial_snapshot.source_name,
        sizeof(initial_snapshot.source_name),
        "%s",
        acquisition.source_name != NULL ? acquisition.source_name : "UNKNOWN"
    );

    err = seismic_recorder_json_write_metadata(
        profile,
        &initial_snapshot,
        "recording",
        &participation
    );
#if CONFIG_PB2_REMOTE_STORAGE
    log_record_start_stage("metadata", &stage_us, err);
#endif
    if (err != ESP_OK) {
        free(profile);
        seismic_recorder_discard_uncommitted_session(
            object_id,
            session_id,
            file
        );
        seismic_recorder_set_start_error(err);
        return err;
    }

    seismic_recorder_search_volume_t search_volume = {0};
    const esp_err_t search_volume_status = s_prepare_search_volume != NULL
        ? s_prepare_search_volume(object_id, session_id, &search_volume)
        : ESP_FAIL;

#if CONFIG_PB2_REMOTE_STORAGE
    log_record_start_stage("search_volume", &stage_us, search_volume_status);
    xSemaphoreTake(s_remote_record_mutex, portMAX_DELAY);
    log_record_start_stage("record_lock", &stage_us, ESP_OK);
    s_remote_start_settings = requested_settings;
    err = pb2_record_command(PB2_MSG_START_ACQUISITION, &initial_snapshot, &s_remote_start_settings, &remote);
    log_record_start_stage("pb2_start_rpc", &stage_us, err);
    const bool unconfirmed = err != ESP_OK;
    if (!unconfirmed && remote.status != PB2_FS_OK) {
        err = pb2_record_status(remote.status);
        xSemaphoreGive(s_remote_record_mutex);
        if (remote.state == PB2_RECORD_IDLE &&
            (remote.status == PB2_FS_NOSPC || remote.status == PB2_FS_BUSY ||
             remote.status == PB2_FS_INVAL)) {
            seismic_recorder_discard_uncommitted_session(object_id, session_id, NULL);
        }
        seismic_recorder_set_start_error(err);
        free(profile);
        return err;
    }
    if (!unconfirmed && remote.state != PB2_RECORD_ACTIVE) {
        xSemaphoreGive(s_remote_record_mutex);
        seismic_recorder_set_start_error(ESP_FAIL);
        free(profile);
        return ESP_FAIL;
    }
    seismic_recorder_lock();
    s_snapshot = initial_snapshot;
    s_snapshot.remote_start_pending = unconfirmed;
    if (!unconfirmed) {
        s_snapshot.sample_rate_hz = remote.rate;
        s_snapshot.remote_session_epoch = remote.epoch;
    }
    s_active_search_volume = search_volume;
    s_active_search_volume_status = search_volume_status;
    s_starting = false;
    s_stop_requested = false;
    xEventGroupClearBits(s_events, SEISMIC_RECORDER_EVENT_STOPPED);
    seismic_recorder_unlock();
    xSemaphoreGive(s_remote_record_mutex);
    free(profile);
    ESP_LOGI(TAG, "PocketBeagle session %s/%s %s", object_id, session_id,
             unconfirmed ? "awaiting START confirmation" : "recording");
    return ESP_OK;
#endif

    /* Session setup may itself use SD. Capture the scheduler baseline directly
     * before the source cursor census so the cadence evidence is scoped to the
     * same recording boundary. Missing evidence never becomes a synthetic 0. */
    seismic_acquisition_snapshot_t boundary_acquisition = {0};
    seismic_recorder_cadence_t cadence_start = {0};
    if (seismic_acquisition_get_snapshot(&boundary_acquisition) == ESP_OK) {
        cadence_start = seismic_recorder_cadence_snapshot(&boundary_acquisition);
    }

    seismic_frame_t scratch;
    size_t scratch_count = 0U;
    seismic_buffer_info_t buffer_info;
    err = seismic_buffer_copy_latest(
        &scratch,
        1U,
        &scratch_count,
        &buffer_info
    );
    if (err != ESP_OK) {
        free(profile);
        seismic_recorder_discard_uncommitted_session(
            object_id,
            session_id,
            file
        );
        seismic_recorder_set_start_error(err);
        return err;
    }

    const int64_t started_us = esp_timer_get_time();

    seismic_recorder_lock();
    if (s_snapshot.running || s_samples_file != NULL) {
        s_starting = false;
        seismic_recorder_unlock();
        free(profile);
        seismic_recorder_discard_uncommitted_session(
            object_id,
            session_id,
            file
        );
        return ESP_ERR_INVALID_STATE;
    }

    seismic_recorder_cache_reset(&s_cache);
    s_active_search_volume = search_volume;
    s_active_search_volume_status = search_volume_status == ESP_ERR_NOT_FOUND ? ESP_FAIL : search_volume_status;
    s_snapshot = initial_snapshot;
    s_cadence_start = cadence_start;
    s_profile = *profile;
    s_participation = participation;
    s_samples_file = file;
    s_ingest_cursor = buffer_info.total_frames;
    s_cursor = buffer_info.total_frames;
    s_stop_target = s_ingest_cursor;
    s_stop_requested = false;
    s_last_batch_log_us = started_us;
    s_started_us = started_us;
    s_last_flush_us = started_us;
    s_starting = false;

    xEventGroupClearBits(s_events, SEISMIC_RECORDER_EVENT_STOPPED);
    seismic_recorder_unlock();
    free(profile);

    if (recording_gate.bypassed) {
        ESP_LOGW(
            TAG,
            "RECORDING_GATE_BYPASS reason=%s assigned=%u leveling=%d",
            recording_gate_bypass_reason(recording_gate.decision),
            (unsigned)recording_gate.assigned_count,
            recording_gate.accepted_count >= recording_gate.assigned_count ? 1 : 0
        );
    }

    ESP_LOGI(
        TAG,
        "Recording %s/%s at %lu Hz from source cursor %llu; PSRAM cache=%u frames, SD threshold=%u frames",
        object_id,
        session_id,
        (unsigned long)acquisition.sample_rate_hz,
        (unsigned long long)buffer_info.total_frames,
        (unsigned)s_cache_capacity,
        (unsigned)seismic_recorder_target_batch_frames(acquisition.sample_rate_hz)
    );

    return ESP_OK;
}


static bool recorder_matches_session_locked(const char *object_id, const char *session_id)
{
    return session_id == NULL || (s_snapshot.state == SEISMIC_RECORDER_RECORDING &&
        strcmp(s_snapshot.object_id, object_id) == 0 && strcmp(s_snapshot.session_id, session_id) == 0);
}

static esp_err_t stop_recording(const char *object_id, const char *session_id)
{
    if (s_mutex == NULL || s_events == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    seismic_recorder_lock();
    if (!recorder_matches_session_locked(object_id, session_id)) {
        seismic_recorder_unlock();
        return ESP_ERR_INVALID_STATE;
    }
    if (!s_snapshot.running) {
        seismic_recorder_unlock();
        return ESP_OK;
    }
    if (s_stop_requested) {
        seismic_recorder_unlock();
        return ESP_OK;
    }
#if CONFIG_PB2_REMOTE_STORAGE
    s_stop_requested = true;
    s_snapshot.state = SEISMIC_RECORDER_STOPPING;
    s_snapshot.stop_stage = SEISMIC_RECORDER_STOP_STAGE_DRAIN;
    seismic_recorder_unlock();
    return ESP_OK;
#endif
    seismic_recorder_unlock();

    seismic_frame_t scratch;
    size_t scratch_count = 0U;
    seismic_buffer_info_t info = {0};
    const esp_err_t info_err = seismic_buffer_copy_latest(
        &scratch,
        1U,
        &scratch_count,
        &info
    );

    /* Read the cumulative cadence immediately after the stop census. The
     * recorder worker has not been told to finalize yet, so the delta is stored
     * before metadata can be committed. A few extra scheduler ticks can only
     * widen the evidence window; they cannot hide a collapsed period. */
    seismic_acquisition_snapshot_t boundary_acquisition = {0};
    seismic_recorder_cadence_t cadence_end = {0};
    if (seismic_acquisition_get_snapshot(&boundary_acquisition) == ESP_OK) {
        cadence_end = seismic_recorder_cadence_snapshot(&boundary_acquisition);
    }

    seismic_recorder_lock();
    if (!recorder_matches_session_locked(object_id, session_id)) {
        seismic_recorder_unlock();
        return ESP_ERR_INVALID_STATE;
    }
    if (!s_snapshot.running) {
        seismic_recorder_unlock();
        return ESP_OK;
    }
    if (s_stop_requested) {
        seismic_recorder_unlock();
        return ESP_OK;
    }

    s_stop_requested = true;
    s_snapshot.state = SEISMIC_RECORDER_STOPPING;
    s_snapshot.stop_stage = SEISMIC_RECORDER_STOP_STAGE_DRAIN;
    s_snapshot.stop_error_stage = SEISMIC_RECORDER_STOP_STAGE_NONE;
    s_snapshot.stop_stage_error = ESP_OK;
    s_stop_target =
        info_err == ESP_OK && info.total_frames >= s_ingest_cursor
            ? info.total_frames
            : s_ingest_cursor;
    seismic_recorder_cadence_delta(
        &s_cadence_start,
        &cadence_end,
        &s_snapshot.cadence
    );
    const uint64_t target = s_stop_target;
    const uint64_t ingest_cursor = s_ingest_cursor;
    const uint64_t persisted_cursor = s_cursor;
    const seismic_recorder_cadence_t cadence = s_snapshot.cadence;
    seismic_recorder_unlock();

    const uint64_t backlog =
        info.total_frames > ingest_cursor
            ? info.total_frames - ingest_cursor
            : 0U;
    ESP_LOGI(
        TAG,
        "STOP_REQUEST stage=drain persisted=%llu ingest=%llu target=%llu producer_total=%llu buffered=%u producer_backlog=%llu info_err=%s cadence_available=%u collapsed_periods=%llu",
        (unsigned long long)persisted_cursor,
        (unsigned long long)ingest_cursor,
        (unsigned long long)target,
        (unsigned long long)info.total_frames,
        (unsigned)info.buffered_frames,
        (unsigned long long)backlog,
        esp_err_to_name(info_err),
        cadence.available ? 1U : 0U,
        (unsigned long long)cadence.collapsed_periods
    );

    return ESP_OK;
}


esp_err_t seismic_recorder_stop(void)
{
    return stop_recording(NULL, NULL);
}

esp_err_t seismic_recorder_stop_session(const char *object_id, const char *session_id)
{
    if (object_id == NULL || session_id == NULL || object_id[0] == '\0' || session_id[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }
    return stop_recording(object_id, session_id);
}

esp_err_t seismic_recorder_wait_for_stop(void)
{
    if (s_mutex == NULL || s_events == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    seismic_recorder_lock();
    const bool running = s_snapshot.running;
    const bool stopping =
        s_stop_requested ||
        s_snapshot.state == SEISMIC_RECORDER_STOPPING;
    const esp_err_t current_error = s_snapshot.last_error;
    seismic_recorder_unlock();

    if (!running) {
        return current_error;
    }

    if (!stopping) {
        return ESP_ERR_INVALID_STATE;
    }

    const EventBits_t stopped_bits = xEventGroupWaitBits(
        s_events,
        SEISMIC_RECORDER_EVENT_STOPPED,
        pdFALSE,
        pdTRUE,
        pdMS_TO_TICKS(APP_STOP_TIMEOUT_RECORDING_MS)
    );
    if ((stopped_bits & SEISMIC_RECORDER_EVENT_STOPPED) == 0U) {
#if CONFIG_PB2_REMOTE_STORAGE
        return ESP_ERR_TIMEOUT;
#endif
        seismic_recorder_record_stop_error(
            SEISMIC_RECORDER_STOP_STAGE_DRAIN,
            ESP_ERR_TIMEOUT,
            SEISMIC_RECORDER_STOP_STAGE_FLUSH
        );
        return ESP_ERR_TIMEOUT;
    }

    seismic_recorder_snapshot_t snapshot;
    const esp_err_t err = seismic_recorder_get_snapshot(&snapshot);
    return err == ESP_OK ? snapshot.last_error : err;
}


void seismic_recorder_set_search_volume_prepare(seismic_recorder_search_volume_prepare_t prepare)
{
    s_prepare_search_volume = prepare;
}


esp_err_t seismic_recorder_get_active_search_volume(
    const char *object_id, const char *session_id, seismic_recorder_search_volume_t *out
)
{
    if (object_id == NULL || session_id == NULL || out == NULL) return ESP_ERR_INVALID_ARG;
    if (s_mutex == NULL) return ESP_ERR_NOT_FOUND;

    esp_err_t err = ESP_ERR_NOT_FOUND;
    seismic_recorder_lock();
    if (s_snapshot.running && strcmp(object_id, s_snapshot.object_id) == 0 &&
        strcmp(session_id, s_snapshot.session_id) == 0) {
        *out = s_active_search_volume;
        err = s_active_search_volume_status;
    }
    seismic_recorder_unlock();
    return err;
}


esp_err_t seismic_recorder_get_snapshot(
    seismic_recorder_snapshot_t *snapshot
)
{
    if (snapshot == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    if (s_mutex == NULL) {
        memset(snapshot, 0, sizeof(*snapshot));
        return ESP_ERR_INVALID_STATE;
    }

    seismic_recorder_lock();
    seismic_recorder_copy_snapshot_locked(snapshot);
    seismic_recorder_unlock();
    return ESP_OK;
}


bool seismic_recorder_is_recording_object(
    const char *object_id
)
{
    if (object_id == NULL || s_mutex == NULL) {
        return false;
    }

    seismic_recorder_lock();
    const bool matches =
        s_snapshot.running &&
        strcmp(s_snapshot.object_id, object_id) == 0;
    seismic_recorder_unlock();
    return matches;
}


bool seismic_recorder_cache_contains_session_range(
    const char *object_id,
    const char *session_id,
    uint64_t first_session_frame,
    uint64_t frame_count
)
{
    if (
        object_id == NULL ||
        session_id == NULL ||
        s_mutex == NULL
    ) {
        return false;
    }

    seismic_recorder_lock();
    const bool matches =
        strcmp(s_snapshot.object_id, object_id) == 0 &&
        strcmp(s_snapshot.session_id, session_id) == 0 &&
        seismic_recorder_cache_contains_range(
            &s_cache,
            first_session_frame,
            frame_count
        );
    seismic_recorder_unlock();
    return matches;
}


esp_err_t seismic_recorder_cache_copy_session_range(
    const char *object_id,
    const char *session_id,
    uint64_t first_session_frame,
    seismic_frame_t *frames,
    size_t frame_count
)
{
    if (
        object_id == NULL ||
        session_id == NULL ||
        frames == NULL ||
        frame_count == 0U ||
        s_mutex == NULL
    ) {
        return ESP_ERR_INVALID_ARG;
    }

    seismic_recorder_lock();
    esp_err_t err = ESP_ERR_NOT_FOUND;
    if (
        strcmp(s_snapshot.object_id, object_id) == 0 &&
        strcmp(s_snapshot.session_id, session_id) == 0
    ) {
        err = seismic_recorder_cache_copy_range(
            &s_cache,
            first_session_frame,
            frames,
            frame_count
        );
    }
    seismic_recorder_unlock();
    return err;
}


esp_err_t seismic_recorder_list_sessions(
    const char *object_id,
    seismic_recorder_session_summary_t *sessions,
    size_t max_sessions,
    size_t *session_count
)
{
    if (s_mutex == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    return seismic_recorder_fs_list_sessions(
        object_id,
        sessions,
        max_sessions,
        session_count
    );
}

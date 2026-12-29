#include "workflow_service.h"

#include <stdlib.h>
#include <stdio.h>
#include <stdatomic.h>
#include <math.h>
#include <string.h>

#include "app_tick.h"
#include "app_task_config.h"
#include "app_stop_timeout_config.h"
#include "device_status.h"
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "localization_config.h"
#if defined(CONFIG_APP_TEST_RECORDING_SCENARIO) && CONFIG_APP_TEST_RECORDING_SCENARIO
#include "app_test_recording_scenario.h"
#endif
#include "localization_job.h"
#include "localization_archive_capacity.h"
#include "localization_material_presets.h"
#include "main_barometer.h"
#include "measurement_service.h"
#include "seismic_recorder.h"
#include "nrf_baro_altitude.h"
#include "nrf_topology_service.h"
#include "workflow_ranging_budget.h"
#include "object_service.h"
#include "object_store.h"
#include "ranging_radio_pause.h"
#include "cJSON.h"
#include "geo_cal_service.h"

#define WORKFLOW_CALIBRATION_TIMEOUT_MS 15000U
/*
 * A REMOTE that cannot take the IMU calibration command (its sensor session is busy, e.g. still finishing
 * the height-reference refresh) drops it and says so only in its own TWIS log; the I2C write is ACKed.
 * 2026-10-31: G1 stayed imu=pending until the timeout. The command is repeated at this interval for the
 * nodes that have not answered; a node that already runs a capture refuses the repeat as busy, harmlessly.
 */
#define WORKFLOW_CALIBRATION_IMU_RETRY_MS 3000U
/* How long a new RANGING start waits for a cancelled run to wind down before it is reported as failed. */
#define WORKFLOW_RANGING_RESTART_WAIT_MS 10000U
/* The Wi-Fi radio is switched off before the nodes range (3 s of notice + the stop); if it does not go off by then the
 * measurement starts anyway, with the radio on, rather than not at all. */
#define WORKFLOW_RANGING_RADIO_WAIT_MS 25000U
/* One sample per WORKFLOW_PLACEMENT_MIN_SAMPLE_GAP_MS at most, so the window can never hold more than this. */
#define WORKFLOW_PLACEMENT_HISTORY_MAX_SAMPLES 32U
_Static_assert(
    WORKFLOW_PLACEMENT_HISTORY_MAX_SAMPLES >=
        WORKFLOW_PLACEMENT_WINDOW_MS / WORKFLOW_PLACEMENT_MIN_SAMPLE_GAP_MS + 2U,
    "the placement history must hold a whole window of samples");
_Static_assert(
    WORKFLOW_PLACEMENT_RECENT_SAMPLES * 2U <= WORKFLOW_PLACEMENT_MIN_SAMPLES,
    "the recent samples must be a minority of the minimum window");
/* While on a placement step each node's stability state is logged this often, and at once on a change. */
#define WORKFLOW_PLACEMENT_LOG_PERIOD_MS 2000U
/*
 * device_status_try_get_snapshot() takes its lock without waiting, so a poll that lands while a writer holds
 * it gets nothing. MAIN's last good status is reused for this long rather than wiping every node's history.
 */
#define WORKFLOW_PLACEMENT_MAIN_HOLD_MS 1000U
#define WORKFLOW_SERVICE_POLL_STACK_BYTES 8192U
#define WORKFLOW_CALC_SETTINGS_MAX_JSON_DEPTH 8U
#define WORKFLOW_SERVICE_STATUS_REFRESH_MS 2000U
#define WORKFLOW_SERVICE_POLL_TASK_PRIORITY 1U
#define WORKFLOW_ASYNC_QUEUE_DEPTH 4U
#define WORKFLOW_CALC_MATERIAL_ID_SIZE 24U

/*
 * 8 KiB is the fixed Xtensa budget for the deepest branch: poll task (48 B) ->
 * poll (32 B) -> async dispatch (80 B) -> command (144 B) -> calculation start
 * (112 B), then an SD settings read, cJSON parse (depth capped at 8), config
 * parse, or job submit. Large poll snapshots and object data are in PSRAM
 * scratch. workflow_snapshot_t is a caller-owned output, never a poll-task local.
 */
static const char *TAG = "WORKFLOW";

typedef struct {
    workflow_calibration_snapshot_t status;
    bool active;
    uint8_t remote_count;
    uint8_t channels[WORKFLOW_MAX_REMOTE_NODES];
    uint8_t node_ids[WORKFLOW_MAX_REMOTE_NODES];
    uint64_t started_ms;
    uint64_t imu_request_ms;
} workflow_calibration_run_t;

typedef struct {
    uint64_t timestamp_ms;
    /* The blind time of the history (MAIN's barometer out) when this sample was stored: it did not age since. */
    uint64_t blind_at_insert_ms;
    int64_t height_rel_main_mm;
} workflow_placement_sample_t;

/*
 * What the window says about one node, in millimetres; the same numbers are logged and drive the verdict.
 * Hampel filter, then the mean: samples farther than 3 sigma from the median are outliers (sigma = 1.4826 times
 * the median absolute deviation, never below WORKFLOW_PLACEMENT_SIGMA_FLOOR_MM), and the height is the mean of
 * the others. That keeps the accuracy of a mean on ordinary noise (a median is a quarter less efficient there)
 * and is not moved by a stray reading. If more than one in eight samples is an outlier the window is not one
 * disturbance but a node that moves or a sensor that is unwell: nothing is dropped and the spread of all samples
 * decides.
 */
typedef struct {
    int64_t center_mm;
    int32_t sigma_mm;   /* standard deviation of the samples used */
    int32_t u95_mm;     /* 95 % half-width of the centre: 2 * sigma / sqrt(n used) */
    int32_t shift_mm;   /* |median of the newest samples - centre| */
    uint8_t outliers;   /* samples dropped by the Hampel filter */
} workflow_placement_stats_t;

typedef struct {
    bool node_valid;
    uint8_t node_id;
    bool vertical_known;
    bool vertical;
    uint16_t generation;
    uint64_t last_sample_ms;
    bool last_sample_valid;
    /* Time spent while MAIN's barometer was blind inside the grace: it does not count towards a sample's age. */
    uint64_t blind_total_ms;
    bool reason_logged;
    workflow_placement_reason_t logged_reason;
    size_t sample_count;
    workflow_placement_stats_t stats;
    workflow_placement_sample_t samples[WORKFLOW_PLACEMENT_HISTORY_MAX_SAMPLES];
} workflow_placement_history_t;

typedef struct {
    workflow_placement_snapshot_t status;
    workflow_placement_history_t history[WORKFLOW_MAX_CALIBRATION_NODES];
    bool main_cached;
    uint64_t main_cached_ms;
    bool main_baro_seen;
    uint64_t main_baro_last_valid_ms;
    uint64_t last_poll_ms;
    device_main_status_t main_cache;
    uint64_t next_log_ms;
} workflow_placement_run_t;

typedef struct {
    bool active;
    bool orphaned;
    bool restart_pending;
    bool radio_wait;            /* waiting for the Wi-Fi radio to go off; the nodes have not been started yet */
    uint64_t started_at_ms;
    uint64_t restart_deadline_ms;
    uint64_t radio_deadline_ms;
} workflow_ranging_run_t;

typedef enum {
    WORKFLOW_ASYNC_COMMAND = 0,
    WORKFLOW_ASYNC_MATERIAL_SAVE,
} workflow_async_kind_t;

typedef struct {
    uint32_t seq;
    workflow_async_kind_t kind;
    workflow_command_t command;
    bool has_generation;
    uint32_t expected_generation;
    workflow_command_params_t distance;
    char material_id[WORKFLOW_CALC_MATERIAL_ID_SIZE];
    uint32_t custom_v_mps;
    uint32_t custom_sigma_mps;
    bool has_range;
    uint32_t range_min_mps;
    uint32_t range_max_mps;
} workflow_async_command_t;

typedef struct {
    workflow_layout_t layout;
    uint64_t retry_started_ms;
    uint64_t retry_updated_ms;
    uint64_t draft_since_ms;
    bool draft_changed;
    bool draft_motion;
    bool draft_blocked;
    nrf_topology_snapshot_t layout_members;
    nrf_topology_placement_heights_t layout_heights;
    int32_t layout_height_bound_mm[NRF_TOPOLOGY_REMOTE_COUNT]; /* indexed by node ID minus one */
    seismic_recorder_tag_layout_t tags;
    device_status_snapshot_t device;
    localization_job_status_t job_status;
    localization_calculate_config_t calculation_config;
    nrf_topology_snapshot_t topology;
    nrf_remote_sensor_cache_t remote_sensor;
    nrf_topology_ranging_progress_t ranging_progress;
    nrf_topology_ranging_result_t accepted_ranging;
    object_store_profile_t ranging_object;
    object_store_cs_pairs_t ranging_pairs;
    workflow_calibration_node_t old_calibration_nodes[WORKFLOW_MAX_CALIBRATION_NODES];
} workflow_poll_scratch_t;

static SemaphoreHandle_t s_mutex;
static SemaphoreHandle_t s_async_enqueue_mutex;
static QueueHandle_t s_async_queue;
static TaskHandle_t s_poll_task;
static SemaphoreHandle_t s_poll_stop_ack;
static atomic_bool s_poll_stop_requested;
static atomic_uint_least32_t s_poll_missed_deadlines;
static bool s_poll_join_pending;
static atomic_bool s_poll_hwm_after_first_calculation;
static bool s_poll_first_calculation_seen;
typedef enum {
    WORKFLOW_LIFECYCLE_STOPPED = 0,
    WORKFLOW_LIFECYCLE_STARTING,
    WORKFLOW_LIFECYCLE_RUNNING,
    WORKFLOW_LIFECYCLE_STOPPING,
    WORKFLOW_LIFECYCLE_DRAINING,
    WORKFLOW_LIFECYCLE_RETRY_REQUIRED,
} workflow_lifecycle_t;

static atomic_int s_lifecycle = WORKFLOW_LIFECYCLE_STOPPED;
static atomic_uint s_active_users = 0U;

static bool workflow_service_enter_mutating(workflow_lifecycle_t *observed_state)
{
    atomic_fetch_add_explicit(&s_active_users, 1U, memory_order_seq_cst);
    const workflow_lifecycle_t state =
        (workflow_lifecycle_t)atomic_load_explicit(&s_lifecycle, memory_order_seq_cst);
    if (observed_state != NULL) *observed_state = state;
    if (state == WORKFLOW_LIFECYCLE_RUNNING) return true;
    atomic_fetch_sub_explicit(&s_active_users, 1U, memory_order_seq_cst);
    return false;
}

static bool workflow_service_enter_reader(workflow_lifecycle_t *observed_state)
{
    atomic_fetch_add_explicit(&s_active_users, 1U, memory_order_seq_cst);
    const workflow_lifecycle_t state =
        (workflow_lifecycle_t)atomic_load_explicit(&s_lifecycle, memory_order_seq_cst);
    if (observed_state != NULL) *observed_state = state;
    if (state == WORKFLOW_LIFECYCLE_RUNNING ||
        state == WORKFLOW_LIFECYCLE_STOPPING ||
        state == WORKFLOW_LIFECYCLE_RETRY_REQUIRED) {
        return true;
    }
    atomic_fetch_sub_explicit(&s_active_users, 1U, memory_order_seq_cst);
    return false;
}

static void workflow_service_leave_user(void)
{
    atomic_fetch_sub_explicit(&s_active_users, 1U, memory_order_seq_cst);
}

static bool workflow_service_running_locked(workflow_lifecycle_t *observed_state)
{
    const workflow_lifecycle_t state =
        (workflow_lifecycle_t)atomic_load_explicit(&s_lifecycle, memory_order_seq_cst);
    if (observed_state != NULL) *observed_state = state;
    return state == WORKFLOW_LIFECYCLE_RUNNING;
}

static bool workflow_service_readable_locked(workflow_lifecycle_t *observed_state)
{
    const workflow_lifecycle_t state =
        (workflow_lifecycle_t)atomic_load_explicit(&s_lifecycle, memory_order_seq_cst);
    if (observed_state != NULL) *observed_state = state;
    return state == WORKFLOW_LIFECYCLE_RUNNING ||
           state == WORKFLOW_LIFECYCLE_STOPPING ||
           state == WORKFLOW_LIFECYCLE_RETRY_REQUIRED;
}
static bool s_recorder_reconciliation_armed;
static uint8_t s_assigned_remotes;
static char s_active_object_id[OBJECT_STORE_ID_SIZE];
/* Protected by the workflow mutex. Keep evidence across a radio pause or a
 * retired draft, separate from the only pairs eligible for confirmation. */
static workflow_range_history_t s_range_history[WORKFLOW_RANGE_HISTORY_DEPTH];
static char s_range_session[SEISMIC_RECORDER_SESSION_ID_SIZE];
static uint32_t s_session_sample_rate_hz;
static char s_session_id[SEISMIC_RECORDER_SESSION_ID_SIZE];
static uint32_t s_async_next_seq;
static size_t s_async_queue_occupancy;
static workflow_service_queue_stats_t s_async_queue_stats;
static workflow_last_async_t s_last_async;
static workflow_last_material_save_t s_last_material_save;
static bool s_placement_ready;
static bool s_has_scan;
static bool s_scan_storage_available;
static bool s_scan_cache_valid;
static uint64_t s_scan_cache_updated_ms;
static workflow_step_t s_scan_cache_step;
static char s_scan_cache_object_id[OBJECT_STORE_ID_SIZE];
static char s_scan_cache_session_id[SEISMIC_RECORDER_SESSION_ID_SIZE];
static bool s_calc_settings_ready;
static bool s_calc_settings_cache_valid;
static uint64_t s_calc_settings_cache_updated_ms;
static char s_calc_settings_cache_object_id[OBJECT_STORE_ID_SIZE];
static char s_calc_material[WORKFLOW_CALC_MATERIAL_ID_SIZE];
static bool s_calc_velocity_range_set;
static float s_calc_velocity_range_min_mps;
static float s_calc_velocity_range_max_mps;
static uint32_t s_calculation_job_id;
/* What the last finished calculation found about the channels; cleared when the next one starts. */
static workflow_channel_health_t s_channel_health;
static uint32_t s_orphaned_job_id;
static workflow_core_t s_core;
static workflow_service_placement_ready_fn s_placement_ready_predicate;
static void *s_placement_ready_context;
static EXT_RAM_BSS_ATTR workflow_calibration_run_t s_calibration;
static EXT_RAM_BSS_ATTR workflow_placement_run_t s_placement;
static EXT_RAM_BSS_ATTR workflow_ranging_run_t s_ranging;
static EXT_RAM_BSS_ATTR workflow_poll_scratch_t s_poll_scratch;

static workflow_command_result_t workflow_service_command_locked(
    workflow_command_t command,
    const workflow_command_params_t *params
);
static void workflow_service_process_async_locked(void);
static void workflow_service_refresh_calc_settings_locked(uint64_t now_ms);
static void workflow_service_mark_calculation_orphaned_locked(void);
static BaseType_t workflow_service_create_poll_task(TaskHandle_t *task_out);
static void workflow_service_poll_task(void *argument);


static void workflow_service_record_async_enqueue(bool accepted)
{
    if (accepted) {
        ++s_async_queue_occupancy;
        if (s_async_queue_stats.peak_occupancy < s_async_queue_occupancy) {
            s_async_queue_stats.peak_occupancy = (uint32_t)s_async_queue_occupancy;
        }
    } else if (s_async_queue_stats.overflow_count < UINT32_MAX) {
        ++s_async_queue_stats.overflow_count;
    }
}


static BaseType_t workflow_service_receive_async(workflow_async_command_t *item)
{
    if (
        item == NULL || s_async_enqueue_mutex == NULL ||
        xSemaphoreTake(s_async_enqueue_mutex, 0U) != pdTRUE
    ) {
        return pdFALSE;
    }
    const BaseType_t received = xQueueReceive(s_async_queue, item, 0U);
    if (received == pdTRUE && s_async_queue_occupancy > 0U) {
        --s_async_queue_occupancy;
    }
    xSemaphoreGive(s_async_enqueue_mutex);
    return received;
}

/*
 * Time budget of one pair, from the bench logs of 2026-11-02:
 *  - 500 ms per attempt (12:55 MAIN, 12:57 REMOTE): all 18 of 18 attempts were cut in SECURING; the radio needed
 *    171..484 ms (median 255) just to connect, so security had 16..329 ms and never finished.
 *  - 4000 ms per attempt, one attempt per direction (14:05 ESP log, nRF events): 11 of 12 attempts measured, and a whole
 *    attempt (connect, security, MTU, RAS discovery, CS configuration, the procedure, the estimate) took 1277..1598 ms
 *    (median 1324). The twelfth, node 1 -> node 2, failed by itself after 388 ms with a security error (status 9), not
 *    by the budget.
 * The budget is 1.5 times the longest attempt measured. The six pairs came out 1.49..2.05 m with confidence 1000, but the
 * two directions of a pair differed by 3, 16, 116, 164 and 1193 mm (two samples cannot tell which one is wrong), and the
 * geometry stayed unsolved for node 4 (geometry_unsolved:4): several samples per direction give a median that drops
 * such a sample. Three samples (15:56 run, 6 pairs) still left pairs whose directions differed by metres, so nine are
 * taken (owner decision after the audit of that run). The slot of an execution
 * is GO skew + (samples + attempts - 1) * (budget + gap) and the slots run one after another.
 * Bench 2026-11-02 (19:55 ESP32, 20:12 and 20:22 nRF): with no spare try the first failed attempt (4 of 24 were
 * pairing failures, status 9 in SECURING; one had confidence 499 against the 500 limit) ended its whole direction,
 * and only 1 series of 6 reached nine samples. One spare try (max_attempts 2, owner decision) is the most the bus
 * allows with some margin: the I2C bus is silent for the whole cycle and sensor_bus_quiet_begin() refuses more than
 * 600000 ms. Slot 300 + 10 x 2550 = 25800 ms; 4 nodes (12 executions) 329 s, 5 nodes (20 executions) 537.5 s. Three
 * tries would leave 11 s on 5 nodes, four do not start at all.
 * Those slots are the worst case, not the time the cycle takes: with relay_order the executions form a chain (each
 * reflector is the next initiator), the initiator that finishes drops the link with a release reason, and the next one
 * starts at once. The ESP32 stops waiting when MAIN, the last reflector, reports the end. A release that does not arrive
 * only means that node waits for its slot.
 */

/* WORKFLOW_RANGING_PAIR_BUDGET_MS and the relaxed budget for smaller networks: see workflow_ranging_budget.h. */
static const nrf_cs_policy_t s_workflow_ranging_policy = {
    .pair_timeout_ms = WORKFLOW_RANGING_PAIR_BUDGET_MS,
    .max_attempts = 2U,
    /* A node reports 400 for a distance nothing else confirms, which is the usual reading on the bench. Below 500 the
     * result is still shown as weak; see NRF_GEOMETRY_SOLID_CONFIDENCE. */
    .min_confidence = 400U,
    .samples_per_pair = 9U,
    .full_rotation = true,
    /* Each execution starts as soon as the previous one lets go; the slots above are only the worst case. */
    .relay_order = true,
    /* A distance from one direction cannot be cross-checked; it is not published as a valid pair (CS-QUALITY-04). */
    .require_both_directions = true,
};

static bool workflow_service_lock(void)
{
    return s_mutex != NULL && xSemaphoreTake(s_mutex, portMAX_DELAY) == pdTRUE;
}

static void workflow_service_unlock(void)
{
    (void)xSemaphoreGive(s_mutex);
}

static bool workflow_service_placement_ready(void)
{
    return s_placement.status.all_stable &&
        (s_placement_ready_predicate == NULL ||
         s_placement_ready_predicate(s_placement_ready_context));
}

static void workflow_service_copy_string(char *target, size_t capacity, const char *source)
{
    if (target == NULL || capacity == 0U) return;
    (void)snprintf(target, capacity, "%s", source != NULL ? source : "");
}

static bool workflow_service_calc_settings_depth_ok(const char *json)
{
    size_t depth = 0U;
    bool in_string = false;
    bool escaped = false;
    if (json == NULL) return false;

    for (const char *cursor = json; *cursor != '\0'; ++cursor) {
        const char value = *cursor;
        if (in_string) {
            if (escaped) escaped = false;
            else if (value == '\\') escaped = true;
            else if (value == '"') in_string = false;
            continue;
        }
        if (value == '"') {
            in_string = true;
        } else if (value == '{' || value == '[') {
            if (++depth > WORKFLOW_CALC_SETTINGS_MAX_JSON_DEPTH) return false;
        } else if (value == '}' || value == ']') {
            if (depth == 0U) return false;
            --depth;
        }
    }
    return !in_string && depth == 0U;
}

/* Called only while s_mutex is held; settings are a flat scalar schema. */
static esp_err_t workflow_service_parse_calc_settings_locked(
    const char *json,
    uint32_t *budget_ms_out,
    localization_calculate_config_t *config_out,
    char material_out[WORKFLOW_CALC_MATERIAL_ID_SIZE],
    bool *velocity_range_present_out
)
{
    if (velocity_range_present_out != NULL) *velocity_range_present_out = false;
    if (json == NULL || budget_ms_out == NULL) return ESP_ERR_INVALID_ARG;
    if (!workflow_service_calc_settings_depth_ok(json)) return ESP_ERR_INVALID_RESPONSE;
    cJSON *root = cJSON_Parse(json);
    if (root == NULL) return ESP_ERR_INVALID_RESPONSE;
    localization_calculate_config_t *config = config_out != NULL
        ? config_out : &s_poll_scratch.calculation_config;
    const esp_err_t err = localization_config_from_json(
        root, config, budget_ms_out);
    if (err == ESP_OK && material_out != NULL) {
        workflow_service_copy_string(material_out, WORKFLOW_CALC_MATERIAL_ID_SIZE,
            config->material[0] != '\0' ? config->material : "custom");
    }
    if (err == ESP_OK && velocity_range_present_out != NULL) {
        *velocity_range_present_out =
            cJSON_GetObjectItemCaseSensitive(root, "velocity_range") != NULL;
    }
    cJSON_Delete(root);
    return err;
}

static uint64_t workflow_service_now_ms(void)
{
    const int64_t now_us = esp_timer_get_time();
    return now_us > 0 ? (uint64_t)now_us / UINT64_C(1000) : 0U;
}

static bool workflow_service_step_has_session(workflow_step_t step)
{
    return step == WORKFLOW_STEP_RECORDING || step == WORKFLOW_STEP_STOPPING ||
        step == WORKFLOW_STEP_RECORD_ERROR || step == WORKFLOW_STEP_STOPPED ||
        step == WORKFLOW_STEP_CALCULATING || step == WORKFLOW_STEP_RESULT;
}

static void workflow_service_update_session_locked(
    esp_err_t measurement_err,
    const measurement_service_snapshot_t *measurement
)
{
    if (!workflow_service_step_has_session(s_core.step)) {
        if (s_session_id[0] != '\0') {
            s_session_id[0] = '\0';
            s_scan_cache_valid = false;
            s_has_scan = false;
        }
        return;
    }
    if (measurement_err != ESP_OK || measurement == NULL ||
        strcmp(measurement->object_id, s_active_object_id) != 0 ||
        measurement->session_id[0] == '\0') {
        return;
    }
    const bool recording = s_core.step == WORKFLOW_STEP_RECORDING &&
        (measurement->state == MEASUREMENT_SERVICE_STARTING ||
         measurement->state == MEASUREMENT_SERVICE_RECORDING);
    const bool reviewing = s_core.step != WORKFLOW_STEP_RECORDING &&
        measurement->state == MEASUREMENT_SERVICE_REVIEW;
    if (recording || reviewing) {
        if (strcmp(s_session_id, measurement->session_id) != 0) {
            s_scan_cache_valid = false;
            s_has_scan = false;
        }
        s_session_sample_rate_hz = measurement->session_sample_rate_hz;
        workflow_service_copy_string(s_session_id, sizeof(s_session_id), measurement->session_id);
    }
}

static void workflow_service_refresh_calc_settings_locked(uint64_t now_ms)
{
    const bool object_changed = strcmp(s_calc_settings_cache_object_id, s_active_object_id) != 0;
    if (!s_calc_settings_cache_valid || object_changed ||
        now_ms - s_calc_settings_cache_updated_ms >= WORKFLOW_SERVICE_STATUS_REFRESH_MS) {
        s_calc_settings_ready = false;
        s_calc_material[0] = '\0';
        s_calc_velocity_range_set = false;
        s_calc_velocity_range_min_mps = 0.0f;
        s_calc_velocity_range_max_mps = 0.0f;
        if (s_active_object_id[0] != '\0') {
            char *json = NULL;
            if (object_store_get_calc_settings_json_cached(s_active_object_id, &json) == ESP_OK && json != NULL) {
                uint32_t budget_ms = 0U;
                bool range_present = false;
                s_calc_settings_ready = workflow_service_parse_calc_settings_locked(
                    json, &budget_ms, &s_poll_scratch.calculation_config, s_calc_material,
                    &range_present) == ESP_OK;
                if (s_calc_settings_ready && range_present &&
                    s_poll_scratch.calculation_config.velocity_range.bounds.set) {
                    s_calc_velocity_range_set = true;
                    s_calc_velocity_range_min_mps =
                        s_poll_scratch.calculation_config.velocity_range.bounds.v_min_mps;
                    s_calc_velocity_range_max_mps =
                        s_poll_scratch.calculation_config.velocity_range.bounds.v_max_mps;
                }
                free(json);
            }
        }
        workflow_core_set_calc_settings_ready(&s_core, s_calc_settings_ready);
        workflow_service_copy_string(
            s_calc_settings_cache_object_id, sizeof(s_calc_settings_cache_object_id), s_active_object_id);
        s_calc_settings_cache_updated_ms = now_ms;
        s_calc_settings_cache_valid = true;
    }
}

/*
 * The scan and the calculation settings are read from the SD card, which shares the SPI bus with the TFT: every
 * read first takes the LVGL lock and drains the display queue. Bench log 2026-11-01 21:46: 8..12 such reads per
 * 20 s during the live preview, each waiting 80..440 ms for the LVGL task, holding workflow_poll (and its
 * priority inheritance) for up to 780 ms and missing 65 workflow deadlines, to learn what no step before the scan
 * choice uses. Those steps leave the card alone; the first poll on a later step reads it (the cache keys on the
 * step).
 */
static bool workflow_service_step_leaves_the_sd_card_alone(workflow_step_t step)
{
    return (step >= WORKFLOW_STEP_CALIB_PREP && step <= WORKFLOW_STEP_RANGING_RESULT) ||
        step == WORKFLOW_STEP_STOPPING;
}

/*
 * The recording leaves the card alone once both answers are cached for its object and session: neither can change while
 * it runs, and a status page left open in a browser polled the card every 2 s while the recorder was writing at 5000 Hz.
 * Board log 2026-11-16 20:35: each such poll waited up to 1.4 s behind the recorder for the card, held the HTTP task
 * (priority inherited) deep in FAT and the SPI driver, and that task ran out of stack. The first poll of a recording
 * still reads whatever is not cached yet, so the steps after it find both answers.
 */
static bool workflow_service_recording_caches_settled(void)
{
    return s_core.step == WORKFLOW_STEP_RECORDING &&
        s_scan_cache_valid && s_calc_settings_cache_valid &&
        strcmp(s_scan_cache_object_id, s_active_object_id) == 0 &&
        strcmp(s_scan_cache_session_id, s_session_id) == 0 &&
        strcmp(s_calc_settings_cache_object_id, s_active_object_id) == 0;
}

static void workflow_service_refresh_presence_locked(void)
{
    if (workflow_service_step_leaves_the_sd_card_alone(s_core.step)) return;
    if (workflow_service_recording_caches_settled()) return;
    const uint64_t now_ms = workflow_service_now_ms();
    const bool identity_changed =
        s_scan_cache_step != s_core.step ||
        strcmp(s_scan_cache_object_id, s_active_object_id) != 0 ||
        strcmp(s_scan_cache_session_id, s_session_id) != 0;
    if (!s_scan_cache_valid || identity_changed ||
        now_ms - s_scan_cache_updated_ms >= WORKFLOW_SERVICE_STATUS_REFRESH_MS) {
        s_has_scan = false;
        s_scan_storage_available = false;
        if (s_active_object_id[0] != '\0') {
            bool present = false;
            if (object_store_scan_present(s_active_object_id, s_session_id, &present) == ESP_OK) {
                s_scan_storage_available = true;
                s_has_scan = present;
                if (!s_has_scan && s_session_id[0] != '\0') {
                    bool staged = false;
                    if (object_store_scan_present(s_active_object_id, "", &staged) == ESP_OK) {
                        s_has_scan = staged;
                    }
                }
            }
        }
        workflow_service_copy_string(s_scan_cache_object_id, sizeof(s_scan_cache_object_id), s_active_object_id);
        workflow_service_copy_string(s_scan_cache_session_id, sizeof(s_scan_cache_session_id), s_session_id);
        s_scan_cache_step = s_core.step;
        s_scan_cache_updated_ms = now_ms;
        s_scan_cache_valid = true;
    }

    workflow_service_refresh_calc_settings_locked(now_ms);
}

static void workflow_service_calibration_add_reason(const char *reason)
{
    if (reason == NULL || reason[0] == '\0') return;
    workflow_calibration_snapshot_t *status = &s_calibration.status;
    for (size_t i = 0U; i < status->reasons_count; ++i) {
        if (strcmp(status->reasons[i], reason) == 0) return;
    }
    if (status->reasons_count >= WORKFLOW_MAX_CALIBRATION_REASONS) return;
    workflow_service_copy_string(
        status->reasons[status->reasons_count++],
        WORKFLOW_CALIBRATION_REASON_MAX,
        reason);
}

static void workflow_service_calibration_log_node(
    const workflow_calibration_node_t *node)
{
    ESP_LOGI(
        TAG,
        "WORKFLOW_CAL node=%s height=%s imu=%s",
        node->node,
        node->height_state,
        node->imu_state);
}

static const char *workflow_service_height_failure(const char *state)
{
    if (strcmp(state, "rejected_moving") == 0) return "height_rejected_moving";
    if (strcmp(state, "sensor_invalid") == 0) return "height_sensor_invalid";
    return NULL;
}

static const char *workflow_service_imu_failure(const char *state)
{
    if (strcmp(state, "calibrated_no_ack") == 0 || strcmp(state, "unconfirmed") == 0)
        return "imu_unconfirmed";
    if (strcmp(state, "rejected_moving") == 0) return "imu_rejected_moving";
    if (strcmp(state, "rejected_gravity") == 0) return "imu_rejected_gravity";
    if (strcmp(state, "sensor_invalid") == 0) return "imu_sensor_invalid";
    return NULL;
}

static void workflow_service_add_node_reason(
    const workflow_calibration_node_t *node,
    const char *reason)
{
    if (reason == NULL) return;
    char full_reason[WORKFLOW_CALIBRATION_REASON_MAX];
    (void)snprintf(full_reason, sizeof(full_reason), "%s:%s", node->node, reason);
    workflow_service_calibration_add_reason(full_reason);
}

/* Shared by the HTTP control and the guided calibration run. */
static esp_err_t workflow_service_capture_height_references_locked(
    uint8_t *requested_channel_mask,
    uint16_t *requested_generation)
{
    if (requested_channel_mask == NULL || requested_generation == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    const esp_err_t err = nrf_topology_service_request_height_reference_capture(
        requested_channel_mask,
        requested_generation);
    if (err != ESP_OK) return err;
    (void)main_barometer_request_height_reference_capture(*requested_generation);
    return ESP_OK;
}

esp_err_t workflow_service_capture_height_references_for_control(
    uint8_t *requested_channel_mask,
    uint16_t *requested_generation,
    const char **busy_reason_out)
{
    if (busy_reason_out != NULL) *busy_reason_out = NULL;
    if (requested_channel_mask == NULL || requested_generation == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    workflow_lifecycle_t state = WORKFLOW_LIFECYCLE_STOPPED;
    if (!workflow_service_enter_mutating(&state)) {
        if (busy_reason_out != NULL &&
            (state == WORKFLOW_LIFECYCLE_STOPPING || state == WORKFLOW_LIFECYCLE_RETRY_REQUIRED)) {
            *busy_reason_out = "shutdown_in_progress";
        }
        return ESP_ERR_INVALID_STATE;
    }
    if (!workflow_service_lock()) {
        workflow_service_leave_user();
        return ESP_ERR_TIMEOUT;
    }
    esp_err_t err = ESP_OK;
    if (!workflow_service_running_locked(&state)) {
        if (busy_reason_out != NULL &&
            (state == WORKFLOW_LIFECYCLE_STOPPING ||
             state == WORKFLOW_LIFECYCLE_DRAINING ||
             state == WORKFLOW_LIFECYCLE_RETRY_REQUIRED)) {
            *busy_reason_out = "shutdown_in_progress";
        }
        err = ESP_ERR_INVALID_STATE;
    } else if (s_core.step == WORKFLOW_STEP_CALIBRATING || geo_cal_running()) {
        if (busy_reason_out != NULL) *busy_reason_out = "calibration_active";
        err = ESP_ERR_INVALID_STATE;
    } else {
        err = workflow_service_capture_height_references_locked(
            requested_channel_mask,
            requested_generation);
    }
    workflow_service_unlock();
    workflow_service_leave_user();
    return err;
}

esp_err_t workflow_service_capture_height_references(
    uint8_t *requested_channel_mask,
    uint16_t *requested_generation)
{
    return workflow_service_capture_height_references_for_control(
        requested_channel_mask,
        requested_generation,
        NULL);
}

static void workflow_service_calibration_start_name(
    workflow_calibration_node_t *node,
    uint8_t node_id)
{
    if (node_id == NRF_TOPOLOGY_MAIN_NODE_ID) {
        workflow_service_copy_string(node->node, sizeof(node->node), "MAIN");
    } else {
        (void)snprintf(node->node, sizeof(node->node), "G%u", (unsigned)node_id);
    }
    workflow_service_copy_string(node->height_state, sizeof(node->height_state), "pending");
    workflow_service_copy_string(
        node->imu_state,
        sizeof(node->imu_state),
        node_id == NRF_TOPOLOGY_MAIN_NODE_ID ? "not_applicable" : "pending");
}

static void workflow_service_calibration_finish(bool ok);

static esp_err_t workflow_service_calibration_start(void)
{
    if (s_assigned_remotes == 0U) {
        memset(&s_calibration, 0, sizeof(s_calibration));
        workflow_service_copy_string(
            s_calibration.status.phase,
            sizeof(s_calibration.status.phase),
            "running");
        s_calibration.status.per_node_count = 1U;
        workflow_service_calibration_start_name(
            &s_calibration.status.per_node[0], NRF_TOPOLOGY_MAIN_NODE_ID);
        workflow_service_calibration_add_reason("insufficient_nodes");
        workflow_service_calibration_finish(false);
        return ESP_OK;
    }

    nrf_topology_snapshot_t *topology = &s_poll_scratch.topology;
    esp_err_t err = nrf_topology_service_get_snapshot(topology);
    if (err != ESP_OK) return err;

    uint8_t channel_mask = 0U;
    uint16_t generation = 0U;
    err = workflow_service_capture_height_references_locked(&channel_mask, &generation);
    if (err != ESP_OK) return err;

    uint8_t channels[WORKFLOW_MAX_REMOTE_NODES];
    uint8_t node_ids[WORKFLOW_MAX_REMOTE_NODES];
    size_t remote_count = 0U;
    for (uint8_t channel = 0U; channel < NRF_TOPOLOGY_REMOTE_COUNT; ++channel) {
        if ((channel_mask & (uint8_t)(1U << channel)) == 0U) continue;
        if (topology->remotes[channel].state != NRF_TOPOLOGY_NODE_ASSIGNED ||
            topology->remotes[channel].node_id == NRF_TOPOLOGY_MAIN_NODE_ID ||
            remote_count >= WORKFLOW_MAX_REMOTE_NODES) {
            nrf_topology_service_cancel_height_reference(generation, channel_mask);
#if CONFIG_APP_SPLIT_SENSOR_I2C
            main_barometer_cancel_height_reference_capture(generation);
#endif
            return ESP_ERR_INVALID_STATE;
        }
        channels[remote_count] = channel;
        node_ids[remote_count] = topology->remotes[channel].node_id;
        ++remote_count;
    }
    if (remote_count == 0U) {
        nrf_topology_service_cancel_height_reference(generation, channel_mask);
#if CONFIG_APP_SPLIT_SENSOR_I2C
        main_barometer_cancel_height_reference_capture(generation);
#endif
        return ESP_ERR_NOT_FOUND;
    }

    err = nrf_topology_service_request_imu_calibration(generation, channel_mask);
    if (err != ESP_OK) {
        nrf_topology_service_cancel_height_reference(generation, channel_mask);
#if CONFIG_APP_SPLIT_SENSOR_I2C
        main_barometer_cancel_height_reference_capture(generation);
#endif
        return err;
    }

    memset(&s_calibration, 0, sizeof(s_calibration));
    s_calibration.active = true;
    s_calibration.remote_count = (uint8_t)remote_count;
    memcpy(s_calibration.channels, channels, remote_count * sizeof(channels[0]));
    memcpy(s_calibration.node_ids, node_ids, remote_count * sizeof(node_ids[0]));
    s_calibration.started_ms = workflow_service_now_ms();
    s_calibration.imu_request_ms = s_calibration.started_ms;
    s_calibration.status.generation = generation;
    workflow_service_copy_string(
        s_calibration.status.phase,
        sizeof(s_calibration.status.phase),
        "running");
    s_calibration.status.per_node_count = remote_count + 1U;
    /* Calibration is height + IMU only: Bluetooth stays idle until ranging, after placement. */
    s_calibration.status.pairs_total = 0U;
    workflow_service_calibration_start_name(
        &s_calibration.status.per_node[0], NRF_TOPOLOGY_MAIN_NODE_ID);
    for (size_t i = 0U; i < remote_count; ++i) {
        workflow_service_calibration_start_name(
            &s_calibration.status.per_node[i + 1U], s_calibration.node_ids[i]);
        workflow_service_calibration_log_node(&s_calibration.status.per_node[i + 1U]);
    }
    workflow_service_calibration_log_node(&s_calibration.status.per_node[0]);
    return ESP_OK;
}

static void workflow_service_calibration_update_main_height(void)
{
    device_status_snapshot_t *device = &s_poll_scratch.device;
    if (device_status_try_get_snapshot(device) != ESP_OK) return;
    workflow_calibration_node_t *node = &s_calibration.status.per_node[0];
    if (device->main.height_reference.generation != s_calibration.status.generation) return;

    node->pressure_pa = device->main.bmp280_valid ? device->main.pressure_pa : 0U;
    switch (device->main.height_reference.state) {
        case DEVICE_MAIN_HEIGHT_REFERENCE_VALID:
            workflow_service_copy_string(node->height_state, sizeof(node->height_state), "valid");
            node->relative_z_mm_valid = true;
            node->relative_z_mm = device->main.height_reference.relative_z_mm;
            break;
        case DEVICE_MAIN_HEIGHT_REFERENCE_REJECTED_UNSTABLE:
            workflow_service_copy_string(
                node->height_state, sizeof(node->height_state), "rejected_moving");
            node->relative_z_mm_valid = false;
            break;
        case DEVICE_MAIN_HEIGHT_REFERENCE_SENSOR_INVALID:
            workflow_service_copy_string(
                node->height_state, sizeof(node->height_state), "sensor_invalid");
            node->relative_z_mm_valid = false;
            break;
        case DEVICE_MAIN_HEIGHT_REFERENCE_NOT_ESTABLISHED:
        default:
            break;
    }
    workflow_service_add_node_reason(node, workflow_service_height_failure(node->height_state));
}

static void workflow_service_calibration_update_remote(
    size_t index,
    nrf_remote_sensor_cache_t *cache)
{
    const uint8_t channel = s_calibration.channels[index];
    const uint8_t node_id = s_calibration.node_ids[index];
    workflow_calibration_node_t *node = &s_calibration.status.per_node[index + 1U];
    if (nrf_topology_service_get_sensor_snapshot(channel, cache) != ESP_OK ||
        !cache->identity_valid || !cache->topology_current || !cache->response_valid ||
        cache->identity.node_id != node_id) {
        return;
    }

    if (cache->sensor.reference_generation == s_calibration.status.generation) {
        node->pressure_pa = (cache->sensor.valid_mask & NRF_UPSTREAM_SENSOR_VALID_ENV) != 0U &&
            (cache->sensor.result == NRF_UPSTREAM_SENSOR_RESULT_OK ||
             cache->sensor.result == NRF_UPSTREAM_SENSOR_RESULT_PARTIAL)
            ? cache->sensor.pressure_pa : 0U;
        switch (cache->sensor.reference_state) {
            case NRF_UPSTREAM_REFERENCE_VALID:
                workflow_service_copy_string(
                    node->height_state, sizeof(node->height_state), "valid");
                node->relative_z_mm_valid = true;
                node->relative_z_mm = cache->sensor.relative_z_mm;
                break;
            case NRF_UPSTREAM_REFERENCE_REJECTED_MOVING:
                workflow_service_copy_string(
                    node->height_state, sizeof(node->height_state), "rejected_moving");
                node->relative_z_mm_valid = false;
                break;
            case NRF_UPSTREAM_REFERENCE_SENSOR_INVALID:
                workflow_service_copy_string(
                    node->height_state, sizeof(node->height_state), "sensor_invalid");
                node->relative_z_mm_valid = false;
                break;
            case NRF_UPSTREAM_REFERENCE_NOT_ESTABLISHED:
            default:
                break;
        }
    }
    workflow_service_add_node_reason(node, workflow_service_height_failure(node->height_state));

    const bool receipt = cache->imu_command_generation == s_calibration.status.generation;
    node->imu_command_confirmed = receipt && cache->imu_command_confirmed;
    node->imu_close_error = receipt ? cache->imu_close_error : 0;
    if (cache->sensor.imu_cal_generation == s_calibration.status.generation) {
        switch (cache->sensor.imu_cal_state) {
            case NRF_UPSTREAM_IMU_CALIBRATION_CALIBRATED:
                workflow_service_copy_string(
                    node->imu_state, sizeof(node->imu_state),
                    !receipt ? "pending" : node->imu_command_confirmed ? "calibrated" :
                    cache->imu_command_observed_only ? "calibrated_no_ack" : "unconfirmed");
                node->imu_values_valid = receipt &&
                    (node->imu_command_confirmed || cache->imu_command_observed_only);
                break;
            case NRF_UPSTREAM_IMU_CALIBRATION_REJECTED_MOVING:
                workflow_service_copy_string(
                    node->imu_state, sizeof(node->imu_state), "rejected_moving");
                node->imu_values_valid = true;
                break;
            case NRF_UPSTREAM_IMU_CALIBRATION_REJECTED_GRAVITY:
                workflow_service_copy_string(
                    node->imu_state, sizeof(node->imu_state), "rejected_gravity");
                node->imu_values_valid = true;
                break;
            case NRF_UPSTREAM_IMU_CALIBRATION_SENSOR_INVALID:
                workflow_service_copy_string(
                    node->imu_state, sizeof(node->imu_state), "sensor_invalid");
                node->imu_values_valid = true;
                break;
            case NRF_UPSTREAM_IMU_CALIBRATION_NOT_CALIBRATED:
            default:
                break;
        }
        if (node->imu_values_valid) {
            memcpy(node->gyro_bias_mdps, cache->sensor.gyro_bias_mdps,
                sizeof(node->gyro_bias_mdps));
            memcpy(node->gravity_ref_mg, cache->sensor.gravity_ref_mg,
                sizeof(node->gravity_ref_mg));
        }
    }
    workflow_service_add_node_reason(node, workflow_service_imu_failure(node->imu_state));
}

static bool workflow_service_calibration_terminal(void)
{
    if (strcmp(s_calibration.status.per_node[0].height_state, "pending") == 0) return false;
    for (size_t i = 0U; i < s_calibration.remote_count; ++i) {
        const workflow_calibration_node_t *node =
            &s_calibration.status.per_node[i + 1U];
        if (strcmp(node->height_state, "pending") == 0 ||
            strcmp(node->imu_state, "pending") == 0) {
            return false;
        }
    }
    return true;
}

static bool workflow_service_calibration_passed(void)
{
    if (strcmp(s_calibration.status.per_node[0].height_state, "valid") != 0) return false;
    for (size_t i = 0U; i < s_calibration.remote_count; ++i) {
        const workflow_calibration_node_t *node =
            &s_calibration.status.per_node[i + 1U];
        if (strcmp(node->height_state, "valid") != 0 ||
            strcmp(node->imu_state, "calibrated") != 0) {
            return false;
        }
    }
    return true;
}

static void workflow_service_sync_geophone_state_locked(void)
{
    workflow_core_set_geophone_state(
        &s_core,
        geo_cal_blocks_placement(),
        geo_cal_retry_available());
}

static void workflow_service_calibration_finish(bool ok)
{
#if CONFIG_APP_SPLIT_SENSOR_I2C
    main_barometer_cancel_height_reference_capture(s_calibration.status.generation);
#endif
    s_calibration.active = false;
    s_calibration.status.result_valid = true;
    s_calibration.status.result_ok = ok;
    workflow_service_copy_string(
        s_calibration.status.phase,
        sizeof(s_calibration.status.phase),
        ok ? "complete" : "failed");

    const workflow_command_params_t params = {
        .has_ok = true,
        .ok = ok,
        .reason = s_calibration.status.reasons_count > 0U
            ? s_calibration.status.reasons[0]
            : NULL,
        .calculation_class = WORKFLOW_CALCULATION_CLASS_NONE,
    };
    (void)workflow_core_apply(
        &s_core,
        WORKFLOW_COMMAND_CALIBRATION_DONE,
        &params,
        s_assigned_remotes,
        workflow_service_placement_ready());
    if (ok && s_core.step == WORKFLOW_STEP_CALIB_RESULT) {
        geo_cal_start();
        workflow_service_sync_geophone_state_locked();
    }
}

static void workflow_service_calibration_poll(void)
{
    if (!s_calibration.active) return;
    workflow_calibration_node_t *old_nodes = s_poll_scratch.old_calibration_nodes;
    memcpy(old_nodes, s_calibration.status.per_node, sizeof(s_poll_scratch.old_calibration_nodes));

    workflow_service_calibration_update_main_height();
    for (size_t i = 0U; i < s_calibration.remote_count; ++i) {
        nrf_remote_sensor_cache_t *cache = &s_poll_scratch.remote_sensor;
        memset(cache, 0, sizeof(*cache));
        workflow_service_calibration_update_remote(i, cache);
    }

    for (size_t i = 0U; i < s_calibration.status.per_node_count; ++i) {
        const workflow_calibration_node_t *old_node = &old_nodes[i];
        const workflow_calibration_node_t *node = &s_calibration.status.per_node[i];
        if (strcmp(old_node->height_state, node->height_state) != 0 ||
            strcmp(old_node->imu_state, node->imu_state) != 0) {
            workflow_service_calibration_log_node(node);
        }
    }

    const bool terminal = workflow_service_calibration_terminal();
    const uint64_t now_ms = workflow_service_now_ms();
    const bool timed_out = now_ms >= s_calibration.started_ms &&
        now_ms - s_calibration.started_ms >= WORKFLOW_CALIBRATION_TIMEOUT_MS;
    if (!terminal && !timed_out && now_ms >= s_calibration.imu_request_ms &&
        now_ms - s_calibration.imu_request_ms >= WORKFLOW_CALIBRATION_IMU_RETRY_MS) {
        uint8_t silent_mask = 0U;
        for (size_t i = 0U; i < s_calibration.remote_count; ++i) {
            if (strcmp(s_calibration.status.per_node[i + 1U].imu_state, "pending") == 0) {
                silent_mask |= (uint8_t)(1U << s_calibration.channels[i]);
            }
        }
        if (silent_mask != 0U) {
            const esp_err_t repeat_err = nrf_topology_service_request_imu_calibration(
                s_calibration.status.generation, silent_mask);
            ESP_LOGW(
                TAG,
                "WORKFLOW_CAL imu command repeated generation=%u channels=0x%02x result=%s",
                (unsigned)s_calibration.status.generation,
                (unsigned)silent_mask,
                esp_err_to_name(repeat_err));
        }
        s_calibration.imu_request_ms = now_ms;
    }
    if (terminal) {
        workflow_service_calibration_finish(workflow_service_calibration_passed());
    } else if (timed_out) {
        workflow_service_calibration_add_reason("timeout");
        workflow_service_calibration_finish(false);
    }
}

static void workflow_service_calibration_cancel(void)
{
#if CONFIG_APP_SPLIT_SENSOR_I2C
    main_barometer_cancel_height_reference_capture(s_calibration.status.generation);
#endif
    if (!s_calibration.active) return;
    uint8_t mask = 0U;
    for (size_t i = 0U; i < s_calibration.remote_count; ++i) {
        mask |= (uint8_t)(1U << s_calibration.channels[i]);
    }
    nrf_topology_service_cancel_height_reference(s_calibration.status.generation, mask);
    s_calibration.active = false;
    workflow_service_copy_string(
        s_calibration.status.phase,
        sizeof(s_calibration.status.phase),
        "cancelled");
}

static void workflow_service_ranging_done(bool success, bool retry_available, const char *reason)
{
    s_core.ranging_retry_available = retry_available;
    const workflow_command_params_t params = {
        .has_ok = true,
        .ok = success,
        .reason = reason,
        .calculation_class = WORKFLOW_CALCULATION_CLASS_NONE,
    };
    (void)workflow_core_apply(
        &s_core,
        WORKFLOW_COMMAND_RANGING_DONE,
        &params,
        s_assigned_remotes,
        workflow_service_placement_ready());
}

static esp_err_t workflow_service_ranging_load_limits(uint32_t limits[NRF_TOPOLOGY_REMOTE_COUNT])
{
    memset(limits, 0, NRF_TOPOLOGY_REMOTE_COUNT * sizeof(limits[0]));
    object_store_profile_t *profile = &s_poll_scratch.ranging_object;
    esp_err_t err = object_store_get_profile_cached(s_active_object_id, profile);
    if (err == ESP_OK) {
        for (size_t i = 0U; i < OBJECT_STORE_POD_COUNT; ++i) {
            const float length = profile->cable_lengths_m[i];
            if (!isfinite(length) || length <= 0.0f || length > (float)INT32_MAX / 1000.0f) {
                err = ESP_ERR_INVALID_ARG;
                break;
            }
            /* Float storage may be just below an integral millimetre. */
            limits[i] = (uint32_t)((double)length * 1000.0 + 0.5);
        }
    }
    return err;
}

/* A rejected request has not replaced the frozen measurement. Re-read it
 * under the topology lock so a concurrent correction wins over our old copy. */
static void workflow_service_retry_rejected(const char *reason)
{
    nrf_topology_ranging_progress_t *p = &s_poll_scratch.ranging_progress;
    const bool current = nrf_topology_service_ranging_get_progress(p) == ESP_OK &&
        p->result_current && p->started_at_ms == s_poll_scratch.retry_started_ms &&
        p->updated_at_ms >= s_poll_scratch.retry_updated_ms && !s_poll_scratch.draft_changed;
    s_poll_scratch.retry_updated_ms = 0;
    ESP_LOGW(TAG, "RANGING_RETRY_REJECTED reason=%s current=%u", reason, (unsigned)current);
    workflow_service_ranging_done(current && p->success, current && p->retry_available, reason);
}

static void workflow_service_ranging_start_now(void)
{
    if (s_assigned_remotes < 3U) {
        workflow_service_ranging_done(false, false, "insufficient_nodes");
        return;
    }
    const bool retry = s_poll_scratch.retry_updated_ms != 0;
    if (!retry) (void)nrf_topology_service_invalidate_ranging();
    uint32_t limits[NRF_TOPOLOGY_REMOTE_COUNT];
    esp_err_t err = workflow_service_ranging_load_limits(limits);
    if (err == ESP_OK) {
        /* MAIN is counted even when it is absent: the budget must fit whichever nodes answer at the start. */
        nrf_cs_policy_t policy = s_workflow_ranging_policy;
        policy.pair_timeout_ms = workflow_ranging_pair_budget_ms(
            s_assigned_remotes + 1U, policy.samples_per_pair, policy.max_attempts);
        ESP_LOGI(TAG, "RANGING_POLICY remotes=%u pair_budget_ms=%u samples=%u max_attempts=%u",
            (unsigned)s_assigned_remotes, (unsigned)policy.pair_timeout_ms,
            (unsigned)policy.samples_per_pair, (unsigned)policy.max_attempts);
        err = retry ? nrf_topology_service_ranging_retry_autonomous_limited(&policy, limits,
            s_poll_scratch.retry_started_ms, s_poll_scratch.retry_updated_ms)
            : nrf_topology_service_ranging_start_autonomous_limited(&policy, limits);
        if (err == ESP_ERR_INVALID_STATE && s_ranging.active && s_ranging.orphaned) {
            /* The run cancelled by BACK is still winding down; poll starts this one once it has stopped. */
            s_ranging.restart_pending = true;
            s_ranging.restart_deadline_ms = workflow_service_now_ms() + WORKFLOW_RANGING_RESTART_WAIT_MS;
            return;
        }
    }
    if (err == ESP_OK) {
        nrf_topology_ranging_progress_t *progress = &s_poll_scratch.ranging_progress;
        err = nrf_topology_service_ranging_get_progress(progress);
        if (err == ESP_OK) {
            s_ranging = (workflow_ranging_run_t){
                .active = true,
                .started_at_ms = progress->started_at_ms,
            };
            return;
        }
        /* The start was accepted. A failed read cannot restore its predecessor. */
    } else if (retry) {
        workflow_service_retry_rejected(esp_err_to_name(err));
        return;
    }

    char reason[WORKFLOW_REASON_MAX];
    (void)snprintf(reason, sizeof(reason), "start_failed:%s", esp_err_to_name(err));
    (void)nrf_topology_service_invalidate_ranging();
    workflow_service_ranging_done(false, false, reason);
}

/*
 * Entering the measurement page: the Wi-Fi radio goes off first (the access point is 13 cm from the MAIN nRF on 2.4 GHz channel 1,
 * over the first Channel Sounding channels), and the nodes are started when it is off. The page says so while it waits. The radio
 * comes back by itself when no run is active any more (workflow_service_ranging_poll), however the run ends.
 */
static void workflow_service_ranging_start(void)
{
    if (s_assigned_remotes < 3U) {
        workflow_service_ranging_done(false, false, "insufficient_nodes");
        return;
    }
    ESP_LOGI(TAG, "RANGING_START wifi=%s", s_core.ranging_keep_wifi ? "kept_by_user" : "pause_requested");
    if (s_core.ranging_keep_wifi) {         /* the user chose to measure with the radio on: it is never touched */
        workflow_service_ranging_start_now();
        return;
    }
    ranging_radio_pause_request_off();
    if (ranging_radio_pause_ready()) {
        workflow_service_ranging_start_now();
        return;
    }
    s_ranging = (workflow_ranging_run_t){
        .active = true,
        .radio_wait = true,
        .radio_deadline_ms = workflow_service_now_ms() + WORKFLOW_RANGING_RADIO_WAIT_MS,
    };
}

static bool workflow_service_tracks_placement(workflow_step_t step);

static void workflow_service_step_changed(workflow_step_t previous, workflow_step_t next)
{
    if (previous == next) return;
    if (next <= WORKFLOW_STEP_CALIBRATING ||
        (geo_cal_blocks_placement() && next != WORKFLOW_STEP_CALIB_RESULT)) geo_cal_reset();
    if (!(previous == WORKFLOW_STEP_RANGING_RESULT && next == WORKFLOW_STEP_LAYOUT_READY) &&
        !(previous == WORKFLOW_STEP_LAYOUT_READY && next == WORKFLOW_STEP_RANGING))
        s_poll_scratch.retry_updated_ms = 0;
    if (next <= WORKFLOW_STEP_PLACEMENT || next == WORKFLOW_STEP_GEOMETRY_CHOICE ||
        next == WORKFLOW_STEP_LAYOUT_READY || next == WORKFLOW_STEP_SCANNING) {
        if (next <= WORKFLOW_STEP_PLACEMENT || next == WORKFLOW_STEP_GEOMETRY_CHOICE) {
            memset(&s_poll_scratch.layout, 0, sizeof(s_poll_scratch.layout));
            if (next <= WORKFLOW_STEP_PLACEMENT) memset(&s_poll_scratch.layout_heights, 0, sizeof(s_poll_scratch.layout_heights));
        } else {
            if (next == WORKFLOW_STEP_SCANNING) s_poll_scratch.layout.tag_hint_mask = 0;
            s_poll_scratch.layout.tags = false;
            s_poll_scratch.layout.confirmed = false;
        }
    }
    nrf_topology_service_set_env_demand(next == WORKFLOW_STEP_SENSOR_CHECK, workflow_service_tracks_placement(next));
#if CONFIG_APP_SPLIT_SENSOR_I2C
    if (previous == WORKFLOW_STEP_SENSOR_CHECK) main_barometer_cancel_polling();
    if (next == WORKFLOW_STEP_RANGING) main_barometer_set_placement_polling(false);
#endif
    if (next == WORKFLOW_STEP_SENSOR_CHECK) main_barometer_request_polling();
    if (previous == WORKFLOW_STEP_RANGING && next != WORKFLOW_STEP_RANGING && s_ranging.active) {
        s_ranging.orphaned = true;
        (void)nrf_topology_service_ranging_cancel();
        (void)nrf_topology_service_invalidate_ranging();
    }
    else if (next == WORKFLOW_STEP_PLACEMENT) {
        (void)nrf_topology_service_invalidate_ranging();
    }
    if (next == WORKFLOW_STEP_RANGING) workflow_service_ranging_start();
}

static void remember_ranging(const nrf_topology_ranging_progress_t *progress)
{
    workflow_range_history_t attempt = {.started_at_ms = progress->started_at_ms};
    if (!attempt.started_at_ms || !s_active_object_id[0]) return;
    for (size_t i = 0; i < progress->pair_count && i < NRF_CS_MAX_PAIRS; ++i) {
        const nrf_cs_pair_result_t *p = &progress->pairs[i];
        if (p->state != NRF_CS_PAIR_VALID || p->distance_mm <= 0 ||
            (p->scheduler_quality_flags & NRF_CS_QUALITY_MANUAL)) continue;
        if (attempt.count >= sizeof(attempt.pairs) / sizeof(attempt.pairs[0])) break;
        const size_t j = attempt.count++;
        attempt.pairs[j].node_a = p->node_a;
        attempt.pairs[j].node_b = p->node_b;
        attempt.pairs[j].distance_mm = p->distance_mm;
        attempt.pairs[j].confidence = p->confidence;
    }
    if (!attempt.count) return;
    if (strcmp(s_range_session, s_session_id) != 0) {
        memset(s_range_history, 0, sizeof(s_range_history));
        workflow_service_copy_string(s_range_session, sizeof(s_range_session), s_session_id);
    }
    if (s_range_history[0].started_at_ms != attempt.started_at_ms) {
        s_range_history[1] = s_range_history[0];
    }
    s_range_history[0] = attempt;
}

static esp_err_t workflow_service_ranging_save(const nrf_topology_ranging_progress_t *progress)
{
    if (progress->pair_count > 0U) {
        object_store_cs_pairs_t *pairs = &s_poll_scratch.ranging_pairs;
        memset(pairs, 0, sizeof(*pairs));
        if (progress->pair_count > OBJECT_STORE_MAX_CS_PAIRS) {
            return ESP_ERR_INVALID_SIZE;
        }
        pairs->pair_count = progress->pair_count;
        for (size_t i = 0U; i < pairs->pair_count; ++i) {
            const nrf_cs_pair_result_t *source = &progress->pairs[i];
            object_store_cs_pair_t *dest = &pairs->pairs[i];
            dest->node_a = source->node_a; dest->node_b = source->node_b;
            dest->valid = source->state == NRF_CS_PAIR_VALID;
            const char *pair_state = source->state == NRF_CS_PAIR_VALID ? "valid"
                : source->state == NRF_CS_PAIR_CABLE_EXCEEDED ? "cable_exceeded"
                : source->state == NRF_CS_PAIR_DIRECTIONS_DISAGREE ? "directions_disagree"
                : source->state == NRF_CS_PAIR_RETRY_EXHAUSTED ? "retry_exhausted"
                : source->state == NRF_CS_PAIR_PENDING ? "pending" : "missing";
            (void)snprintf(dest->state, sizeof(dest->state), "%s", pair_state);
            dest->distance_mm = source->distance_mm; dest->confidence = source->confidence;
            dest->attempts = source->attempts; dest->valid_samples = source->valid_samples;
            dest->spread_mm = source->spread_mm; dest->rejected_samples = source->rejected_samples;
            dest->scheduler_quality_flags = source->scheduler_quality_flags;
            dest->automatic_distance_mm = source->automatic_distance_mm;
        }
        return object_store_set_ranging_pairs(s_active_object_id, pairs);
    }
    return ESP_OK;
}

static const char *workflow_service_pair_state_name(nrf_cs_pair_state_t state)
{
    switch (state) {
    case NRF_CS_PAIR_PENDING: return "pending";
    case NRF_CS_PAIR_VALID: return "valid";
    case NRF_CS_PAIR_MISSING: return "missing";
    case NRF_CS_PAIR_RETRY_EXHAUSTED: return "retry_exhausted";
    case NRF_CS_PAIR_CABLE_EXCEEDED: return "cable_exceeded";
    case NRF_CS_PAIR_DIRECTIONS_DISAGREE: return "directions_disagree";
    case NRF_CS_PAIR_UNKNOWN:
    default: return "unknown";
    }
}

/*
 * What the ranging produced, in the log: until 2026-11-01 21:46 the bench log said only "RANGING_AUTONOMOUS
 * result=0", so a failed positions step could not be told from a solved one. One summary line, then one line per
 * pair and per node (at most 10 + 5), once per ranging.
 */
static void workflow_service_log_ranging_result(const nrf_topology_ranging_progress_t *progress)
{
    /* "5 valid pairs, 1 failed (0-4: low_confidence)" is not "no measurement": the line says which. */
    char failed_pairs[96];
    const size_t valid_pairs = nrf_cs_pairs_summary(progress->pairs,
        progress->pair_count < NRF_CS_MAX_PAIRS ? progress->pair_count : NRF_CS_MAX_PAIRS,
        NRF_CS_MIN_SAMPLES_PER_DIRECTION, failed_pairs, sizeof(failed_pairs));
    ESP_LOGI(TAG,
        "RANGING_RESULT success=%u partial=%u reason=%s valid_pairs=%u/%u failed_pairs=%s executions=%u/%u pairs=%u residual_mm=%d "
        "max_residual_mm=%d inconsistent_pairs=%u main_reference_generation=%u",
        progress->success ? 1U : 0U,
        progress->partial ? 1U : 0U,
        progress->failure_reason[0] != '\0' ? progress->failure_reason : "none",
        (unsigned)valid_pairs, (unsigned)progress->pair_count, failed_pairs[0] != '\0' ? failed_pairs : "none",
        (unsigned)progress->pairs_done,
        (unsigned)progress->pairs_total,
        (unsigned)progress->pair_count,
        (int)progress->solution_residual_mm,
        (int)progress->geometry.max_residual_mm,
        (unsigned)progress->geometry.inconsistent_pair_count,
        (unsigned)progress->main_height_reference_generation);
    for (size_t i = 0U; i < progress->pair_count && i < NRF_CS_MAX_PAIRS; ++i) {
        const nrf_cs_pair_result_t *pair = &progress->pairs[i];
        ESP_LOGI(TAG,
            "RANGING_PAIR %u-%u state=%s distance_mm=%d confidence=%u valid_samples=%u attempts=%u rejected=%u "
            "spread_mm=%d automatic_mm=%d disagreement_mm=%d single_direction=%u cause=%s diag_ab_mm=%d diag_ba_mm=%d "
            "samples_ab=%u/%u samples_ba=%u/%u",
            (unsigned)pair->node_a, (unsigned)pair->node_b,
            workflow_service_pair_state_name(pair->state),
            (int)pair->distance_mm, (unsigned)pair->confidence, (unsigned)pair->valid_samples,
            (unsigned)pair->attempts, (unsigned)pair->rejected_samples, (int)pair->spread_mm,
            (int)pair->automatic_distance_mm, (int)pair->direction_disagreement_mm,
            pair->single_direction ? 1U : 0U,
            nrf_cs_pair_cause_name(nrf_cs_pair_cause(pair, NRF_CS_MIN_SAMPLES_PER_DIRECTION)),
            (int)pair->diag_distance_mm[0], (int)pair->diag_distance_mm[1],
            (unsigned)pair->diag_accepted[0], (unsigned)pair->diag_samples[0],
            (unsigned)pair->diag_accepted[1], (unsigned)pair->diag_samples[1]);
    }
    for (size_t i = 0U; i < progress->geometry.node_count && i < NRF_CS_MAX_NODES; ++i) {
        const nrf_topology_ranging_node_t *node = &progress->geometry.nodes[i];
        ESP_LOGI(TAG,
            "RANGING_NODE id=%u solved=%u x_mm=%d y_mm=%d z_mm=%d residual_mm=%d uncertainty_mm=%d",
            (unsigned)node->node_id, node->solved ? 1U : 0U, (int)node->x_mm, (int)node->y_mm,
            (int)node->z_mm, (int)node->residual_mm, (int)node->uncertainty_mm);
    }
}

static void workflow_service_ranging_poll(void)
{
    if (!s_ranging.active) {
        ranging_radio_pause_request_on();           /* idempotent: nothing is measuring, the radio belongs to the user */
        return;
    }
    if (s_ranging.radio_wait) {
        if (s_ranging.orphaned || s_core.step != WORKFLOW_STEP_RANGING) {
            memset(&s_ranging, 0, sizeof(s_ranging));   /* left the page before the radio went off */
            ranging_radio_pause_request_on();
        } else if (ranging_radio_pause_stop_failed() || workflow_service_now_ms() >= s_ranging.radio_deadline_ms) {
            const char *reason = ranging_radio_pause_stop_failed() ? "wifi_stop_failed" : "wifi_stop_timeout";
            memset(&s_ranging, 0, sizeof(s_ranging));
            ranging_radio_pause_request_on();
            if (s_poll_scratch.retry_updated_ms) workflow_service_retry_rejected(reason);
            else workflow_service_ranging_done(false, false, reason);
        } else if (ranging_radio_pause_ready()) {
            memset(&s_ranging, 0, sizeof(s_ranging));
            workflow_service_ranging_start_now();
        }
        return;
    }
    nrf_topology_ranging_progress_t *progress = &s_poll_scratch.ranging_progress;
    const bool finished = nrf_topology_service_ranging_get_progress(progress) == ESP_OK &&
        progress->started_at_ms == s_ranging.started_at_ms && progress->complete;
    if (!finished) {
        if (s_ranging.restart_pending && s_core.step == WORKFLOW_STEP_RANGING &&
            workflow_service_now_ms() >= s_ranging.restart_deadline_ms) {
            s_ranging.restart_pending = false;
            workflow_service_ranging_done(false, false, "start_failed:ESP_ERR_INVALID_STATE");
        }
        return;
    }
    const bool orphaned = s_ranging.orphaned || s_core.step != WORKFLOW_STEP_RANGING;
    const bool restart = s_ranging.restart_pending && s_core.step == WORKFLOW_STEP_RANGING;
    memset(&s_ranging, 0, sizeof(s_ranging));
    if (orphaned) {
        (void)nrf_topology_service_invalidate_ranging();
        if (restart) workflow_service_ranging_start();
        return;
    }
    workflow_service_log_ranging_result(progress);
    remember_ranging(progress);
    if (workflow_service_ranging_save(progress) != ESP_OK) {
        progress->retry_available = false;
        (void)nrf_topology_service_invalidate_ranging();
        workflow_service_ranging_done(false, false, "ranging_save_failed");
        return;
    }
    if (progress->pair_count == 0U && !progress->success) (void)nrf_topology_service_invalidate_ranging();
    workflow_service_ranging_done(progress->success, progress->retry_available, progress->failure_reason);
}

static void workflow_service_placement_clear_samples(
    workflow_placement_history_t *history)
{
    history->sample_count = 0U;
    history->last_sample_valid = false;
    history->stats = (workflow_placement_stats_t){ 0 };
}

/* Median of `count` values; sorts them in place (insertion sort: at most WORKFLOW_PLACEMENT_HISTORY_MAX_SAMPLES). */
static double workflow_service_median(double *values, size_t count)
{
    for (size_t i = 1U; i < count; ++i) {
        const double key = values[i];
        size_t j = i;
        while (j > 0U && values[j - 1U] > key) {
            values[j] = values[j - 1U];
            --j;
        }
        values[j] = key;
    }
    return (count % 2U) == 1U ? values[count / 2U] : 0.5 * (values[count / 2U - 1U] + values[count / 2U]);
}

static int64_t workflow_service_round_i64(double value)
{
    return (int64_t)(value >= 0.0 ? value + 0.5 : value - 0.5);
}

/*
 *   m      = median(x);  sigma_r = max(1.4826 * median(|x - m|), floor);  outlier: |x - m| > 3 * sigma_r
 *   centre = mean of the samples that are not outliers;  sd = their sample standard deviation
 *   u95    = 2 * sd / sqrt(n used)
 *   shift  = |median(newest RECENT samples) - centre|
 */
static workflow_placement_stats_t workflow_service_placement_stats(
    const workflow_placement_history_t *history)
{
    const size_t n = history->sample_count;
    workflow_placement_stats_t stats = { 0 };
    if (n == 0U) return stats;

    double values[WORKFLOW_PLACEMENT_HISTORY_MAX_SAMPLES];
    for (size_t i = 0U; i < n; ++i) values[i] = (double)history->samples[i].height_rel_main_mm;
    const double median = workflow_service_median(values, n);

    bool keep[WORKFLOW_PLACEMENT_HISTORY_MAX_SAMPLES];
    size_t kept = n;
    for (size_t i = 0U; i < n; ++i) keep[i] = true;
    if (n > 1U) {
        for (size_t i = 0U; i < n; ++i) values[i] = fabs((double)history->samples[i].height_rel_main_mm - median);
        double sigma_r = 1.4826 * workflow_service_median(values, n);
        if (sigma_r < WORKFLOW_PLACEMENT_SIGMA_FLOOR_MM) sigma_r = WORKFLOW_PLACEMENT_SIGMA_FLOOR_MM;
        size_t outliers = 0U;
        for (size_t i = 0U; i < n; ++i) {
            if (fabs((double)history->samples[i].height_rel_main_mm - median) > 3.0 * sigma_r) {
                keep[i] = false;
                ++outliers;
            }
        }
        const size_t allowed = n / 8U > 1U ? n / 8U : 1U;
        if (outliers <= allowed) {
            kept = n - outliers;
            stats.outliers = (uint8_t)outliers;
        } else {
            for (size_t i = 0U; i < n; ++i) keep[i] = true;
        }
    }

    double sum = 0.0;
    for (size_t i = 0U; i < n; ++i) if (keep[i]) sum += (double)history->samples[i].height_rel_main_mm;
    const double centre = sum / (double)kept;
    stats.center_mm = workflow_service_round_i64(centre);
    if (kept > 1U) {
        double squares = 0.0;
        for (size_t i = 0U; i < n; ++i) {
            if (!keep[i]) continue;
            const double deviation = (double)history->samples[i].height_rel_main_mm - centre;
            squares += deviation * deviation;
        }
        const double sd = sqrt(squares / (double)(kept - 1U));
        stats.sigma_mm = (int32_t)(sd + 0.5);
        stats.u95_mm = (int32_t)ceil(2.0 * sd / sqrt((double)kept));
    }

    const size_t recent = n < WORKFLOW_PLACEMENT_RECENT_SAMPLES ? n : WORKFLOW_PLACEMENT_RECENT_SAMPLES;
    for (size_t i = 0U; i < recent; ++i) values[i] = (double)history->samples[n - recent + i].height_rel_main_mm;
    stats.shift_mm = (int32_t)ceil(fabs(workflow_service_median(values, recent) - centre));
    return stats;
}

static void workflow_service_placement_reset_history(
    workflow_placement_history_t *history)
{
    memset(history, 0, sizeof(*history));
}

static bool workflow_service_placement_update_node(
    workflow_placement_history_t *history,
    uint8_t node_id,
    uint16_t generation,
    bool vertical,
    bool height_valid,
    workflow_placement_reason_t blocker,
    int64_t height_rel_main_mm,
    uint64_t sample_ms,
    uint64_t now_ms,
    bool collect_sample,
    workflow_placement_reason_t *reason,
    int32_t *range_mm)
{
    *reason = WORKFLOW_PLACEMENT_REASON_COLLECTING;
    *range_mm = -1;
    if (!history->node_valid || history->node_id != node_id ||
        history->generation != generation) {
        workflow_service_placement_reset_history(history);
        history->node_valid = true;
        history->node_id = node_id;
        history->generation = generation;
    }
    if (history->vertical_known && history->vertical != vertical) {
        workflow_service_placement_clear_samples(history);
    }
    history->vertical_known = true;
    history->vertical = vertical;

    if (now_ms < sample_ms || !vertical || !height_valid) {
        workflow_service_placement_clear_samples(history);
        if (blocker != WORKFLOW_PLACEMENT_REASON_STABLE) {
            *reason = blocker;
        } else if (!vertical) {
            *reason = WORKFLOW_PLACEMENT_REASON_NOT_VERTICAL;
        } else if (!height_valid) {
            *reason = WORKFLOW_PLACEMENT_REASON_MAIN_REFERENCE;
        } else {
            *reason = WORKFLOW_PLACEMENT_REASON_CLOCK_BACKWARD;
        }
        return false;
    }
    if (now_ms - sample_ms > WORKFLOW_PLACEMENT_FRESH_MS) {
        workflow_service_placement_clear_samples(history);
        *reason = WORKFLOW_PLACEMENT_REASON_SAMPLE_STALE;
        return false;
    }

    while (history->sample_count > 0U) {
        const uint64_t oldest_age_ms = now_ms - history->samples[0].timestamp_ms -
            (history->blind_total_ms - history->samples[0].blind_at_insert_ms);
        if (oldest_age_ms <= WORKFLOW_PLACEMENT_WINDOW_MS) break;
        /* Sparse readings: the newest MIN_SAMPLES stay while they are inside the hard bound. */
        if (history->sample_count <= WORKFLOW_PLACEMENT_MIN_SAMPLES &&
            oldest_age_ms <= WORKFLOW_PLACEMENT_HARD_WINDOW_MS) {
            break;
        }
        --history->sample_count;
        memmove(
            &history->samples[0],
            &history->samples[1],
            history->sample_count * sizeof(history->samples[0]));
    }

    if (collect_sample && history->last_sample_valid && sample_ms < history->last_sample_ms) {
        workflow_service_placement_clear_samples(history);
        *reason = WORKFLOW_PLACEMENT_REASON_CLOCK_BACKWARD;
        return false;
    }
    /* A reading closer than the gap to the stored one adds nothing: it is the same atmosphere. */
    if (collect_sample &&
        (!history->last_sample_valid ||
         sample_ms - history->last_sample_ms >= WORKFLOW_PLACEMENT_MIN_SAMPLE_GAP_MS)) {
        /* The static assert on the capacity makes a full history impossible; guard it anyway. */
        if (history->sample_count >= WORKFLOW_PLACEMENT_HISTORY_MAX_SAMPLES) {
            workflow_service_placement_clear_samples(history);
            *reason = WORKFLOW_PLACEMENT_REASON_OVERFLOW_BLOCKED;
            return false;
        }
        history->samples[history->sample_count++] = (workflow_placement_sample_t){
            .timestamp_ms = sample_ms,
            .blind_at_insert_ms = history->blind_total_ms,
            .height_rel_main_mm = height_rel_main_mm,
        };
        history->last_sample_ms = sample_ms;
        history->last_sample_valid = true;
    }

    history->stats = workflow_service_placement_stats(history);
    if (history->sample_count < WORKFLOW_PLACEMENT_MIN_SAMPLES) return false;
    const int32_t drift_bound = (int32_t)(
        ((int64_t)history->stats.shift_mm * WORKFLOW_PLACEMENT_MAX_RANGE_MM +
         WORKFLOW_PLACEMENT_MAX_SHIFT_MM - 1) / WORKFLOW_PLACEMENT_MAX_SHIFT_MM);
    const int32_t bound = history->stats.u95_mm > drift_bound ? history->stats.u95_mm : drift_bound;
    *range_mm = bound;
    if (bound > WORKFLOW_PLACEMENT_MAX_RANGE_MM) {
        *reason = WORKFLOW_PLACEMENT_REASON_RANGE_EXCEEDED;
        return false;
    }
    *reason = WORKFLOW_PLACEMENT_REASON_STABLE;
    return true;
}

static void workflow_service_placement_set_name(
    workflow_placement_node_t *node,
    uint8_t node_id)
{
    if (node_id == NRF_TOPOLOGY_MAIN_NODE_ID) {
        workflow_service_copy_string(node->node, sizeof(node->node), "MAIN");
    } else {
        (void)snprintf(node->node, sizeof(node->node), "G%u", (unsigned)node_id);
    }
}

static bool workflow_service_confirmed_motion_observe(uint8_t channel, uint64_t receipt_ms, uint8_t orientation_state);
static bool workflow_watching_draft(workflow_step_t step)
{
    return (s_poll_scratch.layout.saved || s_poll_scratch.layout.tag_hint_mask ||
            s_poll_scratch.retry_updated_ms || (s_poll_scratch.layout.available &&
            (step == WORKFLOW_STEP_RANGING_RESULT || step == WORKFLOW_STEP_SCAN_REVIEW))) &&
        !s_poll_scratch.layout.confirmed &&
        (step == WORKFLOW_STEP_LAYOUT_READY || step == WORKFLOW_STEP_SCAN_REVIEW ||
         step == WORKFLOW_STEP_RANGING_RESULT);
}

static bool workflow_service_tracks_placement(workflow_step_t step)
{
    return workflow_watching_draft(step) || step == WORKFLOW_STEP_SCAN_REVIEW || step == WORKFLOW_STEP_PLACEMENT ||
        step == WORKFLOW_STEP_GEOMETRY_CHOICE ||
        step == WORKFLOW_STEP_GPS_CHOICE ||
        step == WORKFLOW_STEP_GPS_PENDING ||
        step == WORKFLOW_STEP_LAYOUT_READY;
}

/* Logs a node's stability state at once when its reason changes and otherwise once per log period. */
static void workflow_service_placement_log_node(
    workflow_placement_history_t *history,
    const workflow_placement_node_t *node,
    int32_t age_ms,
    uint32_t pressure_pa,
    bool periodic_due)
{
    const bool changed = !history->reason_logged || history->logged_reason != node->reason;
    if (!changed && !periodic_due) return;
    history->reason_logged = true;
    history->logged_reason = node->reason;
    ESP_LOGI(TAG,
        "PLACEMENT_STABILITY node=%s stable=%u reason=%s trigger=%s samples=%u/%u range_mm=%d limit_mm=%d "
        "age_ms=%d vertical=%u height_valid=%u height_mm=%d pressure_pa=%u sigma_mm=%d u95_mm=%d shift_mm=%d outliers=%u",
        node->node,
        node->stable ? 1U : 0U,
        workflow_core_placement_reason_name(node->reason),
        changed ? "change" : "periodic",
        (unsigned)node->sample_count,
        (unsigned)WORKFLOW_PLACEMENT_MIN_SAMPLES,
        (int)node->range_mm,
        (int)WORKFLOW_PLACEMENT_MAX_RANGE_MM,
        (int)age_ms,
        node->vertical ? 1U : 0U,
        node->height_rel_main_mm_valid ? 1U : 0U,
        (int)node->height_rel_main_mm,
        (unsigned)pressure_pa,
        (int)history->stats.sigma_mm,
        (int)history->stats.u95_mm,
        (int)history->stats.shift_mm,
        (unsigned)history->stats.outliers);
}

/* The window centre replaces the latest reading as soon as there are samples; the node has no other height. */
static void workflow_service_placement_publish_mean(
    const workflow_placement_history_t *history,
    workflow_placement_node_t *node)
{
    if (history->sample_count > 0U && node->height_rel_main_mm_valid) {
        node->height_rel_main_mm = history->stats.center_mm;
    }
}

static void workflow_prepare_layout(void);

/* Heights share MAIN as reference. Only remove a coherent shift seen
 * on at least three channels. Never mask motion or identity changes. */
static void workflow_service_placement_common_shift(const int64_t *shift_mm, uint8_t known_mask, int64_t *common_mm)
{
    int64_t sorted[NRF_TOPOLOGY_REMOTE_COUNT];
    size_t count = 0U;
    for (size_t channel = 0U; channel < NRF_TOPOLOGY_REMOTE_COUNT; ++channel) {
        if (!(known_mask & (1U << channel))) continue;
        size_t at = count++;
        while (at > 0U && sorted[at - 1U] > shift_mm[channel]) {
            sorted[at] = sorted[at - 1U];
            --at;
        }
        sorted[at] = shift_mm[channel];
    }
    if (count < 3U || sorted[count - 1U] - sorted[0] > WORKFLOW_PLACEMENT_MAX_SHIFT_MM) {
        *common_mm = 0;
        return;
    }
    *common_mm = (count & 1U) ? sorted[count / 2U] : (sorted[count / 2U - 1U] + sorted[count / 2U]) / 2;
}

static bool workflow_shift_exceeded(const int64_t *shifts, uint8_t mask)
{
    int64_t common = 0;
    workflow_service_placement_common_shift(shifts, mask, &common);
    for (unsigned i = 0; i < NRF_TOPOLOGY_REMOTE_COUNT; ++i) {
        if ((mask & (1U << i)) && llabs(shifts[i] - common) > WORKFLOW_PLACEMENT_MAX_SHIFT_MM) return true;
    }
    return false;
}

/* Air pressure drifts while nothing moves, so a settled height that left the baseline moves the baseline.
 * Only the IMU and the node set may discard a measurement or a placement. */
static void workflow_service_rebase_heights(
    const nrf_topology_placement_heights_t *placed, const int32_t *bound_mm)
{
    if (nrf_topology_service_set_placement_heights(placed) != ESP_OK) return;
    s_poll_scratch.layout_heights = *placed;
    memcpy(s_poll_scratch.layout_height_bound_mm, bound_mm, sizeof(s_poll_scratch.layout_height_bound_mm));
    workflow_layout_t *layout = &s_poll_scratch.layout;
    for (size_t channel = 0U; channel < NRF_TOPOLOGY_REMOTE_COUNT; ++channel) {
        const unsigned id = placed->node_id[channel];
        if (!placed->node_valid[channel] || id < 1U || id > NRF_TOPOLOGY_REMOTE_COUNT) continue;
        layout->baro_mm[id - 1U] = placed->height_rel_main_mm[channel];
    }
    layout->height_shifted = true;
    ESP_LOGI(TAG, "LAYOUT_HEIGHT_REBASED step=%u z_mm=%ld,%ld,%ld,%ld", (unsigned)s_core.step,
        (long)layout->baro_mm[0], (long)layout->baro_mm[1], (long)layout->baro_mm[2], (long)layout->baro_mm[3]);
}

static void workflow_service_placement_poll(bool collect_samples)
{
    workflow_placement_snapshot_t *status = &s_placement.status;
    memset(status, 0, sizeof(*status));
    s_core.placement_reference_lost = false;
    const uint64_t now_ms = workflow_service_now_ms();
    const bool tracks_placement = workflow_service_tracks_placement(s_core.step);
    nrf_topology_service_set_env_demand(s_core.step == WORKFLOW_STEP_SENSOR_CHECK, tracks_placement);
#if CONFIG_APP_SPLIT_SENSOR_I2C
    main_barometer_set_placement_polling(tracks_placement);
#endif
    device_status_snapshot_t *device = &s_poll_scratch.device;
    bool device_valid = device_status_try_get_snapshot(device) == ESP_OK;
    if (device_valid) {
        s_placement.main_cache = device->main;
        s_placement.main_cached = true;
        s_placement.main_cached_ms = now_ms;
    } else if (s_placement.main_cached && now_ms >= s_placement.main_cached_ms &&
               now_ms - s_placement.main_cached_ms <= WORKFLOW_PLACEMENT_MAIN_HOLD_MS) {
        device->main = s_placement.main_cache;
        device_valid = true;
    }
    const bool main_reference_valid = device_valid &&
        device->main.height_reference.state == DEVICE_MAIN_HEIGHT_REFERENCE_VALID &&
        device->main.height_reference.generation != 0U;
    const uint32_t main_sample_age_ms = (uint32_t)now_ms - device->main.barometer_sample_ms;
    const bool main_baro_valid = device_valid && device->main.bmp280_valid &&
        device->main.pressure_pa > 0U && device->main.barometer_sample_ms != 0U &&
        main_sample_age_ms <= WORKFLOW_PLACEMENT_FRESH_MS && main_sample_age_ms <= now_ms;
    const uint64_t main_sample_ms = main_baro_valid ? now_ms - main_sample_age_ms : now_ms;
    if (tracks_placement && main_baro_valid) {
        s_placement.main_baro_seen = true;
        s_placement.main_baro_last_valid_ms = now_ms;
    }
    const bool main_baro_held = tracks_placement && !main_baro_valid && device_valid &&
        s_placement.main_baro_seen && now_ms >= s_placement.main_baro_last_valid_ms &&
        now_ms - s_placement.main_baro_last_valid_ms <= WORKFLOW_PLACEMENT_MAIN_BARO_GRACE_MS;
    if (main_baro_held && s_placement.last_poll_ms != 0U && now_ms > s_placement.last_poll_ms &&
        now_ms - s_placement.last_poll_ms <= WORKFLOW_PLACEMENT_MAIN_BARO_GRACE_MS) {
        /* The window waits for the barometer: the time it is blind does not age the collected samples. */
        const uint64_t blind_ms = now_ms - s_placement.last_poll_ms;
        for (size_t i = 0U; i < WORKFLOW_MAX_CALIBRATION_NODES; ++i) s_placement.history[i].blind_total_ms += blind_ms;
    }
    s_placement.last_poll_ms = now_ms;
    const bool main_height_valid = main_reference_valid && (main_baro_valid || main_baro_held);
    const uint16_t main_generation = main_reference_valid
        ? device->main.height_reference.generation
        : 0U;
    const workflow_placement_reason_t main_blocker = !device_valid
        ? WORKFLOW_PLACEMENT_REASON_DEVICE_STATUS_BUSY
        : !main_reference_valid ? WORKFLOW_PLACEMENT_REASON_MAIN_REFERENCE
        : !main_baro_valid && !main_baro_held ? WORKFLOW_PLACEMENT_REASON_MAIN_BAROMETER
        : WORKFLOW_PLACEMENT_REASON_STABLE;
    const bool take_samples = tracks_placement && collect_samples;
    /* No new sample while MAIN's barometer is blind: the height of a node is relative to it. */
    const bool collect_now = take_samples && main_baro_valid;
    const bool log_due = take_samples && now_ms >= s_placement.next_log_ms;

    if (!tracks_placement) {
        for (size_t i = 0U; i < WORKFLOW_MAX_CALIBRATION_NODES; ++i) {
            workflow_service_placement_reset_history(&s_placement.history[i]);
        }
        s_placement.next_log_ms = 0U;
        s_placement.main_baro_seen = false;
    }

    workflow_placement_node_t *main_node = &status->per_node[status->per_node_count++];
    workflow_service_placement_set_name(main_node, NRF_TOPOLOGY_MAIN_NODE_ID);
    main_node->vertical = true;
    main_node->height_rel_main_mm_valid = main_height_valid;
    main_node->height_rel_main_mm = 0;
    main_node->altitude_asl_m_valid = main_baro_valid;
    if (main_baro_valid) {
        main_node->altitude_asl_m =
            (double)nrf_baro_pressure_to_altitude_mm(device->main.pressure_pa) / 1000.0;
    }
    main_node->stable = workflow_service_placement_update_node(
        &s_placement.history[0],
        NRF_TOPOLOGY_MAIN_NODE_ID,
        main_generation,
        main_node->vertical,
        main_height_valid,
        main_blocker,
        device_valid ? device->main.barometer_filtered_altitude_mm : 0,
        main_sample_ms,
        now_ms,
        collect_now,
        &main_node->reason,
        &main_node->range_mm);
    main_node->sample_count = (uint8_t)s_placement.history[0].sample_count;
    if (take_samples) {
        workflow_service_placement_log_node(
            &s_placement.history[0], main_node, 0,
            device_valid ? device->main.pressure_pa : 0U, log_due);
    }

    nrf_topology_snapshot_t *topology = &s_poll_scratch.topology;
    const bool topology_valid = nrf_topology_service_get_snapshot(topology) == ESP_OK;
    const bool watch = workflow_watching_draft(s_core.step);
    s_poll_scratch.draft_blocked = watch && !topology_valid;
    int64_t stable_shift[NRF_TOPOLOGY_REMOTE_COUNT] = {0};
    uint8_t stable_mask = 0;
    bool assigned[NRF_TOPOLOGY_REMOTE_COUNT] = { false };
    int32_t height_bound_mm[NRF_TOPOLOGY_REMOTE_COUNT] = {0};
    nrf_topology_placement_heights_t placed = { .valid = main_height_valid, .generation = main_generation };
    bool all_stable = topology_valid && tracks_placement && main_node->stable;
    if (topology_valid) {
        for (uint8_t channel = 0U; channel < NRF_TOPOLOGY_REMOTE_COUNT; ++channel) {
            const nrf_topology_node_snapshot_t *remote = &topology->remotes[channel];
            if (remote->state != NRF_TOPOLOGY_NODE_ASSIGNED) continue;
            assigned[channel] = true;
            workflow_placement_node_t *node =
                &status->per_node[status->per_node_count++];
            workflow_service_placement_set_name(node, remote->node_id);

            nrf_remote_sensor_cache_t *cache = &s_poll_scratch.remote_sensor;
            memset(cache, 0, sizeof(*cache));
            const bool cache_read =
                nrf_topology_service_get_sensor_snapshot(channel, cache) == ESP_OK;
            const uint64_t remote_now_ms = workflow_service_now_ms();
            const bool cache_current = cache_read && cache->identity_valid &&
                cache->topology_current && cache->response_valid &&
                cache->identity.node_id == remote->node_id &&
                remote_now_ms >= cache->esp_receipt_uptime_ms &&
                remote_now_ms - cache->esp_receipt_uptime_ms <= WORKFLOW_PLACEMENT_FRESH_MS;
            /* A stop before CONFIRM must not erase sustained motion observed since SAVE.
             * A lone MOVING frame only delays confirmation (nRF settling interval). */
            if (watch) {
                if (!cache_current || cache->sensor.orientation_state != NRF_UPSTREAM_ORIENTATION_STATE_ACCEPTED)
                    s_poll_scratch.draft_blocked = true;
                if (cache_current && cache->esp_receipt_uptime_ms > s_poll_scratch.draft_since_ms &&
                    workflow_service_confirmed_motion_observe(channel, cache->esp_receipt_uptime_ms,
                        cache->sensor.orientation_state))
                    s_poll_scratch.draft_motion = s_poll_scratch.draft_changed = true;
            }
            const bool environment_valid = cache_current &&
                (cache->sensor.valid_mask & NRF_UPSTREAM_SENSOR_VALID_ENV) != 0U &&
                cache->sensor.pressure_pa > 0U;
            const bool environment_missing = cache_current && !environment_valid &&
                cache->sensor.orientation_state == NRF_UPSTREAM_ORIENTATION_STATE_ACCEPTED &&
                cache->sensor.reference_state == NRF_UPSTREAM_REFERENCE_VALID &&
                cache->sensor.reference_generation == main_generation;
            workflow_placement_history_t *history = &s_placement.history[(size_t)channel + 1U];
            if ((!cache_current || environment_missing) && main_reference_valid && history->node_valid &&
                history->node_id == remote->node_id && history->generation == main_generation &&
                (!cache_read || !cache->identity_valid || cache->identity.node_id == remote->node_id) &&
                history->last_sample_valid && remote_now_ms >= history->last_sample_ms &&
                remote_now_ms - history->last_sample_ms <= WORKFLOW_PLACEMENT_FRESH_MS) {
                node->reason = environment_missing ? WORKFLOW_PLACEMENT_REASON_NODE_ENVIRONMENT :
                    WORKFLOW_PLACEMENT_REASON_NODE_STALE;
                node->range_mm = -1;
                node->sample_count = (uint8_t)history->sample_count;
                if (take_samples) workflow_service_placement_log_node(history, node, -1, 0U, log_due);
                all_stable = false;
                continue;
            }
            node->vertical = cache_current &&
                cache->sensor.orientation_state == NRF_UPSTREAM_ORIENTATION_STATE_ACCEPTED;
            const bool reference_matches = cache_current &&
                cache->sensor.reference_state == NRF_UPSTREAM_REFERENCE_VALID &&
                cache->sensor.reference_generation == main_generation;
            node->height_rel_main_mm_valid = main_height_valid && environment_valid &&
                reference_matches;
            if (node->height_rel_main_mm_valid) {
                node->height_rel_main_mm = nrf_baro_density_corrected_height_mm(
                    (int64_t)cache->sensor.relative_z_mm -
                        (int64_t)device->main.height_reference.relative_z_mm,
                    device->main.bmp280_valid,
                    device->main.pressure_pa,
                    device->main.temperature_mc);
            }
            node->altitude_asl_m_valid = environment_valid;
            if (environment_valid) {
                node->altitude_asl_m = (double)cache->sensor.altitude_mm / 1000.0;
            }
            /* A reboot clears both references. Levelling alone cannot restore the
             * shared height origin. Require a fresh ENV reading before diagnosing it. */
            const bool reference_lost = main_reference_valid && environment_valid &&
                !reference_matches && cache->sensor.reference_state != NRF_UPSTREAM_REFERENCE_SENSOR_INVALID;
            if (reference_lost && s_core.step == WORKFLOW_STEP_PLACEMENT) {
                s_core.placement_reference_lost = true;
            }
            const workflow_placement_reason_t blocker = !cache_current
                ? WORKFLOW_PLACEMENT_REASON_NODE_STALE
                : reference_lost ? WORKFLOW_PLACEMENT_REASON_NODE_REFERENCE
                : !node->vertical ? WORKFLOW_PLACEMENT_REASON_NOT_VERTICAL
                : main_blocker != WORKFLOW_PLACEMENT_REASON_STABLE ? main_blocker
                : !environment_valid ? WORKFLOW_PLACEMENT_REASON_NODE_ENVIRONMENT
                : !reference_matches ? WORKFLOW_PLACEMENT_REASON_NODE_REFERENCE
                : WORKFLOW_PLACEMENT_REASON_STABLE;
            node->stable = workflow_service_placement_update_node(
                history,
                remote->node_id,
                node->height_rel_main_mm_valid ? main_generation : 0U,
                node->vertical,
                node->height_rel_main_mm_valid,
                blocker,
                node->height_rel_main_mm,
                cache->esp_receipt_uptime_ms,
                remote_now_ms,
                collect_now && cache_current,
                &node->reason,
                &node->range_mm);
            node->sample_count = (uint8_t)history->sample_count;
            workflow_service_placement_publish_mean(history, node);
            if (watch && node->stable && node->height_rel_main_mm_valid &&
                s_poll_scratch.layout_heights.node_valid[channel]) {
                stable_shift[channel] = (int64_t)node->height_rel_main_mm - s_poll_scratch.layout_heights.height_rel_main_mm[channel];
                stable_mask |= (uint8_t)(1U << channel);
            }
            placed.node_valid[channel] = node->stable && node->height_rel_main_mm_valid;
            if (remote->node_id > 0U && remote->node_id <= NRF_TOPOLOGY_REMOTE_COUNT)
                height_bound_mm[remote->node_id - 1U] = node->range_mm;
            placed.node_id[channel] = remote->node_id;
            placed.height_rel_main_mm[channel] = (int32_t)node->height_rel_main_mm;
            if (take_samples) {
                if (reference_lost && (!history->reason_logged || history->logged_reason != node->reason)) {
                    ESP_LOGI(TAG, "PLACEMENT_REFERENCE node=%s tca=%u main_gen=%u ref_state=%u ref_gen=%u imu_state=%u imu_gen=%u orientation=%u",
                        node->node, (unsigned)channel, (unsigned)main_generation,
                        (unsigned)cache->sensor.reference_state, (unsigned)cache->sensor.reference_generation,
                        (unsigned)cache->sensor.imu_cal_state, (unsigned)cache->sensor.imu_cal_generation,
                        (unsigned)cache->sensor.orientation_state);
                }
                const uint64_t age = remote_now_ms - cache->esp_receipt_uptime_ms;
                const int32_t age_ms = cache_read && remote_now_ms >= cache->esp_receipt_uptime_ms
                    ? (int32_t)(age > INT32_MAX ? INT32_MAX : age)
                    : -1;
                workflow_service_placement_log_node(
                    history, node, age_ms, cache_read ? cache->sensor.pressure_pa : 0U, log_due);
            }
            all_stable = all_stable && node->stable;
        }
    }
    for (size_t channel = 0U; channel < NRF_TOPOLOGY_REMOTE_COUNT; ++channel) {
        if (!assigned[channel]) {
            workflow_service_placement_reset_history(&s_placement.history[channel + 1U]);
        }
    }
    const bool height_shifted = workflow_shift_exceeded(stable_shift, stable_mask);
    if (log_due) s_placement.next_log_ms = now_ms + WORKFLOW_PLACEMENT_LOG_PERIOD_MS;
    status->all_stable = all_stable;
    /*
     * The geometry of the ranging and of the recording takes Z from the settled heights, not from the reading of
     * the instant. They follow the window while the placement is tracked, stay as they were through ranging and
     * recording (the nodes are not touched then), and go when the workflow returns to before the placement.
     */
    if (tracks_placement) {
        placed.all_stable = status->all_stable;
        if (!s_poll_scratch.layout.available &&
            nrf_topology_service_set_placement_heights(&placed) == ESP_OK &&
            topology_valid && placed.all_stable) {
            s_poll_scratch.layout_members = *topology;
            s_poll_scratch.layout_heights = placed;
            memcpy(s_poll_scratch.layout_height_bound_mm, height_bound_mm, sizeof(height_bound_mm));
            /* A moved sensor returns here without another PLACEMENT_CONFIRMED command. */
            if (s_core.step == WORKFLOW_STEP_LAYOUT_READY || s_core.step == WORKFLOW_STEP_SCAN_REVIEW)
                workflow_prepare_layout();
        } else if (collect_samples && height_shifted && placed.all_stable) {
            /* Not inside a command: its Z was checked against the baseline the operator saw. */
            workflow_service_rebase_heights(&placed, height_bound_mm);
        }
    } else if (s_core.step < WORKFLOW_STEP_PLACEMENT) {
        (void)nrf_topology_service_set_placement_heights(NULL);
    }
}

/* Assigned remotes that have not reported "level"; refreshed together with the assigned count. */
static uint8_t s_unleveled_remotes;

static uint8_t workflow_service_assigned_remote_count(void)
{
    nrf_topology_snapshot_t *topology = &s_poll_scratch.topology;
    if (nrf_topology_service_get_snapshot(topology) != ESP_OK) return 0U;

    size_t count = 0U;
    size_t unleveled = 0U;
    for (size_t i = 0U; i < NRF_TOPOLOGY_REMOTE_COUNT; ++i) {
        if (topology->remotes[i].state != NRF_TOPOLOGY_NODE_ASSIGNED) continue;
        ++count;
        nrf_remote_sensor_cache_t *cache = &s_poll_scratch.remote_sensor;
        if (nrf_topology_service_get_sensor_snapshot((uint8_t)i, cache) != ESP_OK ||
            !cache->response_valid || !cache->topology_current ||
            cache->sensor.orientation_state != NRF_UPSTREAM_ORIENTATION_STATE_ACCEPTED) ++unleveled;
    }
    s_unleveled_remotes = unleveled > UINT8_MAX ? UINT8_MAX : (uint8_t)unleveled;
    return count > UINT8_MAX ? UINT8_MAX : (uint8_t)count;
}

static esp_err_t workflow_service_active_object(
    char object_id[OBJECT_SERVICE_OBJECT_ID_SIZE],
    bool *active_out
)
{
    if (object_id == NULL || active_out == NULL) return ESP_ERR_INVALID_ARG;
    object_id[0] = '\0';
    *active_out = false;
    object_service_summary_t object;
    const esp_err_t err = object_service_get_active(&object);
    if (err == ESP_ERR_NOT_FOUND) return ESP_OK;
    if (err != ESP_OK) return err;
    if (!object.active || object.id[0] == '\0') return ESP_OK;
    (void)snprintf(object_id, OBJECT_SERVICE_OBJECT_ID_SIZE, "%s", object.id);
    *active_out = true;
    return ESP_OK;
}

static void workflow_service_reconcile_locked(void)
{
    const workflow_step_t previous_step = s_core.step;
    measurement_service_snapshot_t measurement;
    const esp_err_t measurement_err = measurement_service_get_snapshot(&measurement);

    char object_id[OBJECT_SERVICE_OBJECT_ID_SIZE] = {0};
    bool active_object_present = false;
    if (workflow_service_active_object(object_id, &active_object_present) == ESP_OK &&
        strcmp(object_id, s_active_object_id) != 0) {
        geo_cal_reset();
        workflow_service_calibration_cancel();
        (void)nrf_topology_service_invalidate_ranging();
        if (s_core.step == WORKFLOW_STEP_CALCULATING) {
            workflow_service_mark_calculation_orphaned_locked();
        }
        (void)snprintf(s_active_object_id, sizeof(s_active_object_id), "%s", object_id);
        memset(s_range_history, 0, sizeof(s_range_history));
        s_session_id[0] = '\0';
        s_has_scan = false;
        s_scan_storage_available = false;
        s_calc_settings_ready = false;
        s_scan_cache_valid = false;
        s_calc_settings_cache_valid = false;
        s_calc_velocity_range_set = false;
        s_calc_velocity_range_min_mps = 0.0f;
        s_calc_velocity_range_max_mps = 0.0f;
        workflow_core_reset_object(&s_core, active_object_present, true);
    }

    s_assigned_remotes = workflow_service_assigned_remote_count();
    if (measurement_err != ESP_OK) {
        workflow_service_update_session_locked(measurement_err, NULL);
        workflow_service_step_changed(previous_step, s_core.step);
        return;
    }

    if (measurement.state == MEASUREMENT_SERVICE_LIVE) {
        s_recorder_reconciliation_armed = true;
        workflow_service_update_session_locked(measurement_err, &measurement);
        workflow_service_step_changed(previous_step, s_core.step);
        return;
    }
    if (!s_recorder_reconciliation_armed) {
        workflow_service_update_session_locked(measurement_err, &measurement);
        workflow_service_step_changed(previous_step, s_core.step);
        return;
    }

    if ((measurement.state == MEASUREMENT_SERVICE_STARTING ||
        measurement.state == MEASUREMENT_SERVICE_RECORDING) && s_core.step != WORKFLOW_STEP_STOPPING) {
        workflow_core_reconcile(&s_core, WORKFLOW_STEP_RECORDING, NULL);
    }
    else if (measurement.state == MEASUREMENT_SERVICE_STOPPING && s_core.step == WORKFLOW_STEP_RECORDING) {
        workflow_core_reconcile(&s_core, WORKFLOW_STEP_STOPPING, NULL);
    }
    else if (measurement.state == MEASUREMENT_SERVICE_REVIEW &&
        (s_core.step == WORKFLOW_STEP_RECORDING || s_core.step == WORKFLOW_STEP_STOPPING)) {
        workflow_core_reconcile(&s_core, WORKFLOW_STEP_STOPPED, NULL);
    }
    else if (measurement.state == MEASUREMENT_SERVICE_ERROR &&
        (s_core.step == WORKFLOW_STEP_RECORDING || s_core.step == WORKFLOW_STEP_STOPPING ||
         s_core.step == WORKFLOW_STEP_STOPPED)) {
        char reason[sizeof(s_core.reason)];
        const esp_err_t error = measurement.stop_stage_error != ESP_OK
            ? measurement.stop_stage_error : measurement.last_error;
        if (error != ESP_OK) (void)snprintf(reason, sizeof(reason), "recording_error:%s", esp_err_to_name(error));
        else (void)snprintf(reason, sizeof(reason), "%s", "recording_error");
        workflow_core_reconcile(&s_core, WORKFLOW_STEP_RECORD_ERROR, reason);
    }
    workflow_service_update_session_locked(measurement_err, &measurement);
    workflow_service_step_changed(previous_step, s_core.step);
}

static void workflow_service_mark_calculation_orphaned_locked(void)
{
    if (s_calculation_job_id != 0U) s_orphaned_job_id = s_calculation_job_id;
    s_calculation_job_id = 0U;
}

static void workflow_service_calculation_done_locked(
    bool ok,
    workflow_calculation_class_t calculation_class,
    const char *reason
)
{
    const workflow_step_t previous_step = s_core.step;
    const workflow_command_params_t params = {
        .has_ok = true,
        .ok = ok,
        .reason = reason,
        .calculation_class = calculation_class,
    };
    if (workflow_core_apply(
            &s_core, WORKFLOW_COMMAND_CALCULATION_DONE, &params,
            s_assigned_remotes, s_placement_ready) == WORKFLOW_COMMAND_RESULT_OK) {
        s_calculation_job_id = 0U;
        workflow_service_step_changed(previous_step, s_core.step);
    }
}

static void workflow_service_calculation_start_locked(void)
{
    localization_job_status_t *status = &s_poll_scratch.job_status;
    localization_job_get_status(status);
    if (status->state == LOCALIZATION_JOB_QUEUED || status->state == LOCALIZATION_JOB_RUNNING) {
        workflow_service_calculation_done_locked(
            false, WORKFLOW_CALCULATION_CLASS_INTERNAL, "busy");
        return;
    }
    if (s_orphaned_job_id != 0U && status->job_id == s_orphaned_job_id) {
        s_orphaned_job_id = 0U;
    }

    char *json = NULL;
    uint32_t budget_ms = 0U;
    esp_err_t err = s_active_object_id[0] == '\0'
        ? ESP_ERR_NOT_FOUND
        : object_store_get_calc_settings_json_cached(s_active_object_id, &json);
    if (err == ESP_OK && json != NULL) {
        err = workflow_service_parse_calc_settings_locked(
            json, &budget_ms, &s_poll_scratch.calculation_config, NULL, NULL);
    }
    free(json);
    if (err != ESP_OK) {
        workflow_service_calculation_done_locked(
            false, WORKFLOW_CALCULATION_CLASS_INTERNAL, "calc_settings_invalid");
        return;
    }

    uint32_t job_id = 0U;
    err = localization_job_submit(
        s_active_object_id,
        s_session_id,
        &s_poll_scratch.calculation_config,
        budget_ms,
        &job_id);
    if (err != ESP_OK) {
        char reason[WORKFLOW_REASON_MAX];
        (void)snprintf(reason, sizeof(reason), "submit_failed:%s", esp_err_to_name(err));
        workflow_service_calculation_done_locked(
            false, WORKFLOW_CALCULATION_CLASS_INTERNAL, reason);
        return;
    }
    s_calculation_job_id = job_id;
    memset(&s_channel_health, 0, sizeof(s_channel_health));
    if (!s_poll_first_calculation_seen) {
        s_poll_first_calculation_seen = true;
        atomic_store_explicit(&s_poll_hwm_after_first_calculation, true, memory_order_release);
    }
    (void)workflow_core_set_progress(&s_core, 0);
}

static void workflow_service_calculation_poll_locked(void)
{
    if (s_calculation_job_id == 0U && s_orphaned_job_id == 0U) return;
    localization_job_status_t *status = &s_poll_scratch.job_status;
    localization_job_get_status(status);

    if (s_orphaned_job_id != 0U && status->job_id == s_orphaned_job_id) {
        if (status->state == LOCALIZATION_JOB_QUEUED || status->state == LOCALIZATION_JOB_RUNNING) return;
        s_orphaned_job_id = 0U;
    } else if (s_orphaned_job_id != 0U) {
        s_orphaned_job_id = 0U;
    }

    if (s_calculation_job_id == 0U || s_core.step != WORKFLOW_STEP_CALCULATING ||
        status->job_id != s_calculation_job_id ||
        strcmp(status->object_id, s_active_object_id) != 0 ||
        strcmp(status->session_id, s_session_id) != 0) {
        return;
    }
    if (status->state == LOCALIZATION_JOB_QUEUED || status->state == LOCALIZATION_JOB_RUNNING) {
        (void)workflow_core_set_progress(&s_core, (int)status->progress_percent);
        return;
    }
    if (status->state != LOCALIZATION_JOB_SUCCEEDED && status->state != LOCALIZATION_JOB_FAILED) return;

    s_channel_health.flat_channel_mask = status->summary.channel_health.flat_channel_mask;
    s_channel_health.identical_pair_mask = status->summary.channel_health.identical_pair_mask;
    const localization_recommendation_t *recommendation = &status->summary.recommendation;
    const bool ok = status->state == LOCALIZATION_JOB_SUCCEEDED && recommendation->successful;
    workflow_calculation_class_t calculation_class = WORKFLOW_CALCULATION_CLASS_NONE;
    const char *reason = recommendation->reason_summary;
    if (!ok) {
        switch (recommendation->action) {
            case LOCALIZATION_RECOMMENDATION_RECORD_AGAIN:
                calculation_class = WORKFLOW_CALCULATION_CLASS_RECORD_AGAIN;
                break;
            case LOCALIZATION_RECOMMENDATION_MOVE_SENSORS:
                calculation_class = WORKFLOW_CALCULATION_CLASS_MOVE_SENSORS;
                break;
            case LOCALIZATION_RECOMMENDATION_NONE:
            default:
                calculation_class = WORKFLOW_CALCULATION_CLASS_INTERNAL;
                break;
        }
        if (status->state == LOCALIZATION_JOB_FAILED && status->error != ESP_OK) {
            reason = esp_err_to_name(status->error);
            /* localization_calculate refuses a session with fewer than 3 participating geophones (a recording made
             * with the remote-count gate bypassed has no geometry): say that instead of the bare error name. */
            if (status->error == ESP_ERR_INVALID_STATE && status->summary.participating_channel_count < 3U) {
                reason = "insufficient_geophones";
            }
        }
        if (reason == NULL || reason[0] == '\0') reason = "calculation_failed";
    }
    workflow_service_calculation_done_locked(ok, calculation_class, reason);
}

static void workflow_service_abort_starting(bool reset_geo_cal)
{
    if (reset_geo_cal) {
        if (s_mutex != NULL && workflow_service_lock()) {
            geo_cal_reset();
            workflow_service_unlock();
        }
    }
    if (s_async_queue != NULL) {
        vQueueDelete(s_async_queue);
        s_async_queue = NULL;
    }
    if (s_async_enqueue_mutex != NULL) {
        vSemaphoreDelete(s_async_enqueue_mutex);
        s_async_enqueue_mutex = NULL;
    }
    if (s_poll_stop_ack != NULL) {
        vSemaphoreDelete(s_poll_stop_ack);
        s_poll_stop_ack = NULL;
    }
    if (s_mutex != NULL) {
        vSemaphoreDelete(s_mutex);
        s_mutex = NULL;
    }
    s_poll_task = NULL;
    s_poll_join_pending = false;
    memset(&s_core, 0, sizeof(s_core));
    atomic_store_explicit(&s_lifecycle, WORKFLOW_LIFECYCLE_STOPPED, memory_order_seq_cst);
}

esp_err_t workflow_service_init(void)
{
    int expected = atomic_load_explicit(&s_lifecycle, memory_order_seq_cst);
    for (;;) {
        if (expected == WORKFLOW_LIFECYCLE_RUNNING) return ESP_OK;
        if (expected != WORKFLOW_LIFECYCLE_STOPPED) return ESP_ERR_INVALID_STATE;
        if (atomic_compare_exchange_weak_explicit(
                &s_lifecycle,
                &expected,
                WORKFLOW_LIFECYCLE_STARTING,
                memory_order_seq_cst,
                memory_order_seq_cst)) {
            break;
        }
    }
    if (s_poll_task != NULL || s_poll_join_pending) {
        atomic_store_explicit(&s_lifecycle, WORKFLOW_LIFECYCLE_STOPPED, memory_order_seq_cst);
        return ESP_ERR_INVALID_STATE;
    }
    s_mutex = xSemaphoreCreateMutex();
    if (s_mutex == NULL) {
        atomic_store_explicit(&s_lifecycle, WORKFLOW_LIFECYCLE_STOPPED, memory_order_seq_cst);
        return ESP_ERR_NO_MEM;
    }
    s_async_enqueue_mutex = xSemaphoreCreateMutex();
    s_poll_stop_ack = xSemaphoreCreateBinary();
    s_async_queue = xQueueCreate(WORKFLOW_ASYNC_QUEUE_DEPTH, sizeof(workflow_async_command_t));
    if (s_async_enqueue_mutex == NULL || s_poll_stop_ack == NULL || s_async_queue == NULL) {
        workflow_service_abort_starting(false);
        return ESP_ERR_NO_MEM;
    }

    char object_id[OBJECT_SERVICE_OBJECT_ID_SIZE] = {0};
    bool active_object_present = false;
    (void)workflow_service_active_object(object_id, &active_object_present);
    (void)snprintf(s_active_object_id, sizeof(s_active_object_id), "%s", object_id);
    workflow_core_init(&s_core, active_object_present);
    geo_cal_init();
    if (workflow_service_lock()) {
        s_assigned_remotes = workflow_service_assigned_remote_count();
        workflow_service_unlock();
    }
    s_placement_ready_predicate = NULL;
    s_placement_ready_context = NULL;
    s_session_id[0] = '\0';
    memset(&s_last_async, 0, sizeof(s_last_async));
    memset(&s_last_material_save, 0, sizeof(s_last_material_save));
    s_placement_ready = false;
    s_has_scan = false;
    s_scan_storage_available = false;
    s_scan_cache_valid = false;
    s_scan_cache_updated_ms = 0U;
    s_scan_cache_step = WORKFLOW_STEP_COUNT;
    s_scan_cache_object_id[0] = '\0';
    s_scan_cache_session_id[0] = '\0';
    s_calc_settings_ready = false;
    s_calc_settings_cache_valid = false;
    s_calc_settings_cache_updated_ms = 0U;
    s_calc_settings_cache_object_id[0] = '\0';
    s_calc_material[0] = '\0';
    s_calc_velocity_range_set = false;
    s_calc_velocity_range_min_mps = 0.0f;
    s_calc_velocity_range_max_mps = 0.0f;
    s_calculation_job_id = 0U;
    s_orphaned_job_id = 0U;
    atomic_store_explicit(&s_poll_hwm_after_first_calculation, false, memory_order_relaxed);
    atomic_store_explicit(&s_poll_missed_deadlines, 0U, memory_order_relaxed);
    s_poll_first_calculation_seen = false;
    s_poll_task = NULL;
    atomic_store_explicit(&s_poll_stop_requested, false, memory_order_release);
    s_poll_join_pending = false;
    s_async_queue_occupancy = 0U;
    memset(&s_async_queue_stats, 0, sizeof(s_async_queue_stats));
    memset(&s_calibration, 0, sizeof(s_calibration));
    memset(&s_placement, 0, sizeof(s_placement));
    memset(&s_ranging, 0, sizeof(s_ranging));
    workflow_service_copy_string(
        s_calibration.status.phase,
        sizeof(s_calibration.status.phase),
        "idle");

    measurement_service_snapshot_t measurement;
    s_recorder_reconciliation_armed =
        measurement_service_get_snapshot(&measurement) == ESP_OK &&
        measurement.state == MEASUREMENT_SERVICE_LIVE;
    if (localization_job_init() != ESP_OK) {
        workflow_service_abort_starting(true);
        return ESP_ERR_NO_MEM;
    }
    memset(s_range_history, 0, sizeof(s_range_history));
    const BaseType_t task_created = workflow_service_create_poll_task(&s_poll_task);
    if (task_created != pdPASS) {
        workflow_service_abort_starting(true);
        return ESP_ERR_NO_MEM;
    }
    s_poll_join_pending = true;
    atomic_store_explicit(&s_lifecycle, WORKFLOW_LIFECYCLE_RUNNING, memory_order_seq_cst);
    return ESP_OK;
}

esp_err_t workflow_service_shutdown(void)
{
    int expected = atomic_load_explicit(&s_lifecycle, memory_order_seq_cst);
    for (;;) {
        if (expected == WORKFLOW_LIFECYCLE_STOPPED) return ESP_OK;
        if (expected != WORKFLOW_LIFECYCLE_RUNNING &&
            expected != WORKFLOW_LIFECYCLE_RETRY_REQUIRED) {
            return ESP_ERR_INVALID_STATE;
        }
        if (atomic_compare_exchange_weak_explicit(
                &s_lifecycle,
                &expected,
                WORKFLOW_LIFECYCLE_STOPPING,
                memory_order_seq_cst,
                memory_order_seq_cst)) {
            break;
        }
    }

    const TickType_t shutdown_start = xTaskGetTickCount();
    const TickType_t shutdown_budget = pdMS_TO_TICKS(APP_STOP_TIMEOUT_WORKER_MS);

    if (s_poll_join_pending) {
        atomic_store_explicit(&s_poll_stop_requested, true, memory_order_release);
        if (
            s_poll_stop_ack == NULL ||
            xSemaphoreTake(
                s_poll_stop_ack,
                shutdown_budget
            ) != pdTRUE
        ) {
            atomic_store_explicit(&s_lifecycle, WORKFLOW_LIFECYCLE_RETRY_REQUIRED, memory_order_seq_cst);
            return ESP_ERR_TIMEOUT;
        }
        s_poll_join_pending = false;
        s_poll_task = NULL;
    }

    const TickType_t lock_elapsed = (TickType_t)(xTaskGetTickCount() - shutdown_start);
    const TickType_t lock_wait = lock_elapsed < shutdown_budget
        ? (TickType_t)(shutdown_budget - lock_elapsed)
        : 0U;
    if (s_mutex == NULL || xSemaphoreTake(s_mutex, lock_wait) != pdTRUE) {
        atomic_store_explicit(&s_lifecycle, WORKFLOW_LIFECYCLE_RETRY_REQUIRED, memory_order_seq_cst);
        return ESP_ERR_TIMEOUT;
    }
    geo_cal_reset();
    workflow_service_sync_geophone_state_locked();
    bool teardown_ok = true;
#if GEO_CAL_BOARD
    {
        geo_cal_result_t cal = {0};
        geo_cal_snapshot(&cal);
        if (!geo_cal_is_safe() ||
            (cal.state != GEO_CAL_PENDING && cal.state != GEO_CAL_UNAVAILABLE)) {
            teardown_ok = false;
        }
    }
#endif
    workflow_service_unlock();
    if (!teardown_ok) {
        atomic_store_explicit(&s_lifecycle, WORKFLOW_LIFECYCLE_RETRY_REQUIRED, memory_order_seq_cst);
        return ESP_ERR_INVALID_STATE;
    }

    atomic_store_explicit(&s_lifecycle, WORKFLOW_LIFECYCLE_DRAINING, memory_order_seq_cst);
    while (atomic_load_explicit(&s_active_users, memory_order_seq_cst) != 0U) {
        if ((TickType_t)(xTaskGetTickCount() - shutdown_start) >= shutdown_budget) {
            atomic_store_explicit(&s_lifecycle, WORKFLOW_LIFECYCLE_RETRY_REQUIRED, memory_order_seq_cst);
            return ESP_ERR_TIMEOUT;
        }
#if defined(ESP_PLATFORM) || defined(INCLUDE_vTaskDelay)
        vTaskDelay(1U);
#else
        taskYIELD();
#endif
    }
    if (s_async_queue != NULL) {
        vQueueDelete(s_async_queue);
        s_async_queue = NULL;
    }
    if (s_async_enqueue_mutex != NULL) {
        vSemaphoreDelete(s_async_enqueue_mutex);
        s_async_enqueue_mutex = NULL;
    }
    if (s_poll_stop_ack != NULL) {
        vSemaphoreDelete(s_poll_stop_ack);
        s_poll_stop_ack = NULL;
    }
    if (s_mutex != NULL) {
        vSemaphoreDelete(s_mutex);
        s_mutex = NULL;
    }
    s_recorder_reconciliation_armed = false;
    s_assigned_remotes = 0U;
    s_unleveled_remotes = 0U;
    s_active_object_id[0] = '\0';
    s_session_id[0] = '\0';
    s_calculation_job_id = 0U;
    s_orphaned_job_id = 0U;
    s_scan_cache_valid = false;
    s_scan_storage_available = false;
    s_calc_settings_cache_valid = false;
    s_calc_material[0] = '\0';
    s_calc_velocity_range_set = false;
    s_calc_velocity_range_min_mps = 0.0f;
    s_calc_velocity_range_max_mps = 0.0f;
    atomic_store_explicit(&s_poll_hwm_after_first_calculation, false, memory_order_relaxed);
    s_poll_first_calculation_seen = false;
    s_placement_ready_predicate = NULL;
    s_placement_ready_context = NULL;
    memset(&s_calibration, 0, sizeof(s_calibration));
    memset(&s_placement, 0, sizeof(s_placement));
    memset(&s_ranging, 0, sizeof(s_ranging));
    memset(&s_core, 0, sizeof(s_core));
    atomic_store_explicit(&s_lifecycle, WORKFLOW_LIFECYCLE_STOPPED, memory_order_seq_cst);
    return ESP_OK;
}

/* When each remote began showing MOVING and when its last MOVING frame arrived (ESP receipt time); 0 = not moving. */
static uint64_t s_confirmed_motion_since_ms[NRF_TOPOLOGY_REMOTE_COUNT];
static uint64_t s_confirmed_motion_last_ms[NRF_TOPOLOGY_REMOTE_COUNT];

static void workflow_service_confirmed_motion_reset(void)
{
    memset(s_confirmed_motion_since_ms, 0, sizeof(s_confirmed_motion_since_ms));
    memset(s_confirmed_motion_last_ms, 0, sizeof(s_confirmed_motion_last_ms));
}

/* True once a node has shown MOVING without a gap for WORKFLOW_CONFIRMED_MOTION_HOLD_MS. */
static bool workflow_service_confirmed_motion_observe(uint8_t channel, uint64_t receipt_ms, uint8_t orientation_state)
{
    if (orientation_state == NRF_UPSTREAM_ORIENTATION_STATE_ACCEPTED) {
        s_confirmed_motion_since_ms[channel] = 0U;
        s_confirmed_motion_last_ms[channel] = 0U;
        return false;
    }
    if (orientation_state != NRF_UPSTREAM_ORIENTATION_STATE_MOVING) return false;
    const uint64_t last = s_confirmed_motion_last_ms[channel];
    if (s_confirmed_motion_since_ms[channel] == 0U || receipt_ms < last ||
        receipt_ms - last > WORKFLOW_PLACEMENT_FRESH_MS) {
        s_confirmed_motion_since_ms[channel] = receipt_ms;
    }
    s_confirmed_motion_last_ms[channel] = receipt_ms;
    return receipt_ms - s_confirmed_motion_since_ms[channel] >= WORKFLOW_CONFIRMED_MOTION_HOLD_MS;
}

/*
 * ESP_OK: the confirmed setup holds. ESP_ERR_INVALID_STATE: something proves it changed (membership, sustained motion,
 * a new height reference), so the confirmation is dropped for good. ESP_ERR_TIMEOUT or another code: it cannot be
 * checked right now (stale snapshot after a bus error, quiet barometer); nothing moved, so the confirmation stays and
 * only START waits.
 */
static esp_err_t workflow_service_confirmed_setup_status(void)
{
    nrf_topology_snapshot_t *topology = &s_poll_scratch.topology;
    nrf_topology_ranging_result_t *accepted = &s_poll_scratch.accepted_ranging;
    device_status_snapshot_t *device = &s_poll_scratch.device;
    if (nrf_topology_service_get_snapshot(topology) != ESP_OK) return ESP_ERR_TIMEOUT;
    const esp_err_t accepted_err = nrf_topology_service_get_accepted_ranging_result(
        s_active_object_id, topology, workflow_service_now_ms(), accepted);
    if (accepted_err == ESP_ERR_TIMEOUT) return ESP_ERR_TIMEOUT;
    if (accepted_err != ESP_OK) {
        workflow_service_confirmed_motion_reset();
        return ESP_ERR_INVALID_STATE;
    }
    const uint64_t now_ms = workflow_service_now_ms();
    bool moved = false;
    for (uint8_t channel = 0U; channel < NRF_TOPOLOGY_REMOTE_COUNT; ++channel) {
        const nrf_topology_node_snapshot_t *remote = &topology->remotes[channel];
        nrf_remote_sensor_cache_t *cache = &s_poll_scratch.remote_sensor;
        if (remote->state != NRF_TOPOLOGY_NODE_ASSIGNED ||
            nrf_topology_service_get_sensor_snapshot(channel, cache) != ESP_OK) continue;
        if (cache->identity_valid && cache->topology_current && cache->response_valid &&
            cache->identity.node_id == remote->node_id && cache->esp_receipt_uptime_ms > accepted->timestamp_ms &&
            cache->esp_receipt_uptime_ms <= now_ms &&
            now_ms - cache->esp_receipt_uptime_ms <= WORKFLOW_PLACEMENT_FRESH_MS &&
            workflow_service_confirmed_motion_observe(
                channel, cache->esp_receipt_uptime_ms, cache->sensor.orientation_state)) {
            moved = true;
        }
    }
    if (moved) {
        workflow_service_confirmed_motion_reset();
        return ESP_ERR_INVALID_STATE;
    }
    if (accepted->main_height_reference_generation == 0U) return ESP_OK;
    const esp_err_t err = device_status_try_get_snapshot(device);
    if (err != ESP_OK) return err;
    if (device->main.height_reference.generation != accepted->main_height_reference_generation) return ESP_ERR_INVALID_STATE;
    if (device->main.height_reference.state == DEVICE_MAIN_HEIGHT_REFERENCE_VALID) return ESP_OK;
    /* A barometer that went quiet keeps the reference it had and returns to VALID with the next good sample. */
    return device->main.height_reference.state == DEVICE_MAIN_HEIGHT_REFERENCE_SENSOR_INVALID
        ? ESP_ERR_TIMEOUT : ESP_ERR_INVALID_STATE;
}

static void workflow_service_invalidate_geometry(void)
{
    const workflow_step_t previous = s_core.step;
    (void)nrf_topology_service_invalidate_ranging();
    (void)nrf_topology_service_set_placement_heights(NULL);
    workflow_service_confirmed_motion_reset();
    s_poll_scratch.retry_updated_ms = 0;
    /* Never mix pre-move samples with the next settled placement window. */
    memset(&s_placement, 0, sizeof(s_placement));
    s_placement_ready = false;
    memset(&s_poll_scratch.layout, 0, sizeof(s_poll_scratch.layout));
    memset(&s_poll_scratch.layout_members, 0, sizeof(s_poll_scratch.layout_members));
    memset(&s_poll_scratch.layout_heights, 0, sizeof(s_poll_scratch.layout_heights));
    memset(&s_poll_scratch.layout_height_bound_mm, 0, sizeof(s_poll_scratch.layout_height_bound_mm));
    /* Reacquire heights after a scan without selecting Bluetooth for the user.
     * The old coordinates and tag hints remain invalid even after settling. */
    /* A failed presence read is not evidence that the selected scan was removed. */
    const bool review = previous == WORKFLOW_STEP_SCAN_REVIEW &&
        (s_has_scan || !s_scan_storage_available) &&
        s_poll_scratch.draft_changed && !s_poll_scratch.draft_motion;
    ESP_LOGW(TAG, "GEOMETRY_INVALIDATED step=%u review=%u motion=%u draft_changed=%u",
        (unsigned)previous, (unsigned)review, (unsigned)s_poll_scratch.draft_motion,
        (unsigned)s_poll_scratch.draft_changed);
    s_poll_scratch.draft_motion = false;
    s_poll_scratch.draft_changed = false;
    workflow_core_reconcile(&s_core, review ? WORKFLOW_STEP_SCAN_REVIEW : WORKFLOW_STEP_LAYOUT_READY,
        previous == WORKFLOW_STEP_RANGING_RESULT ? "ranging_geometry_changed" : "geometry_changed");
    workflow_service_step_changed(previous, s_core.step);
}

static void workflow_service_snapshot_locked(workflow_snapshot_t *snapshot)
{
    workflow_core_snapshot(
        &s_core, s_assigned_remotes, s_placement_ready, snapshot);
    snapshot->unleveled_remotes = s_unleveled_remotes;
    if (!s_scan_storage_available || s_active_object_id[0] == '\0') {
        snapshot->allowed_actions &= ~WORKFLOW_ACTION(WORKFLOW_COMMAND_SCAN_START);
    }
    workflow_service_copy_string(snapshot->object_id, sizeof(snapshot->object_id), s_active_object_id);
    workflow_service_copy_string(snapshot->session_id, sizeof(snapshot->session_id), s_session_id);
    snapshot->esp32_analysis_max_rate_hz = localization_archive_max_rate_hz();
    snapshot->session_sample_rate_hz = s_session_id[0] ? s_session_sample_rate_hz : 0U;
    snapshot->pb2_archive_required = LOCALIZATION_PB2_ARCHIVE_REQUIRED;
    snapshot->pb2_archive_available = localization_pb2_archive_available();
    if (!localization_archive_can_run(snapshot->session_sample_rate_hz,
                                      snapshot->esp32_analysis_max_rate_hz, snapshot->pb2_archive_required,
                                      snapshot->pb2_archive_available)) {
        snapshot->allowed_actions &= ~WORKFLOW_ACTION(WORKFLOW_COMMAND_CALCULATE_SOURCES);
    }
    snapshot->has_scan = s_has_scan;
    snapshot->calc_settings_ready = s_calc_settings_ready;
    workflow_service_copy_string(snapshot->calc_material, sizeof(snapshot->calc_material), s_calc_material);
    snapshot->calc_velocity_range_set = s_calc_velocity_range_set;
    snapshot->calc_velocity_range_min_mps = s_calc_velocity_range_min_mps;
    snapshot->calc_velocity_range_max_mps = s_calc_velocity_range_max_mps;
    snapshot->last_async = s_last_async;
    snapshot->last_material_save = s_last_material_save;
    snapshot->calibration = s_calibration.status;
#if GEO_CAL_BOARD
    geo_cal_snapshot(&snapshot->geophone_calibration);
#else
    snapshot->geophone_calibration.state = GEO_CAL_UNAVAILABLE;
#endif
    snapshot->placement = s_placement.status;
    snapshot->layout = s_poll_scratch.layout;
    if ((s_core.step == WORKFLOW_STEP_RANGING_RESULT || s_core.step == WORKFLOW_STEP_LAYOUT_READY) &&
        strcmp(s_range_session, s_session_id) == 0) {
        memcpy(snapshot->ranging_history, s_range_history, sizeof(s_range_history));
    }
    if (!snapshot->layout.available) snapshot->allowed_actions &= ~(WORKFLOW_ACTION(WORKFLOW_COMMAND_CONFIRM_LAYOUT) | WORKFLOW_ACTION(WORKFLOW_COMMAND_SAVE_LAYOUT));
    snapshot->channel_health = s_channel_health;
}

/*
 * Poll waits indefinitely for the workflow mutex; measurement, object-service,
 * topology/calibration/ranging, and localization-job getters may also wait on
 * their service mutexes. Device-status reads are try-only. Presence refresh
 * checks scan presence and uses the object store's cached settings snapshot;
 * settings file reads occur on a cold cache or generation change. The task is
 * low priority and the LVGL path uses try_get_snapshot(), never this poll.
 */
esp_err_t workflow_service_poll(void)
{
    workflow_lifecycle_t state = WORKFLOW_LIFECYCLE_STOPPED;
    if (!workflow_service_enter_reader(&state)) return ESP_ERR_INVALID_STATE;
    if (state != WORKFLOW_LIFECYCLE_RUNNING) {
        workflow_service_leave_user();
        return ESP_OK;
    }
    if (!workflow_service_lock()) {
        workflow_service_leave_user();
        return ESP_ERR_INVALID_STATE;
    }
    if (!workflow_service_running_locked(NULL)) {
        workflow_service_unlock();
        workflow_service_leave_user();
        return ESP_OK;
    }
    workflow_service_process_async_locked();
    workflow_service_reconcile_locked();
    workflow_service_calibration_poll();
    /* Completion or hardware teardown changes the allowed commands without leaving CALIB_RESULT. */
    (void)geo_cal_poll();
    workflow_service_sync_geophone_state_locked();
    workflow_service_ranging_poll();
    workflow_service_placement_poll(true);
    if ((workflow_watching_draft(s_core.step) && s_poll_scratch.draft_changed) ||
        (s_core.step == WORKFLOW_STEP_RECORD_READY &&
         workflow_service_confirmed_setup_status() == ESP_ERR_INVALID_STATE)) {
        workflow_service_invalidate_geometry();
    }
    s_placement_ready = workflow_service_placement_ready();
    workflow_service_refresh_presence_locked();
    workflow_service_calculation_poll_locked();
    workflow_service_unlock();
    workflow_service_leave_user();
    return ESP_OK;
}

esp_err_t workflow_service_get_snapshot(workflow_snapshot_t *snapshot)
{
    if (snapshot == NULL) return ESP_ERR_INVALID_ARG;
    const esp_err_t poll_err = workflow_service_poll();
    if (poll_err != ESP_OK) return poll_err;
    if (!workflow_service_enter_reader(NULL)) return ESP_ERR_INVALID_STATE;
    if (!workflow_service_lock()) {
        workflow_service_leave_user();
        return ESP_ERR_INVALID_STATE;
    }
    if (!workflow_service_readable_locked(NULL)) {
        workflow_service_unlock();
        workflow_service_leave_user();
        return ESP_ERR_INVALID_STATE;
    }
    workflow_service_snapshot_locked(snapshot);
    workflow_service_unlock();
    workflow_service_leave_user();
    return ESP_OK;
}

esp_err_t workflow_service_try_get_snapshot(workflow_snapshot_t *out)
{
    if (out == NULL) return ESP_ERR_INVALID_ARG;
    if (!workflow_service_enter_reader(NULL)) return ESP_ERR_INVALID_STATE;
    if (s_mutex == NULL) {
        workflow_service_leave_user();
        return ESP_ERR_INVALID_STATE;
    }
    if (xSemaphoreTake(s_mutex, 0U) != pdTRUE) {
        workflow_service_leave_user();
        return ESP_ERR_TIMEOUT;
    }
    if (!workflow_service_readable_locked(NULL)) {
        workflow_service_unlock();
        workflow_service_leave_user();
        return ESP_ERR_INVALID_STATE;
    }
    workflow_service_snapshot_locked(out);
    workflow_service_unlock();
    workflow_service_leave_user();
    return ESP_OK;
}


esp_err_t workflow_service_get_queue_stats(workflow_service_queue_stats_t *stats)
{
    if (stats == NULL) return ESP_ERR_INVALID_ARG;
    if (!workflow_service_enter_reader(NULL)) return ESP_ERR_INVALID_STATE;
    if (s_async_enqueue_mutex == NULL) {
        workflow_service_leave_user();
        return ESP_ERR_INVALID_STATE;
    }
    if (xSemaphoreTake(s_async_enqueue_mutex, 0U) != pdTRUE) {
        workflow_service_leave_user();
        return ESP_ERR_TIMEOUT;
    }
    if (!workflow_service_readable_locked(NULL)) {
        xSemaphoreGive(s_async_enqueue_mutex);
        workflow_service_leave_user();
        return ESP_ERR_INVALID_STATE;
    }
    *stats = s_async_queue_stats;
    xSemaphoreGive(s_async_enqueue_mutex);
    workflow_service_leave_user();
    return ESP_OK;
}

/*
 * A finished recording stays in the measurement service's REVIEW state until it is kept or deleted, and a new START is
 * refused from REVIEW. The guided workflow never said "keep", so the second recording after "Record again" was rejected
 * ("State changed" on the TFT, board log 2026-11-15 15:46: START_RECORDING result=1 after RECORD_AGAIN). Leaving the
 * review steps for anything but a delete is the user's decision to keep the recording.
 */
static bool workflow_service_step_is_review(workflow_step_t step)
{
    return step == WORKFLOW_STEP_STOPPED || step == WORKFLOW_STEP_CALCULATING || step == WORKFLOW_STEP_RESULT;
}


static void workflow_service_release_review_locked(
    workflow_command_t command,
    workflow_step_t from,
    workflow_step_t to
)
{
    if (command == WORKFLOW_COMMAND_DELETE_RECORDING) return;   /* the delete itself releases REVIEW */
    if (!workflow_service_step_is_review(from) || workflow_service_step_is_review(to)) return;
    measurement_service_snapshot_t measurement;
    if (measurement_service_get_snapshot(&measurement) != ESP_OK || measurement.state != MEASUREMENT_SERVICE_REVIEW) {
        return;
    }
    const esp_err_t err = measurement_service_keep_async();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "WORKFLOW_KEEP_RECORDING command=%d err=%s", (int)command, esp_err_to_name(err));
    }
}


/* A stored proposal is never a recording gate. Recheck channel identities,
 * observed heights and scan data before publishing a saved revision. */
static bool workflow_members(uint8_t ids[5][10], const nrf_topology_snapshot_t *members)
{
    memset(ids, 0, 5 * sizeof(*ids));
    for (unsigned i = 0; i < 5; ++i) {
        const nrf_topology_node_snapshot_t *n = i ? &members->remotes[i-1] : &members->main;
        if (n->state != NRF_TOPOLOGY_NODE_ASSIGNED || !n->hardware_id_length || n->hardware_id_length > 8U) return false;
        ids[i][0] = n->node_id;
        ids[i][1] = n->hardware_id_length;
        memcpy(&ids[i][2], n->hardware_id, n->hardware_id_length);
    }
    return true;
}

bool workflow_service_layout_members(const char *object_id, uint8_t ids[5][10])
{
    if (!object_id || !ids || !workflow_service_enter_reader(NULL)) return false;
    if (!workflow_service_lock()) {
        workflow_service_leave_user();
        return false;
    }
    if (!workflow_service_readable_locked(NULL)) {
        workflow_service_unlock();
        workflow_service_leave_user();
        return false;
    }
    const bool ok = s_poll_scratch.layout.available && !strcmp(object_id, s_active_object_id) &&
        workflow_members(ids, &s_poll_scratch.layout_members);
    workflow_service_unlock();
    workflow_service_leave_user();
    return ok;
}

static void workflow_saved_layout(workflow_layout_t *map, const object_store_layout_t *saved)
{
    uint8_t ids[5][10];
    s_poll_scratch.draft_since_ms = workflow_service_now_ms();
    s_poll_scratch.draft_motion = false;
    s_poll_scratch.draft_changed = false;
    workflow_service_confirmed_motion_reset();
    map->saved_revision = saved->revision;
    map->saved = saved->revision && workflow_members(ids, &s_poll_scratch.layout_members) &&
        !memcmp(ids, saved->identity, sizeof(ids));
    map->saved_tags = map->saved && saved->tags;
    if (map->saved) memcpy(map->saved_xyz, saved->xyz, sizeof(map->saved_xyz));
}

static void workflow_prepare_layout(void)
{
    workflow_layout_t *layout = &s_poll_scratch.layout;
    const nrf_topology_snapshot_t *members = &s_poll_scratch.layout_members;
    const nrf_topology_placement_heights_t *levels = &s_poll_scratch.layout_heights;
    uint32_t limits[NRF_TOPOLOGY_REMOTE_COUNT];
    if (members->main.state != NRF_TOPOLOGY_NODE_ASSIGNED ||
        workflow_service_ranging_load_limits(limits) != ESP_OK) return;
    unsigned seen = 0;
    for (size_t ch = 0; ch < NRF_TOPOLOGY_REMOTE_COUNT; ++ch) {
        const nrf_topology_node_snapshot_t *node = &members->remotes[ch];
        if (node->state != NRF_TOPOLOGY_NODE_ASSIGNED) continue;
        if (!node->node_id || node->node_id > 4U) return;
        const unsigned i = node->node_id - 1U;
        if (seen & (1U << i)) return;
        seen |= 1U << i;
        layout->cable_mm[i] = limits[i];
        if (levels->valid && levels->node_valid[ch] && levels->node_id[ch] == node->node_id) {
            layout->baro_mm[i] = levels->height_rel_main_mm[ch];
            layout->height_mask |= (uint8_t)(1U << i);
        }
    }
    layout->available = seen == 15U;
    object_store_layout_t saved;
    if (layout->available && object_store_layout_read(s_active_object_id, &saved) == ESP_OK)
        workflow_saved_layout(layout, &saved);
}

static void workflow_review_tags(void)
{
    workflow_layout_t *layout = &s_poll_scratch.layout;
    seismic_recorder_tag_layout_t *tags = &s_poll_scratch.tags;
    layout->tags = false;
    layout->tag_hint_mask = 0;
    if (!layout->available || seismic_recorder_read_session_tag_layout(s_active_object_id, "", tags) != ESP_OK ||
        !tags->available || !tags->scan_frame_id[0]) return;
    for (unsigned id = 0; id < 5U; ++id) {
        const seismic_recorder_tag_node_t *n = &tags->nodes[id];
        if (!n->valid || n->node_id != id || n->tag_id != id || !n->confirmed ||
            n->observations < 5U || n->views < 3U || n->views > n->observations ||
            n->uncertainty_mm < 0 || n->uncertainty_mm > 750 || n->z_mm > INT32_MAX - 58) {
            if (id == 0U) return; /* A partial draft still requires a trusted origin. */
            continue;
        }
        if (id != 0U && (layout->height_mask & (1U << (id - 1U)))) {
            /* Both estimates are MAIN-relative. Tag 1-sigma already includes MAIN.
             * Require overlap of the two-sigma tag interval and the settled
             * barometer's 95%/drift interval. Keep the measured scan Z. */
            const unsigned i = id - 1U;
            const int64_t delta = (int64_t)n->z_mm + 58 - layout->baro_mm[i];
            const int32_t bound = s_poll_scratch.layout_height_bound_mm[i];
            const int64_t tolerance = 2LL * n->uncertainty_mm + bound;
            if (bound < 0 || delta < -tolerance || delta > tolerance) continue;
        }
        if (id) {
            layout->tag_hint_mask |= (uint8_t)(1U << (id - 1U));
            layout->tag_hint_xy[id - 1U][0] = n->x_mm;
            layout->tag_hint_xy[id - 1U][1] = n->y_mm;
        }
    }
    if (layout->tag_hint_mask != 15U || tags->node_count != 5U ||
        tags->weakest_main_triangle_height_mm < SEISMIC_RECORDER_TAG_LAYOUT_MIN_TRIANGLE_HEIGHT_MM) return;
    for (unsigned id = 1; id < 5U; ++id) {
        const seismic_recorder_tag_node_t *n = &tags->nodes[id];
        const unsigned i = id - 1U;
        layout->xyz[i][0] = n->x_mm;
        layout->xyz[i][1] = n->y_mm;
        /* Tag centres are 100 mm above MAIN's base and 42 mm above each remote base. */
        layout->xyz[i][2] = n->z_mm + 58;
    }
    if (layout->saved_tags) {
        object_store_layout_t saved;
        if (object_store_layout_read(s_active_object_id, &saved) != ESP_OK ||
            saved.revision != layout->saved_revision || strcmp(saved.frame, tags->scan_frame_id))
            layout->saved = false;
    }
    layout->tags = true;
}

static bool workflow_publish_layout(workflow_step_t step, const workflow_command_params_t *params, bool save)
{
    workflow_layout_t *layout = &s_poll_scratch.layout;
    const bool tags = params->use_tags;
    if (tags && (step != WORKFLOW_STEP_SCAN_REVIEW || !layout->tags)) return false;
    if (!tags && layout->height_mask != 15U) return false;
    if (tags) {
        seismic_recorder_tag_layout_t current;
        if (seismic_recorder_read_session_tag_layout(s_active_object_id, "", &current) != ESP_OK ||
            strcmp(current.scan_frame_id, s_poll_scratch.tags.scan_frame_id) != 0 ||
            current.created_at_ms != s_poll_scratch.tags.created_at_ms ||
            !current.available || current.node_count != 5U ||
            current.weakest_main_triangle_height_mm != s_poll_scratch.tags.weakest_main_triangle_height_mm ||
            memcmp(params->layout_xyz, layout->xyz, sizeof(layout->xyz)) != 0) return false;
        for (unsigned id = 0; id < 5U; ++id) {
            const seismic_recorder_tag_node_t *a = &current.nodes[id];
            const seismic_recorder_tag_node_t *b = &s_poll_scratch.tags.nodes[id];
            if (!a->valid || !a->confirmed || a->node_id != id || a->tag_id != id ||
                a->x_mm != b->x_mm || a->y_mm != b->y_mm || a->z_mm != b->z_mm ||
                a->uncertainty_mm != b->uncertainty_mm || a->views != b->views ||
                a->observations != b->observations) return false;
        }
    }
    const bool after_ble = step == WORKFLOW_STEP_RANGING_RESULT;
    if (after_ble != (params->ranging_updated_at_ms != 0U)) return false;
    if (after_ble) {
        nrf_topology_ranging_progress_t *p = &s_poll_scratch.ranging_progress;
        if (nrf_topology_service_ranging_get_progress(p) != ESP_OK || !p->complete || p->active ||
            p->started_at_ms != params->ranging_started_at_ms ||
            p->updated_at_ms != params->ranging_updated_at_ms) return false;
    } else if (params->ranging_started_at_ms) return false;
    uint32_t limits[NRF_TOPOLOGY_REMOTE_COUNT];
    if (workflow_service_ranging_load_limits(limits) != ESP_OK ||
        memcmp(limits, layout->cable_mm, sizeof(layout->cable_mm)) != 0) return false;
    nrf_topology_ranging_geometry_t candidate = { .node_count = 5U };
    candidate.nodes[0].solved = true;
    for (unsigned i = 0; i < 4; ++i) {
        if (!tags && params->layout_xyz[i][2] != layout->baro_mm[i]) return false;
        candidate.nodes[i+1] = (nrf_topology_ranging_node_t){
            .node_id = (uint8_t)(i+1), .solved = true,
            .x_mm = params->layout_xyz[i][0], .y_mm = params->layout_xyz[i][1], .z_mm = params->layout_xyz[i][2],
            .uncertainty_mm = tags ? s_poll_scratch.tags.nodes[i+1].uncertainty_mm : 50,
        };
    }
    object_store_layout_t stored;
    if (object_store_layout_read(s_active_object_id, &stored) != ESP_OK ||
        stored.revision != params->layout_revision) return false;
    uint8_t ids[5][10];
    uint8_t current_ids[5][10];
    if (!workflow_members(ids, &s_poll_scratch.layout_members) ||
        nrf_topology_service_get_snapshot(&s_poll_scratch.topology) != ESP_OK ||
        !workflow_members(current_ids, &s_poll_scratch.topology) ||
        memcmp(ids, current_ids, sizeof(ids))) return false;
    const char *frame = tags ? s_poll_scratch.tags.scan_frame_id : "";
    if (save) {
        memcpy(stored.identity, ids, sizeof(ids));
        memcpy(stored.xyz, params->layout_xyz, sizeof(stored.xyz));
        stored.tags = tags;
        snprintf(stored.frame, sizeof(stored.frame), "%s", frame);
        if (object_store_layout_save(s_active_object_id, &stored) != ESP_OK) return false;
        workflow_saved_layout(layout, &stored);
        layout->height_shifted = false;
        return true;
    }
    if (!stored.revision || stored.tags != tags || strcmp(stored.frame, frame) ||
        memcmp(stored.identity, ids, sizeof(ids)) || memcmp(stored.xyz, params->layout_xyz, sizeof(stored.xyz)))
        return false;
    const uint64_t revision = stored.revision;
    if (nrf_topology_service_accept_layout(s_active_object_id, &s_poll_scratch.layout_members,
        &candidate, limits, s_poll_scratch.layout_heights.generation, revision, workflow_service_now_ms(), tags,
        params->ranging_started_at_ms, params->ranging_updated_at_ms) != ESP_OK) return false;
    memcpy(layout->xyz, params->layout_xyz, sizeof(layout->xyz));
    layout->tags = tags;
    layout->confirmed = true;
    layout->height_shifted = false;
    layout->revision_ms = revision;
    return true;
}

static workflow_command_result_t workflow_service_command_locked(
    workflow_command_t command,
    const workflow_command_params_t *params
)
{
    workflow_service_reconcile_locked();
    workflow_service_placement_poll(false);
    s_placement_ready = workflow_service_placement_ready();

    workflow_command_params_t applied_params = *params;
#if GEO_CAL_BOARD
    /* Only the barometer worker may finish calibration on the instrument. */
    if (command == WORKFLOW_COMMAND_CALIBRATION_DONE) return WORKFLOW_COMMAND_RESULT_NOT_ALLOWED;
#endif
    const bool layout_command = command == WORKFLOW_COMMAND_CONFIRM_LAYOUT || command == WORKFLOW_COMMAND_SAVE_LAYOUT;
    if (layout_command && params->has_generation && params->expected_generation != s_core.generation)
        return WORKFLOW_COMMAND_RESULT_STALE;
    const bool retry = command == WORKFLOW_COMMAND_RETRY && s_core.step == WORKFLOW_STEP_RANGING_RESULT;
    const bool resume = s_poll_scratch.retry_updated_ms && (command == WORKFLOW_COMMAND_CALCULATE_POSITIONS ||
        command == WORKFLOW_COMMAND_CALCULATE_POSITIONS_KEEP_WIFI);
    if ((layout_command || retry || resume) && workflow_watching_draft(s_core.step)) {
        if (s_poll_scratch.draft_changed) {
            workflow_service_invalidate_geometry();
            return WORKFLOW_COMMAND_RESULT_STALE;
        }
        if (s_poll_scratch.draft_blocked) return WORKFLOW_COMMAND_RESULT_NOT_ALLOWED;
    }
    if (layout_command && (!params->has_generation || !params->has_layout ||
        !s_poll_scratch.layout.available || strcmp(s_active_object_id, params->layout_object) != 0))
        return WORKFLOW_COMMAND_RESULT_INVALID_ARGUMENT;
    if (layout_command && params->layout_revision != s_poll_scratch.layout.saved_revision)
        return WORKFLOW_COMMAND_RESULT_STALE;
    if (command == WORKFLOW_COMMAND_SET_DISTANCE) {
        if (!params->has_generation || !params->has_distance || params->distance_mm <= 0 || params->distance_mm % 100 != 0 ||
            params->node_a == params->node_b) return WORKFLOW_COMMAND_RESULT_INVALID_ARGUMENT;
        if (params->expected_generation != s_core.generation) return WORKFLOW_COMMAND_RESULT_STALE;
        if (s_core.step != WORKFLOW_STEP_RANGING_RESULT || s_active_object_id[0] == '\0')
            return WORKFLOW_COMMAND_RESULT_NOT_ALLOWED;
        uint32_t limits[NRF_TOPOLOGY_REMOTE_COUNT];
        esp_err_t err = workflow_service_ranging_load_limits(limits);
        if (err == ESP_OK) err = nrf_topology_service_ranging_set_manual(
            params->ranging_started_at_ms, params->ranging_updated_at_ms,
            params->node_a, params->node_b, params->distance_mm, limits);
        if (err != ESP_OK) {
            /* A refused manual distance used to leave no trace: say which pair, which value and why. */
            ESP_LOGW(TAG, "RANGING_MANUAL_REJECTED pair=%u-%u distance_mm=%ld err=%s (%s)",
                (unsigned)params->node_a, (unsigned)params->node_b, (long)params->distance_mm,
                esp_err_to_name(err),
                err == ESP_ERR_INVALID_ARG ? "longer than the cables allow, or a cable length is not set"
                : err == ESP_ERR_NOT_FOUND ? "no such pair in the ranging result"
                : err == ESP_ERR_INVALID_STATE ? "the ranging result changed meanwhile"
                : "not available");
        }
        if (err == ESP_ERR_INVALID_ARG || err == ESP_ERR_NOT_FOUND) return WORKFLOW_COMMAND_RESULT_INVALID_ARGUMENT;
        if (err == ESP_ERR_INVALID_STATE) return WORKFLOW_COMMAND_RESULT_STALE;
        if (err != ESP_OK) return WORKFLOW_COMMAND_RESULT_UNAVAILABLE;
        nrf_topology_ranging_progress_t *progress = &s_poll_scratch.ranging_progress;
        err = nrf_topology_service_ranging_get_progress(progress);
        if (err == ESP_OK) err = workflow_service_ranging_save(progress);
        if (err != ESP_OK) {
            (void)nrf_topology_service_invalidate_ranging();
            applied_params.has_ok = true;
            applied_params.ok = false;
            applied_params.reason = "ranging_save_failed";
            (void)workflow_core_apply(&s_core, command, &applied_params, s_assigned_remotes, s_placement_ready);
            return WORKFLOW_COMMAND_RESULT_UNAVAILABLE;
        }
        applied_params.has_ok = true;
        applied_params.ok = progress->success;
        applied_params.reason = progress->failure_reason;
    }
    if (command == WORKFLOW_COMMAND_SCAN_START || command == WORKFLOW_COMMAND_SCAN_COMPLETE) {
        s_scan_cache_valid = false;
        workflow_service_refresh_presence_locked();
        if (s_active_object_id[0] == '\0' || !s_scan_storage_available ||
            (command == WORKFLOW_COMMAND_SCAN_COMPLETE && !s_has_scan)) {
            return WORKFLOW_COMMAND_RESULT_NOT_ALLOWED;
        }
        if (command == WORKFLOW_COMMAND_SCAN_COMPLETE) {
            applied_params.has_ok = true;
            applied_params.ok = true;
        }
    }
    if ((command == WORKFLOW_COMMAND_GPS_ACCEPT ||
         command == WORKFLOW_COMMAND_GPS_CAPTURE_FAILED) && !params->has_generation) {
        return WORKFLOW_COMMAND_RESULT_INVALID_ARGUMENT;
    }
    if (command == WORKFLOW_COMMAND_GPS_ACCEPT && s_active_object_id[0] == '\0') {
        return WORKFLOW_COMMAND_RESULT_NOT_ALLOWED;
    }
    if (command == WORKFLOW_COMMAND_CALCULATE_SOURCES && s_session_id[0] &&
        !localization_archive_can_run(s_session_sample_rate_hz, localization_archive_max_rate_hz(),
                                      LOCALIZATION_PB2_ARCHIVE_REQUIRED, localization_pb2_archive_available())) {
        if (params->has_generation && params->expected_generation != s_core.generation)
            return WORKFLOW_COMMAND_RESULT_STALE;
        return WORKFLOW_COMMAND_RESULT_NOT_ALLOWED;
    }
    if (command == WORKFLOW_COMMAND_START_RECORDING && s_core.step == WORKFLOW_STEP_RECORD_READY) {
        if (params->has_generation && params->expected_generation != s_core.generation)
            return WORKFLOW_COMMAND_RESULT_STALE;
        const esp_err_t setup_status = workflow_service_confirmed_setup_status();
        if (setup_status != ESP_OK) {
            if (setup_status == ESP_ERR_INVALID_STATE) {
                workflow_service_invalidate_geometry();
            }
            return WORKFLOW_COMMAND_RESULT_NOT_ALLOWED;
        }
    }

    const workflow_core_t previous = s_core;
    char previous_session[SEISMIC_RECORDER_SESSION_ID_SIZE];
    memcpy(previous_session, s_session_id, sizeof(previous_session));
    const workflow_command_result_t result = workflow_core_apply(
        &s_core, command, &applied_params, s_assigned_remotes, s_placement_ready);
    if (result != WORKFLOW_COMMAND_RESULT_OK) return result;


    if (command == WORKFLOW_COMMAND_SET_DISTANCE)
        s_core.ranging_retry_available = s_poll_scratch.ranging_progress.retry_available;
    if (previous.step == WORKFLOW_STEP_RANGING_RESULT && s_core.step == WORKFLOW_STEP_LAYOUT_READY) {
        /* BACK starts a fresh plan. Only RETRY may reuse this exact completed run,
         * after placement settles and the operator selects the Wi-Fi mode. */
        nrf_topology_ranging_progress_t *p = &s_poll_scratch.ranging_progress;
        s_poll_scratch.retry_updated_ms = 0;
        if (retry && previous.ranging_retry_available && p->complete &&
            !p->active && p->retry_available) {
            s_poll_scratch.retry_started_ms = p->started_at_ms;
            s_poll_scratch.retry_updated_ms = p->updated_at_ms;
        }
    }
    if (command == WORKFLOW_COMMAND_SCAN_COMPLETE) workflow_review_tags();
    if (layout_command) {
        if (!workflow_publish_layout(previous.step, params, command == WORKFLOW_COMMAND_SAVE_LAYOUT)) {
            s_core = previous;
            return WORKFLOW_COMMAND_RESULT_NOT_ALLOWED;
        }
        if (command == WORKFLOW_COMMAND_SAVE_LAYOUT) return WORKFLOW_COMMAND_RESULT_OK;
        workflow_service_confirmed_motion_reset();
    }
    if (command == WORKFLOW_COMMAND_CONFIRM && previous.step == WORKFLOW_STEP_RANGING_RESULT) {
        workflow_service_confirmed_motion_reset();
        nrf_topology_snapshot_t topology;
        nrf_topology_ranging_progress_t *progress = &s_poll_scratch.ranging_progress;
        if (s_active_object_id[0] == '\0' || nrf_topology_service_get_snapshot(&topology) != ESP_OK ||
            nrf_topology_service_ranging_get_progress(progress) != ESP_OK ||
            nrf_topology_service_accept_ranging_result(s_active_object_id, &topology, progress->updated_at_ms) != ESP_OK) {
            s_core = previous;
            return WORKFLOW_COMMAND_RESULT_NOT_ALLOWED;
        }
    }

    if (command == WORKFLOW_COMMAND_GPS_ACCEPT) {
        object_store_location_t location = {0};
        location.valid = true;
        location.latitude = params->latitude;
        location.longitude = params->longitude;
        location.accuracy_m = (float)params->accuracy_m;
        location.altitude_valid = params->altitude_valid;
        location.altitude_m = params->altitude_m;
        location.altitude_accuracy_m = (float)params->altitude_accuracy_m;
        location.captured_at_ms = params->captured_at_ms;
        workflow_service_copy_string(location.source, sizeof(location.source), "PHONE_GPS");
        const esp_err_t save_result = object_store_set_location(s_active_object_id, &location);
        if (save_result != ESP_OK) {
            ESP_LOGW(TAG, "GPS_SAVE_FAILED generation=%lu err=%d",
                (unsigned long)previous.generation, (int)save_result);
            s_core = previous;
            return WORKFLOW_COMMAND_RESULT_NOT_ALLOWED;
        }
    }

    if (s_core.step != previous.step) {
        workflow_service_placement_poll(false);
        workflow_service_step_changed(previous.step, s_core.step);
        if (s_core.step == WORKFLOW_STEP_GEOMETRY_CHOICE) workflow_prepare_layout();
        if (!workflow_service_step_has_session(s_core.step)) {
            workflow_service_update_session_locked(ESP_ERR_INVALID_STATE, NULL);
        }
    }
    if (previous.step == WORKFLOW_STEP_CALCULATING && s_core.step != WORKFLOW_STEP_CALCULATING) {
        workflow_service_mark_calculation_orphaned_locked();
    }

    if (s_core.step == WORKFLOW_STEP_CALIBRATING && previous.step != WORKFLOW_STEP_CALIBRATING) {
        if (workflow_service_calibration_start() != ESP_OK) {
            s_core = previous;
            memcpy(s_session_id, previous_session, sizeof(s_session_id));
            return WORKFLOW_COMMAND_RESULT_NOT_ALLOWED;
        }
    } else if (previous.step == WORKFLOW_STEP_CALIBRATING &&
               s_core.step != WORKFLOW_STEP_CALIBRATING) {
        workflow_service_calibration_cancel();
    } else if (command == WORKFLOW_COMMAND_RETRY &&
               previous.step == WORKFLOW_STEP_CALIB_RESULT &&
               previous.calibration_ok) {
        geo_cal_start();
        workflow_service_sync_geophone_state_locked();
    }

    esp_err_t measurement_err = ESP_OK;
    if (command == WORKFLOW_COMMAND_START_RECORDING) {
        s_session_id[0] = '\0';
        s_scan_cache_valid = false;
        measurement_err = measurement_service_start_async();
        if (measurement_err == ESP_OK) s_recorder_reconciliation_armed = true;
    } else if (command == WORKFLOW_COMMAND_STOP_RECORDING && previous.step != WORKFLOW_STEP_STOPPING) {
        measurement_err = measurement_service_stop_async();
    } else if (command == WORKFLOW_COMMAND_DELETE_RECORDING) {
        measurement_err = measurement_service_delete_async();
    }
    if (measurement_err != ESP_OK) {
        s_core = previous;
        memcpy(s_session_id, previous_session, sizeof(s_session_id));
        return WORKFLOW_COMMAND_RESULT_NOT_ALLOWED;
    }

    workflow_service_release_review_locked(command, previous.step, s_core.step);

    if (command == WORKFLOW_COMMAND_CALCULATE_SOURCES && s_core.step == WORKFLOW_STEP_CALCULATING) {
        workflow_service_calculation_start_locked();
    }
    return WORKFLOW_COMMAND_RESULT_OK;
}

static void workflow_service_process_async_locked(void)
{
    workflow_async_command_t item;
    while (workflow_service_receive_async(&item) == pdTRUE) {
        if (item.kind == WORKFLOW_ASYNC_MATERIAL_SAVE) {
            workflow_service_reconcile_locked();
            esp_err_t result = ESP_ERR_NOT_FOUND;
            if (s_active_object_id[0] != '\0') {
                const localization_material_preset_t *preset =
                    localization_material_preset_lookup(item.material_id);
                const bool custom = strcmp(item.material_id, "custom") == 0;
                if (custom || preset != NULL) {
                    uint32_t budget_ms = 0U;
                    result = localization_config_standard_processing(
                        &s_poll_scratch.calculation_config, &budget_ms);
                    if (result == ESP_OK) {
                        s_poll_scratch.calculation_config.propagation_speed_mps = custom
                            ? (double)item.custom_v_mps : (double)preset->propagation_speed_mps;
                        s_poll_scratch.calculation_config.propagation_speed_uncertainty_mps = custom
                            ? (double)item.custom_sigma_mps
                            : (double)preset->propagation_speed_uncertainty_mps;
                        if (item.has_range) {
                            s_poll_scratch.calculation_config.velocity_range.bounds =
                                (localization_velocity_bounds_t) {
                                    .v_min_mps = (float)item.range_min_mps,
                                    .v_max_mps = (float)item.range_max_mps,
                                    .vp_vs_min = 0.0f,
                                    .vp_vs_max = 0.0f,
                                    .set = true,
                                };
                            s_poll_scratch.calculation_config.velocity_range.source =
                                LOCALIZATION_VELOCITY_RANGE_SOURCE_USER;
                        }
                        char *json = NULL;
                        result = localization_config_to_json(
                            &s_poll_scratch.calculation_config, item.material_id, budget_ms, &json);
                        if (result == ESP_OK && custom && !item.has_range) {
                            cJSON *settings = cJSON_Parse(json);
                            if (settings == NULL) {
                                result = ESP_ERR_INVALID_RESPONSE;
                            } else {
                                cJSON_DeleteItemFromObjectCaseSensitive(settings, "velocity_range");
                                char *without_range = cJSON_PrintUnformatted(settings);
                                cJSON_Delete(settings);
                                if (without_range == NULL) {
                                    result = ESP_ERR_NO_MEM;
                                } else {
                                    cJSON_free(json);
                                    json = without_range;
                                }
                            }
                        }
                        if (result == ESP_OK) {
                            result = object_store_set_calc_settings_json(s_active_object_id, json);
                        }
                        cJSON_free(json);
                    }
                } else {
                    result = ESP_ERR_INVALID_ARG;
                }
            }
            s_last_material_save = (workflow_last_material_save_t) {
                .seq = item.seq,
                .result = result,
            };
            if (result == ESP_OK) {
                s_calc_settings_cache_valid = false;
                workflow_service_refresh_calc_settings_locked(workflow_service_now_ms());
            }
            continue;
        }
        const workflow_command_params_t params = {
            .has_generation = item.has_generation,
            .expected_generation = item.expected_generation,
            .has_distance = item.distance.has_distance,
            .node_a = item.distance.node_a, .node_b = item.distance.node_b,
            .distance_mm = item.distance.distance_mm,
            .ranging_started_at_ms = item.distance.ranging_started_at_ms,
            .ranging_updated_at_ms = item.distance.ranging_updated_at_ms,
        };
        s_last_async = (workflow_last_async_t){
            .seq = item.seq,
            .command = item.command,
            .result = workflow_service_command_locked(item.command, &params),
        };
        ESP_LOGI(TAG, "WORKFLOW_COMMAND_DONE seq=%lu name=%s result=%d expected_gen=%lu gen=%lu step=%s remotes=%u",
            (unsigned long)item.seq, workflow_core_command_name(item.command),
            (int)s_last_async.result, (unsigned long)item.expected_generation,
            (unsigned long)s_core.generation, workflow_core_step_name(s_core.step),
            (unsigned)s_assigned_remotes);
    }
}

workflow_command_result_t workflow_service_command(
    workflow_command_t command,
    const workflow_command_params_t *params
)
{
    if (params == NULL) return WORKFLOW_COMMAND_RESULT_INVALID_ARGUMENT;
    if (!workflow_service_enter_mutating(NULL)) return WORKFLOW_COMMAND_RESULT_UNAVAILABLE;
    if (!workflow_service_lock()) {
        workflow_service_leave_user();
        return WORKFLOW_COMMAND_RESULT_UNAVAILABLE;
    }
    if (!workflow_service_running_locked(NULL)) {
        workflow_service_unlock();
        workflow_service_leave_user();
        return WORKFLOW_COMMAND_RESULT_UNAVAILABLE;
    }
    const workflow_command_result_t result = workflow_service_command_locked(command, params);
    if (command == WORKFLOW_COMMAND_REQUEST_GPS || command == WORKFLOW_COMMAND_GPS_ACCEPT ||
        command == WORKFLOW_COMMAND_GPS_CAPTURE_FAILED) {
        ESP_LOGI(TAG, "GPS_COMMAND command=%s result=%d expected=%lu current=%lu step=%s",
            workflow_core_command_name(command), (int)result, (unsigned long)params->expected_generation,
            (unsigned long)s_core.generation, workflow_core_step_name(s_core.step));
    }
    workflow_service_unlock();
    workflow_service_leave_user();
    return result;
}

static esp_err_t workflow_service_enqueue_command(
    workflow_command_t command,
    const workflow_command_params_t *params,
    uint32_t *out_seq
)
{
    if (command < 0 || command >= WORKFLOW_COMMAND_COUNT || out_seq == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (command == WORKFLOW_COMMAND_CALIBRATION_DONE ||
        command == WORKFLOW_COMMAND_RANGING_DONE ||
        command == WORKFLOW_COMMAND_CALCULATION_DONE) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!workflow_service_enter_mutating(NULL)) return ESP_ERR_INVALID_STATE;
    if (s_async_queue == NULL || s_async_enqueue_mutex == NULL) {
        workflow_service_leave_user();
        return ESP_ERR_INVALID_STATE;
    }
    if (xSemaphoreTake(s_async_enqueue_mutex, 0U) != pdTRUE) {
        workflow_service_leave_user();
        return ESP_ERR_TIMEOUT;
    }
    if (!workflow_service_running_locked(NULL)) {
        xSemaphoreGive(s_async_enqueue_mutex);
        workflow_service_leave_user();
        return ESP_ERR_INVALID_STATE;
    }
    uint32_t seq = s_async_next_seq + 1U;
    if (seq == 0U) seq = 1U;
    workflow_async_command_t item = {
        .seq = seq,
        .kind = WORKFLOW_ASYNC_COMMAND,
        .command = command,
        .has_generation = params->has_generation,
        .expected_generation = params->expected_generation,
        .distance = {
            .has_distance = params->has_distance, .node_a = params->node_a, .node_b = params->node_b,
            .distance_mm = params->distance_mm,
            .ranging_started_at_ms = params->ranging_started_at_ms,
            .ranging_updated_at_ms = params->ranging_updated_at_ms,
        },
    };
    if (xQueueSend(s_async_queue, &item, 0U) != pdTRUE) {
        workflow_service_record_async_enqueue(false);
        xSemaphoreGive(s_async_enqueue_mutex);
        workflow_service_leave_user();
        return ESP_ERR_NO_MEM;
    }
    workflow_service_record_async_enqueue(true);
    s_async_next_seq = seq;
    *out_seq = seq;
    xSemaphoreGive(s_async_enqueue_mutex);
    workflow_service_leave_user();
    return ESP_OK;
}

esp_err_t workflow_service_command_async(workflow_command_t command, bool has_generation,
    uint32_t expected_generation, uint32_t *out_seq)
{
    if (command == WORKFLOW_COMMAND_SET_DISTANCE) return ESP_ERR_INVALID_ARG;
    const workflow_command_params_t params = {.has_generation = has_generation, .expected_generation = expected_generation};
    return workflow_service_enqueue_command(command, &params, out_seq);
}

esp_err_t workflow_service_set_distance_async(const workflow_command_params_t *params, uint32_t *out_seq)
{
    if (params == NULL || !params->has_generation || !params->has_distance ||
        params->distance_mm <= 0 || params->node_a == params->node_b) return ESP_ERR_INVALID_ARG;
    return workflow_service_enqueue_command(WORKFLOW_COMMAND_SET_DISTANCE, params, out_seq);
}

esp_err_t workflow_service_save_calc_material_range_async(
    const char *material_id,
    uint32_t custom_v_mps,
    uint32_t custom_sigma_mps,
    bool has_range,
    uint32_t range_min_mps,
    uint32_t range_max_mps
)
{
    if (material_id == NULL || strnlen(material_id, WORKFLOW_CALC_MATERIAL_ID_SIZE) >=
        WORKFLOW_CALC_MATERIAL_ID_SIZE) return ESP_ERR_INVALID_ARG;
    const bool custom = strcmp(material_id, "custom") == 0;
    const localization_material_preset_t *preset = custom
        ? NULL : localization_material_preset_lookup(material_id);
    if ((!custom && preset == NULL) ||
        (custom && (!(custom_v_mps > 50U && custom_v_mps < 8000U) ||
            custom_sigma_mps == 0U || custom_sigma_mps >= custom_v_mps)) ||
        (!custom && has_range) ||
        (has_range && (range_min_mps < 50U || range_min_mps > range_max_mps ||
            range_max_mps > 8000U || range_max_mps > 10U * range_min_mps))) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!workflow_service_enter_mutating(NULL)) return ESP_ERR_INVALID_STATE;
    if (s_async_queue == NULL || s_async_enqueue_mutex == NULL) {
        workflow_service_leave_user();
        return ESP_ERR_INVALID_STATE;
    }
    if (xSemaphoreTake(s_async_enqueue_mutex, 0U) != pdTRUE) {
        workflow_service_leave_user();
        return ESP_ERR_TIMEOUT;
    }
    if (!workflow_service_running_locked(NULL)) {
        xSemaphoreGive(s_async_enqueue_mutex);
        workflow_service_leave_user();
        return ESP_ERR_INVALID_STATE;
    }
    uint32_t seq = s_async_next_seq + 1U;
    if (seq == 0U) seq = 1U;
    workflow_async_command_t item = {
        .seq = seq,
        .kind = WORKFLOW_ASYNC_MATERIAL_SAVE,
        .custom_v_mps = custom_v_mps,
        .custom_sigma_mps = custom_sigma_mps,
        .has_range = has_range,
        .range_min_mps = range_min_mps,
        .range_max_mps = range_max_mps,
    };
    (void)snprintf(item.material_id, sizeof(item.material_id), "%s", material_id);
    if (xQueueSend(s_async_queue, &item, 0U) != pdTRUE) {
        workflow_service_record_async_enqueue(false);
        xSemaphoreGive(s_async_enqueue_mutex);
        workflow_service_leave_user();
        return ESP_ERR_NO_MEM;
    }
    workflow_service_record_async_enqueue(true);
    s_async_next_seq = seq;
    xSemaphoreGive(s_async_enqueue_mutex);
    workflow_service_leave_user();
    return ESP_OK;
}

esp_err_t workflow_service_save_calc_material_async(
    const char *material_id,
    uint32_t custom_v_mps,
    uint32_t custom_sigma_mps
)
{
    return workflow_service_save_calc_material_range_async(
        material_id, custom_v_mps, custom_sigma_mps, false, 0U, 0U);
}

esp_err_t workflow_service_set_placement_ready_predicate(
    workflow_service_placement_ready_fn predicate,
    void *context
)
{
    if (!workflow_service_enter_mutating(NULL)) return ESP_ERR_INVALID_STATE;
    if (!workflow_service_lock()) {
        workflow_service_leave_user();
        return ESP_ERR_INVALID_STATE;
    }
    if (!workflow_service_running_locked(NULL)) {
        workflow_service_unlock();
        workflow_service_leave_user();
        return ESP_OK;
    }
    s_placement_ready_predicate = predicate;
    s_placement_ready_context = context;
    s_placement_ready = workflow_service_placement_ready();
    workflow_service_unlock();
    workflow_service_leave_user();
    return ESP_OK;
}

esp_err_t workflow_service_set_progress(int progress)
{
    if (!workflow_service_enter_mutating(NULL)) return ESP_ERR_INVALID_STATE;
    if (!workflow_service_lock()) {
        workflow_service_leave_user();
        return ESP_ERR_INVALID_STATE;
    }
    if (!workflow_service_running_locked(NULL)) {
        workflow_service_unlock();
        workflow_service_leave_user();
        return ESP_OK;
    }
    const bool updated = workflow_core_set_progress(&s_core, progress);
    workflow_service_unlock();
    workflow_service_leave_user();
    return updated ? ESP_OK : ESP_ERR_INVALID_ARG;
}

esp_err_t workflow_service_notify_calc_settings_saved(const char *object_id)
{
    if (object_id == NULL || object_id[0] == '\0' || strlen(object_id) >= OBJECT_STORE_ID_SIZE) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!workflow_service_enter_mutating(NULL)) return ESP_ERR_INVALID_STATE;
    if (!workflow_service_lock()) {
        workflow_service_leave_user();
        return ESP_ERR_INVALID_STATE;
    }
    if (!workflow_service_running_locked(NULL)) {
        workflow_service_unlock();
        workflow_service_leave_user();
        return ESP_OK;
    }
    if (strcmp(object_id, s_active_object_id) == 0) {
        s_calc_settings_cache_valid = false;
        s_calc_settings_ready = false;
        s_calc_velocity_range_set = false;
        s_calc_velocity_range_min_mps = 0.0f;
        s_calc_velocity_range_max_mps = 0.0f;
        workflow_core_set_calc_settings_ready(&s_core, false);
    }
    workflow_service_unlock();
    workflow_service_leave_user();
    return ESP_OK;
}

/*
 * This call graph has no cache-disabling SPI-flash writes: settings and scan
 * presence are SD reads; measurement *_async only queues commands (the START
 * guard reserves RAM state, and workflow START supplies no object ID); topology
 * requests and barometer/device snapshots only update or copy RAM; and
 * localization_job_submit queues RAM state for its separate worker task.
 * Object activation writes and NVS/partition/SPI-flash APIs are not reachable,
 * so the fixed task stack can safely stay in PSRAM.
 */
static BaseType_t workflow_service_create_poll_task(TaskHandle_t *task_out)
{
    return xTaskCreatePinnedToCoreWithCaps(
        workflow_service_poll_task,
        "workflow_poll",
        WORKFLOW_SERVICE_POLL_STACK_BYTES,
        NULL,
        WORKFLOW_SERVICE_POLL_TASK_PRIORITY,
        task_out,
        APP_TASK_CORE_SERVICES,
        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT
    );
}

static void workflow_service_log_poll_stack_hwm(const char *phase, uint32_t poll_count)
{
    const uint32_t free_bytes = (uint32_t)uxTaskGetStackHighWaterMark(NULL);
    ESP_LOGI(TAG, "poll task STACK_HWM phase=%s free=%u of %u bytes polls=%u",
        phase,
        (unsigned)free_bytes,
        (unsigned)WORKFLOW_SERVICE_POLL_STACK_BYTES,
        (unsigned)poll_count);
}

static void workflow_service_poll_task(void *argument)
{
    (void)argument;
    uint32_t poll_count = 0U;
    TickType_t last_wake = xTaskGetTickCount();
    const TickType_t poll_period_ticks = pdMS_TO_TICKS(WORKFLOW_SERVICE_POLL_PERIOD_MS);
    for (;;) {
        if (atomic_load_explicit(&s_poll_stop_requested, memory_order_acquire)) break;
        (void)workflow_service_poll();
        ++poll_count;
        if (poll_count == 100U) workflow_service_log_poll_stack_hwm("after-100-polls", poll_count);
        if (atomic_exchange_explicit(
                &s_poll_hwm_after_first_calculation, false, memory_order_acq_rel)) {
            workflow_service_log_poll_stack_hwm("after-first-calculation", poll_count);
        }
        if (atomic_load_explicit(&s_poll_stop_requested, memory_order_acquire)) break;
        uint32_t last_wake_tick = (uint32_t)last_wake;
        const uint32_t missed_deadlines = app_tick_skip_missed_periods(
            &last_wake_tick,
            (uint32_t)xTaskGetTickCount(),
            (uint32_t)poll_period_ticks);
        last_wake = (TickType_t)last_wake_tick;
        if (missed_deadlines > 0U) {
            const uint32_t total_missed = (uint32_t)atomic_fetch_add_explicit(
                &s_poll_missed_deadlines,
                missed_deadlines,
                memory_order_relaxed) + missed_deadlines;
            ESP_LOGW(TAG, "poll missed_deadlines=%u total_missed_deadlines=%u",
                (unsigned)missed_deadlines, (unsigned)total_missed);
        }
        vTaskDelayUntil(&last_wake, poll_period_ticks);
    }
    s_poll_task = NULL;
    (void)xSemaphoreGive(s_poll_stop_ack);
    vTaskDelete(NULL);
}

#if defined(WORKFLOW_SERVICE_TEST_HARNESS)
void workflow_service_test_lock_mutex(void)
{
    if (s_mutex != NULL) (void)xSemaphoreTake(s_mutex, portMAX_DELAY);
}

void workflow_service_test_unlock_mutex(void)
{
    if (s_mutex != NULL) (void)xSemaphoreGive(s_mutex);
}

bool workflow_service_test_enter_user(void)
{
    return workflow_service_enter_reader(NULL);
}

void workflow_service_test_leave_user(void)
{
    workflow_service_leave_user();
}

uint32_t workflow_service_test_poll_missed_deadline_count(void)
{
    return (uint32_t)atomic_load_explicit(&s_poll_missed_deadlines, memory_order_relaxed);
}
#endif

#if defined(CONFIG_APP_TEST_RECORDING_SCENARIO) && CONFIG_APP_TEST_RECORDING_SCENARIO
/*
 * TEST ONLY (ESP-EMU recording scenario): submit the source calculation the way CALCULATE_SOURCES does -- the object's
 * calculation settings parsed by the same function -- without driving the whole workflow state machine.
 */
esp_err_t workflow_service_test_submit_calculation(const char *object_id, const char *session_id, uint32_t *job_id_out)
{
    if (object_id == NULL || session_id == NULL || job_id_out == NULL) return ESP_ERR_INVALID_ARG;
    localization_calculate_config_t *config =
        heap_caps_calloc(1U, sizeof(*config), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (config == NULL) return ESP_ERR_NO_MEM;
    char *json = NULL;
    uint32_t budget_ms = 0U;
    esp_err_t err = object_store_get_calc_settings_json_cached(object_id, &json);
    if (err != ESP_OK || json == NULL) {
        /* A fresh object has no saved settings: the calculation defaults apply, as for an unedited object. */
        ESP_LOGW("TEST_RECORDING", "calculation settings of %s unavailable (%s): using the defaults", object_id,
                 esp_err_to_name(err));
        free(json);
        json = NULL;
        err = localization_config_standard_processing_to_json(&json);
        if (err == ESP_OK) {
            /* The material part the user would have entered: a slow medium, so 500 Hz resolves the delays. */
            cJSON *settings = cJSON_Parse(json);
            free(json);
            json = NULL;
            err = settings != NULL ? ESP_OK : ESP_ERR_NO_MEM;
            if (err == ESP_OK &&
                (cJSON_AddStringToObject(settings, "material", "custom") == NULL ||
                 cJSON_AddNumberToObject(settings, "propagation_speed_mps", TEST_REC_SPEED_MPS) == NULL ||
                 cJSON_AddNumberToObject(settings, "propagation_speed_uncertainty_mps", TEST_REC_SPEED_UNCERTAINTY_MPS) == NULL ||
                 cJSON_AddNumberToObject(settings, "timing_uncertainty_us", TEST_REC_TIMING_UNCERTAINTY_US) == NULL)) {
                err = ESP_ERR_NO_MEM;
            }
            if (err == ESP_OK) {
                json = cJSON_PrintUnformatted(settings);
                if (json == NULL) err = ESP_ERR_NO_MEM;
            }
            cJSON_Delete(settings);
        }
    }
    if (err == ESP_OK) {
        err = workflow_service_parse_calc_settings_locked(json, &budget_ms, config, NULL, NULL);
        if (err != ESP_OK) ESP_LOGE("TEST_RECORDING", "calculation settings rejected: %s", esp_err_to_name(err));
    }
    free(json);
    if (err == ESP_OK) {
        err = localization_job_submit(object_id, session_id, config, budget_ms, job_id_out);
        if (err != ESP_OK) ESP_LOGE("TEST_RECORDING", "calculation submit rejected: %s", esp_err_to_name(err));
    }
    heap_caps_free(config);
    return err;
}
#endif

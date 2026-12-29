#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <pthread.h>
#endif
#include "sdkconfig.h"
#include "geo_cal_service.h"
#include "workflow_service.h"
#include "main_barometer.h"
#include "measurement_service.h"
#include "nrf_topology_service.h"
#include "object_service.h"
#include "object_store.h"
#include "pb2_preview.h"
#include "power_control.h"
#include "seismic_buffer.h"
#include "seismic_recorder.h"
#include "sensor_bus.h"
#include "board_config.h"
#include "device_status.h"
#include "esp_timer.h"
#include "freertos/semphr.h"
#include "host_rtos.h"
#include "workflow_service_host_fakes.h"

/* --- Hardware & PB2 fakes --- */
static pb2_preview_status_t s_preview = {
    .state = PB2_PREVIEW_LIVE, .generation = 3U, .source_stride = 1U, .source_rate_hz = 500U,
    .channels = {{.input = 1}, {.input = 2}, {.input = 5}, {.input = 6}},
};
static pb2_correction_t s_correction;
static pb2_adc8_t s_adc;
static bool s_bus_fault, s_pin_fault, s_delete_fault, s_timer_delete_fault, s_reserved, s_missing;
static int64_t s_now_us;
static unsigned s_pins[47], s_dac_code;
static unsigned s_probe_calls;
static void (*s_probe_hook)(void);
void workflow_service_test_lock_mutex(void);
void workflow_service_test_unlock_mutex(void);

int64_t esp_timer_get_time(void) { return s_now_us; }
int esp_timer_create(const esp_timer_create_args_t *args, void **timer) { (void)args; *timer = &s_now_us; return 0; }
int esp_timer_start_periodic(void *timer, uint64_t interval) { (void)timer; (void)interval; return 0; }
int esp_timer_stop(void *timer) { (void)timer; return 0; }
int esp_timer_delete(void *timer) { (void)timer; return s_timer_delete_fault ? -1 : 0; }
bool power_control_is_shutdown_requested(void) { return false; }
bool seismic_recorder_calibration_reserve(void) { if (s_reserved) return false; s_reserved = true; return true; }
void seismic_recorder_calibration_release(void) { s_reserved = false; }
int gpio_set_level(int pin, unsigned value) { if (s_pin_fault) return -1; s_pins[pin] = value; return 0; }
int gpio_config(const gpio_config_t *cfg) { (void)cfg; return 0; }
int local_sensor_bus_get_handles(sensor_bus_handles_t *h) { h->bus = &s_preview; return 0; }
int local_sensor_bus_probe_address(uint8_t addr)
{
    (void)addr;
    ++s_probe_calls;
    if (s_probe_hook) s_probe_hook();
    return s_missing ? ESP_ERR_NOT_FOUND : 0;
}
int local_sensor_bus_device_create(void *bus, uint8_t addr, unsigned hz, void **device) { (void)bus; (void)addr; (void)hz; *device = &s_dac_code; return 0; }
int local_sensor_bus_device_delete(void **device) { *device = NULL; return s_delete_fault ? -1 : 0; }
int local_sensor_bus_write_bytes(void *device, uint8_t reg, size_t count, const uint8_t *bytes)
{
    (void)device; (void)reg; (void)count;
    if (s_bus_fault) return -1;
    s_dac_code = (unsigned)bytes[0] * 256U + (unsigned)bytes[1];
    return 0;
}
void pb2_preview_get_status(pb2_preview_status_t *p) { *p = s_preview; }
void pb2_preview_set_correction(const pb2_correction_t *c) { s_correction = c ? *c : (pb2_correction_t){0}; }
bool pb2_adc8_read(const pb2_preview_status_t *p, pb2_adc8_t *out) { (void)p; *out = s_adc; return true; }

/* --- RTOS & service fakes --- */
typedef struct {
    bool is_binary;
    unsigned count;
#ifdef _WIN32
    SRWLOCK lock;
#else
    pthread_mutex_t lock;
#endif
} fake_sem_t;
static fake_sem_t *s_ack;

SemaphoreHandle_t xSemaphoreCreateMutex(void)
{
    fake_sem_t *s = calloc(1, sizeof(*s));
#ifdef _WIN32
    InitializeSRWLock(&s->lock);
#else
    pthread_mutex_init(&s->lock, NULL);
#endif
    return s;
}
SemaphoreHandle_t xSemaphoreCreateBinary(void)
{
    s_ack = calloc(1, sizeof(*s_ack));
    s_ack->is_binary = true;
    return s_ack;
}
BaseType_t xSemaphoreTake(SemaphoreHandle_t sem, TickType_t t)
{
    (void)t;
    fake_sem_t *s = sem;
    if (s == NULL) return pdFALSE;
    if (s->is_binary) {
        if (s == s_ack && s->count == 0U && !workflow_host_rtos_task_thread_running()) {
            workflow_host_rtos_run_created_task_sync();
        }
        for (unsigned tries = 0U; s->count == 0U && tries < 200U && workflow_host_rtos_task_thread_running(); ++tries) {
#ifdef _WIN32
            Sleep(5);
#else
            struct timespec ts = {0, 5000000L};
            nanosleep(&ts, NULL);
#endif
        }
        if (s->count == 0U) return pdFALSE;
        --s->count;
        return pdTRUE;
    }
#ifdef _WIN32
    if (t == 0U) return TryAcquireSRWLockExclusive(&s->lock) ? pdTRUE : pdFALSE;
    AcquireSRWLockExclusive(&s->lock);
    return pdTRUE;
#else
    if (t == 0U) return pthread_mutex_trylock(&s->lock) == 0 ? pdTRUE : pdFALSE;
    return pthread_mutex_lock(&s->lock) == 0 ? pdTRUE : pdFALSE;
#endif
}
BaseType_t xSemaphoreGive(SemaphoreHandle_t sem)
{
    fake_sem_t *s = sem;
    if (!s) return pdFALSE;
    if (s->is_binary) {
        ++s->count;
        return pdTRUE;
    }
#ifdef _WIN32
    ReleaseSRWLockExclusive(&s->lock);
#else
    pthread_mutex_unlock(&s->lock);
#endif
    return pdTRUE;
}
void vSemaphoreDelete(SemaphoreHandle_t sem)
{
    fake_sem_t *s = sem;
    if (s == s_ack) s_ack = NULL;
#ifndef _WIN32
    if (s && !s->is_binary) pthread_mutex_destroy(&s->lock);
#endif
    free(sem);
}

static char s_object_id[OBJECT_SERVICE_OBJECT_ID_SIZE] = "obj-1";
static nrf_topology_snapshot_t s_topo;
static nrf_remote_sensor_cache_t s_remotes[NRF_TOPOLOGY_REMOTE_COUNT];
static device_status_snapshot_t s_device;
static uint16_t s_height_gen;

esp_err_t measurement_service_get_snapshot(measurement_service_snapshot_t *out)
{
    memset(out, 0, sizeof(*out));
    out->initialized = true;
    out->state = MEASUREMENT_SERVICE_LIVE;
    return ESP_OK;
}
esp_err_t measurement_service_start_async(void) { return ESP_OK; }
esp_err_t measurement_service_stop_async(void) { return ESP_OK; }
esp_err_t measurement_service_delete_async(void) { return ESP_OK; }
esp_err_t measurement_service_keep_async(void) { return ESP_OK; }
esp_err_t device_status_try_get_snapshot(device_status_snapshot_t *out) { *out = s_device; return ESP_OK; }
esp_err_t object_service_get_active(object_summary_t *out)
{
    memset(out, 0, sizeof(*out));
    out->active = s_object_id[0] != '\0';
    snprintf(out->id, sizeof(out->id), "%s", s_object_id);
    return out->active ? ESP_OK : ESP_ERR_NOT_FOUND;
}
esp_err_t object_store_get_calc_settings_cached(const char *id, char *buf, size_t n) { (void)id; (void)buf; (void)n; return ESP_ERR_NOT_FOUND; }
esp_err_t object_store_get_scan_state(const char *id, bool *has_scan, bool *avail) { (void)id; *has_scan = false; *avail = false; return ESP_OK; }
esp_err_t nrf_topology_service_get_snapshot(nrf_topology_snapshot_t *out) { *out = s_topo; return ESP_OK; }
esp_err_t nrf_topology_service_get_sensor_snapshot(uint8_t ch, nrf_remote_sensor_cache_t *out)
{
    *out = ch < NRF_TOPOLOGY_REMOTE_COUNT ? s_remotes[ch] : (nrf_remote_sensor_cache_t){0};
    return ESP_OK;
}
esp_err_t nrf_topology_service_request_height_reference_capture(uint8_t *m, uint16_t *g) { *m = 0x07U; *g = ++s_height_gen; return ESP_OK; }
void nrf_topology_service_cancel_height_reference(uint16_t g, uint8_t m) { (void)g; (void)m; }
esp_err_t nrf_topology_service_request_imu_calibration(uint16_t g, uint8_t m) { (void)g; (void)m; return ESP_OK; }
esp_err_t nrf_topology_service_start_ranging(uint64_t t, const uint32_t *l) { (void)t; (void)l; return ESP_OK; }
esp_err_t nrf_topology_service_ranging_cancel(void) { return ESP_OK; }
esp_err_t nrf_topology_service_ranging_get_progress(nrf_topology_ranging_progress_t *out) { memset(out, 0, sizeof(*out)); return ESP_OK; }
esp_err_t nrf_topology_service_ranging_set_manual(uint64_t s, uint64_t u, uint8_t a, uint8_t b, int32_t d, const uint32_t *l) { (void)s; (void)u; (void)a; (void)b; (void)d; (void)l; return ESP_OK; }
esp_err_t nrf_topology_service_invalidate_ranging(void) { return ESP_OK; }
esp_err_t nrf_topology_service_accept_ranging_result(const char *id, const nrf_topology_snapshot_t *t, uint64_t u) { (void)id; (void)t; (void)u; return ESP_OK; }
esp_err_t nrf_topology_service_get_accepted_ranging_result(const char *id, const nrf_topology_snapshot_t *t, uint64_t n, nrf_topology_ranging_result_t *r) { (void)id; (void)t; (void)n; memset(r, 0, sizeof(*r)); return ESP_ERR_NOT_FOUND; }
esp_err_t nrf_topology_service_ranging_start_autonomous_limited(const nrf_cs_policy_t *p, const uint32_t *l) { (void)p; (void)l; return ESP_OK; }
esp_err_t nrf_topology_service_ranging_retry_autonomous_limited(const nrf_cs_policy_t *p, const uint32_t l[NRF_TOPOLOGY_REMOTE_COUNT], uint64_t s, uint64_t u) { (void)p; (void)l; (void)s; (void)u; return ESP_OK; }
esp_err_t nrf_topology_service_set_placement_heights(const nrf_topology_placement_heights_t *h) { (void)h; return ESP_OK; }
void nrf_topology_service_set_env_demand(bool s, bool p) { (void)s; (void)p; }
esp_err_t main_barometer_request_height_reference_capture(uint16_t g) { (void)g; return ESP_OK; }
void main_barometer_cancel_height_reference_capture(uint16_t g) { (void)g; }
void main_barometer_request_polling(void) {}
void main_barometer_cancel_polling(void) {}
void main_barometer_set_placement_polling(bool e) { (void)e; }
esp_err_t localization_job_cancel(uint32_t id) { (void)id; return ESP_OK; }
bool localization_archive_can_run(uint32_t a, uint32_t b, bool c, bool d) { (void)a; (void)b; (void)c; (void)d; return true; }
uint32_t localization_archive_max_rate_hz(void) { return 200000U; }
bool localization_pb2_archive_available(void) { return true; }
int32_t nrf_baro_pressure_to_altitude_mm(uint32_t p) { return (int32_t)((101325 - (int64_t)p) * 1000 / 12); }

static unsigned g_checks, g_failures;
#define CHECK_BUG(name, cond, fmt, ...)                                      \
    do {                                                                     \
        ++g_checks;                                                          \
        if (!(cond)) {                                                       \
            ++g_failures;                                                    \
            printf("[RED] %s: " fmt "\n", (name), __VA_ARGS__);              \
        } else {                                                             \
            printf("[PASS] %s\n", (name));                                   \
        }                                                                    \
    } while (0)

static void setup_baro_imu_ok(uint16_t gen)
{
    memset(&s_device, 0, sizeof(s_device));
    s_device.main.bmp280_valid = true;
    s_device.main.pressure_pa = 101325U;
    s_device.main.height_reference.generation = gen;
    s_device.main.height_reference.state = DEVICE_MAIN_HEIGHT_REFERENCE_VALID;
    memset(&s_topo, 0, sizeof(s_topo));
    for (unsigned i = 0; i < 3U; ++i) {
        s_topo.remotes[i].state = NRF_TOPOLOGY_NODE_ASSIGNED;
        s_topo.remotes[i].node_id = (uint8_t)(i + 1U);
        s_remotes[i] = (nrf_remote_sensor_cache_t){
            .identity_valid = true, .topology_current = true, .response_valid = true,
            .imu_command_generation = gen, .imu_command_confirmed = true,
            .identity = {.node_id = (uint8_t)(i + 1U)},
            .sensor = {
                .result = NRF_UPSTREAM_SENSOR_RESULT_OK,
                .valid_mask = NRF_UPSTREAM_SENSOR_VALID_ENV,
                .pressure_pa = 101325U,
                .reference_state = NRF_UPSTREAM_REFERENCE_VALID, .reference_generation = gen,
                .imu_cal_state = NRF_UPSTREAM_IMU_CALIBRATION_CALIBRATED, .imu_cal_generation = gen,
            },
        };
    }
}

static void reach_running_geo_cal(workflow_snapshot_t *snap)
{
    s_bus_fault = s_pin_fault = s_delete_fault = s_timer_delete_fault = s_reserved = s_missing = false;
    workflow_service_host_fakes_reset();
    (void)seismic_buffer_init();
    (void)seismic_buffer_configure(SEISMIC_SOURCE_AD7606, 500U);
    (void)workflow_service_init();
    (void)workflow_service_get_snapshot(snap);
    workflow_command_params_t p = {.has_generation = true, .expected_generation = snap->generation};
    (void)workflow_service_command(WORKFLOW_COMMAND_START_MEASUREMENT, &p);
    (void)workflow_service_get_snapshot(snap);
    p.expected_generation = snap->generation;
    (void)workflow_service_command(WORKFLOW_COMMAND_GO_CALIBRATION, &p);
    (void)workflow_service_get_snapshot(snap);
    setup_baro_imu_ok((uint16_t)snap->calibration.generation);
    p.expected_generation = snap->generation;
    (void)workflow_service_command(WORKFLOW_COMMAND_SENSORS_PLACED, &p);
    (void)workflow_service_get_snapshot(snap);
    setup_baro_imu_ok((uint16_t)snap->calibration.generation);
    (void)workflow_service_poll();
    (void)workflow_service_get_snapshot(snap);
}

static void test_d1_pdd_unsafe_failure_unlocks_placement(void)
{
    for (unsigned mask = 1U; mask < 16U; ++mask) {
        workflow_snapshot_t snap = {0};
        reach_running_geo_cal(&snap);
        s_pin_fault = (mask & 1U) != 0U;
        s_bus_fault = (mask & 2U) != 0U;
        s_delete_fault = (mask & 4U) != 0U;
        s_timer_delete_fault = (mask & 8U) != 0U;
        ++s_preview.generation;
        (void)workflow_service_poll();
        (void)workflow_service_get_snapshot(&snap);

        const bool action_offered = (snap.allowed_actions & WORKFLOW_ACTION(WORKFLOW_COMMAND_PLACE_SENSORS)) != 0U;
        workflow_command_params_t p = {.has_generation = true, .expected_generation = snap.generation};
        const workflow_command_result_t cmd_res = workflow_service_command(WORKFLOW_COMMAND_PLACE_SENSORS, &p);
        char label[64];
        (void)snprintf(label, sizeof(label), "D1_unsafe_teardown_mask_0x%x", mask);
        CHECK_BUG(label,
                  snap.geophone_calibration.state == GEO_CAL_FAILED && s_reserved &&
                      !action_offered && cmd_res == WORKFLOW_COMMAND_RESULT_NOT_ALLOWED,
                  "state=%d reserved=%d action_offered=%d cmd_res=%d (expected NOT_ALLOWED)",
                  (int)snap.geophone_calibration.state, (int)s_reserved, (int)action_offered, (int)cmd_res);

        s_bus_fault = s_pin_fault = s_delete_fault = s_timer_delete_fault = false;
        (void)workflow_service_shutdown();
    }

    /* Positive control: safely-finished failure allows PLACE_SENSORS and RETRY. */
    {
        workflow_snapshot_t snap = {0};
        reach_running_geo_cal(&snap);
        ++s_preview.generation;
        (void)workflow_service_poll();
        (void)workflow_service_get_snapshot(&snap);
        const bool place_ok = (snap.allowed_actions & WORKFLOW_ACTION(WORKFLOW_COMMAND_PLACE_SENSORS)) != 0U;
        const bool retry_ok = (snap.allowed_actions & WORKFLOW_ACTION(WORKFLOW_COMMAND_RETRY)) != 0U;
        CHECK_BUG("D1_positive_safe_failure_allows_place_and_retry",
                  snap.geophone_calibration.state == GEO_CAL_FAILED && !s_reserved && place_ok && retry_ok,
                  "state=%d reserved=%d place=%d retry=%d",
                  (int)snap.geophone_calibration.state, (int)s_reserved, (int)place_ok, (int)retry_ok);
        (void)workflow_service_shutdown();
    }

    /* Recovery: unsafe teardown blocks PLACE_SENSORS; clearing fault + RETRY recovers cleanly. */
    {
        workflow_snapshot_t snap = {0};
        reach_running_geo_cal(&snap);
        s_pin_fault = true;
        ++s_preview.generation;
        (void)workflow_service_poll();
        (void)workflow_service_get_snapshot(&snap);
        s_pin_fault = false;
        workflow_command_params_t p = {.has_generation = true, .expected_generation = snap.generation};
        const workflow_command_result_t retry_res = workflow_service_command(WORKFLOW_COMMAND_RETRY, &p);
        (void)workflow_service_get_snapshot(&snap);
        CHECK_BUG("D1_recovery_retry_after_fault_clears",
                  retry_res == WORKFLOW_COMMAND_RESULT_OK && snap.step == WORKFLOW_STEP_CALIB_RESULT &&
                      snap.geophone_calibration.state == GEO_CAL_RUNNING && !s_pins[46],
                  "retry_res=%d step=%d state=%d pin46=%u",
                  (int)retry_res, (int)snap.step, (int)snap.geophone_calibration.state, s_pins[46]);
        (void)workflow_service_shutdown();
    }

    /* Positive control: optional DAC absent (GEO_CAL_UNAVAILABLE) allows placement & clean shutdown. */
    {
        workflow_snapshot_t snap = {0};
        s_bus_fault = s_pin_fault = s_delete_fault = s_timer_delete_fault = s_reserved = false;
        s_missing = true;
        workflow_service_host_fakes_reset();
        (void)seismic_buffer_init();
        (void)seismic_buffer_configure(SEISMIC_SOURCE_AD7606, 500U);
        (void)workflow_service_init();
        (void)workflow_service_get_snapshot(&snap);
        workflow_command_params_t p = {.has_generation = true, .expected_generation = snap.generation};
        (void)workflow_service_command(WORKFLOW_COMMAND_START_MEASUREMENT, &p);
        (void)workflow_service_get_snapshot(&snap);
        p.expected_generation = snap.generation;
        (void)workflow_service_command(WORKFLOW_COMMAND_GO_CALIBRATION, &p);
        (void)workflow_service_get_snapshot(&snap);
        setup_baro_imu_ok((uint16_t)snap.calibration.generation);
        p.expected_generation = snap.generation;
        (void)workflow_service_command(WORKFLOW_COMMAND_SENSORS_PLACED, &p);
        (void)workflow_service_get_snapshot(&snap);
        setup_baro_imu_ok((uint16_t)snap.calibration.generation);
        (void)workflow_service_poll();
        (void)workflow_service_get_snapshot(&snap);
        const bool place_ok = (snap.allowed_actions & WORKFLOW_ACTION(WORKFLOW_COMMAND_PLACE_SENSORS)) != 0U;
        const esp_err_t shut_ok = workflow_service_shutdown();
        CHECK_BUG("D1_D2_positive_optional_dac_absent",
                  snap.geophone_calibration.state == GEO_CAL_UNAVAILABLE && place_ok && shut_ok == ESP_OK,
                  "state=%d place=%d shut_err=%d (expected UNAVAILABLE(3), place=1, ESP_OK)",
                  (int)snap.geophone_calibration.state, (int)place_ok, (int)shut_ok);
        s_missing = false;
    }
}

static void test_d2b_shutdown_destroys_state_on_error(void)
{
    workflow_snapshot_t snap = {0};
    reach_running_geo_cal(&snap);

    /* Atomic height-capture admission must reject while GEO_CAL_RUNNING. */
    uint8_t mask = 0U;
    uint16_t gen = 0U;
    const char *busy_reason = NULL;
    const esp_err_t cap_busy = workflow_service_capture_height_references_for_control(&mask, &gen, &busy_reason);
    CHECK_BUG("D8b_atomic_capture_rejects_geo_cal_running",
              cap_busy == ESP_ERR_INVALID_STATE && busy_reason != NULL &&
                  strcmp(busy_reason, "calibration_active") == 0,
              "err=%d reason=%s", (int)cap_busy, busy_reason ? busy_reason : "null");

    s_pin_fault = true;
    const esp_err_t shut_err = workflow_service_shutdown();
    const esp_err_t snap_err = workflow_service_get_snapshot(&snap);
    workflow_snapshot_t try_snap = {0};
    const esp_err_t try_err = workflow_service_try_get_snapshot(&try_snap);
    workflow_command_params_t p = {.has_generation = true, .expected_generation = snap.generation};
    const workflow_command_result_t cmd_blocked = workflow_service_command(WORKFLOW_COMMAND_BACK, &p);
    const char *shut_reason = NULL;
    const esp_err_t cap_shut = workflow_service_capture_height_references_for_control(&mask, &gen, &shut_reason);
    CHECK_BUG("D2b_shutdown_preserves_state_on_error",
              shut_err == ESP_ERR_INVALID_STATE && snap_err == ESP_OK && try_err == ESP_OK &&
                  snap.geophone_calibration.state == GEO_CAL_FAILED &&
                  cmd_blocked == WORKFLOW_COMMAND_RESULT_UNAVAILABLE &&
                  cap_shut == ESP_ERR_INVALID_STATE && shut_reason != NULL &&
                  strcmp(shut_reason, "shutdown_in_progress") == 0,
              "shut_err=%d snap_err=%d try_err=%d state=%d cmd=%d cap_shut=%d",
              (int)shut_err, (int)snap_err, (int)try_err, (int)snap.geophone_calibration.state,
              (int)cmd_blocked, (int)cap_shut);
    s_pin_fault = false;
    const esp_err_t retry_shut = workflow_service_shutdown();
    CHECK_BUG("D2b_shutdown_recovery_after_fault_clears",
              retry_shut == ESP_OK && !s_reserved && !s_pins[46],
              "retry_shut=%d reserved=%d pin46=%u",
              (int)retry_shut, (int)s_reserved, s_pins[46]);
}

static void test_d8a_no_retry_after_geo_cal_fail(void)
{
    workflow_snapshot_t snap = {0};
    reach_running_geo_cal(&snap);
    ++s_preview.generation;
    (void)workflow_service_poll();
    (void)workflow_service_get_snapshot(&snap);
    const bool retry_offered = (snap.allowed_actions & WORKFLOW_ACTION(WORKFLOW_COMMAND_RETRY)) != 0U;
    workflow_command_params_t p = {.has_generation = true, .expected_generation = snap.generation};
    const workflow_command_result_t cmd_res = workflow_service_command(WORKFLOW_COMMAND_RETRY, &p);
    CHECK_BUG("D8a_retry_offered_after_geo_cal_fail",
              retry_offered && cmd_res == WORKFLOW_COMMAND_RESULT_OK,
              "retry_offered=%d cmd_res=%d (expected RETRY allowed in CALIB_RESULT)",
              (int)retry_offered, (int)cmd_res);
    (void)workflow_service_shutdown();
}

static int s_nested_stop_err, s_nested_init_err, s_nested_cmd_res, s_nested_snap_err;
static bool s_nested_hook_ran;

static void hook_during_drain(void)
{
    if (s_nested_hook_ran) return;
    s_nested_hook_ran = true;
    s_nested_stop_err = workflow_service_shutdown();
    s_nested_init_err = workflow_service_init();
    workflow_host_rtos_advance_ticks(10000U);
}

static void hook_during_teardown(void)
{
    if (s_nested_hook_ran) return;
    s_nested_hook_ran = true;
    s_nested_stop_err = workflow_service_shutdown();
    s_nested_init_err = workflow_service_init();
}

static void hook_during_starting(void)
{
    if (s_nested_hook_ran) return;
    s_nested_hook_ran = true;
    s_nested_init_err = workflow_service_init();
    s_nested_stop_err = workflow_service_shutdown();
    workflow_command_params_t p = {0};
    s_nested_cmd_res = workflow_service_command(WORKFLOW_COMMAND_START_MEASUREMENT, &p);
    workflow_snapshot_t snap = {0};
    s_nested_snap_err = workflow_service_get_snapshot(&snap);
}

#ifdef _WIN32
static DWORD WINAPI thread_cmd_fn(LPVOID arg)
{
    workflow_command_params_t p = {.has_generation = true, .expected_generation = *(uint32_t *)arg};
    return (DWORD)workflow_service_command(WORKFLOW_COMMAND_START_MEASUREMENT, &p);
}
static DWORD WINAPI thread_cap_fn(LPVOID arg)
{
    const char **reason = (const char **)arg;
    uint8_t mask = 0U;
    uint16_t gen = 0U;
    return (DWORD)workflow_service_capture_height_references_for_control(&mask, &gen, reason);
}
static DWORD WINAPI thread_shut_fn(LPVOID arg)
{
    (void)arg;
    return (DWORD)workflow_service_shutdown();
}
#else
static void *thread_cmd_fn(void *arg)
{
    workflow_command_params_t p = {.has_generation = true, .expected_generation = *(uint32_t *)arg};
    return (void *)(intptr_t)workflow_service_command(WORKFLOW_COMMAND_START_MEASUREMENT, &p);
}
static void *thread_cap_fn(void *arg)
{
    const char **reason = (const char **)arg;
    uint8_t mask = 0U;
    uint16_t gen = 0U;
    return (void *)(intptr_t)workflow_service_capture_height_references_for_control(&mask, &gen, reason);
}
static void *thread_shut_fn(void *arg)
{
    (void)arg;
    return (void *)(intptr_t)workflow_service_shutdown();
}
#endif

static void test_lifecycle_concurrent_stop_and_init_during_teardown(void)
{
    s_bus_fault = s_pin_fault = s_delete_fault = s_timer_delete_fault = s_reserved = s_missing = false;
    workflow_service_host_fakes_reset();
    workflow_host_rtos_reset_ticks();
    (void)workflow_service_init();
    s_nested_hook_ran = false;
    s_nested_stop_err = s_nested_init_err = -1;
    workflow_host_rtos_set_queue_delete_hook(hook_during_teardown);
    const esp_err_t shut_err = workflow_service_shutdown();
    workflow_host_rtos_set_queue_delete_hook(NULL);
    CHECK_BUG("P0_concurrent_stop_and_init_during_teardown",
              s_nested_hook_ran && shut_err == ESP_OK &&
                  s_nested_stop_err == ESP_ERR_INVALID_STATE &&
                  s_nested_init_err == ESP_ERR_INVALID_STATE &&
                  workflow_service_shutdown() == ESP_OK,
              "ran=%d shut=%d nested_stop=%d nested_init=%d",
              (int)s_nested_hook_ran, (int)shut_err, s_nested_stop_err, s_nested_init_err);
    CHECK_BUG("P0_clean_restart_after_teardown",
              workflow_service_init() == ESP_OK && workflow_service_shutdown() == ESP_OK,
              "restart failed (%d)", 0);
}

static void test_lifecycle_concurrent_init_and_stop_during_starting(void)
{
    s_bus_fault = s_pin_fault = s_delete_fault = s_timer_delete_fault = s_reserved = s_missing = false;
    workflow_service_host_fakes_reset();
    workflow_host_rtos_reset_ticks();
    s_nested_hook_ran = false;
    s_nested_init_err = s_nested_stop_err = s_nested_cmd_res = s_nested_snap_err = -1;
    s_probe_hook = hook_during_starting;
    const esp_err_t init_err = workflow_service_init();
    s_probe_hook = NULL;
    CHECK_BUG("P0_concurrent_init_and_stop_during_starting",
              s_nested_hook_ran && init_err == ESP_OK &&
                  s_nested_init_err == ESP_ERR_INVALID_STATE &&
                  s_nested_stop_err == ESP_ERR_INVALID_STATE &&
                  s_nested_cmd_res == WORKFLOW_COMMAND_RESULT_UNAVAILABLE &&
                  s_nested_snap_err == ESP_ERR_INVALID_STATE,
              "ran=%d init=%d n_init=%d n_stop=%d n_cmd=%d n_snap=%d",
              (int)s_nested_hook_ran, (int)init_err, s_nested_init_err,
              s_nested_stop_err, s_nested_cmd_res, s_nested_snap_err);
    CHECK_BUG("P0_shutdown_after_starting_race",
              workflow_service_shutdown() == ESP_OK,
              "shutdown failed (%d)", 0);
}

static void test_lifecycle_admitted_pending_mutations_rejected_after_shutdown_starts(void)
{
    s_bus_fault = s_pin_fault = s_delete_fault = s_timer_delete_fault = s_reserved = s_missing = false;
    workflow_service_host_fakes_reset();
    workflow_host_rtos_reset_ticks();
    (void)workflow_service_init();
    workflow_snapshot_t snap = {0};
    (void)workflow_service_get_snapshot(&snap);
    uint32_t gen = snap.generation;
    const char *busy_reason = NULL;

    workflow_host_rtos_delay_barrier_enable();
    workflow_host_rtos_start_created_task();
    workflow_host_rtos_delay_barrier_wait();

    workflow_service_test_lock_mutex();
#ifdef _WIN32
    HANDLE t1 = CreateThread(NULL, 0, thread_cmd_fn, &gen, 0, NULL);
    HANDLE t2 = CreateThread(NULL, 0, thread_cap_fn, (LPVOID)&busy_reason, 0, NULL);
    Sleep(30);
    HANDLE t3 = CreateThread(NULL, 0, thread_shut_fn, NULL, 0, NULL);
    Sleep(30);
    workflow_service_test_unlock_mutex();
    WaitForSingleObject(t1, INFINITE);
    WaitForSingleObject(t2, INFINITE);
    DWORD cmd_res = 0, cap_res = 0, shut_res = 0;
    GetExitCodeThread(t1, &cmd_res);
    GetExitCodeThread(t2, &cap_res);
    CloseHandle(t1);
    CloseHandle(t2);
    workflow_host_rtos_delay_barrier_release();
    WaitForSingleObject(t3, INFINITE);
    GetExitCodeThread(t3, &shut_res);
    CloseHandle(t3);
#else
    pthread_t t1, t2, t3;
    pthread_create(&t1, NULL, thread_cmd_fn, &gen);
    pthread_create(&t2, NULL, thread_cap_fn, (void *)&busy_reason);
    struct timespec ts = {0, 30000000L};
    nanosleep(&ts, NULL);
    pthread_create(&t3, NULL, thread_shut_fn, NULL);
    nanosleep(&ts, NULL);
    workflow_service_test_unlock_mutex();
    void *r1 = NULL, *r2 = NULL, *r3 = NULL;
    pthread_join(t1, &r1);
    pthread_join(t2, &r2);
    workflow_host_rtos_delay_barrier_release();
    pthread_join(t3, &r3);
    int cmd_res = (int)(intptr_t)r1, cap_res = (int)(intptr_t)r2, shut_res = (int)(intptr_t)r3;
#endif
    workflow_host_rtos_join_created_task();
    workflow_host_rtos_delay_barrier_disable();

    CHECK_BUG("P0_admitted_pending_mutations_rejected_on_shutdown",
              (int)cmd_res == WORKFLOW_COMMAND_RESULT_UNAVAILABLE &&
                  (int)cap_res == ESP_ERR_INVALID_STATE &&
                  busy_reason != NULL && strcmp(busy_reason, "shutdown_in_progress") == 0 &&
                  (int)shut_res == ESP_OK,
              "cmd=%d cap=%d reason=%s shut=%d",
              (int)cmd_res, (int)cap_res, busy_reason ? busy_reason : "null", (int)shut_res);
}

int main(void)
{
    test_d1_pdd_unsafe_failure_unlocks_placement();
    test_d2b_shutdown_destroys_state_on_error();
    test_d8a_no_retry_after_geo_cal_fail();
    test_lifecycle_concurrent_stop_and_init_during_teardown();
    test_lifecycle_concurrent_init_and_stop_during_starting();
    test_lifecycle_admitted_pending_mutations_rejected_after_shutdown_starts();
    printf("SUMMARY: %u checks, %u failures (RED proofs)\n", g_checks, g_failures);
    return g_failures == 0U ? 0 : 1;
}

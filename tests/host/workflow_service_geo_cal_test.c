/* Real integration test: workflow_service.c + workflow_core.c + geo_cal_{engine,service,timing}.c
 * compiled with GEO_CAL_BOARD=1. */
#include <assert.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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

/* --- Hardware & PB2 fakes for geo_cal_service --- */
static pb2_preview_status_t s_preview = {
    .state = PB2_PREVIEW_LIVE, .generation = 3U, .source_stride = 1U, .source_rate_hz = 500U,
    .channels = {{.input = 1}, {.input = 2}, {.input = 5}, {.input = 6}},
};
static pb2_correction_t s_correction;
static pb2_adc8_t s_adc;
static bool s_bus_fault, s_pin_fault, s_reserved;
static int64_t s_now_us;
static uint64_t s_now_ms = 1000U;
static unsigned s_pins[47], s_dac_code;
static void (*s_watchdog)(void *);

int64_t esp_timer_get_time(void) { return s_now_us; }
int esp_timer_create(const esp_timer_create_args_t *args, void **timer) { s_watchdog = args->callback; *timer = &s_now_us; return 0; }
int esp_timer_start_periodic(void *timer, uint64_t interval) { assert(timer && interval <= 100000); return 0; }
int esp_timer_stop(void *timer) { assert(timer); return 0; }
int esp_timer_delete(void *timer) { assert(timer); s_watchdog = NULL; return 0; }
bool power_control_is_shutdown_requested(void) { return false; }
bool seismic_recorder_calibration_reserve(void) { if (s_reserved) return false; s_reserved = true; return true; }
void seismic_recorder_calibration_release(void) { assert(s_reserved); s_reserved = false; }
int gpio_set_level(int pin, unsigned value) { assert(pin == 3 || pin == 38 || pin == 46); if (s_pin_fault) return -1; s_pins[pin] = value; return 0; }
int gpio_config(const gpio_config_t *cfg) { assert(cfg); return 0; }
int local_sensor_bus_get_handles(sensor_bus_handles_t *h) { h->bus = &s_preview; return 0; }
int local_sensor_bus_probe_address(uint8_t addr) { assert(addr == 0x60); return 0; }
int local_sensor_bus_device_create(void *bus, uint8_t addr, unsigned hz, void **device)
{
    assert(bus && addr == 0x60 && hz == 100000);
    *device = &s_dac_code;
    return 0;
}
int local_sensor_bus_device_delete(void **device) { assert(*device); *device = NULL; return 0; }
int local_sensor_bus_write_bytes(void *device, uint8_t reg, size_t count, const uint8_t *bytes)
{
    assert(device == &s_dac_code && count == 2 && reg == 255);
    if (s_bus_fault) return -1;
    s_dac_code = bytes[0] * 256U + bytes[1];
    return 0;
}
void pb2_preview_get_status(pb2_preview_status_t *p) { *p = s_preview; }
void pb2_preview_set_correction(const pb2_correction_t *c) { s_correction = c ? *c : (pb2_correction_t){0}; }
bool pb2_adc8_read(const pb2_preview_status_t *p, pb2_adc8_t *out) { assert(p->generation == s_preview.generation); *out = s_adc; return true; }

/* --- Workflow service RTOS & service fakes --- */
typedef struct { unsigned count; } fake_sem_t;
static fake_sem_t *s_ack;
SemaphoreHandle_t xSemaphoreCreateMutex(void) { fake_sem_t *s = calloc(1, sizeof(*s)); assert(s); s->count = 1; return s; }
SemaphoreHandle_t xSemaphoreCreateBinary(void) { s_ack = calloc(1, sizeof(*s_ack)); assert(s_ack); return s_ack; }
BaseType_t xSemaphoreTake(SemaphoreHandle_t sem, TickType_t t)
{
    (void)t;
    fake_sem_t *s = sem;
    if (s == s_ack && s->count == 0U && !workflow_host_rtos_task_thread_running()) workflow_host_rtos_run_created_task_sync();
    if (!s || s->count == 0U) return pdFALSE;
    --s->count;
    return pdTRUE;
}
BaseType_t xSemaphoreGive(SemaphoreHandle_t sem) { fake_sem_t *s = sem; if (!s) return pdFALSE; ++s->count; return pdTRUE; }
void vSemaphoreDelete(SemaphoreHandle_t sem) { if (sem == s_ack) s_ack = NULL; free(sem); }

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
esp_err_t device_status_try_get_snapshot(device_status_snapshot_t *out)
{
    *out = s_device;
    return ESP_OK;
}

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
esp_err_t nrf_topology_service_ranging_set_manual(uint64_t s, uint64_t u, uint8_t a, uint8_t b, int32_t d, const uint32_t *l)
{ (void)s; (void)u; (void)a; (void)b; (void)d; (void)l; return ESP_OK; }
esp_err_t nrf_topology_service_invalidate_ranging(void) { return ESP_OK; }
esp_err_t nrf_topology_service_accept_ranging_result(const char *id, const nrf_topology_snapshot_t *t, uint64_t u)
{ (void)id; (void)t; (void)u; return ESP_OK; }
esp_err_t nrf_topology_service_get_accepted_ranging_result(const char *id, const nrf_topology_snapshot_t *t, uint64_t n, nrf_topology_ranging_result_t *r)
{ (void)id; (void)t; (void)n; memset(r, 0, sizeof(*r)); return ESP_ERR_NOT_FOUND; }
esp_err_t nrf_topology_service_ranging_start_autonomous_limited(const nrf_cs_policy_t *p, const uint32_t *l)
{ (void)p; (void)l; return ESP_OK; }
esp_err_t nrf_topology_service_ranging_retry_autonomous_limited(const nrf_cs_policy_t *p, const uint32_t l[NRF_TOPOLOGY_REMOTE_COUNT], uint64_t s, uint64_t u)
{ (void)p; (void)l; (void)s; (void)u; return ESP_OK; }
esp_err_t nrf_topology_service_set_placement_heights(const nrf_topology_placement_heights_t *h)
{ (void)h; return ESP_OK; }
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

static int16_t counts(double mv) { return (int16_t)lround(mv * 6.5536); }
static void emit_adc8(unsigned phase, bool transition)
{
    const double gains[] = {910, 960, 1010, 1060};
    const double zero[] = {-36, 12, 70, -21};
    const unsigned amps[] = {0, 1, 4, 5}, coils[] = {2, 3, 6, 7};
    const double dac = s_dac_code == 4096 ? 0.0 : s_dac_code * 3300.0 / 4096.0;
    s_adc.generation = s_preview.generation;
    s_adc.first = s_preview.last_source_index + 1U;
    s_preview.last_source_index += 500U;
    s_adc.last = s_preview.last_source_index;
    s_now_us += 1000000LL;
    for (unsigned i = 0; i < 4U; ++i) {
        const unsigned a = amps[i], g = coils[i];
        double v = s_pins[38] ? dac * 0.026284 : dac * 1000000.0 / 1010000.0;
        double input = s_pins[46] ? dac * 3400.0 / 343400.0 - s_pins[3] * 4.53 : s_pins[38] ? v : 0.0;
        double y = fmin(3400.0, fmax(-3400.0, input * gains[i] + zero[i]));
        double peak = (phase == 13U && transition) ? 87.0 : v;
        s_adc.latest[g] = s_adc.low[g] = counts(v);
        s_adc.high[g] = counts(peak);
        s_adc.latest[a] = counts(y);
        s_adc.high[a] = counts(y + 1.0);
        s_adc.low[a] = counts(y - 1.0);
    }
}

static void setup_topology_assigned(void)
{
    memset(&s_topo, 0, sizeof(s_topo));
    for (unsigned i = 0; i < 3U; ++i) {
        s_topo.remotes[i].state = NRF_TOPOLOGY_NODE_ASSIGNED;
        s_topo.remotes[i].node_id = (uint8_t)(i + 1U);
    }
}

static void setup_baro_imu_ok(uint16_t gen)
{
    memset(&s_device, 0, sizeof(s_device));
    s_device.main.bmp280_valid = true;
    s_device.main.pressure_pa = 101325U;
    s_device.main.height_reference.generation = gen;
    s_device.main.height_reference.state = DEVICE_MAIN_HEIGHT_REFERENCE_VALID;
    setup_topology_assigned();
    for (unsigned i = 0; i < 3U; ++i) {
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

int main(void)
{
    workflow_service_host_fakes_reset();
    assert(seismic_buffer_init() == ESP_OK);
    assert(seismic_buffer_configure(SEISMIC_SOURCE_AD7606, 500U) == ESP_OK);

    /* 1. Real geo_cal_init() hardware fault is preserved and blocks clean shutdown until cleared. */
    s_bus_fault = true;
    assert(workflow_service_init() == ESP_OK);
    assert(workflow_service_poll() == ESP_OK);
    workflow_snapshot_t snap;
    assert(workflow_service_get_snapshot(&snap) == ESP_OK);
    assert(snap.geophone_calibration.state == GEO_CAL_FAILED);
    assert(workflow_service_shutdown() == ESP_ERR_INVALID_STATE);
    assert(workflow_service_shutdown() == ESP_ERR_INVALID_STATE);
    geo_cal_result_t cal = {0};
    geo_cal_snapshot(&cal);
    assert(cal.state == GEO_CAL_FAILED);
    s_bus_fault = false;
    assert(workflow_service_shutdown() == ESP_OK);
    geo_cal_snapshot(&cal);
    assert(cal.state == GEO_CAL_PENDING);

    /* 2. Clean init -> GEO_CAL_PENDING; external CALIBRATION_DONE is blocked by GEO_CAL_BOARD=1. */
    assert(workflow_service_init() == ESP_OK);
    assert(workflow_service_get_snapshot(&snap) == ESP_OK);
    assert(snap.geophone_calibration.state == GEO_CAL_PENDING);

    workflow_command_params_t params = {.has_generation = true, .expected_generation = snap.generation};
    assert(workflow_service_command(WORKFLOW_COMMAND_START_MEASUREMENT, &params) == WORKFLOW_COMMAND_RESULT_OK);
    assert(workflow_service_get_snapshot(&snap) == ESP_OK);
    params.expected_generation = snap.generation;
    assert(workflow_service_command(WORKFLOW_COMMAND_GO_CALIBRATION, &params) == WORKFLOW_COMMAND_RESULT_OK);
    assert(workflow_service_get_snapshot(&snap) == ESP_OK);
    setup_topology_assigned();
    params.expected_generation = snap.generation;
    assert(workflow_service_command(WORKFLOW_COMMAND_SENSORS_PLACED, &params) == WORKFLOW_COMMAND_RESULT_OK);
    assert(workflow_service_get_snapshot(&snap) == WORKFLOW_COMMAND_RESULT_OK);

    workflow_command_params_t forged_done = {.has_ok = true, .ok = true};
    assert(workflow_service_command(WORKFLOW_COMMAND_CALIBRATION_DONE, &forged_done) == WORKFLOW_COMMAND_RESULT_NOT_ALLOWED);

    /* 3. Barometer/IMU completion auto-starts geo_cal_start() and blocks PLACE_SENSORS. */
    setup_baro_imu_ok((uint16_t)snap.calibration.generation);
    assert(workflow_service_poll() == ESP_OK);
    assert(workflow_service_get_snapshot(&snap) == ESP_OK);
    assert(snap.step == WORKFLOW_STEP_CALIB_RESULT);
    assert(snap.geophone_calibration.state == GEO_CAL_RUNNING);
    assert((snap.allowed_actions & WORKFLOW_ACTION(WORKFLOW_COMMAND_PLACE_SENSORS)) == 0U);
    params.expected_generation = snap.generation;
    assert(workflow_service_command(WORKFLOW_COMMAND_PLACE_SENSORS, &params) == WORKFLOW_COMMAND_RESULT_NOT_ALLOWED);

    /* 4. Poll all 18 phases -> GEO_CAL_CALIBRATED unlocks PLACE_SENSORS. */
    for (unsigned phase = 0; phase < 18U; ++phase) {
        emit_adc8(phase, true);
        assert(workflow_service_poll() == ESP_OK);
        emit_adc8(phase, false);
        assert(workflow_service_poll() == ESP_OK);
    }
    assert(workflow_service_get_snapshot(&snap) == ESP_OK);
    assert(snap.geophone_calibration.state == GEO_CAL_CALIBRATED);
    assert((snap.allowed_actions & WORKFLOW_ACTION(WORKFLOW_COMMAND_PLACE_SENSORS)) != 0U);
    assert(s_correction.valid && !s_reserved);

    /* 5. Active-object switch resets calibration and clears preview correction. */
    snprintf(s_object_id, sizeof(s_object_id), "obj-2");
    assert(workflow_service_poll() == ESP_OK);
    assert(workflow_service_get_snapshot(&snap) == ESP_OK);
    assert(snap.geophone_calibration.state == GEO_CAL_PENDING && !s_correction.valid && !s_reserved);

    /* 6. BACK during active calibration with teardown fault preserves GEO_CAL_FAILED. */
    params.expected_generation = snap.generation;
    assert(workflow_service_command(WORKFLOW_COMMAND_START_MEASUREMENT, &params) == WORKFLOW_COMMAND_RESULT_OK);
    assert(workflow_service_get_snapshot(&snap) == ESP_OK);
    params.expected_generation = snap.generation;
    assert(workflow_service_command(WORKFLOW_COMMAND_GO_CALIBRATION, &params) == WORKFLOW_COMMAND_RESULT_OK);
    assert(workflow_service_get_snapshot(&snap) == ESP_OK);
    setup_topology_assigned();
    params.expected_generation = snap.generation;
    assert(workflow_service_command(WORKFLOW_COMMAND_SENSORS_PLACED, &params) == WORKFLOW_COMMAND_RESULT_OK);
    assert(workflow_service_get_snapshot(&snap) == WORKFLOW_COMMAND_RESULT_OK);
    assert(workflow_service_get_snapshot(&snap) == ESP_OK);
    setup_baro_imu_ok((uint16_t)snap.calibration.generation);
    assert(workflow_service_poll() == ESP_OK);
    assert(workflow_service_get_snapshot(&snap) == ESP_OK);
    assert(snap.geophone_calibration.state == GEO_CAL_RUNNING);
    s_bus_fault = true;
    params.expected_generation = snap.generation;
    assert(workflow_service_command(WORKFLOW_COMMAND_BACK, &params) == WORKFLOW_COMMAND_RESULT_OK);
    assert(workflow_service_get_snapshot(&snap) == ESP_OK);
    assert(snap.step == WORKFLOW_STEP_CALIB_PREP && snap.geophone_calibration.state == GEO_CAL_FAILED && s_reserved);

    /* Repeated reset/object-switch while fault persists must keep GEO_CAL_FAILED and s_reserved. */
    snprintf(s_object_id, sizeof(s_object_id), "obj-3");
    assert(workflow_service_poll() == ESP_OK);
    assert(workflow_service_get_snapshot(&snap) == ESP_OK);
    assert(snap.geophone_calibration.state == GEO_CAL_FAILED && s_reserved);

    s_bus_fault = false;
    snprintf(s_object_id, sizeof(s_object_id), "obj-4");
    assert(workflow_service_poll() == ESP_OK);
    assert(workflow_service_get_snapshot(&snap) == ESP_OK);
    assert(snap.geophone_calibration.state == GEO_CAL_PENDING && !s_reserved);

    assert(workflow_service_shutdown() == ESP_OK);
    assert(!s_correction.valid && !s_reserved);

    /* 7. Shutdown during active calibration with DAC bus fault returns ESP_ERR_INVALID_STATE and keeps s_reserved. */
    assert(workflow_service_init() == ESP_OK);
    assert(workflow_service_get_snapshot(&snap) == ESP_OK);
    params.expected_generation = snap.generation;
    assert(workflow_service_command(WORKFLOW_COMMAND_START_MEASUREMENT, &params) == WORKFLOW_COMMAND_RESULT_OK);
    assert(workflow_service_get_snapshot(&snap) == ESP_OK);
    params.expected_generation = snap.generation;
    assert(workflow_service_command(WORKFLOW_COMMAND_GO_CALIBRATION, &params) == WORKFLOW_COMMAND_RESULT_OK);
    assert(workflow_service_get_snapshot(&snap) == ESP_OK);
    setup_topology_assigned();
    params.expected_generation = snap.generation;
    assert(workflow_service_command(WORKFLOW_COMMAND_SENSORS_PLACED, &params) == WORKFLOW_COMMAND_RESULT_OK);
    assert(workflow_service_get_snapshot(&snap) == WORKFLOW_COMMAND_RESULT_OK);
    setup_baro_imu_ok((uint16_t)snap.calibration.generation);
    assert(workflow_service_poll() == ESP_OK);
    emit_adc8(0U, true);
    assert(workflow_service_poll() == ESP_OK);
    emit_adc8(0U, false);
    assert(workflow_service_poll() == ESP_OK);
    assert(s_reserved && s_pins[46] == 1U);

    s_bus_fault = true;
    assert(workflow_service_shutdown() == ESP_ERR_INVALID_STATE);
    assert(workflow_service_shutdown() == ESP_ERR_INVALID_STATE);
    geo_cal_snapshot(&cal);
    assert(s_reserved && cal.state == GEO_CAL_FAILED);
    s_bus_fault = false;
    assert(workflow_service_shutdown() == ESP_OK);
    geo_cal_snapshot(&cal);
    assert(!s_reserved && cal.state == GEO_CAL_PENDING && !s_pins[46] && !s_pins[38] && !s_pins[3]);

    /* 8. Shutdown during active calibration with relay GPIO fault returns ESP_ERR_INVALID_STATE until pins release. */
    assert(workflow_service_init() == ESP_OK);
    assert(workflow_service_get_snapshot(&snap) == ESP_OK);
    params.expected_generation = snap.generation;
    assert(workflow_service_command(WORKFLOW_COMMAND_START_MEASUREMENT, &params) == WORKFLOW_COMMAND_RESULT_OK);
    assert(workflow_service_get_snapshot(&snap) == ESP_OK);
    params.expected_generation = snap.generation;
    assert(workflow_service_command(WORKFLOW_COMMAND_GO_CALIBRATION, &params) == WORKFLOW_COMMAND_RESULT_OK);
    assert(workflow_service_get_snapshot(&snap) == ESP_OK);
    setup_topology_assigned();
    params.expected_generation = snap.generation;
    assert(workflow_service_command(WORKFLOW_COMMAND_SENSORS_PLACED, &params) == WORKFLOW_COMMAND_RESULT_OK);
    assert(workflow_service_get_snapshot(&snap) == WORKFLOW_COMMAND_RESULT_OK);
    setup_baro_imu_ok((uint16_t)snap.calibration.generation);
    assert(workflow_service_poll() == ESP_OK);
    emit_adc8(0U, true);
    assert(workflow_service_poll() == ESP_OK);
    emit_adc8(0U, false);
    assert(workflow_service_poll() == ESP_OK);
    assert(s_reserved && s_pins[46] == 1U);

    s_pin_fault = true;
    assert(workflow_service_shutdown() == ESP_ERR_INVALID_STATE);
    assert(workflow_service_shutdown() == ESP_ERR_INVALID_STATE);
    geo_cal_snapshot(&cal);
    assert(s_reserved && s_pins[46] == 1U && cal.state == GEO_CAL_FAILED);
    s_pin_fault = false;
    assert(workflow_service_shutdown() == ESP_OK);
    geo_cal_snapshot(&cal);
    assert(!s_reserved && !s_pins[46] && !s_pins[38] && !s_pins[3] && cal.state == GEO_CAL_PENDING && !s_correction.valid);

    puts("PASS workflow_service + GEO_CAL_BOARD=1 integration");
    return 0;
}

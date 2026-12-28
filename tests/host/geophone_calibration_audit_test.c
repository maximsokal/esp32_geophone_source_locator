#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "sdkconfig.h"
#include "geo_cal_service.h"
#include "geo_cal_engine.h"
#include "pb2_preview.h"
#include "esp_timer.h"
#include "board_config.h"
#include "sensor_bus.h"
#include "power_control.h"
#include "seismic_recorder.h"
#include "seismic_buffer.h"

static pb2_preview_status_t preview = {
    .state = PB2_PREVIEW_LIVE, .generation = 7, .source_stride = 1, .source_rate_hz = 500,
    .channels = {{.input = 1}, {.input = 2}, {.input = 5}, {.input = 6}},
};
static pb2_adc8_t adc;
static bool busy, reserved, missing, handles_fault, create_fault, bus_fault, pin_fault, delete_fault, shutdown_requested;
static bool d3_watchdog_fired;
static esp_err_t probe_err = ESP_OK;
static int64_t now_us;
static unsigned pins[47], code;
static void (*watchdog)(void *);
static void (*preview_hook)(unsigned call_index);
static unsigned preview_hook_calls;

int64_t esp_timer_get_time(void) { return now_us; }
int esp_timer_create(const esp_timer_create_args_t *args, void **timer)
{
    watchdog = args->callback;
    *timer = &now_us;
    return 0;
}
int esp_timer_start_periodic(void *timer, uint64_t interval) { (void)timer; (void)interval; return 0; }
int esp_timer_stop(void *timer) { (void)timer; return 0; }
int esp_timer_delete(void *timer) { (void)timer; watchdog = NULL; return 0; }
bool power_control_is_shutdown_requested(void) { return shutdown_requested; }
bool seismic_recorder_calibration_reserve(void) { if (busy || reserved) return false; reserved = true; return true; }
void seismic_recorder_calibration_release(void) { reserved = false; }
int gpio_set_level(int pin, unsigned value) { if (pin_fault) return -1; pins[pin] = value; return 0; }
int gpio_config(const gpio_config_t *cfg) { (void)cfg; return 0; }
int local_sensor_bus_get_handles(sensor_bus_handles_t *h) { if (handles_fault) return -1; h->bus = &preview; return 0; }
int local_sensor_bus_probe_address(uint8_t addr) { (void)addr; return missing ? ESP_ERR_NOT_FOUND : probe_err; }
int local_sensor_bus_device_create(void *bus, uint8_t addr, unsigned hz, void **device)
{
    (void)bus; (void)addr; (void)hz;
    if (create_fault) return -1;
    *device = &code;
    return 0;
}
int local_sensor_bus_device_delete(void **device) { *device = NULL; return delete_fault ? -1 : 0; }
int local_sensor_bus_write_bytes(void *device, uint8_t reg, size_t count, const uint8_t *bytes)
{
    (void)device; (void)reg; (void)count;
    if (bus_fault) return -1;
    code = (unsigned)bytes[0] * 256U + (unsigned)bytes[1];
    return 0;
}
void pb2_preview_get_status(pb2_preview_status_t *p)
{
    if (preview_hook) preview_hook(++preview_hook_calls);
    *p = preview;
}
void pb2_preview_set_correction(const pb2_correction_t *c) { (void)c; }
bool pb2_adc8_read(const pb2_preview_status_t *p, pb2_adc8_t *out)
{
    (void)p;
    *out = adc;
    return true;
}

static unsigned g_failures;
static unsigned g_checks;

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

static geo_cal_result_t snapshot(void)
{
    geo_cal_result_t result;
    geo_cal_snapshot(&result);
    return result;
}

static void reset_env(void)
{
    busy = reserved = missing = handles_fault = create_fault = false;
    bus_fault = pin_fault = delete_fault = shutdown_requested = false;
    d3_watchdog_fired = false;
    probe_err = ESP_OK;
    now_us = 0;
    preview_hook = NULL;
    preview_hook_calls = 0;
    preview = (pb2_preview_status_t){
        .state = PB2_PREVIEW_LIVE, .generation = 7, .source_stride = 1, .source_rate_hz = 500,
        .channels = {{.input = 1}, {.input = 2}, {.input = 5}, {.input = 6}},
    };
    memset(&adc, 0, sizeof(adc));
    memset(pins, 0, sizeof(pins));
    code = 4096U;
    (void)seismic_buffer_init();
    (void)seismic_buffer_configure(SEISMIC_SOURCE_AD7606, 500);
    geo_cal_init();
}

static void d3_hook_expire_on_first_live_read(unsigned call_index)
{
    if (call_index == 1U) {
        now_us += 5100000LL;
        if (watchdog) {
            watchdog(NULL);
            d3_watchdog_fired = true;
        }
    }
}

static void test_d3_watchdog_bypass_on_gc_ref(void)
{
    reset_env();
    preview.state = PB2_PREVIEW_WAITING;
    geo_cal_start();
    ++preview.generation;
    preview.state = PB2_PREVIEW_LIVE;
    preview.age_ms = 0U;
    preview_hook = d3_hook_expire_on_first_live_read;
    preview_hook_calls = 0;
    const bool done = geo_cal_poll();
    preview_hook = NULL;
    const geo_cal_result_t r = snapshot();
    CHECK_BUG("D3_watchdog_bypass_on_GC_REF",
              preview_hook_calls >= 1U && d3_watchdog_fired &&
                  done && r.state == GEO_CAL_FAILED && code == 4096U &&
                  !reserved && !pins[46] && !pins[38] && !pins[3],
              "hooks=%u fired=%d done=%d state=%d dac_code=%u reserved=%d (expected FAILED(2), dac_code=4096)",
              preview_hook_calls, (int)d3_watchdog_fired, (int)done, (int)r.state, code, (int)reserved);
    geo_cal_reset();

    /* Positive control: WAITING -> LIVE before deadline succeeds and energizes DAC. */
    reset_env();
    preview.state = PB2_PREVIEW_WAITING;
    geo_cal_start();
    now_us += 1000000LL;
    ++preview.generation;
    preview.state = PB2_PREVIEW_LIVE;
    preview.age_ms = 0U;
    const bool pos_done = geo_cal_poll();
    const geo_cal_result_t pos_r = snapshot();
    CHECK_BUG("D3_positive_control_live_before_deadline",
              !pos_done && pos_r.state == GEO_CAL_RUNNING && code != 4096U,
              "done=%d state=%d dac_code=%u (expected RUNNING(1) and driven DAC)",
              (int)pos_done, (int)pos_r.state, code);
    geo_cal_reset();
    CHECK_BUG("D3_positive_control_reset_releases",
              code == 4096U && !reserved,
              "dac_code=%u reserved=%d (expected 4096 and released)",
              code, (int)reserved);
}

static void test_d4_reset_overwrites_unavailable(void)
{
    reset_env();
    missing = true;
    geo_cal_init();
    const geo_cal_result_t before = snapshot();
    geo_cal_reset();
    const geo_cal_result_t after = snapshot();
    CHECK_BUG("D4_reset_preserves_UNAVAILABLE_when_absent",
              before.state == GEO_CAL_UNAVAILABLE && after.state == GEO_CAL_UNAVAILABLE,
              "before=%d after=%d (expected both UNAVAILABLE(3), got PENDING(0))",
              (int)before.state, (int)after.state);

    /* Positive control: re-attaching optional DAC allows geo_cal_reset() to recover PENDING. */
    missing = false;
    geo_cal_reset();
    const geo_cal_result_t redetected = snapshot();
    CHECK_BUG("D4_positive_control_redetects_DAC",
              redetected.state == GEO_CAL_PENDING && code == 4096U,
              "state=%d dac_code=%u (expected PENDING(0) and powered down)",
              (int)redetected.state, code);

    /* Bus error during re-probe must surface GEO_CAL_FAILED, not PENDING. */
    reset_env();
    missing = true;
    geo_cal_init();
    missing = false;
    probe_err = ESP_ERR_TIMEOUT;
    geo_cal_reset();
    const geo_cal_result_t bus_err_r = snapshot();
    CHECK_BUG("D4_reprobe_bus_error_fails",
              bus_err_r.state == GEO_CAL_FAILED,
              "state=%d (expected FAILED(2))",
              (int)bus_err_r.state);
}

static void test_d5_pdd_awaiting_preview_misclassification(void)
{
    /* Initial stale LIVE at geo_cal_start() with compatible stream config must wait, then recover. */
    reset_env();
    preview.state = PB2_PREVIEW_LIVE;
    preview.age_ms = 600U;
    geo_cal_start();
    const geo_cal_result_t init_stale_r = snapshot();
    CHECK_BUG("D5_initial_stale_live_waits_for_fresh",
              init_stale_r.state == GEO_CAL_RUNNING && code == 4096U,
              "state=%d dac_code=%u (expected RUNNING(1) waiting for fresh, not UNAVAILABLE(3))",
              (int)init_stale_r.state, code);
    if (init_stale_r.state == GEO_CAL_RUNNING) {
        preview.age_ms = 50U;
        const bool rec_done = geo_cal_poll();
        const geo_cal_result_t rec_r = snapshot();
        CHECK_BUG("D5_initial_stale_live_recovers_on_fresh",
                  !rec_done && rec_r.state == GEO_CAL_RUNNING && code != 4096U,
                  "done=%d state=%d dac_code=%u (expected RUNNING(1) and driven DAC)",
                  (int)rec_done, (int)rec_r.state, code);
    }
    geo_cal_reset();

    /* Initial stale LIVE that never freshens must time out to GEO_CAL_FAILED. */
    reset_env();
    preview.state = PB2_PREVIEW_LIVE;
    preview.age_ms = 600U;
    geo_cal_start();
    now_us += 5100000LL;
    const bool init_timeout_done = geo_cal_poll();
    const geo_cal_result_t init_timeout_r = snapshot();
    CHECK_BUG("D5_initial_stale_live_times_out_to_FAILED",
              init_timeout_done && init_timeout_r.state == GEO_CAL_FAILED && !reserved && code == 4096U,
              "done=%d state=%d reserved=%d (expected FAILED(2))",
              (int)init_timeout_done, (int)init_timeout_r.state, (int)reserved);
    geo_cal_reset();

    /* Transient stale preview with compatible stream config must keep waiting, then recover. */
    reset_env();
    preview.state = PB2_PREVIEW_WAITING;
    geo_cal_start();
    ++preview.generation;
    preview.state = PB2_PREVIEW_LIVE;
    preview.age_ms = 600U;
    const bool wait_done = geo_cal_poll();
    const geo_cal_result_t wait_r = snapshot();
    CHECK_BUG("D5_transient_stale_preview_keeps_waiting",
              !wait_done && wait_r.state == GEO_CAL_RUNNING,
              "done=%d state=%d (expected waiting in RUNNING(1), not UNAVAILABLE(3))",
              (int)wait_done, (int)wait_r.state);
    if (!wait_done && wait_r.state == GEO_CAL_RUNNING) {
        preview.age_ms = 50U;
        const bool rec_done = geo_cal_poll();
        const geo_cal_result_t rec_r = snapshot();
        CHECK_BUG("D5_transient_stale_preview_recovers_on_fresh",
                  !rec_done && rec_r.state == GEO_CAL_RUNNING && code != 4096U,
                  "done=%d state=%d dac_code=%u (expected RUNNING(1) and driven DAC)",
                  (int)rec_done, (int)rec_r.state, code);
    }
    geo_cal_reset();

    /* Persistent stale preview must time out to GEO_CAL_FAILED, never UNAVAILABLE. */
    reset_env();
    preview.state = PB2_PREVIEW_WAITING;
    geo_cal_start();
    ++preview.generation;
    preview.state = PB2_PREVIEW_LIVE;
    preview.age_ms = 600U;
    now_us += 5100000LL;
    const bool timeout_done = geo_cal_poll();
    const geo_cal_result_t timeout_r = snapshot();
    CHECK_BUG("D5_persistent_stale_preview_times_out_to_FAILED",
              timeout_done && timeout_r.state == GEO_CAL_FAILED && !reserved && code == 4096U,
              "done=%d state=%d reserved=%d (expected FAILED(2))",
              (int)timeout_done, (int)timeout_r.state, (int)reserved);
    geo_cal_reset();

    /* Positive control: incompatible channel map still yields GEO_CAL_UNAVAILABLE. */
    reset_env();
    preview.state = PB2_PREVIEW_WAITING;
    geo_cal_start();
    ++preview.generation;
    preview.state = PB2_PREVIEW_LIVE;
    preview.channels[0].input = 2;
    const bool map_done = geo_cal_poll();
    const geo_cal_result_t map_r = snapshot();
    CHECK_BUG("D5_positive_control_incompatible_map_UNAVAILABLE",
              map_done && map_r.state == GEO_CAL_UNAVAILABLE && !reserved,
              "done=%d state=%d reserved=%d (expected UNAVAILABLE(3))",
              (int)map_done, (int)map_r.state, (int)reserved);
    geo_cal_reset();

    reset_env();
    preview.state = PB2_PREVIEW_WAITING;
    geo_cal_start();
    ++preview.generation;
    preview.state = PB2_PREVIEW_LIVE;
    shutdown_requested = true;
    const bool shut_done = geo_cal_poll();
    const geo_cal_result_t shut_r = snapshot();
    CHECK_BUG("D5_shutdown_during_awaiting_preview",
              shut_done && shut_r.state == GEO_CAL_FAILED && !reserved,
              "done=%d state=%d reserved=%d (expected FAILED(2))",
              (int)shut_done, (int)shut_r.state, (int)reserved);
    geo_cal_reset();
}

static int16_t counts(double mv) { return (int16_t)lround(mv * 6.5536); }

static void emit_step_with_latency(double onset_ms, double start_mv, double end_mv, uint64_t *idx)
{
    for (unsigned win = 0; win < 2U; ++win) {
        for (unsigned j = 0; j < 500U; ++j) {
            const double t_ms = (double)(win * 500U + j) * 2.0;
            const double y = (t_ms < onset_ms)
                ? start_mv
                : end_mv + (start_mv - end_mv) * exp(-(t_ms - onset_ms) / 8.584);
            const float uv = (float)(counts(y) * (5000000.0 / 32768.0));
            const float frame[4] = {uv, uv, uv, uv};
            (void)seismic_buffer_push_indexed((int64_t)(*idx) * 2000, *idx, frame);
            ++(*idx);
        }
        if (win == 0U) {
            adc.generation = preview.generation;
            adc.first = *idx - 500U;
            adc.last = *idx - 1U;
            preview.last_source_index = adc.last;
        }
    }
}

static void push_settled_plateau(double mv, uint64_t *idx)
{
    const float uv = (float)(counts(mv) * (5000000.0 / 32768.0));
    const float frame[4] = {uv, uv, uv, uv};
    for (unsigned j = 0; j < 16U; ++j) {
        (void)seismic_buffer_push_indexed((int64_t)(*idx) * 2000, *idx, frame);
        ++(*idx);
    }
}

static geo_timing_result_t run_synthetic_timing_onset(double onset_ms)
{
    const double steps[6][2] = {
        {700.0, 1500.0}, {1500.0, 2400.0}, {2400.0, 3000.0},
        {-700.0, -1500.0}, {-1500.0, -2400.0}, {-2400.0, -3000.0}
    };
    const geo_phase_t phases[6] = {GC_P2, GC_P3, GC_P4, GC_N2, GC_N3, GC_N4};

    reset_env();
    uint64_t idx = 0;
    geo_timing_result_t timing = {0};
    for (size_t e = 0; e < 6; ++e) {
        push_settled_plateau(steps[e][0], &idx);
        geo_timing_arm(phases[e], idx - 1U);
        emit_step_with_latency(onset_ms, steps[e][0], steps[e][1], &idx);
        geo_timing_poll(&timing);
    }
    return timing;
}

static void test_d6_pdd_pb2_latency_qualify_synthetic(void)
{
    /* Positive controls: valid synthetic steps at 10, 40, 72 ms MUST pass unchanged geo_cal_timing.c. */
    const double passing_onsets_ms[] = {10.0, 40.0, 72.0};
    for (size_t k = 0; k < sizeof(passing_onsets_ms) / sizeof(passing_onsets_ms[0]); ++k) {
        const geo_timing_result_t timing = run_synthetic_timing_onset(passing_onsets_ms[k]);
        char label[64];
        (void)snprintf(label, sizeof(label), "D6_positive_control_synthetic_%.0f_ms", passing_onsets_ms[k]);
        CHECK_BUG(label,
                  timing.status == GEO_TIMING_OK && timing.edges == 6U,
                  "status=%d edges=%u (expected OK(1) and edges=6)",
                  (int)timing.status, timing.edges);
    }

    /* Separate synthetic boundary qualification (NOT measured hardware latency). */
    const double boundary_onsets_ms[] = {80.0, 90.0, 100.0};
    for (size_t k = 0; k < sizeof(boundary_onsets_ms) / sizeof(boundary_onsets_ms[0]); ++k) {
        const geo_timing_result_t timing = run_synthetic_timing_onset(boundary_onsets_ms[k]);
        printf("[QUAL-SYNTHETIC] onset=%.0f ms -> status=%d edges=%u (FRAMES=64 analytical cutoff)\n",
               boundary_onsets_ms[k], (int)timing.status, timing.edges);
    }
}

int main(void)
{
    test_d3_watchdog_bypass_on_gc_ref();
    test_d4_reset_overwrites_unavailable();
    test_d5_pdd_awaiting_preview_misclassification();
    test_d6_pdd_pb2_latency_qualify_synthetic();
    printf("SUMMARY: %u checks, %u failures (RED proofs)\n", g_checks, g_failures);
    return g_failures == 0U ? 0 : 1;
}

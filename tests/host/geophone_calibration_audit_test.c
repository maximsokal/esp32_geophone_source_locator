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
    probe_err = ESP_OK;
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

static void d3_hook_expire_on_second_read(unsigned call_index)
{
    if (call_index == 2U) {
        now_us += 5100000LL;
        if (watchdog) watchdog(NULL);
        ++preview.generation;
        preview.state = PB2_PREVIEW_LIVE;
    }
}

static void test_d3_watchdog_bypass_on_gc_ref(void)
{
    reset_env();
    preview.state = PB2_PREVIEW_WAITING;
    geo_cal_start();
    preview_hook = d3_hook_expire_on_second_read;
    preview_hook_calls = 0;
    const bool done = geo_cal_poll();
    preview_hook = NULL;
    const geo_cal_result_t r = snapshot();
    CHECK_BUG("D3_watchdog_bypass_on_GC_REF",
              done && r.state == GEO_CAL_FAILED && code == 4096U,
              "done=%d state=%d dac_code=%u (expected done=1 state=FAILED(2) dac_code=4096)",
              (int)done, (int)r.state, code);
    geo_cal_reset();
}

static void test_d4_reset_overwrites_unavailable(void)
{
    reset_env();
    missing = true;
    geo_cal_init();
    const geo_cal_result_t before = snapshot();
    geo_cal_reset();
    const geo_cal_result_t after = snapshot();
    CHECK_BUG("D4_reset_erases_UNAVAILABLE",
              before.state == GEO_CAL_UNAVAILABLE && after.state == GEO_CAL_UNAVAILABLE,
              "before=%d after=%d (expected both UNAVAILABLE(3), got PENDING(0))",
              (int)before.state, (int)after.state);
}

static void test_d5_pdd_awaiting_preview_misclassification(void)
{
    const uint32_t stale_ages[] = {501U, 600U, 1000U};
    for (size_t i = 0; i < sizeof(stale_ages) / sizeof(stale_ages[0]); ++i) {
        reset_env();
        preview.state = PB2_PREVIEW_WAITING;
        geo_cal_start();
        ++preview.generation;
        preview.state = PB2_PREVIEW_LIVE;
        preview.age_ms = stale_ages[i];
        const bool done = geo_cal_poll();
        const geo_cal_result_t r = snapshot();
        char label[64];
        (void)snprintf(label, sizeof(label), "D5_stale_age_%u_ms", (unsigned)stale_ages[i]);
        CHECK_BUG(label,
                  done && r.state == GEO_CAL_FAILED,
                  "done=%d state=%d (expected FAILED(2), got UNAVAILABLE(3))",
                  (int)done, (int)r.state);
        geo_cal_reset();
    }

    reset_env();
    preview.state = PB2_PREVIEW_WAITING;
    geo_cal_start();
    ++preview.generation;
    preview.state = PB2_PREVIEW_LIVE;
    shutdown_requested = true;
    const bool done = geo_cal_poll();
    const geo_cal_result_t r = snapshot();
    CHECK_BUG("D5_shutdown_during_awaiting_preview",
              done && r.state == GEO_CAL_FAILED,
              "done=%d state=%d (expected FAILED(2), got UNAVAILABLE(3))",
              (int)done, (int)r.state);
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

static void test_d6_pdd_pb2_latency_breaks_timing(void)
{
    const double latencies_ms[] = {10.0, 40.0, 72.0, 80.0, 90.0, 100.0};
    const double steps[6][2] = {
        {700.0, 1500.0}, {1500.0, 2400.0}, {2400.0, 3000.0},
        {-2500.0, -1700.0}, {-1700.0, -800.0}, {-800.0, -200.0}
    };
    const geo_phase_t phases[6] = {GC_P2, GC_P3, GC_P4, GC_N2, GC_N3, GC_N4};

    for (size_t k = 0; k < sizeof(latencies_ms) / sizeof(latencies_ms[0]); ++k) {
        reset_env();
        uint64_t idx = 0;
        for (unsigned j = 0; j < 500U; ++j) {
            const float frame[4] = {0.0f, 0.0f, 0.0f, 0.0f};
            (void)seismic_buffer_push_indexed((int64_t)idx * 2000, idx, frame);
            ++idx;
        }
        geo_timing_result_t timing = {0};
        for (size_t e = 0; e < 6; ++e) {
            geo_timing_arm(phases[e], idx - 1U);
            emit_step_with_latency(latencies_ms[k], steps[e][0], steps[e][1], &idx);
            geo_timing_poll(&timing);
        }
        char label[64];
        (void)snprintf(label, sizeof(label), "D6_timing_latency_%.0f_ms", latencies_ms[k]);
        CHECK_BUG(label,
                  timing.status == GEO_TIMING_OK && timing.edges == 6U,
                  "status=%d edges=%u (expected OK(1) and edges=6)",
                  (int)timing.status, timing.edges);
    }
}

int main(void)
{
    test_d3_watchdog_bypass_on_gc_ref();
    test_d4_reset_overwrites_unavailable();
    test_d5_pdd_awaiting_preview_misclassification();
    test_d6_pdd_pb2_latency_breaks_timing();
    printf("SUMMARY: %u checks, %u failures (RED proofs)\n", g_checks, g_failures);
    return g_failures == 0U ? 0 : 1;
}

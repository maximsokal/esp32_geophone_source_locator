#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include "sdkconfig.h"
#include "geo_cal_service.h"
#include "pb2_preview.h"
#include "esp_timer.h"
#include "board_config.h"
#include "sensor_bus.h"
#include "power_control.h"
#include "seismic_recorder.h"
#include "seismic_buffer.h"

static pb2_preview_status_t preview = {
    .state = PB2_PREVIEW_LIVE, .generation = 7, .source_stride = 1, .source_rate_hz = 500,
    .channels = {{.input=1}, {.input=2}, {.input=5}, {.input=6}},
};
static pb2_correction_t correction;
static pb2_adc8_t adc;
static bool busy, reserved, missing, handles_fault, create_fault, bus_fault, pin_fault, delete_fault, shutdown_requested;
static esp_err_t probe_err;
static int64_t now;
static unsigned pins[47], code, correction_set_calls;
static void (*watchdog)(void *);

int64_t esp_timer_get_time(void) { return now; }
int esp_timer_create(const esp_timer_create_args_t *args, void **timer)
{
    watchdog = args->callback;
    *timer = &now;
    return 0;
}
int esp_timer_start_periodic(void *timer, uint64_t interval) { assert(timer && interval <= 100000); return 0; }
int esp_timer_stop(void *timer) { assert(timer); return 0; }
int esp_timer_delete(void *timer) { assert(timer); watchdog = NULL; return 0; }
bool power_control_is_shutdown_requested(void) { return shutdown_requested; }
bool seismic_recorder_calibration_reserve(void) { assert(!reserved); reserved = !busy; return reserved; }
void seismic_recorder_calibration_release(void) { assert(reserved); reserved = false; }
int gpio_set_level(int pin, unsigned value) { assert(pin == 3 || pin == 38 || pin == 46); if (pin_fault) return -1; pins[pin] = value; return 0; }
int gpio_config(const gpio_config_t *cfg)
{
    assert(cfg->pin_bit_mask == ((1ULL << 46) | (1ULL << 38) | 8ULL));
    return 0;
}
int local_sensor_bus_get_handles(sensor_bus_handles_t *h) { if (handles_fault) return -1; h->bus = &preview; return 0; }
int local_sensor_bus_probe_address(uint8_t addr) { assert(addr == 0x60); return missing ? ESP_ERR_NOT_FOUND : probe_err; }
int local_sensor_bus_device_create(void *bus, uint8_t addr, unsigned hz, void **device)
{
    assert(bus && addr == 0x60 && hz == 100000);
    if (create_fault) return -1;
    *device = &code;
    return 0;
}
int local_sensor_bus_device_delete(void **device) { assert(*device); *device = NULL; return delete_fault ? -1 : 0; }
int local_sensor_bus_write_bytes(void *device, uint8_t reg, size_t count, const uint8_t *bytes)
{
    assert(device == &code && count == 2 && reg == 255);
    if (bus_fault) return -1;
    code = bytes[0] * 256U + bytes[1];
    assert(code == 4096 || code <= 2048);
    return 0;
}
void pb2_preview_get_status(pb2_preview_status_t *p) { *p = preview; }
void pb2_preview_set_correction(const pb2_correction_t *c) { ++correction_set_calls; correction = c ? *c : (pb2_correction_t){0}; }
bool pb2_adc8_read(const pb2_preview_status_t *p, pb2_adc8_t *out)
{
    assert(p->generation == preview.generation);
    *out = adc;
    return true;
}

static const double gains[] = {910, 960, 1010, 1060};
static const double zero[] = {-36, 12, 70, -21};
static int16_t counts(double mv) { return (int16_t)lround(mv * 6.5536); }

static double delay_us[4], plateau[4];
static int timing_fault;
static unsigned phase_offset;

static void init_fixture(void)
{
    assert(seismic_buffer_init() == ESP_OK);
    assert(seismic_buffer_configure(SEISMIC_SOURCE_AD7606, 500) == ESP_OK);
    geo_cal_init();
}

/* Independent continuous RC response, varying CONVST phase, quantized after gain and DC. */
static void preview_edge(unsigned phase)
{
    const unsigned amps[] = {0, 1, 4, 5};
    const double onset = 8000 + (phase * 773 + phase_offset) % 2000;
    for (unsigned j = 0; j < 500; ++j) {
        float frame[4];
        for (unsigned i = 0; i < 4; ++i) {
            double end = adc.latest[amps[i]] / 6.5536;
            double extra = (i == 2 && phase == 4 && timing_fault == 2) ? 1800 : 0;
            double t = j * 2000.0 - onset - delay_us[i] - extra;
            double y = end + (plateau[i] - end) * exp(-fmax(t, 0) / 8584.0);
            if (timing_fault == 3) y = end;
            frame[i] = (float)(counts(y + 0.5 * sin(j + 2*i)) * (5000000.0 / 32768));
            if (timing_fault == 4 && j == 6 && i == 1) frame[i] = NAN;
            if (j == 499) plateau[i] = end;
        }
        uint64_t index = adc.first + j;
        if (timing_fault == 1 && j == 20) ++index;
        assert(seismic_buffer_push_indexed((int64_t)index * 2000, index, frame) == ESP_OK);
    }
}

static void emit(unsigned phase, bool transition, geo_cal_fault_t defect)
{
    /* Independent fixture from the order table, using the actual pin states
     * and decoded DAC bytes. A step exists ONLY in the first straddling window. */
    const unsigned nominal[] = {1500,0,70,150,240,300,380,300,210,150,500,0,0,1650,0,100,100,0};
    const unsigned amps[] = {0,1,4,5}, coils[] = {2,3,6,7};
    assert((pins[46] != 0) == (phase >= 1 && phase <= 13));
    assert((pins[38] != 0) == (phase >= 12 && phase <= 15));
    assert((pins[3] != 0) == ((phase >= 6 && phase <= 9) || phase == 11));
    assert((code == 4096) == (phase == 1 || phase == 12 || phase == 14 || phase == 17));
    const double dac = code == 4096 ? 0 : code * 3300.0 / 4096;
    assert(fabs(dac - nominal[phase]) < 0.41);
    adc.generation = preview.generation;
    adc.first = preview.last_source_index + 1;
    preview.last_source_index += 500;
    adc.last = preview.last_source_index;
    now += 1000000;
    for (unsigned i = 0; i < 4; ++i) {
        const unsigned a = amps[i], g = coils[i];
        double v = pins[38] ? dac * 0.026284 : dac * 1000000 / 1010000;
        double input = pins[46] ? dac * 3400 / 343400 - pins[3] * 4.53 : pins[38] ? v : 0;
        double y = fmin(3400, fmax(-3400, input * gains[i] + zero[i]));
        double peak = phase == 13 && transition ? 87 : v;
        if (i == 2) {
            if (phase == 13) {
                if (defect == GEO_SHORT) v = 0;
                if (defect == GEO_COIL_OPEN) v = 145;
                if (defect == GEO_CABLE_OPEN) v = 1634;
                if (defect == GEO_RESISTANCE) v = 59.6;
                if (defect != GEO_OK && defect != GEO_PATH) peak = v;
            }
            if (phase == 4 && defect == GEO_AMP) y -= 480;
            if (phase == 15 && defect == GEO_PATH) y = zero[i];
        }
        adc.latest[g] = adc.low[g] = counts(v);
        adc.high[g] = counts(peak);
        adc.latest[a] = counts(y);
        adc.high[a] = counts(y + 1);
        adc.low[a] = counts(y - 1);
    }
    preview_edge(phase);
}

static geo_cal_result_t snapshot(void)
{
    geo_cal_result_t result;
    geo_cal_snapshot(&result);
    return result;
}

static void released(void)
{
    assert(!reserved && !watchdog && !pins[46] && !pins[38] && !pins[3]);
    assert(!geo_cal_running());
    if (!bus_fault) assert(code == 4096);
}

static void run(geo_cal_fault_t defect)
{
    geo_cal_start();
    assert(reserved && !correction.valid);
    for (unsigned phase = 0; phase < 18; ++phase) {
        assert(snapshot().progress == phase * 100 / 18);
        emit(phase, true, defect);
        assert(!geo_cal_poll());
        assert(!geo_cal_poll()); /* duplicate */
        assert(snapshot().progress == phase * 100 / 18);
        emit(phase, false, defect);
        assert(geo_cal_poll() == (phase == 17));
    }
    released();
    const geo_cal_result_t r = snapshot();
    assert(r.progress == 100 && r.channels[2].fault == defect);
    assert(r.state == (defect == GEO_OK ? GEO_CAL_CALIBRATED : GEO_CAL_FAILED));
    assert(correction.valid == (defect == GEO_OK));
    for (unsigned i = 0; i < 4; ++i) {
        if (defect && i == 2) continue;
        const geo_cal_channel_t *ch = &r.channels[i];
        assert(!ch->fault && fabs(ch->gain - gains[i]) < 1);
        assert(fabs(ch->offset_mv - zero[i]) < 0.1 && fabs(ch->noise_mv - 2) < 0.2);
        assert(fabs(ch->resistance_ohm - 270) < 1 && fabs(ch->peak_mv - 87) < 0.1);
        if (correction.valid) {
            const double normalized = counts(zero[i] + gains[i]) * correction.scale[i] + correction.offset[i];
            assert(fabs(normalized - 1000000) < 1000);
        }
    }
}

static void reach_injection(void)
{
    geo_cal_start();
    emit(0, true, GEO_OK);
    assert(!geo_cal_poll());
    emit(0, false, GEO_OK);
    assert(!geo_cal_poll() && pins[46] && watchdog);
}

int main(void)
{
    init_fixture();
    released();
    assert(snapshot().state == GEO_CAL_PENDING);
    run(GEO_OK);
    assert(snapshot().timing.status == GEO_TIMING_OK && snapshot().timing.edges == 6);
    delay_us[2] = 1000;
    run(GEO_OK);
    geo_timing_result_t timing = snapshot().timing;
    assert(timing.status == GEO_TIMING_SKEW && abs(timing.delay_us[2] - 1000) < 90);
    assert(timing.spread_us >= 910 && timing.spread_us <= 1090 && correction.valid);
    delay_us[2] = 0;
    delay_us[1] = -400;
    delay_us[3] = 400;
    run(GEO_OK);
    timing = snapshot().timing;
    assert(timing.status == GEO_TIMING_SKEW && timing.delay_us[1] < -310 && timing.delay_us[3] > 310);
    delay_us[1] = delay_us[3] = 0;
    int largest_error = 0;
    for (phase_offset = 0; phase_offset < 2000; phase_offset += 125) {
        for (int lag = -1000; lag <= 1000; lag += 250) {
            delay_us[2] = lag;
            run(GEO_OK);
            timing = snapshot().timing;
            assert(timing.edges == 6);
            if (abs(lag) == 500) {
                assert(timing.status == GEO_TIMING_UNKNOWN);
                continue;
            }
            assert(timing.status == (abs(lag) < 500 ? GEO_TIMING_OK : GEO_TIMING_SKEW));
            int error = abs(timing.delay_us[2] - lag);
            if (error > largest_error) largest_error = error;
            assert(error < 90);
        }
    }
    printf("Timing sweep 144 cases, 32 guard-band cases, maximum absolute G3 error %d us\n", largest_error);
    delay_us[2] = 0;
    for (timing_fault = 1; timing_fault <= 4; ++timing_fault) {
        run(GEO_OK);
        assert(snapshot().timing.status == GEO_TIMING_UNKNOWN && correction.valid);
    }
    timing_fault = 0;
    run(GEO_OK);
    assert(snapshot().timing.status == GEO_TIMING_OK);
    for (int fault = GEO_AMP; fault <= GEO_PATH; ++fault) run((geo_cal_fault_t)fault);
    run(GEO_OK);
    geo_cal_reset();
    assert(!correction.valid && snapshot().state == GEO_CAL_PENDING);
    missing = true;
    geo_cal_start();
    assert(snapshot().state == GEO_CAL_UNAVAILABLE);
    released();
    missing = false;
    busy = true;
    geo_cal_start();
    released();
    busy = false;
    preview.channels[0].input = 2;
    geo_cal_start();
    released();
    preview.channels[0].input = 1;
    reach_injection();
    geo_cal_reset();
    released();
    reach_injection();
    ++preview.generation;
    assert(geo_cal_poll());
    released();
    reach_injection();
    shutdown_requested = true;
    assert(geo_cal_poll());
    released();
    shutdown_requested = false;
    reach_injection();
    now += 5100000;
    watchdog(NULL);
    assert(!pins[46] && !pins[38] && !pins[3]);
    assert(geo_cal_poll());
    released();
    reach_injection();
    preview.last_source_index += 500;
    emit(1, false, GEO_OK);
    assert(geo_cal_poll() && snapshot().state == GEO_CAL_FAILED);
    released();
    reach_injection();
    emit(1, true, GEO_OK);
    assert(!geo_cal_poll());
    bus_fault = true;
    emit(1, false, GEO_OK);
    assert(geo_cal_poll() && snapshot().state == GEO_CAL_FAILED);
    assert(reserved);
    bus_fault = false;
    geo_cal_reset();
    released();
    assert(snapshot().state == GEO_CAL_PENDING);

    /* Real init/reset hardware failures must remain GEO_CAL_FAILED, never masked as PENDING,
     * and repeated geo_cal_reset()/geo_cal_start() must not clear GEO_CAL_FAILED while fault persists. */
    missing = true;
    geo_cal_init();
    assert(snapshot().state == GEO_CAL_UNAVAILABLE);
    missing = false;
    geo_cal_reset();
    assert(snapshot().state == GEO_CAL_PENDING);

    handles_fault = true;
    geo_cal_init();
    assert(snapshot().state == GEO_CAL_FAILED);
    geo_cal_reset();
    assert(snapshot().state == GEO_CAL_FAILED);
    geo_cal_start();
    assert(snapshot().state == GEO_CAL_FAILED);
    handles_fault = false;
    geo_cal_reset();
    assert(snapshot().state == GEO_CAL_PENDING);

    create_fault = true;
    geo_cal_init();
    assert(snapshot().state == GEO_CAL_FAILED);
    geo_cal_reset();
    assert(snapshot().state == GEO_CAL_FAILED);
    create_fault = false;
    geo_cal_reset();
    assert(snapshot().state == GEO_CAL_PENDING);

    bus_fault = true;
    geo_cal_init();
    assert(snapshot().state == GEO_CAL_FAILED);
    geo_cal_reset();
    assert(snapshot().state == GEO_CAL_FAILED);
    geo_cal_start();
    assert(snapshot().state == GEO_CAL_FAILED);
    bus_fault = false;
    geo_cal_reset();
    assert(snapshot().state == GEO_CAL_PENDING);

    probe_err = ESP_ERR_TIMEOUT;
    geo_cal_init();
    assert(snapshot().state == GEO_CAL_FAILED);
    geo_cal_reset();
    assert(snapshot().state == GEO_CAL_FAILED);
    geo_cal_start();
    assert(snapshot().state == GEO_CAL_FAILED);
    probe_err = ESP_OK;
    geo_cal_reset();
    assert(snapshot().state == GEO_CAL_PENDING);

    probe_err = ESP_ERR_INVALID_STATE;
    geo_cal_start();
    assert(snapshot().state == GEO_CAL_FAILED);
    probe_err = ESP_OK;
    geo_cal_reset();
    assert(snapshot().state == GEO_CAL_PENDING);

    reach_injection();
    bus_fault = true;
    geo_cal_reset();
    assert(snapshot().state == GEO_CAL_FAILED && reserved && !watchdog);
    geo_cal_reset();
    assert(snapshot().state == GEO_CAL_FAILED && reserved);
    bus_fault = false;
    geo_cal_reset();
    assert(snapshot().state == GEO_CAL_PENDING && !reserved);

    reach_injection();
    pin_fault = true;
    geo_cal_reset();
    assert(snapshot().state == GEO_CAL_FAILED && reserved && !watchdog && pins[46] == 1);
    geo_cal_reset();
    assert(snapshot().state == GEO_CAL_FAILED && reserved && pins[46] == 1);
    geo_cal_start();
    assert(snapshot().state == GEO_CAL_FAILED && reserved && pins[46] == 1);
    pin_fault = false;
    /* Do NOT manually zero pins[]: geo_cal_reset() must actually release them. */
    geo_cal_reset();
    assert(snapshot().state == GEO_CAL_PENDING && !reserved && !pins[46] && !pins[38] && !pins[3]);

    reach_injection();
    delete_fault = true;
    geo_cal_reset();
    assert(snapshot().state == GEO_CAL_FAILED && reserved && !watchdog);
    geo_cal_reset();
    assert(snapshot().state == GEO_CAL_FAILED && reserved);
    delete_fault = false;
    geo_cal_reset();
    assert(snapshot().state == GEO_CAL_PENDING && !reserved);

    /* open_dac failure must not spuriously clear corrections when none were active. */
    correction_set_calls = 0;
    missing = true;
    geo_cal_start();
    assert(snapshot().state == GEO_CAL_UNAVAILABLE && correction_set_calls == 0);
    missing = false;
    geo_cal_reset();
    assert(correction_set_calls == 0);

    /* Mid-run reset without calibration never calls pb2_preview_set_correction(NULL). */
    reach_injection();
    geo_cal_reset();
    assert(correction_set_calls == 0);

    /* Waiting for PB2_PREVIEW_WAITING -> PB2_PREVIEW_LIVE keeps relays OFF until live. */
    preview.state = PB2_PREVIEW_WAITING;
    geo_cal_start();
    assert(geo_cal_running() && reserved && !pins[46] && !pins[38] && !pins[3] && code == 4096);
    assert(!geo_cal_poll() && !pins[46]);
    ++preview.generation;
    preview.state = PB2_PREVIEW_LIVE;
    assert(!geo_cal_poll() && !pins[46] && code != 4096);
    for (unsigned phase = 0; phase < 18; ++phase) {
        emit(phase, true, GEO_OK);
        assert(!geo_cal_poll());
        emit(phase, false, GEO_OK);
        assert(geo_cal_poll() == (phase == 17));
    }
    assert(snapshot().state == GEO_CAL_CALIBRATED && correction.valid);
    released();
    geo_cal_reset();

    /* Timeout while waiting in PB2_PREVIEW_WAITING fails safely without energizing relays. */
    preview.state = PB2_PREVIEW_WAITING;
    geo_cal_start();
    assert(geo_cal_running() && !pins[46]);
    now += 5100000;
    assert(geo_cal_poll() && snapshot().state == GEO_CAL_FAILED);
    released();
    preview.state = PB2_PREVIEW_LIVE;

    puts("PASS 18 phases, gain/offset, 7 electrical faults, aborts, timing reference, skew, gaps and unstable edges");
    return 0;
}

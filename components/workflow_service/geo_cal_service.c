#include "sdkconfig.h"
#include "geo_cal_service.h"

#if GEO_CAL_BOARD
#include "geo_cal_engine.h"
#include "board_config.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "sensor_bus.h"
#include "power_control.h"
#include "seismic_recorder.h"

#define DAC_ADDRESS 0x60
#define PHASE_TIMEOUT_US 5000000LL
#define GUARD_INTERVAL_US 100000U
#define MAX_PREVIEW_AGE_MS 500U

static geo_engine_t engine;
static geo_cal_result_t published;
static portMUX_TYPE mux = portMUX_INITIALIZER_UNLOCKED;
static i2c_bus_device_handle_t dac;
static int64_t deadline;
static bool reserved, pins_active, awaiting_preview, deadline_armed;
static bool dac_dirty, dac_delete_failed, correction_applied;
static pb2_adc8_t window;
static esp_timer_handle_t guard;

void geo_cal_snapshot(geo_cal_result_t *result)
{
    portENTER_CRITICAL(&mux);
    *result = published;
    portEXIT_CRITICAL(&mux);
}

static void publish(void)
{
    portENTER_CRITICAL(&mux);
    published = engine.result;
    portEXIT_CRITICAL(&mux);
}

bool geo_cal_running(void)
{
    return engine.result.state == GEO_CAL_RUNNING;
}

bool geo_cal_is_safe(void)
{
    return !reserved && !pins_active && !dac_dirty && !dac_delete_failed && !dac && !guard;
}

bool geo_cal_blocks_placement(void)
{
    return geo_cal_running() || !geo_cal_is_safe();
}

bool geo_cal_retry_available(void)
{
    return !geo_cal_running() && engine.result.state != GEO_CAL_CALIBRATED;
}

static bool release_pins(void)
{
    /* Attempt all three writes even on error. External base pull-downs are mandatory. */
    esp_err_t geo = gpio_set_level(BOARD_CAL_GEO_GPIO, 0);
    esp_err_t amp = gpio_set_level(BOARD_CAL_AMP_GPIO, 0);
    esp_err_t pol = gpio_set_level(BOARD_CAL_POL_GPIO, 0);
    return geo == ESP_OK && amp == ESP_OK && pol == ESP_OK;
}

static void timeout_release(void *arg)
{
    (void)arg;
    portENTER_CRITICAL(&mux);
    if (deadline && esp_timer_get_time() >= deadline) {
        deadline = 0;
        (void)release_pins();
    }
    portEXIT_CRITICAL(&mux);
}

static bool write_dac(unsigned mv, bool down)
{
    /* Fast write, no EEPROM cycling. PD=01 selects 1k to ground. */
    if (mv > 1650U || !dac) return false;
    const unsigned code = down ? 0x1000U : (mv * 4096U + 1650U) / 3300U;
    const uint8_t bytes[2] = {(uint8_t)(code >> 8), (uint8_t)code};
    return local_sensor_bus_write_bytes(dac, NULL_I2C_MEM_ADDR, 2, bytes) == ESP_OK;
}

typedef enum {
    DAC_OPEN_OK = 0,
    DAC_OPEN_ABSENT,
    DAC_OPEN_ERROR,
} dac_open_result_t;

static dac_open_result_t open_dac(void);

static void finish_internal(geo_cal_state_t state, bool retry_dac_open)
{
    bool safe = true;
    if (guard) {
        (void)esp_timer_stop(guard);
        if (esp_timer_delete(guard) == ESP_OK) guard = NULL;
        else safe = false;
    }
    portENTER_CRITICAL(&mux);
    const bool timed_out = deadline_armed && (!deadline || esp_timer_get_time() >= deadline);
    deadline = 0;
    deadline_armed = false;
    portEXIT_CRITICAL(&mux);
    if (pins_active) {
        if (release_pins()) pins_active = false;
        else safe = false;
    }
    if ((dac_dirty || dac_delete_failed) && !dac && retry_dac_open) {
        if (open_dac() != DAC_OPEN_OK) safe = false;
    }
    if (dac) {
        if (write_dac(0, true)) dac_dirty = false;
        else {
            dac_dirty = true;
            safe = false;
        }
        if (local_sensor_bus_device_delete(&dac) == ESP_OK) dac_delete_failed = false;
        else {
            dac_delete_failed = true;
            safe = false;
        }
    }
    if (dac_dirty || dac_delete_failed) safe = false;
    awaiting_preview = false;
    if (!safe || timed_out) state = GEO_CAL_FAILED;
    if (state == GEO_CAL_CALIBRATED) {
        pb2_correction_t coefficients = {.valid = true};
        for (unsigned i = 0; i < 4; ++i) {
            const geo_cal_channel_t *ch = &engine.result.channels[i];
            const float normalization = 1000.0f / ch->gain;
            coefficients.scale[i] = normalization * (5000000.0f / 32768.0f);
            coefficients.offset[i] = -ch->offset_mv * 1000.0f * normalization;
        }
        pb2_preview_set_correction(&coefficients);
        correction_applied = true;
    } else if (correction_applied) {
        pb2_preview_set_correction(NULL);
        correction_applied = false;
    }
    if (reserved && safe) {
        seismic_recorder_calibration_release();
        reserved = false;
    }
    engine.result.state = state;
    publish();
}

static void finish(geo_cal_state_t state)
{
    finish_internal(state, false);
}

void geo_cal_reset(void)
{
    if (engine.result.state == GEO_CAL_UNAVAILABLE &&
        !dac && !dac_dirty && !dac_delete_failed && !pins_active &&
        !reserved && !awaiting_preview && !guard) {
        const dac_open_result_t opened = open_dac();
        if (opened == DAC_OPEN_ABSENT) return;
        if (opened == DAC_OPEN_OK) {
            dac_dirty = true;
            finish_internal(GEO_CAL_PENDING, false);
        } else {
            dac_dirty = true;
            finish_internal(GEO_CAL_FAILED, false);
        }
        const geo_cal_state_t final_state = engine.result.state;
        engine = (geo_engine_t){0};
        engine.result.state = final_state;
        publish();
        return;
    }
    if (engine.result.state != GEO_CAL_PENDING || dac || dac_dirty ||
        dac_delete_failed || pins_active || reserved || awaiting_preview || guard) {
        finish_internal(GEO_CAL_PENDING, true);
        const geo_cal_state_t final_state = engine.result.state;
        engine = (geo_engine_t){0};
        engine.result.state = final_state;
        publish();
    }
}

static bool drive(uint64_t last_index)
{
    const geo_drive_t level = geo_sequence[engine.phase];
    geo_timing_arm(engine.phase, last_index);
    /* Discharge before switching the coil back to its amplifier. */
    if (level.power_down) {
        if (!write_dac(0, true)) {
            dac_dirty = true;
            return false;
        }
        dac_dirty = false;
    }
    portENTER_CRITICAL(&mux);
    const int64_t now = esp_timer_get_time();
    const bool permitted = (!deadline_armed && engine.phase == GC_REF) || (deadline && now < deadline);
    const bool ok = permitted &&
        gpio_set_level(BOARD_CAL_POL_GPIO, level.pol) == ESP_OK &&
        gpio_set_level(BOARD_CAL_AMP_GPIO, level.amp) == ESP_OK &&
        gpio_set_level(BOARD_CAL_GEO_GPIO, level.geo) == ESP_OK;
    if (ok) {
        deadline = now + PHASE_TIMEOUT_US;
        deadline_armed = true;
    }
    portEXIT_CRITICAL(&mux);
    if (!ok) return false;
    if (!level.power_down) {
        dac_dirty = true;
        return write_dac(level.mv, false);
    }
    return true;
}

static bool preview_config_compatible(const pb2_preview_status_t *p)
{
    return !p->invalid_map && p->generation &&
        p->source_stride == 1 && p->source_rate_hz == 500 &&
        p->channels[0].input == 1 && p->channels[1].input == 2 &&
        p->channels[2].input == 5 && p->channels[3].input == 6;
}

static bool correct_preview(pb2_preview_status_t *p)
{
    pb2_preview_get_status(p);
    return !power_control_is_shutdown_requested() &&
        p->state == PB2_PREVIEW_LIVE &&
        preview_config_compatible(p) &&
        p->age_ms <= MAX_PREVIEW_AGE_MS;
}

static dac_open_result_t open_dac(void)
{
    if (dac) return DAC_OPEN_OK;
    sensor_bus_handles_t h = {0};
    if (local_sensor_bus_get_handles(&h) != ESP_OK || !h.bus) return DAC_OPEN_ERROR;
    const esp_err_t probe_err = local_sensor_bus_probe_address(DAC_ADDRESS);
    if (probe_err == ESP_ERR_NOT_FOUND) return DAC_OPEN_ABSENT;
    if (probe_err != ESP_OK) return DAC_OPEN_ERROR;
    if (local_sensor_bus_device_create(h.bus, DAC_ADDRESS, SENSOR_BUS_I2C_SPEED_HZ, &dac) != ESP_OK) {
        return DAC_OPEN_ERROR;
    }
    return DAC_OPEN_OK;
}

void geo_cal_init(void)
{
    /* The DAC restores EEPROM at power-on. Quiet the spare inputs even if
     * the operator goes straight to live signals. Do not energize a relay. */
    const dac_open_result_t opened = open_dac();
    if (opened == DAC_OPEN_OK) {
        dac_dirty = true;
        finish_internal(GEO_CAL_PENDING, false);
    } else if (opened == DAC_OPEN_ABSENT) {
        finish_internal(GEO_CAL_UNAVAILABLE, false);
    } else {
        dac_dirty = true;
        finish_internal(GEO_CAL_FAILED, false);
    }
}

void geo_cal_start(void)
{
    geo_cal_reset();
    if (engine.result.state == GEO_CAL_FAILED) return;
    pb2_preview_status_t p;
    const bool live_ok = correct_preview(&p);
    const bool stale_live = !power_control_is_shutdown_requested() &&
        p.state == PB2_PREVIEW_LIVE && preview_config_compatible(&p) &&
        p.age_ms > MAX_PREVIEW_AGE_MS;
    const bool waiting = !power_control_is_shutdown_requested() &&
        ((p.state == PB2_PREVIEW_WAITING && !p.invalid_map) || stale_live);
    if ((!live_ok && !waiting) || !seismic_recorder_calibration_reserve()) {
        finish(GEO_CAL_UNAVAILABLE);
        return;
    }
    reserved = true;
    const dac_open_result_t opened = open_dac();
    if (opened != DAC_OPEN_OK) {
        if (opened == DAC_OPEN_ERROR) dac_dirty = true;
        finish_internal(opened == DAC_OPEN_ABSENT ? GEO_CAL_UNAVAILABLE : GEO_CAL_FAILED, false);
        return;
    }
    dac_dirty = true;
    if (!write_dac(0, true)) {
        finish_internal(GEO_CAL_FAILED, false);
        return;
    }
    dac_dirty = false;
    const gpio_config_t cfg = {
        .pin_bit_mask = (1ULL << BOARD_CAL_GEO_GPIO) | (1ULL << BOARD_CAL_AMP_GPIO) |
                        (1ULL << BOARD_CAL_POL_GPIO),
        .mode = GPIO_MODE_OUTPUT,
    };
    const esp_timer_create_args_t timer = {.callback = timeout_release, .name = "geo_safe"};
    pins_active = true;
    if (!release_pins() || gpio_config(&cfg) != ESP_OK ||
        (!guard && esp_timer_create(&timer, &guard) != ESP_OK) ||
        esp_timer_start_periodic(guard, GUARD_INTERVAL_US) != ESP_OK) {
        finish(GEO_CAL_FAILED);
        return;
    }
    if (live_ok) {
        geo_engine_begin(&engine, p.generation, p.last_source_index);
        if (!drive(p.last_source_index)) finish(GEO_CAL_FAILED);
        else publish();
    } else {
        awaiting_preview = true;
        engine = (geo_engine_t){0};
        engine.result.state = GEO_CAL_RUNNING;
        portENTER_CRITICAL(&mux);
        deadline = esp_timer_get_time() + PHASE_TIMEOUT_US;
        deadline_armed = true;
        portEXIT_CRITICAL(&mux);
        publish();
    }
}

/* Called under the workflow mutex. Never sleep for settling or await a frame. */
bool geo_cal_poll(void)
{
    if (!geo_cal_running()) return false;
    pb2_preview_status_t p;
    portENTER_CRITICAL(&mux);
    const bool expired = !deadline || esp_timer_get_time() >= deadline;
    portEXIT_CRITICAL(&mux);
    if (awaiting_preview) {
        if (expired || power_control_is_shutdown_requested()) {
            ESP_LOGW("GEO_CAL", "preview wait timeout or shutdown");
            finish(GEO_CAL_FAILED);
            return true;
        }
        pb2_preview_get_status(&p);
        if (power_control_is_shutdown_requested()) {
            ESP_LOGW("GEO_CAL", "shutdown during preview wait");
            finish(GEO_CAL_FAILED);
            return true;
        }
        if (p.state == PB2_PREVIEW_WAITING && !p.invalid_map) return false;
        if (p.state == PB2_PREVIEW_LIVE) {
            if (!preview_config_compatible(&p)) {
                finish(GEO_CAL_UNAVAILABLE);
                return true;
            }
            if (p.age_ms > MAX_PREVIEW_AGE_MS) return false;
        } else {
            finish(GEO_CAL_FAILED);
            return true;
        }
        awaiting_preview = false;
        geo_engine_begin(&engine, p.generation, p.last_source_index);
        if (!drive(p.last_source_index)) {
            finish(GEO_CAL_FAILED);
            return true;
        }
        publish();
        return false;
    }
    if (expired || !correct_preview(&p) || p.generation != engine.generation) {
        ESP_LOGW("GEO_CAL", "preview lost or timeout in phase %u", (unsigned)engine.phase);
        finish(GEO_CAL_FAILED);
        return true;
    }
    geo_timing_poll(&engine.result.timing);
    if (!pb2_adc8_read(&p, &window) || !geo_engine_window(&engine, &window, p.last_source_index))
        return false;
    if (!geo_cal_running()) finish(engine.result.state);
    else if (!drive(p.last_source_index)) finish(GEO_CAL_FAILED);
    else publish();
    return !geo_cal_running();
}
#else
void geo_cal_snapshot(geo_cal_result_t *result)
{
    *result = (geo_cal_result_t){.state = GEO_CAL_UNAVAILABLE};
}
#endif

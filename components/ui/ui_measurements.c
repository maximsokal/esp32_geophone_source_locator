#include "ui_internal.h"
#include "ui_utf8_format.h"
#include "ui_measurements_internal.h"

#if defined(__has_include)
#if __has_include("sdkconfig.h")
#include "sdkconfig.h"
#endif
#endif

#include <inttypes.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <stdint.h>

#include "esp_heap_caps.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "device_status.h"
#include "nrf_topology_service.h"
#include "seismic_recorder.h"

#include "ui_measurement_trace.h"
#include "ui_perf_policy.h"
#include "ui_measurements_route.h"
#if CONFIG_PB2_REMOTE_STORAGE && CONFIG_PB2_ADC_OWNER_BEAGLE
#include "geophone_calibration.h"
#include "pb2_preview.h"
#endif


#define UI_MEASUREMENT_CHART_HEIGHT 42
/* The channel value lines change with every sample; redrawing them at the chart rate doubles the dirty area. */
#define UI_MEASUREMENT_LABEL_PERIOD_US 1000000U

#define UI_MEASUREMENT_CHART_ROW_STEP 44
#define UI_MEASUREMENT_CHART_LINK_TOP 21


static const char *TAG = "UI_MEASUREMENTS";

/* Measurements refresh runs on taskLVGL under the port lock. */
static EXT_RAM_BSS_ATTR device_status_snapshot_t s_measurements_status;

#if defined(CONFIG_UI_MEASUREMENTS_GRAPHS_ENABLED)
#define UI_MEASUREMENTS_GRAPHS_ENABLED CONFIG_UI_MEASUREMENTS_GRAPHS_ENABLED
#else
#define UI_MEASUREMENTS_GRAPHS_ENABLED 1
#endif

static bool ui_measurements_transport_fault(
    const seismic_acquisition_snapshot_t *acquisition
)
{
    return acquisition != NULL &&
        acquisition->serial_quality != NULL &&
        strcmp(acquisition->serial_quality, "FAULT") == 0;
}


static bool ui_measurements_digital_interference(
    const seismic_acquisition_snapshot_t *acquisition
)
{
    return acquisition != NULL &&
        acquisition->serial_pattern != NULL &&
        strcmp(
            acquisition->serial_pattern,
            "DIGITAL_INTERFERENCE"
        ) == 0;
}

#if UI_MEASUREMENTS_GRAPHS_ENABLED
/* 24 KiB fixed PSRAM read scratch; reducer state stays below 2 KiB in DRAM. */
static seismic_frame_t *s_preview_chunk = NULL;
static ui_measurement_trace_accumulator_t s_preview_reducer;
static float s_preview_latest[SEISMIC_CHANNEL_COUNT];
static float s_preview_min[SEISMIC_CHANNEL_COUNT];
static float s_preview_max[SEISMIC_CHANNEL_COUNT];
static uint64_t s_last_chart_generation = UINT64_MAX;

static bool ui_measurements_label_set_if_changed(lv_obj_t *label, const char *text)
{
    if (label == NULL || text == NULL) return false;
    const char *current = lv_label_get_text(label);
    if (current != NULL && strcmp(current, text) == 0) return false;
    lv_label_set_text(label, text);
    return true;
}

static bool ui_measurements_text_color_set_if_changed(lv_obj_t *object, uint32_t color_hex)
{
    if (object == NULL) return false;
    const lv_color_t color = lv_color_hex(color_hex);
    if (lv_color_eq(lv_obj_get_style_text_color(object, 0), color)) return false;
    lv_obj_set_style_text_color(object, color, 0);
    return true;
}

static int32_t s_trace_min[
    SEISMIC_CHANNEL_COUNT
][
    UI_MEASUREMENT_TRACE_POINTS
];

static int32_t s_trace_max[
    SEISMIC_CHANNEL_COUNT
][
    UI_MEASUREMENT_TRACE_POINTS
];

static float s_scale_uv[SEISMIC_CHANNEL_COUNT];
static int32_t s_last_applied_scale_uv[SEISMIC_CHANNEL_COUNT];
static bool s_last_transport_fault = false;
static bool s_last_digital_interference = false;

static uint64_t s_measurement_perf_started_us = 0U;
static uint64_t s_measurement_perf_refreshes = 0U;
static uint64_t s_measurement_perf_copy_us = 0U;
static uint64_t s_measurement_perf_reduce_us = 0U;
static uint64_t s_measurement_perf_chart_us = 0U;
static uint64_t s_measurement_perf_label_us = 0U;
static uint64_t s_measurement_perf_total_us = 0U;
static uint64_t s_measurement_perf_max_total_us = 0U;
static uint64_t s_last_chart_refresh_us = 0U;
static uint64_t s_last_label_refresh_us = 0U;
static uint32_t s_last_label_mode = UINT32_MAX;


static void ui_measurements_perf_reset(uint64_t started_us)
{
    s_measurement_perf_started_us = started_us;
    s_measurement_perf_refreshes = 0U;
    s_measurement_perf_copy_us = 0U;
    s_measurement_perf_reduce_us = 0U;
    s_measurement_perf_chart_us = 0U;
    s_measurement_perf_label_us = 0U;
    s_measurement_perf_total_us = 0U;
    s_measurement_perf_max_total_us = 0U;
}


static void ui_measurements_perf_log_if_due(uint64_t now_us)
{
    if (s_measurement_perf_started_us == 0U) {
        ui_measurements_perf_reset(now_us);
        return;
    }

    if (now_us - s_measurement_perf_started_us < 10000000U) {
        return;
    }

    const uint64_t refreshes = s_measurement_perf_refreshes;
    ESP_LOGI(
        TAG,
        "UI_MEASURE_TIMING window_ms=%u refreshes=%llu avg_total_us=%llu max_total_us=%llu avg_copy_us=%llu avg_reduce_us=%llu avg_chart_us=%llu avg_label_us=%llu",
        (unsigned)((now_us - s_measurement_perf_started_us) / 1000U),
        (unsigned long long)refreshes,
        (unsigned long long)(refreshes > 0U ? s_measurement_perf_total_us / refreshes : 0U),
        (unsigned long long)s_measurement_perf_max_total_us,
        (unsigned long long)(refreshes > 0U ? s_measurement_perf_copy_us / refreshes : 0U),
        (unsigned long long)(refreshes > 0U ? s_measurement_perf_reduce_us / refreshes : 0U),
        (unsigned long long)(refreshes > 0U ? s_measurement_perf_chart_us / refreshes : 0U),
        (unsigned long long)(refreshes > 0U ? s_measurement_perf_label_us / refreshes : 0U)
    );
    ui_measurements_perf_reset(now_us);
}


static size_t ui_measurements_preview_buffer_limit(const seismic_buffer_info_t *info)
{
    return info != NULL ? info->buffered_frames : 0U;
}


static bool ui_measurements_ensure_preview_chunk(void)
{
    if (s_preview_chunk != NULL) return true;
    const size_t bytes =
        sizeof(seismic_frame_t) * UI_PERF_PREVIEW_CHUNK_FRAMES;
    s_preview_chunk = heap_caps_malloc(
        bytes,
        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT
    );

    if (s_preview_chunk == NULL) {
        ESP_LOGE(
            TAG,
            "Unable to allocate %u-byte measurement preview scratch in PSRAM",
            (unsigned)bytes
        );
        return false;
    }

    ESP_LOGI(
        TAG,
        "Measurement preview scratch allocated in PSRAM: %u frames, %u bytes",
        (unsigned)UI_PERF_PREVIEW_CHUNK_FRAMES,
        (unsigned)bytes
    );

    return true;
}


static esp_err_t ui_measurements_reduce_preview(
    size_t requested_frames,
    const seismic_buffer_info_t *snapshot,
    bool load_limited,
    uint64_t budget_started_us,
    size_t *frame_count_out
)
{
    *frame_count_out = 0U;
    const size_t available_frames = ui_measurements_preview_buffer_limit(snapshot);
    const size_t frame_count = requested_frames < available_frames
        ? requested_frames
        : available_frames;
    if (frame_count == 0U) {
        (void)ui_measurement_trace_reduce(NULL, 0U, s_trace_min, s_trace_max);
        memset(s_preview_latest, 0, sizeof(s_preview_latest));
        memset(s_preview_min, 0, sizeof(s_preview_min));
        memset(s_preview_max, 0, sizeof(s_preview_max));
        return ESP_OK;
    }
    if (!ui_measurements_ensure_preview_chunk()) return ESP_ERR_NO_MEM;
    if (!ui_measurement_trace_accumulator_begin(&s_preview_reducer, frame_count)) {
        return ESP_ERR_INVALID_ARG;
    }

    uint64_t cursor = snapshot->total_frames > frame_count
        ? snapshot->total_frames - frame_count
        : 0U;
    size_t copied_total = 0U;
    while (copied_total < frame_count) {
        if (load_limited) {
            const uint64_t now_us = (uint64_t)esp_timer_get_time();
            const uint64_t elapsed_us = now_us >= budget_started_us
                ? now_us - budget_started_us
                : 0U;
            if (ui_perf_policy_data_prep_budget_exhausted(elapsed_us)) {
                return ESP_ERR_TIMEOUT;
            }
        }
        const size_t remaining = frame_count - copied_total;
        const size_t chunk_size =
            ui_perf_policy_preview_chunk_limit(remaining, load_limited);
        size_t copied = 0U;
        uint64_t dropped = 0U;
        seismic_buffer_info_t chunk_info;
        const esp_err_t err = seismic_buffer_copy_since(
            &cursor,
            s_preview_chunk,
            chunk_size,
            &copied,
            &dropped,
            &chunk_info
        );
        if (err != ESP_OK) return err;
        if (dropped != 0U) return ESP_ERR_INVALID_STATE;
        if (copied == 0U) {
            return ESP_ERR_INVALID_STATE;
        }
        if (!ui_measurement_trace_accumulator_add(
                &s_preview_reducer, copied_total, s_preview_chunk, copied
            )) {
            return ESP_ERR_INVALID_STATE;
        }
        copied_total += copied;
        if (load_limited) {
            const uint64_t now_us = (uint64_t)esp_timer_get_time();
            const uint64_t elapsed_us = now_us >= budget_started_us
                ? now_us - budget_started_us
                : 0U;
            if (ui_perf_policy_data_prep_budget_exhausted(elapsed_us)) {
                return ESP_ERR_TIMEOUT;
            }
        }
    }

    *frame_count_out = copied_total;
#if CONFIG_PB2_REMOTE_STORAGE && CONFIG_PB2_ADC_OWNER_BEAGLE
    s_preview_reducer.preserve_level = true;
#endif
    (void)ui_measurement_trace_accumulator_finish(
        &s_preview_reducer, s_trace_min, s_trace_max,
        s_preview_latest, s_preview_min, s_preview_max
    );
    return ESP_OK;
}


static lv_obj_t *ui_measurements_create_chart_locked(
    lv_obj_t *screen,
    size_t channel,
    int x,
    int y
)
{
    ui_context_t *context = ui_context();

    lv_obj_t *card = ui_create_card_locked(
        screen,
        x,
        y,
        148,
        UI_MEASUREMENT_CHART_HEIGHT
    );

    if (card == NULL) {
        return NULL;
    }

    char label[24];
    ui_utf8_format(
        label,
        sizeof(label),
        ui_tr(UI_I18N_KEY_MEASUREMENT_CHANNEL_EMPTY),
        (unsigned)(channel + 1U)
    );

    context->measurement_channel_labels[channel] =
        ui_create_label_locked(
            card,
            5,
            0,
            UI_MEASUREMENT_CHANNEL_LABEL_WIDTH,
            label,
            UI_COLOR_TEXT
        );
    context->measurement_link_labels[channel] = ui_create_label_locked(
        card,
        65,
        UI_MEASUREMENT_CHART_LINK_TOP,
        UI_MEASUREMENT_LINK_LABEL_WIDTH,
        ui_tr(UI_I18N_KEY_MEASUREMENT_LINK_NOT_CONNECTED),
        UI_COLOR_MUTED
    );
    context->measurement_link_status[channel] = NRF_NODE_LINK_STATUS_NOT_CONNECTED;
    context->measurement_link_status_valid[channel] = false;
    context->measurement_charts[channel] = NULL;
    context->measurement_min_series[channel] = NULL;
    context->measurement_max_series[channel] = NULL;

    lv_obj_t *chart = lv_chart_create(card);
    if (chart == NULL) {
        return card;
    }

    lv_obj_set_pos(chart, 4, UI_MEASUREMENT_CHART_LINK_TOP);
    lv_obj_set_size(chart, 58, 14);
    lv_obj_set_style_bg_opa(chart, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(chart, 0, 0);
    lv_obj_set_style_pad_all(chart, 0, 0);
    /* LVGL's default line-chart indicator is a filled bullet per point. */
    lv_obj_set_style_width(chart, 0, LV_PART_INDICATOR);
    lv_obj_set_style_height(chart, 0, LV_PART_INDICATOR);
    lv_obj_set_scrollable(chart, false);

    lv_chart_set_type(chart, LV_CHART_TYPE_LINE);
    lv_chart_set_point_count(chart, UI_MEASUREMENT_TRACE_POINTS);
    lv_chart_set_div_line_count(chart, 3, 0);
    lv_chart_set_axis_range(
        chart,
        LV_CHART_AXIS_PRIMARY_Y,
        -(int32_t)UI_MEASUREMENT_MIN_SCALE_UV,
        (int32_t)UI_MEASUREMENT_MIN_SCALE_UV
    );

    context->measurement_charts[channel] = chart;
    context->measurement_min_series[channel] = lv_chart_add_series(
        chart,
        lv_color_hex(UI_COLOR_ACCENT),
        LV_CHART_AXIS_PRIMARY_Y
    );
    context->measurement_max_series[channel] = lv_chart_add_series(
        chart,
        lv_color_hex(UI_COLOR_ACCENT),
        LV_CHART_AXIS_PRIMARY_Y
    );

    if (context->measurement_min_series[channel] != NULL) {
        lv_chart_set_series_ext_y_array(
            chart,
            context->measurement_min_series[channel],
            s_trace_min[channel]
        );
    }
    if (context->measurement_max_series[channel] != NULL) {
        lv_chart_set_series_ext_y_array(
            chart,
            context->measurement_max_series[channel],
            s_trace_max[channel]
        );
    }

    return card;
}


static lv_obj_t *ui_measurements_create_graph_container_locked(
    lv_obj_t *screen,
    int y
)
{
    lv_obj_t *container = lv_obj_create(screen);
    if (container == NULL) {
        return NULL;
    }

    lv_obj_set_pos(container, 10, y);
    lv_obj_set_size(container, 300, UI_MEASUREMENT_CHART_ROW_STEP + UI_MEASUREMENT_CHART_HEIGHT);
    lv_obj_set_style_bg_opa(container, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(container, 0, 0);
    lv_obj_set_style_pad_all(container, 0, 0);
    lv_obj_set_style_radius(container, 0, 0);
    lv_obj_set_scrollable(container, false);
    return container;
}


void ui_measurements_refresh_charts_locked(
    const seismic_acquisition_snapshot_t *acquisition
)
{
    ui_context_t *context = ui_context();

    const bool serial_suspicious =
        acquisition != NULL &&
        acquisition->serial_suspicious;
    const bool transport_fault =
        ui_measurements_transport_fault(acquisition);
    const bool digital_interference =
        ui_measurements_digital_interference(acquisition);
    const char *serial_pattern =
        acquisition != NULL &&
        acquisition->serial_pattern != NULL
            ? acquisition->serial_pattern
            : ui_tr(UI_I18N_KEY_MEASUREMENT_UNKNOWN);

    const bool load_limited = ui_perf_policy_measurements_load_active(
        true,
        acquisition != NULL && acquisition->running
    );

    size_t frame_count = 0U;
    seismic_buffer_info_t buffer_info;
    seismic_frame_t latest_frame;
    size_t latest_frame_count = 0U;

    const uint64_t refresh_now_us = (uint64_t)esp_timer_get_time();
    if (
        s_last_chart_refresh_us != 0U &&
        !ui_perf_policy_chart_refresh_due(
            refresh_now_us - s_last_chart_refresh_us,
            load_limited
        ) &&
        transport_fault == s_last_transport_fault &&
        digital_interference == s_last_digital_interference
    ) {
        ui_measurements_perf_log_if_due(refresh_now_us);
        return;
    }
    s_last_chart_refresh_us = refresh_now_us;

    const int64_t refresh_started_us = (int64_t)refresh_now_us;
    const int64_t copy_started_us = refresh_started_us;
    esp_err_t err = seismic_buffer_copy_latest(
        &latest_frame,
        1U,
        &latest_frame_count,
        &buffer_info
    );

    const uint64_t copy_us =
        (uint64_t)(esp_timer_get_time() - copy_started_us);

#if CONFIG_PB2_REMOTE_STORAGE && CONFIG_PB2_ADC_OWNER_BEAGLE
    static uint32_t last_window;
    pb2_preview_status_t preview;
    pb2_preview_get_status(&preview);
    if (preview.state != PB2_PREVIEW_LIVE) err = ESP_ERR_INVALID_STATE;
    else if (err == ESP_OK && preview.published_frames != buffer_info.total_frames) return;
    if (last_window != preview.generation || err != ESP_OK) {
        s_last_chart_generation = UINT64_MAX;
        if (last_window != preview.generation) {
            s_last_label_refresh_us = 0U;
            memset(s_scale_uv, 0, sizeof(s_scale_uv));
        }
        last_window = preview.generation;
    }
#endif
    if (
        err == ESP_OK &&
        buffer_info.total_frames == s_last_chart_generation &&
        transport_fault == s_last_transport_fault &&
        digital_interference == s_last_digital_interference
    ) {
        ui_measurements_perf_log_if_due((uint64_t)esp_timer_get_time());
        return;
    }
    const int64_t reduce_started_us = esp_timer_get_time();
    if (err == ESP_OK) {
        size_t requested_frames = ui_measurements_preview_frames_for_rate(buffer_info.sample_rate_hz);
        requested_frames = ui_perf_policy_preview_frame_limit(requested_frames, load_limited);
        err = ui_measurements_reduce_preview(
            requested_frames,
            &buffer_info,
            load_limited,
            (uint64_t)refresh_started_us,
            &frame_count
        );
#if CONFIG_PB2_REMOTE_STORAGE && CONFIG_PB2_ADC_OWNER_BEAGLE
        pb2_preview_get_status(&preview);
        if (preview.state != PB2_PREVIEW_LIVE || last_window != preview.generation) err = ESP_ERR_INVALID_STATE;
#endif
        if (err == ESP_OK) s_last_chart_generation = buffer_info.total_frames;
    }

    const uint64_t reduce_us =
        (uint64_t)(esp_timer_get_time() - reduce_started_us);
    const uint64_t data_prep_us = copy_us + reduce_us;

    if (load_limited && err == ESP_ERR_TIMEOUT) {
        const uint64_t now_us = (uint64_t)esp_timer_get_time();
        ui_perf_policy_record_data_prep(data_prep_us);
        ++s_measurement_perf_refreshes;
        s_measurement_perf_copy_us += copy_us;
        s_measurement_perf_reduce_us += reduce_us;
        s_measurement_perf_total_us += data_prep_us;
        if (data_prep_us > s_measurement_perf_max_total_us) {
            s_measurement_perf_max_total_us = data_prep_us;
        }
        ui_measurements_perf_log_if_due(now_us);
        return;
    }

    if (err != ESP_OK) {
        frame_count = 0U;
        (void)ui_measurement_trace_reduce(NULL, 0U, s_trace_min, s_trace_max);
        memset(s_preview_latest, 0, sizeof(s_preview_latest));
        memset(s_preview_min, 0, sizeof(s_preview_min));
        memset(s_preview_max, 0, sizeof(s_preview_max));
    }
    const int64_t chart_started_us = esp_timer_get_time();
    for (size_t channel = 0; channel < SEISMIC_CHANNEL_COUNT; ++channel) {
        lv_obj_t *chart = context->measurement_charts[channel];
        lv_chart_series_t *min_series =
            context->measurement_min_series[channel];
        lv_chart_series_t *max_series =
            context->measurement_max_series[channel];

        if (chart != NULL && min_series != NULL && max_series != NULL) {
            const int32_t scale_uv = ui_measurement_channel_scale(
                s_preview_min[channel], s_preview_max[channel], &s_scale_uv[channel]);
            if (s_last_applied_scale_uv[channel] != scale_uv) {
                s_last_applied_scale_uv[channel] = scale_uv;
                lv_chart_set_axis_range(
                    chart,
                    LV_CHART_AXIS_PRIMARY_Y,
                    -scale_uv,
                    scale_uv
                );
            }

        }
    }
    /*
     * Only the four 58x14 chart strips change when the external min/max arrays are updated. Invalidating the
     * container of the four cards redrew its 86 rows (12 of the 30 eight-row flush chunks, 40 % of the screen)
     * on every update, and a chunk costs ~20 ms of core 0 on this hardware: the bench log 2026-11-01 21:46 had
     * 340 ms per frame, taskLVGL at 66 % of the core and the sensor bus services starved.
     */
    for (size_t channel = 0U; channel < SEISMIC_CHANNEL_COUNT; ++channel) {
        if (context->measurement_charts[channel] != NULL) {
            lv_obj_invalidate(context->measurement_charts[channel]);
        }
    }
    const uint64_t chart_us =
        (uint64_t)(esp_timer_get_time() - (uint64_t)chart_started_us);

    const int64_t label_started_us = esp_timer_get_time();
    /* A change of what the lines say (a fault, data appearing) shows at once; the values follow once a second. */
    const uint32_t label_mode = (transport_fault ? 1U : 0U) | (digital_interference ? 2U : 0U) |
        (serial_suspicious ? 4U : 0U) | (err == ESP_OK && frame_count > 0U ? 8U : 0U);
    const bool label_due = s_last_label_refresh_us == 0U || label_mode != s_last_label_mode ||
        refresh_now_us - s_last_label_refresh_us >= UI_MEASUREMENT_LABEL_PERIOD_US;
    if (label_due) {
        s_last_label_refresh_us = refresh_now_us;
        s_last_label_mode = label_mode;
    }
    for (size_t channel = 0; label_due && channel < SEISMIC_CHANNEL_COUNT; ++channel) {
        lv_obj_t *label = context->measurement_channel_labels[channel];
        if (label == NULL) {
            continue;
        }

        char text[64];

        if (transport_fault) {
            ui_utf8_format(
                text,
                sizeof(text),
                ui_tr(UI_I18N_KEY_MEASUREMENT_CHANNEL_INVALID),
                (unsigned)(channel + 1U),
                serial_pattern
            );
        }
        else if (digital_interference) {
            ui_utf8_format(
                text,
                sizeof(text),
                ui_tr(UI_I18N_KEY_MEASUREMENT_CHANNEL_DIGITAL),
                (unsigned)(channel + 1U)
            );
        }
        else if (serial_suspicious) {
            ui_utf8_format(
                text,
                sizeof(text),
                ui_tr(UI_I18N_KEY_MEASUREMENT_CHANNEL_SERIAL),
                (unsigned)(channel + 1U),
                serial_pattern
            );
        }
        else if (err == ESP_OK && frame_count > 0U) {
#if CONFIG_PB2_REMOTE_STORAGE && CONFIG_PB2_ADC_OWNER_BEAGLE
            const pb2_preview_channel_t *c = &preview.channels[channel];
            /* Keep all four voltage statistics and add the cable legend in live view. */
            const unsigned phase = (unsigned)((refresh_now_us / 2000000U) %
                (context->measurement_listen_only ? 5U : 4U));
            const float values[] = {c->min_uv, c->max_uv, c->max_uv - c->min_uv, c->rms_uv};
            const char *names[] = {"min", "max", "pp", "RMS"};
            if (phase == 4U) {
                ui_utf8_format(text, sizeof(text), "G%u P%u V%u nRF%u", (unsigned)channel + 1U,
                               (unsigned)channel + 1U, (unsigned)c->input, (unsigned)channel + 1U);
            } else if (c->min_uv == c->max_uv && phase == 3U) {
                ui_utf8_format(text, sizeof(text), "G%u V%u %s", (unsigned)channel + 1U, (unsigned)c->input,
                               ui_tr(UI_I18N_KEY_MEASUREMENT_CHANNEL_FLAT));
            } else {
                ui_utf8_format(text, sizeof(text), "G%u V%u %s%.0f", (unsigned)channel + 1U, (unsigned)c->input,
                               names[phase], (double)values[phase]);
            }
#else
            const double latest_mv = (double)s_preview_latest[channel] / 1000.0;
            const bool flat = s_preview_min[channel] == s_preview_max[channel];

            ui_utf8_format(
                text,
                sizeof(text),
                ui_tr(UI_I18N_KEY_MEASUREMENT_CHANNEL_VALUE),
                (unsigned)(channel + 1U),
                latest_mv,
                flat ? ui_tr(UI_I18N_KEY_MEASUREMENT_CHANNEL_FLAT) : ui_tr(UI_I18N_KEY_MEASUREMENT_CHANNEL_VARIABLE)
            );
#endif
        }
        else {
            ui_utf8_format(
                text,
                sizeof(text),
                ui_tr(UI_I18N_KEY_MEASUREMENT_CHANNEL_EMPTY),
                (unsigned)(channel + 1U)
            );
        }

        (void)ui_measurements_label_set_if_changed(label, text);
    }
    const uint64_t label_us =
        (uint64_t)(esp_timer_get_time() - (uint64_t)label_started_us);

    s_last_transport_fault = transport_fault;
    s_last_digital_interference = digital_interference;

    const uint64_t now_us = (uint64_t)esp_timer_get_time();
    const uint64_t total_us =
        (uint64_t)(now_us - (uint64_t)refresh_started_us);
    ++s_measurement_perf_refreshes;
    s_measurement_perf_copy_us += copy_us;
    s_measurement_perf_reduce_us += reduce_us;
    s_measurement_perf_chart_us += chart_us;
    s_measurement_perf_label_us += label_us;
    s_measurement_perf_total_us += total_us;
    ui_perf_policy_record_data_prep(data_prep_us);
    if (total_us > s_measurement_perf_max_total_us) {
        s_measurement_perf_max_total_us = total_us;
    }
    ui_measurements_perf_log_if_due(now_us);
}
#else


static bool ui_measurements_label_set_if_changed(lv_obj_t *label, const char *text)
{
    if (label == NULL || text == NULL) return false;
    const char *current = lv_label_get_text(label);
    if (current != NULL && strcmp(current, text) == 0) return false;
    lv_label_set_text(label, text);
    return true;
}


static bool ui_measurements_text_color_set_if_changed(lv_obj_t *object, uint32_t color_hex)
{
    if (object == NULL) return false;
    const lv_color_t color = lv_color_hex(color_hex);
    if (lv_color_eq(lv_obj_get_style_text_color(object, 0), color)) return false;
    lv_obj_set_style_text_color(object, color, 0);
    return true;
}


static lv_obj_t *ui_measurements_create_chart_locked(
    lv_obj_t *screen,
    size_t channel,
    int x,
    int y
)
{
    ui_context_t *context = ui_context();
    lv_obj_t *card = ui_create_card_locked(screen, x, y, 148,
        UI_MEASUREMENT_CHART_HEIGHT);
    if (card == NULL) return NULL;

    char label[24];
    ui_utf8_format(label, sizeof(label), ui_tr(UI_I18N_KEY_MEASUREMENT_CHANNEL_EMPTY), (unsigned)(channel + 1U));
    context->measurement_channel_labels[channel] = ui_create_label_locked(
        card,
        5,
        2,
        UI_MEASUREMENT_CHANNEL_LABEL_WIDTH,
        label,
        UI_COLOR_TEXT
    );
    context->measurement_link_labels[channel] = ui_create_label_locked(
        card,
        65,
        UI_MEASUREMENT_CHART_LINK_TOP,
        UI_MEASUREMENT_LINK_LABEL_WIDTH,
        ui_tr(UI_I18N_KEY_MEASUREMENT_LINK_NOT_CONNECTED),
        UI_COLOR_MUTED
    );
    context->measurement_link_status[channel] = NRF_NODE_LINK_STATUS_NOT_CONNECTED;
    context->measurement_link_status_valid[channel] = false;
    context->measurement_charts[channel] = NULL;
    context->measurement_min_series[channel] = NULL;
    context->measurement_max_series[channel] = NULL;
    return card;
}


void ui_measurements_refresh_charts_locked(
    const seismic_acquisition_snapshot_t *acquisition
)
{
    (void)acquisition;
}


#endif


void ui_measurements_create_charts_locked(lv_obj_t *screen, int y)
{
    ui_context_t *context = ui_context();
    context->measurement_graphs = NULL;
#if UI_MEASUREMENTS_GRAPHS_ENABLED
    s_last_chart_generation = UINT64_MAX;
    memset(s_scale_uv, 0, sizeof(s_scale_uv));
    memset(s_last_applied_scale_uv, 0, sizeof(s_last_applied_scale_uv));
    s_last_transport_fault = false;
    s_last_digital_interference = false;
    s_last_chart_refresh_us = 0U;
    s_last_label_refresh_us = 0U;
    s_last_label_mode = UINT32_MAX;
    ui_measurements_perf_reset((uint64_t)esp_timer_get_time());
#endif

    lv_obj_t *graph_parent = screen;
    int chart_x_left = 10;
    int chart_x_right = 162;
    int chart_y_top = y;
    const int row_step = UI_MEASUREMENT_CHART_ROW_STEP;
    int chart_y_bottom = y + row_step;
#if UI_MEASUREMENTS_GRAPHS_ENABLED
    context->measurement_graphs = ui_measurements_create_graph_container_locked(screen, y);
    if (context->measurement_graphs != NULL) {
        graph_parent = context->measurement_graphs;
        chart_x_left = 0;
        chart_x_right = 152;
        chart_y_top = 0;
        chart_y_bottom = row_step;
    }
#endif
    (void)ui_measurements_create_chart_locked(graph_parent, 0U, chart_x_left, chart_y_top);
    (void)ui_measurements_create_chart_locked(graph_parent, 1U, chart_x_right, chart_y_top);
    (void)ui_measurements_create_chart_locked(graph_parent, 2U, chart_x_left, chart_y_bottom);
    (void)ui_measurements_create_chart_locked(graph_parent, 3U, chart_x_right, chart_y_bottom);
}


static const char *ui_measurements_state_name(
    measurement_service_state_t state
)
{
    switch (state) {
        case MEASUREMENT_SERVICE_LIVE:
            /* The listen-only view (before recording, opened from the ranging result) says it is not a recording. */
            return ui_tr(ui_context()->measurement_listen_only
                ? UI_I18N_KEY_MEASUREMENT_STATE_LISTEN : UI_I18N_KEY_MEASUREMENT_STATE_LIVE);
        case MEASUREMENT_SERVICE_STARTING:
            return ui_tr(UI_I18N_KEY_MEASUREMENT_STATE_STARTING);
        case MEASUREMENT_SERVICE_RECORDING:
            return ui_tr(UI_I18N_KEY_MEASUREMENT_STATE_RECORDING);
        case MEASUREMENT_SERVICE_STOPPING:
            return ui_tr(UI_I18N_KEY_MEASUREMENT_STATE_STOPPING);
        case MEASUREMENT_SERVICE_REVIEW:
            return ui_tr(UI_I18N_KEY_MEASUREMENT_STATE_COMPLETE);
        case MEASUREMENT_SERVICE_DELETING:
            return ui_tr(UI_I18N_KEY_MEASUREMENT_STATE_DELETING);
        case MEASUREMENT_SERVICE_ERROR:
        default:
            return ui_tr(UI_I18N_KEY_MEASUREMENT_STATE_ERROR);
    }
}


static ui_measurements_node_level_t ui_measurements_node_level_get(
    uint8_t channel
)
{
    nrf_remote_sensor_cache_t cache;
    if (
        nrf_topology_service_get_sensor_snapshot(channel, &cache) != ESP_OK ||
        !cache.response_valid ||
        !cache.topology_current
    ) {
        return UI_MEASUREMENTS_NODE_LEVEL_NO_DATA;
    }

    switch (cache.sensor.orientation_state) {
        case NRF_TOPOLOGY_LEVELING_MOVING - 1U:
            return UI_MEASUREMENTS_NODE_LEVEL_MOVING;
        case NRF_TOPOLOGY_LEVELING_ACCEPTED - 1U:
            return UI_MEASUREMENTS_NODE_LEVEL_LEVELED;
        case NRF_TOPOLOGY_LEVELING_OUTSIDE - 1U:
            return UI_MEASUREMENTS_NODE_LEVEL_TILTED;
        case NRF_TOPOLOGY_LEVELING_UNAVAILABLE - 1U:
        default:
            return UI_MEASUREMENTS_NODE_LEVEL_NO_DATA;
    }
}


static void ui_measurements_refresh_nodes_locked(void)
{
    static const ui_i18n_key_t node_name_keys[UI_MEASUREMENTS_NODE_COUNT] = {
        UI_I18N_KEY_MEASUREMENT_NODE_MAIN,
        UI_I18N_KEY_MEASUREMENT_NODE_G1,
        UI_I18N_KEY_MEASUREMENT_NODE_G2,
        UI_I18N_KEY_MEASUREMENT_NODE_G3,
        UI_I18N_KEY_MEASUREMENT_NODE_G4,
    };

    ui_context_t *context = ui_context();
    const bool status_available =
        device_status_try_get_snapshot(&s_measurements_status) == ESP_OK;
    const ui_measurements_node_text_t text = {
        .unknown = ui_tr(UI_I18N_KEY_SHARED_EMPTY),
        .no_data = ui_tr(UI_I18N_KEY_MEASUREMENT_NODE_NO_DATA),
        .leveled = ui_tr(UI_I18N_KEY_MEASUREMENT_NODE_LEVEL),
        .tilted = ui_tr(UI_I18N_KEY_MEASUREMENT_NODE_TILTED),
        .moving = ui_tr(UI_I18N_KEY_MEASUREMENT_NODE_MOVING),
        .solved = ui_tr(UI_I18N_KEY_MEASUREMENT_NODE_SOLVED),
        .unsolved = ui_tr(UI_I18N_KEY_MEASUREMENT_NODE_UNSOLVED),
    };

    for (size_t row = 0U; row < UI_MEASUREMENTS_NODE_COUNT; ++row) {
        const bool main_node = row == 0U;
        const size_t pod_index = main_node ? 0U : row - 1U;
        const bool computed = main_node || (
            status_available &&
            pod_index < DEVICE_STATUS_POD_COUNT &&
            s_measurements_status.pods[pod_index].position.local_valid
        );
        const float x_m = main_node
            ? 0.0f
            : computed ? s_measurements_status.pods[pod_index].position.local_x_m : 0.0f;
        const float y_m = main_node
            ? 0.0f
            : computed ? s_measurements_status.pods[pod_index].position.local_y_m : 0.0f;
        const ui_measurements_node_level_t level = main_node
            ? UI_MEASUREMENTS_NODE_LEVEL_NO_DATA
            : ui_measurements_node_level_get((uint8_t)pod_index);

        char line[96];
        (void)ui_measurements_node_format(
            line,
            sizeof(line),
            ui_tr(node_name_keys[row]),
            computed,
            x_m,
            y_m,
            level,
            &text);
        (void)ui_measurements_label_set_if_changed(
            context->measurement_node_labels[row],
            line);
    }
}


static void ui_measurements_refresh_link_status_locked(bool recording)
{
    ui_context_t *context = ui_context();
    const uint64_t now_ms = (uint64_t)esp_timer_get_time() / 1000U;

    for (uint8_t channel = 0U; channel < SEISMIC_CHANNEL_COUNT; ++channel) {
        nrf_node_link_status_input_t input = {0};
        const ui_node_link_node_slot_t node_slot =
            ui_node_link_node_for_channel(channel);
        const esp_err_t err = nrf_topology_service_get_node_status_snapshot(
            (uint8_t)node_slot,
            &input);
        const nrf_node_link_status_t current = err == ESP_OK
            ? nrf_node_link_status_evaluate(&input, now_ms, recording)
            : NRF_NODE_LINK_STATUS_NOT_CONNECTED;
        if (context->measurement_link_status_valid[channel] &&
            !ui_node_link_status_changed(
                context->measurement_link_status[channel],
                current)) {
            continue;
        }

        const uint32_t color_hex = ui_node_link_status_color(current);
        lv_obj_t *chart = context->measurement_charts[channel];
        lv_chart_series_t *minimum = context->measurement_min_series[channel];
        lv_chart_series_t *maximum = context->measurement_max_series[channel];
        if (chart != NULL && minimum != NULL && maximum != NULL) {
            /* In the wiring view only the nRF label follows digital link health. */
#if CONFIG_PB2_REMOTE_STORAGE && CONFIG_PB2_ADC_OWNER_BEAGLE
            const lv_color_t color = lv_color_hex(context->measurement_listen_only
                ? UI_COLOR_ACCENT : color_hex);
#else
            const lv_color_t color = lv_color_hex(color_hex);
#endif
            lv_chart_set_series_color(chart, minimum, color);
            lv_chart_set_series_color(chart, maximum, color);
        }
        (void)ui_measurements_label_set_if_changed(
            context->measurement_link_labels[channel],
            ui_tr(ui_node_link_status_label_key(current)));
        (void)ui_measurements_text_color_set_if_changed(
            context->measurement_link_labels[channel],
            color_hex);
        context->measurement_link_status[channel] = current;
        context->measurement_link_status_valid[channel] = true;
    }
}


#if CONFIG_PB2_REMOTE_STORAGE && CONFIG_PB2_ADC_OWNER_BEAGLE
/* In the existing scroll area, below the five position rows. */
enum { ROUTE_ROWS = 3 * SEISMIC_CHANNEL_COUNT, ADC_ROWS = ROUTE_ROWS + 1 + 8 };
static lv_obj_t *s_adc_rows[ADC_ROWS];

static void ui_refresh_adc_rows(const pb2_preview_status_t *preview)
{
    pb2_adc8_t d;
    const bool valid = pb2_adc8_read(preview, &d);
    char text[72];
    static const unsigned amp[] = {6, 9, 12, 15};
    static const unsigned expected[] = {1, 2, 5, 6};
    for (unsigned i = 0; i < SEISMIC_CHANNEL_COUNT; ++i) {
        const unsigned row = 3U * i;
        ui_utf8_format(text, sizeof(text), "%s G%u  P%u  U%u > V%u",
                       ui_tr(UI_I18N_KEY_MEASUREMENT_CABLE), i+1U, i+1U, amp[i], expected[i]);
        (void)ui_measurements_label_set_if_changed(s_adc_rows[row], text);
        const pb2_cable_event_t *event = &d.cables[i];
        ui_utf8_format(text, sizeof(text), "nRF%u TCA%u  %s", i+1U, i,
                       valid && event->id[0] ? event->id : "-");
        (void)ui_measurements_label_set_if_changed(s_adc_rows[row+1], text);
        (void)ui_measurements_text_color_set_if_changed(s_adc_rows[row+1],
            ui_node_link_status_color(ui_context()->measurement_link_status[i]));
        if (!valid || !event->step) {
            text[0] = 0;
        } else if (!event->input) {
            ui_utf8_format(text, sizeof(text), "#%u  %s", (unsigned)event->step,
                event->result == PB2_CABLE_WAIT ? "..." : "?");
        } else {
            const char *plot = "-";
            static const char *const plots[] = {"G1", "G2", "G3", "G4"};
            for (unsigned j = 0; j < SEISMIC_CHANNEL_COUNT; ++j)
                if (preview->channels[j].input == event->input) plot = plots[j];
            ui_utf8_format(text, sizeof(text), "#%u %s V%u/%s %u>%u", (unsigned)event->step,
                ui_tr(event->result == PB2_CABLE_DROP ? UI_I18N_KEY_MEASUREMENT_ATTENUATED :
                      UI_I18N_KEY_MEASUREMENT_QUIET), (unsigned)event->input, plot,
                (unsigned)event->before, (unsigned)event->after);
        }
        (void)ui_measurements_label_set_if_changed(s_adc_rows[row+2], text);
    }
    if (valid) {
        ui_utf8_format(text, sizeof(text), "%s  #%" PRIu64 "  pp",
                       ui_tr(UI_I18N_KEY_MEASUREMENT_ADC_CODES), d.last);
    } else {
        ui_utf8_format(text, sizeof(text), "AD7606 V1-V8  -");
    }
    (void)ui_measurements_label_set_if_changed(s_adc_rows[ROUTE_ROWS], text);
    for (unsigned i = 0; i < 8; ++i) {
        if (valid) {
            ui_utf8_format(text, sizeof(text), "V%u  %d..%d  pp%u", i + 1U,
                           (int)d.low[i], (int)d.high[i], (unsigned)(d.high[i] - d.low[i]));
        } else {
            text[0] = 0;
        }
        (void)ui_measurements_label_set_if_changed(s_adc_rows[ROUTE_ROWS+1+i], text);
    }
}
#endif

void ui_render_measurements_locked(void)
{
    ui_context_t *context = ui_context();
    context->measurement_exit_after_stop = false;
    context->measurement_screen = NULL;
    context->measurement_graphs = NULL;
    lv_obj_t *screen = ui_create_screen_base_locked(
        ui_tr(UI_I18N_KEY_MEASUREMENT_TITLE),
        ui_tr(UI_I18N_KEY_MEASUREMENT_FOOTER)
    );

    if (screen == NULL) {
        return;
    }
    context->measurement_screen = screen;

    /* Keep all diagnostics readable; the fixed status and footer remain visible. */
    lv_obj_t *content = lv_obj_create(screen);
    if (content == NULL) return;
    context->measurement_content = content;
    lv_obj_set_pos(content, 0, 34);
    lv_obj_set_size(content, 320, 160);
    lv_obj_set_style_bg_opa(content, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(content, 0, 0);
    lv_obj_set_style_pad_all(content, 0, 0);
    lv_obj_set_scroll_dir(content, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(content, LV_SCROLLBAR_MODE_AUTO);
    lv_obj_set_scrollable(content, true);

    lv_obj_t *summary_card = ui_create_card_locked(
        content,
        10,
        2,
        300,
        64
    );

    if (summary_card == NULL) {
        return;
    }

    context->measurement_summary = ui_create_label_locked(
        summary_card,
        8,
        1,
        222,
        ui_tr(UI_I18N_KEY_MEASUREMENT_SUMMARY_LIVE),
        UI_COLOR_TEXT
    );

    context->measurement_link_legend = ui_create_label_locked(
        summary_card,
        234,
        1,
        UI_MEASUREMENT_LEGEND_LABEL_WIDTH,
        ui_tr(UI_I18N_KEY_MEASUREMENT_LINK_LEGEND),
        UI_COLOR_MUTED
    );

    context->measurement_transport = ui_create_label_locked(
        summary_card,
        8,
        22,
        284,
        ui_tr(UI_I18N_KEY_MEASUREMENT_SUMMARY_OBJECT),
        UI_COLOR_MUTED
    );

    context->measurement_calibration = ui_create_label_locked(
        summary_card, 8, 42, 284, ui_tr(UI_I18N_KEY_MEASUREMENT_GEO_MISSING), UI_COLOR_WARNING);
    ui_measurements_create_charts_locked(content, 70);

    static const int node_row_y[UI_MEASUREMENTS_NODE_COUNT] = {
        160, 180, 200, 220, 240,
    };
    for (size_t row = 0U; row < UI_MEASUREMENTS_NODE_COUNT; ++row) {
        context->measurement_node_labels[row] = ui_create_label_locked(
            content,
            10,
            node_row_y[row],
            300,
            ui_tr(UI_I18N_KEY_SHARED_EMPTY),
            UI_COLOR_TEXT);
    }

#if CONFIG_PB2_REMOTE_STORAGE && CONFIG_PB2_ADC_OWNER_BEAGLE
    if (context->measurement_listen_only) {
        for (unsigned row = 0; row < ADC_ROWS; ++row) {
            s_adc_rows[row] = ui_create_label_locked(content, 10, 264 + 20 * (int)row, 300, "",
                row == ROUTE_ROWS ? UI_COLOR_ACCENT :
                row < ROUTE_ROWS && row % 3 == 2 ? UI_COLOR_WARNING : UI_COLOR_TEXT);
        }
        (void)ui_measurements_label_set_if_changed(context->measurement_link_legend, "nRF");
    }
#endif
    context->measurement_health = ui_create_label_locked(
        screen,
        12,
        195,
        296,
#if UI_MEASUREMENTS_GRAPHS_ENABLED
        ui_tr(UI_I18N_KEY_MEASUREMENT_HEALTH_START),
#else
        ui_tr(UI_I18N_KEY_MEASUREMENT_GRAPHS_OFF),
#endif
        UI_COLOR_ACCENT
    );

    ui_measurements_refresh_locked();
}


#if CONFIG_PB2_REMOTE_STORAGE && CONFIG_PB2_ADC_OWNER_BEAGLE
static void refresh_calibration_label(lv_obj_t *label)
{
    geo_cal_result_t result = {0};
    geo_cal_snapshot(&result);
    const bool calibrated = result.state == GEO_CAL_CALIBRATED;
    if (result.state == GEO_CAL_RUNNING) {
        char text[80], progress[12];
        (void)snprintf(progress, sizeof(progress), "%u", result.progress);
        ui_utf8_format(text, sizeof(text), ui_tr(UI_I18N_KEY_MEASUREMENT_GEO_RUNNING), progress);
        (void)ui_measurements_label_set_if_changed(label, text);
    } else {
        const ui_i18n_key_t key =
            result.state == GEO_CAL_FAILED ? UI_I18N_KEY_TFT_WORKFLOW_GEO_FAILED :
            result.state == GEO_CAL_UNAVAILABLE ? UI_I18N_KEY_TFT_WORKFLOW_GEO_UNAVAILABLE :
            !calibrated ? UI_I18N_KEY_MEASUREMENT_GEO_MISSING :
            result.timing.status == GEO_TIMING_OK ? UI_I18N_KEY_MEASUREMENT_GEO_DONE :
            result.timing.status == GEO_TIMING_SKEW ? UI_I18N_KEY_MEASUREMENT_GEO_SKEW :
            UI_I18N_KEY_MEASUREMENT_GEO_UNKNOWN;
        (void)ui_measurements_label_set_if_changed(label, ui_tr(key));
    }
    const uint32_t color =
        result.state == GEO_CAL_FAILED ? UI_COLOR_ERROR :
        result.state == GEO_CAL_UNAVAILABLE ? UI_COLOR_MUTED :
        (calibrated && result.timing.status == GEO_TIMING_OK) ? UI_COLOR_GOOD :
        UI_COLOR_WARNING;
    (void)ui_measurements_text_color_set_if_changed(label, color);
}
#endif

void ui_measurements_refresh_locked(void)
{
    ui_context_t *context = ui_context();

    if (
        context->measurement_summary == NULL ||
        context->measurement_transport == NULL ||
        context->measurement_health == NULL
    ) {
        return;
    }

    seismic_acquisition_snapshot_t acquisition;
    const esp_err_t acquisition_err =
        seismic_acquisition_get_snapshot(&acquisition);

    measurement_service_snapshot_t measurement;
    const esp_err_t measurement_err =
        measurement_service_get_snapshot(&measurement);

    ui_measurements_refresh_charts_locked(
        acquisition_err == ESP_OK ? &acquisition : NULL
    );
    ui_measurements_refresh_nodes_locked();
    ui_measurements_refresh_link_status_locked(
        measurement_err == ESP_OK &&
        measurement.state == MEASUREMENT_SERVICE_RECORDING);

#if CONFIG_PB2_REMOTE_STORAGE && CONFIG_PB2_ADC_OWNER_BEAGLE
    refresh_calibration_label(context->measurement_calibration);
    pb2_preview_status_t p = {0};
    if (context->measurement_listen_only) {
        pb2_preview_get_status(&p);
        ui_refresh_adc_rows(&p);
    }
#endif
    char text[128];

    if (measurement_err != ESP_OK) {
        (void)ui_measurements_label_set_if_changed(
            context->measurement_summary,
            ui_tr(UI_I18N_KEY_SHARED_MEASURE_SERVICE_UNAVAILABLE)
        );
        (void)ui_measurements_text_color_set_if_changed(
            context->measurement_summary,
            UI_COLOR_ERROR
        );
        return;
    }

    /*
     * BACK may be requested while START/STOP is still in progress. Remember
     * that intent instead of discarding LEFT. Once START reaches RECORDING we
     * queue STOP; once STOP reaches REVIEW we keep the completed session and
     * return home. If START failed, leave the measurement screen as well.
     */
    if (context->measurement_exit_after_stop && !measurement.busy) {
        if (measurement.state == MEASUREMENT_SERVICE_RECORDING) {
            const esp_err_t stop_err = measurement_service_stop_async();
            if (stop_err == ESP_OK) {
                ui_set_notice_locked(ui_tr(UI_I18N_KEY_MEASUREMENT_STOPPING_LEAVING));
                return;
            }

            context->measurement_exit_after_stop = false;
            ui_set_notice_locked(ui_tr(UI_I18N_KEY_MEASUREMENT_STOP_FAILED));
        }
        else if (measurement.state == MEASUREMENT_SERVICE_REVIEW) {
            const esp_err_t keep_err = measurement_service_keep_async();
            if (keep_err == ESP_OK) {
                context->measurement_exit_after_stop = false;
                ui_screen_open_locked(UI_SCREEN_HOME);
                return;
            }

            context->measurement_exit_after_stop = false;
            ui_set_notice_locked(ui_tr(UI_I18N_KEY_MEASUREMENT_LEAVE_FAILED));
        }
        else if (
            measurement.state == MEASUREMENT_SERVICE_LIVE ||
            measurement.state == MEASUREMENT_SERVICE_ERROR
        ) {
            context->measurement_exit_after_stop = false;
            ui_screen_open_locked(UI_SCREEN_HOME);
            return;
        }
    }

    unsigned long sample_rate_hz = acquisition_err == ESP_OK
        ? (unsigned long)acquisition.sample_rate_hz : 0UL;
#if CONFIG_PB2_REMOTE_STORAGE && CONFIG_PB2_ADC_OWNER_BEAGLE
    if (context->measurement_listen_only && measurement.state != MEASUREMENT_SERVICE_RECORDING &&
        p.state == PB2_PREVIEW_LIVE) sample_rate_hz = (unsigned long)p.rate_hz;
#endif

    if (measurement.state == MEASUREMENT_SERVICE_RECORDING) {
        ui_utf8_format(
            text,
            sizeof(text),
            ui_tr(UI_I18N_KEY_MEASUREMENT_RECORDING),
            measurement.session_id[0] != '\0'
                ? measurement.session_id
                : ui_tr(UI_I18N_KEY_SHARED_EMPTY),
            (unsigned long)(measurement.recording_ms / 1000U),
            sample_rate_hz
        );
    }
    else if (measurement.state == MEASUREMENT_SERVICE_REVIEW) {
        ui_utf8_format(
            text,
            sizeof(text),
            ui_tr(UI_I18N_KEY_MEASUREMENT_STOPPED),
            measurement.session_id[0] != '\0'
                ? measurement.session_id
                : ui_tr(UI_I18N_KEY_SHARED_EMPTY),
            (unsigned long)(measurement.recording_ms / 1000U)
        );
    }
    else {
        ui_utf8_format(
            text,
            sizeof(text),
            ui_tr(UI_I18N_KEY_MEASUREMENT_IDLE_SUMMARY),
            ui_measurements_state_name(measurement.state),
            sample_rate_hz
        );
    }

    (void)ui_measurements_label_set_if_changed(context->measurement_summary, text);

    uint32_t summary_color = UI_COLOR_TEXT;
    if (measurement.state == MEASUREMENT_SERVICE_RECORDING) {
        summary_color = UI_COLOR_ERROR;
    }
    else if (
        measurement.state == MEASUREMENT_SERVICE_STARTING ||
        measurement.state == MEASUREMENT_SERVICE_STOPPING ||
        measurement.state == MEASUREMENT_SERVICE_DELETING
    ) {
        summary_color = UI_COLOR_WARNING;
    }
    else if (measurement.state == MEASUREMENT_SERVICE_ERROR) {
        summary_color = UI_COLOR_ERROR;
    }

    (void)ui_measurements_text_color_set_if_changed(
        context->measurement_summary,
        summary_color
    );

    const bool idle_object_context =
        measurement.state == MEASUREMENT_SERVICE_LIVE ||
        (measurement.state == MEASUREMENT_SERVICE_ERROR &&
         measurement.object_id[0] == '\0');
    const bool displayed_object_present =
        idle_object_context
            ? measurement.active_object_present
            : measurement.object_id[0] != '\0';

    if (displayed_object_present) {
        ui_utf8_format(
            text,
            sizeof(text),
            ui_tr(UI_I18N_KEY_MEASUREMENT_OBJECT_FORMAT),
            measurement.object_name[0] != '\0'
                ? measurement.object_name
                : ui_tr(UI_I18N_KEY_SHARED_EMPTY),
            measurement.object_id
        );
    }
    else if (measurement.state == MEASUREMENT_SERVICE_STARTING) {
        ui_utf8_format(text, sizeof(text), "%s", ui_tr(UI_I18N_KEY_MEASUREMENT_OBJECT_RESOLVING));
    }
    else {
        ui_utf8_format(text, sizeof(text), "%s", ui_tr(UI_I18N_KEY_MEASUREMENT_OBJECT_NONE));
    }

    (void)ui_measurements_label_set_if_changed(context->measurement_transport, text);
    (void)ui_measurements_text_color_set_if_changed(
        context->measurement_transport,
        displayed_object_present
            ? UI_COLOR_MUTED
            : idle_object_context
                ? UI_COLOR_ERROR
                : UI_COLOR_WARNING
    );

    uint32_t action_color = UI_COLOR_ACCENT;

    switch (measurement.state) {
        case MEASUREMENT_SERVICE_LIVE:
            ui_utf8_format(
                text,
                sizeof(text),
                "%s",
                measurement.active_object_present
                    ? ui_tr(UI_I18N_KEY_MEASUREMENT_HEALTH_START)
                    : ui_tr(UI_I18N_KEY_MEASUREMENT_SELECT_OBJECT)
            );
            action_color =
                measurement.active_object_present
                    ? UI_COLOR_ACCENT
                    : UI_COLOR_ERROR;
            break;

        case MEASUREMENT_SERVICE_RECORDING:
            ui_utf8_format(
                text,
                sizeof(text),
                ui_tr(UI_I18N_KEY_MEASUREMENT_RECORDING_STATUS),
                (unsigned long long)measurement.samples_written,
                (unsigned long long)measurement.dropped_frames
            );
            action_color = UI_COLOR_ERROR;
            break;

        case MEASUREMENT_SERVICE_REVIEW: {
            static const ui_i18n_key_t action_keys[3] = {
                UI_I18N_KEY_MEASUREMENT_ACTION_SAVE,
                UI_I18N_KEY_MEASUREMENT_ACTION_DELETE,
                UI_I18N_KEY_MEASUREMENT_ACTION_PREVIEW,
            };
            ui_utf8_format(
                text,
                sizeof(text),
                ui_tr(UI_I18N_KEY_MEASUREMENT_REVIEW_COUNTS),
                ui_tr(action_keys[context->measurement_action % 3U]),
                (unsigned long long)measurement.samples_written,
                (unsigned long long)measurement.dropped_frames
            );
            action_color =
                context->measurement_action == 0U
                    ? UI_COLOR_GOOD
                    : context->measurement_action == 1U
                        ? UI_COLOR_WARNING
                        : UI_COLOR_ACCENT;
            break;
        }

        case MEASUREMENT_SERVICE_ERROR:
            if (measurement.last_error == SEISMIC_RECORDER_ERR_LAYOUT_BEYOND_CABLE) {
                ui_utf8_format(text, sizeof(text), "%s", ui_tr(UI_I18N_KEY_MEASUREMENT_ERROR_LAYOUT_CABLE));
            } else {
                ui_utf8_format(
                    text,
                    sizeof(text),
                    ui_tr(UI_I18N_KEY_MEASUREMENT_ERROR_RETRY),
                    esp_err_to_name(measurement.last_error)
                );
            }
            action_color = UI_COLOR_ERROR;
            break;

        case MEASUREMENT_SERVICE_STARTING:
        case MEASUREMENT_SERVICE_STOPPING:
        case MEASUREMENT_SERVICE_DELETING:
        default:
            ui_utf8_format(
                text,
                sizeof(text),
                "%s",
                context->measurement_exit_after_stop
                    ? ui_tr(UI_I18N_KEY_MEASUREMENT_WAIT_LEAVING)
                    : ui_tr(UI_I18N_KEY_MEASUREMENT_WAIT)
            );
            action_color = UI_COLOR_WARNING;
            break;
    }

    if (
        acquisition_err == ESP_OK &&
        ui_measurements_transport_fault(&acquisition)
    ) {
        ui_utf8_format(
            text,
            sizeof(text),
            ui_tr(UI_I18N_KEY_MEASUREMENT_TRANSPORT_FAULT),
            acquisition.serial_pattern != NULL
                ? acquisition.serial_pattern
                : ui_tr(UI_I18N_KEY_MEASUREMENT_UNKNOWN)
        );
        action_color = UI_COLOR_ERROR;
    }
    else if (
        acquisition_err == ESP_OK &&
        ui_measurements_digital_interference(&acquisition)
    ) {
        ui_utf8_format(
            text,
            sizeof(text),
            ui_tr(UI_I18N_KEY_MEASUREMENT_DIGITAL_FAULT),
            acquisition.serial_pattern != NULL
                ? acquisition.serial_pattern
                : ui_tr(UI_I18N_KEY_MEASUREMENT_UNKNOWN)
        );
        action_color = UI_COLOR_WARNING;
    }
    else if (
        acquisition_err == ESP_OK &&
        acquisition.serial_suspicious
    ) {
        ui_utf8_format(
            text,
            sizeof(text),
            ui_tr(UI_I18N_KEY_MEASUREMENT_SERIAL_FAULT),
            acquisition.serial_pattern != NULL
                ? acquisition.serial_pattern
                : ui_tr(UI_I18N_KEY_MEASUREMENT_UNKNOWN)
        );
        action_color = UI_COLOR_ERROR;
    }

#if CONFIG_PB2_REMOTE_STORAGE && CONFIG_PB2_ADC_OWNER_BEAGLE
    if (context->measurement_listen_only) {
        if (p.state == PB2_PREVIEW_LIVE) {
            ui_utf8_format(text, sizeof(text), "PB2 %uHz 1s n=%u uV GAP=%u", (unsigned)p.rate_hz,
                           (unsigned)p.samples, (unsigned)p.gaps);
            action_color = UI_COLOR_GOOD;
        } else if (p.invalid_map) {
            ui_utf8_format(text, sizeof(text), "PB2 V1-V8 MAP ?");
            action_color = UI_COLOR_ERROR;
        } else {
            ui_utf8_format(text, sizeof(text), "%s", ui_tr(p.state == PB2_PREVIEW_STALE ?
                UI_I18N_KEY_MEASUREMENT_PREVIEW_STALE : p.state == PB2_PREVIEW_OFFLINE ?
                UI_I18N_KEY_MEASUREMENT_LINK_NOT_CONNECTED : UI_I18N_KEY_MEASUREMENT_PREVIEW_WAIT));
            action_color = UI_COLOR_WARNING;
        }
    }
#endif
#if !UI_MEASUREMENTS_GRAPHS_ENABLED
    char graph_mode_text[128];
    ui_utf8_format(graph_mode_text, sizeof(graph_mode_text), ui_tr(UI_I18N_KEY_MEASUREMENT_GRAPHS_STATUS), text);
    ui_utf8_format(text, sizeof(text), "%s", graph_mode_text);
#endif

    (void)ui_measurements_label_set_if_changed(context->measurement_health, text);
    (void)ui_measurements_text_color_set_if_changed(
        context->measurement_health,
        action_color
    );
}


void ui_handle_measurements_key_locked(
    keypad_key_t key
)
{
    ui_context_t *context = ui_context();

    /* A recording may have been started from another client while listening. */
    if (context->measurement_listen_only &&
        (key == KEYPAD_KEY_LEFT || key == KEYPAD_KEY_OK || key == KEYPAD_KEY_RIGHT)) {
        ui_screen_open_locked(UI_SCREEN_WORKFLOW);
        return;
    }
    if (context->measurement_content != NULL &&
        (key == KEYPAD_KEY_UP || key == KEYPAD_KEY_DOWN)) {
        /* Four presses still reveal all five position rows after the extra calibration line. */
        lv_obj_scroll_by_bounded(context->measurement_content, 0,
            key == KEYPAD_KEY_DOWN ? -25 : 25, LV_ANIM_OFF);
    }

    measurement_service_snapshot_t snapshot;
    if (measurement_service_get_snapshot(&snapshot) != ESP_OK) {
        ui_set_notice_locked(ui_tr(UI_I18N_KEY_SHARED_MEASURE_SERVICE_UNAVAILABLE));
        return;
    }

    /*
     * LEFT must never be swallowed by an asynchronous START/STOP/DELETE.
     * During a transition we remember the user's request and complete a safe
     * stop/keep sequence from the periodic refresh once the worker is free.
     */
    if (key == KEYPAD_KEY_LEFT) {
        if (
            snapshot.state == MEASUREMENT_SERVICE_STARTING ||
            snapshot.state == MEASUREMENT_SERVICE_STOPPING ||
            snapshot.state == MEASUREMENT_SERVICE_DELETING ||
            snapshot.busy
        ) {
            context->measurement_exit_after_stop = true;
            ui_set_notice_locked(ui_tr(UI_I18N_KEY_MEASUREMENT_LEAVING_AFTER_OPERATION));
            return;
        }

        if (snapshot.state == MEASUREMENT_SERVICE_RECORDING) {
            context->measurement_exit_after_stop = true;

            const esp_err_t err = measurement_service_stop_async();
            if (err != ESP_OK) {
                context->measurement_exit_after_stop = false;
            }

            ui_set_notice_locked(
                err == ESP_OK
                    ? ui_tr(UI_I18N_KEY_MEASUREMENT_STOPPING_LEAVING)
                    : ui_tr(UI_I18N_KEY_MEASUREMENT_STOP_FAILED)
            );
            if (err == ESP_OK) {
                ui_measurements_refresh_locked();
            }
            return;
        }

        context->measurement_exit_after_stop = false;

        if (snapshot.state == MEASUREMENT_SERVICE_REVIEW) {
            const esp_err_t err = measurement_service_keep_async();
            if (err != ESP_OK) {
                ui_set_notice_locked(ui_tr(UI_I18N_KEY_MEASUREMENT_KEEP_FAILED));
                return;
            }
        }

        ui_screen_open_locked(
            ui_measurements_exit_destination(context->measurement_listen_only) == UI_MEASUREMENTS_EXIT_WORKFLOW
                ? UI_SCREEN_WORKFLOW
                : UI_SCREEN_HOME);
        return;
    }

    const bool transitional =
        snapshot.busy ||
        snapshot.state == MEASUREMENT_SERVICE_STARTING ||
        snapshot.state == MEASUREMENT_SERVICE_STOPPING ||
        snapshot.state == MEASUREMENT_SERVICE_DELETING;

    if (transitional) {
        ui_set_notice_locked(ui_tr(UI_I18N_KEY_SHARED_MEASURE_OPERATION_BUSY));
        return;
    }

    if (
        snapshot.state == MEASUREMENT_SERVICE_REVIEW &&
        (key == KEYPAD_KEY_UP || key == KEYPAD_KEY_DOWN)
    ) {
        context->measurement_action = (context->measurement_action + 1U) % 3U;
        ui_measurements_refresh_locked();
        return;
    }

    if (key != KEYPAD_KEY_OK && key != KEYPAD_KEY_RIGHT) {
        return;
    }

    esp_err_t err = ESP_ERR_INVALID_STATE;

    switch (snapshot.state) {
        case MEASUREMENT_SERVICE_LIVE:
        case MEASUREMENT_SERVICE_ERROR:
            if (!snapshot.active_object_present) {
                ui_set_notice_locked(ui_tr(UI_I18N_KEY_MEASUREMENT_SELECT_OBJECT));
                ui_measurements_refresh_locked();
                return;
            }

            err = measurement_service_start_async();
            ui_set_notice_locked(
                err == ESP_OK
                    ? ui_tr(UI_I18N_KEY_MEASUREMENT_STARTING_RECORDING)
                    : ui_tr(UI_I18N_KEY_MEASUREMENT_START_FAILED)
            );
            break;

        case MEASUREMENT_SERVICE_RECORDING:
            err = measurement_service_stop_async();
            ui_set_notice_locked(
                err == ESP_OK
                    ? ui_tr(UI_I18N_KEY_MEASUREMENT_STOPPING_RECORDING)
                    : ui_tr(UI_I18N_KEY_MEASUREMENT_STOP_FAILED)
            );
            break;

        case MEASUREMENT_SERVICE_REVIEW:
            if (context->measurement_action == 0U) {
                err = measurement_service_keep_async();
                ui_set_notice_locked(
                    err == ESP_OK
                        ? ui_tr(UI_I18N_KEY_MEASUREMENT_SESSION_SAVED)
                        : ui_tr(UI_I18N_KEY_MEASUREMENT_SAVE_FAILED)
                );
            }
            else if (context->measurement_action == 1U) {
                err = measurement_service_delete_async();
                ui_set_notice_locked(
                    err == ESP_OK
                        ? ui_tr(UI_I18N_KEY_MEASUREMENT_DELETING_SESSION)
                        : ui_tr(UI_I18N_KEY_MEASUREMENT_DELETE_FAILED)
                );
            }
            else if (snapshot.object_id[0] != '\0' && snapshot.session_id[0] != '\0') {
                ui_scan_preview_open_locked(snapshot.object_id, snapshot.session_id);
                return;
            }
            else {
                ui_set_notice_locked(ui_tr(UI_I18N_KEY_MEASUREMENT_NO_SESSION_PREVIEW));
            }
            break;

        case MEASUREMENT_SERVICE_STARTING:
        case MEASUREMENT_SERVICE_STOPPING:
        case MEASUREMENT_SERVICE_DELETING:
        default:
            return;
    }

    if (err == ESP_OK) {
        ui_measurements_refresh_locked();
    }
}

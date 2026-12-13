#include "ui.h"

#include <string.h>

#include "app_events.h"
#include "spi_bus.h"
#include "object_service.h"
#include "storage_service.h"
#include "seismic_acquisition.h"
#include "ui_frame_scheduler.h"
#include "ui_internal.h"
#include "ui_i18n_nvs.h"
#include "ui_perf_policy.h"

#include "esp_log.h"
#include "esp_lvgl_port.h"
#include "esp_timer.h"


static const char *TAG = "UI";

static ui_context_t s_context;
static ui_frame_scheduler_t s_frame_scheduler;
static uint64_t s_refresh_generation;
static int64_t s_perf_started_us;
static uint64_t s_render_max_us;
static ui_perf_pacer_t s_pacer;
static bool s_measurement_load_active;
static ui_perf_policy_state_t s_perf_log_state;


ui_context_t *ui_context(void)
{
    return &s_context;
}


/* LVGL walks the whole object tree of the screen for every flush chunk, so the count is part of the chunk cost. */
static uint32_t ui_scene_object_count(lv_obj_t *object)
{
    if (object == NULL) return 0U;
    uint32_t count = 1U;
    const uint32_t children = lv_obj_get_child_count(object);
    for (uint32_t i = 0U; i < children; ++i) count += ui_scene_object_count(lv_obj_get_child(object, (int32_t)i));
    return count;
}


static void ui_refresh_timer_callback(lv_timer_t *timer)
{
    (void)timer;

    if (
        !atomic_load_explicit(
            &s_context.runtime_ready,
            memory_order_acquire
        )
    ) {
        return;
    }

    /*
     * The screen is paced (ui_perf_policy.h): at most 4 frames a second, 1 while a client uses the web API, and no
     * frame starts while an SD operation is queued. Skipping a tick here costs nothing: nothing is invalidated, so
     * LVGL flushes nothing, the display lock is released at once and the waiting SD operation proceeds.
     */
    const uint64_t now_us = (uint64_t)esp_timer_get_time();
    if (ui_perf_pacer_begin(&s_pacer, now_us, app_spi_bus_sd_operation_pending()) != UI_PERF_PACER_RUN) return;

    /* APP_LOOP only queues events; UI mutation stays on LVGL's own task. */
    const bool input_handled = ui_event_dispatcher_dispatch_pending_locked();

    seismic_acquisition_snapshot_t acquisition;
    const esp_err_t acquisition_error = seismic_acquisition_get_snapshot(&acquisition);
    const bool acquisition_running =
        acquisition_error == ESP_OK && acquisition.running;
    /* The workflow's RECORDING step draws the same charts: it gets the same throttled profile. */
    const bool measurements_screen_active = ui_perf_policy_live_charts_screen(
        s_context.screen == UI_SCREEN_MEASUREMENTS,
        s_context.screen == UI_SCREEN_WORKFLOW,
        ui_workflow_recording_charts_active_locked()
    );
    const bool measurement_load_active = ui_perf_policy_measurements_load_active(
        measurements_screen_active,
        acquisition_running
    );
    const bool measurement_load_started =
        measurement_load_active && !s_measurement_load_active;
    s_measurement_load_active = measurement_load_active;
    if (measurement_load_started) ui_perf_pacer_periodic_now(&s_pacer, now_us);

    uint32_t last_request_ms = 0U;
    const bool remote_client = ui_perf_policy_remote_client_active(
        app_events_remote_activity_last(&last_request_ms),
        last_request_ms,
        (uint32_t)(now_us / 1000U)
    );

    const uint64_t generation = acquisition_error == ESP_OK
        ? acquisition.samples
        : ++s_refresh_generation;
    ui_frame_scheduler_submit(&s_frame_scheduler, generation);
    const uint32_t target_fps = ui_perf_policy_target_fps(remote_client);
    /* New data waits for its own, slower interval; a handled key press is drawn at once (this tick). */
    const bool periodic_due = ui_perf_pacer_periodic_due(&s_pacer, now_us);
    if (!input_handled && !periodic_due) return;
    if (!ui_frame_scheduler_take(&s_frame_scheduler, now_us, NULL)) return;

    const int64_t started_us = esp_timer_get_time();
    ui_refresh_dynamic_locked();
    const uint64_t render_us = (uint64_t)(esp_timer_get_time() - started_us);
    ui_perf_policy_record_update(render_us);
    if (render_us > s_render_max_us) s_render_max_us = render_us;
    ui_perf_pacer_frame_done(&s_pacer, now_us, periodic_due, remote_client, measurement_load_active, ui_perf_policy_last_render_us());

    if ((int64_t)now_us - s_perf_started_us >= 10000000LL) {
        const uint64_t frames = s_frame_scheduler.frames_rendered;
        const uint64_t elapsed_us = now_us - (uint64_t)s_perf_started_us;
        const ui_perf_stage_metrics_t stage_snapshot = ui_perf_policy_stage_snapshot();
        const uint64_t max_render_us = stage_snapshot.render_max_us > s_render_max_us
            ? stage_snapshot.render_max_us
            : s_render_max_us;
        if (ui_perf_policy_should_log(
                &s_perf_log_state,
                (uint32_t)(now_us / 1000U),
                frames,
                elapsed_us,
                target_fps,
                max_render_us
            )) {
            const ui_perf_stage_metrics_t stages = ui_perf_policy_stage_take();
            const uint64_t reported_max_render_us = stages.render_max_us > s_render_max_us
                ? stages.render_max_us
                : s_render_max_us;
            const bool warning = ui_perf_policy_render_warning(reported_max_render_us);
            const unsigned long long avg_render_us = (unsigned long long)(
                stages.render_samples > 0U
                    ? stages.render_total_us / stages.render_samples
                    : 0U);
            const unsigned long long avg_update_us = (unsigned long long)(
                stages.update_samples > 0U
                    ? stages.update_total_us / stages.update_samples
                    : 0U);
            const unsigned long long avg_flush_submit_us = (unsigned long long)(
                stages.flush_chunks > 0U
                    ? stages.flush_submit_total_us / stages.flush_chunks
                    : 0U);
            const unsigned long long avg_flush_wait_us = (unsigned long long)(
                stages.flush_waits > 0U
                    ? stages.flush_wait_total_us / stages.flush_waits
                    : 0U);
            const unsigned long long avg_data_prep_us = (unsigned long long)(
                stages.data_prep_samples > 0U
                    ? stages.data_prep_total_us / stages.data_prep_samples
                    : 0U);
#define UI_LOG_PERF(level, ...) level(TAG, __VA_ARGS__)
            if (warning) {
                UI_LOG_PERF(
                    ESP_LOGW,
                    "UI_PERF: target_fps=%u actual_fps=%.1f frames_rendered=%llu frames_coalesced=%llu max_render_us=%llu avg_render_us=%llu max_update_us=%llu avg_update_us=%llu max_flush_submit_us=%llu avg_flush_submit_us=%llu max_flush_wait_us=%llu avg_flush_wait_us=%llu flush_chunks=%u flush_yields=%u flush_submit_over_5ms=%u max_data_prep_us=%llu avg_data_prep_us=%llu starvation_windows=%u",
                    (unsigned)target_fps,
                    elapsed_us > 0U ? (double)frames * 1000000.0 / (double)elapsed_us : 0.0,
                    (unsigned long long)frames,
                    (unsigned long long)s_frame_scheduler.frames_coalesced,
                    (unsigned long long)reported_max_render_us,
                    avg_render_us,
                    (unsigned long long)stages.update_max_us,
                    avg_update_us,
                    (unsigned long long)stages.flush_submit_max_us,
                    avg_flush_submit_us,
                    (unsigned long long)stages.flush_wait_max_us,
                    avg_flush_wait_us,
                    (unsigned)stages.flush_chunks,
                    (unsigned)stages.flush_yields,
                    (unsigned)stages.flush_submit_over_budget_chunks,
                    (unsigned long long)stages.data_prep_max_us,
                    avg_data_prep_us,
                    (unsigned)s_perf_log_state.starvation_windows
                );
            }
            else {
                UI_LOG_PERF(
                    ESP_LOGI,
                    "UI_PERF: target_fps=%u actual_fps=%.1f frames_rendered=%llu frames_coalesced=%llu max_render_us=%llu avg_render_us=%llu max_update_us=%llu avg_update_us=%llu max_flush_submit_us=%llu avg_flush_submit_us=%llu max_flush_wait_us=%llu avg_flush_wait_us=%llu flush_chunks=%u flush_yields=%u flush_submit_over_5ms=%u max_data_prep_us=%llu avg_data_prep_us=%llu starvation_windows=%u",
                    (unsigned)target_fps,
                    elapsed_us > 0U ? (double)frames * 1000000.0 / (double)elapsed_us : 0.0,
                    (unsigned long long)frames,
                    (unsigned long long)s_frame_scheduler.frames_coalesced,
                    (unsigned long long)reported_max_render_us,
                    avg_render_us,
                    (unsigned long long)stages.update_max_us,
                    avg_update_us,
                    (unsigned long long)stages.flush_submit_max_us,
                    avg_flush_submit_us,
                    (unsigned long long)stages.flush_wait_max_us,
                    avg_flush_wait_us,
                    (unsigned)stages.flush_chunks,
                    (unsigned)stages.flush_yields,
                    (unsigned)stages.flush_submit_over_budget_chunks,
                    (unsigned long long)stages.data_prep_max_us,
                    avg_data_prep_us,
                    (unsigned)s_perf_log_state.starvation_windows
                );
            }
#undef UI_LOG_PERF
            const ui_perf_profile_t profile = ui_perf_policy_profile(&stages);
            ESP_LOGI(
                TAG,
                "UI_PROFILE: frames=%llu chunks_per_frame_x10=%u chunks_per_frame_max=%u chunk_draw_avg_us=%llu chunk_draw_max_us=%llu pixels_per_chunk=%u draw_ns_per_pixel=%u scene_objects=%u",
                (unsigned long long)stages.render_samples,
                (unsigned)profile.chunks_per_frame_x10,
                (unsigned)profile.chunks_per_frame_max,
                (unsigned long long)profile.chunk_draw_avg_us,
                (unsigned long long)profile.chunk_draw_max_us,
                (unsigned)profile.pixels_per_chunk,
                (unsigned)profile.draw_ns_per_pixel,
                (unsigned)ui_scene_object_count(lv_screen_active())
            );
            ui_lvgl_log_memory_speed_live(acquisition_running);
        }
        ui_frame_scheduler_init(&s_frame_scheduler, now_us + UI_FRAME_MIN_PERIOD_US);
        s_perf_started_us = (int64_t)now_us;
        s_render_max_us = 0U;
    }
}


static void ui_unregister_service_callbacks(void)
{
    (void)object_service_set_event_callback(NULL, NULL);
    (void)storage_service_set_event_callback(NULL, NULL);
}


static void ui_delete_refresh_timer(void)
{
    if (s_context.refresh_timer == NULL) {
        return;
    }

    if (!lvgl_port_lock(500)) {
        ESP_LOGW(TAG, "Unable to lock LVGL while deleting refresh timer");
        return;
    }

    if (s_context.refresh_timer != NULL) {
        lv_timer_delete(s_context.refresh_timer);
        s_context.refresh_timer = NULL;
    }

    lvgl_port_unlock();
}


static void ui_runtime_init_rollback(void)
{
    ui_event_dispatcher_stop();
    ui_unregister_service_callbacks();
    atomic_store_explicit(
        &s_context.runtime_ready,
        false,
        memory_order_release
    );
    ui_delete_refresh_timer();
}


esp_err_t ui_boot_init(void)
{
    if (s_context.port_ready) {
        return ESP_OK;
    }

    memset(&s_context, 0, sizeof(s_context));
    atomic_init(
        &s_context.runtime_ready,
        false
    );

    esp_err_t err = ui_lvgl_init();
    if (err != ESP_OK) {
        ESP_LOGE(
            TAG,
            "LVGL initialization failed: %s",
            esp_err_to_name(err)
        );
        return err;
    }

    if (!lvgl_port_lock(1000)) {
        ui_lvgl_deinit();
        return ESP_ERR_TIMEOUT;
    }

    ui_render_boot_locked("STARTING...");
    lvgl_port_unlock();

    ESP_LOGI(TAG, "LVGL boot UI ready");
    return ESP_OK;
}


void ui_boot_set_stage(const char *stage)
{
    if (!s_context.port_ready || stage == NULL) {
        return;
    }

    if (!lvgl_port_lock(250)) {
        ESP_LOGW(TAG, "Unable to lock LVGL for boot stage '%s'", stage);
        return;
    }

    ui_render_boot_locked(stage);
    lvgl_port_unlock();
}


void ui_boot_show_error(const char *message)
{
    if (!s_context.port_ready || message == NULL) {
        return;
    }

    if (!lvgl_port_lock(500)) {
        return;
    }

    ui_render_boot_error_locked(message);
    lvgl_port_unlock();
}


void ui_boot_show_storage_recovery(
    const char *reason,
    const char *technical_code,
    const char *warning,
    const char *primary_hint,
    const char *retry_hint,
    const char *cancel_hint
)
{
    if (!s_context.port_ready) {
        return;
    }

    if (!lvgl_port_lock(500)) {
        return;
    }

    ui_render_boot_recovery_locked(
        reason,
        technical_code,
        warning,
        primary_hint,
        retry_hint,
        cancel_hint
    );
    lvgl_port_unlock();
}


void ui_boot_show_format_progress(unsigned percent)
{
    if (!s_context.port_ready) {
        return;
    }

    if (!lvgl_port_lock(500)) {
        return;
    }

    ui_render_boot_format_progress_locked(percent);
    lvgl_port_unlock();
}


void ui_boot_show_recovery_result(
    bool success,
    bool formatted,
    const char *error_name
)
{
    if (!s_context.port_ready) {
        return;
    }

    if (!lvgl_port_lock(500)) {
        return;
    }

    ui_render_boot_recovery_result_locked(success, formatted, error_name);
    lvgl_port_unlock();
}


esp_err_t ui_init(void)
{
    if (!s_context.port_ready) {
        return ESP_ERR_INVALID_STATE;
    }

    if (
        atomic_load_explicit(
            &s_context.runtime_ready,
            memory_order_acquire
        )
    ) {
        return ESP_OK;
    }

    esp_err_t err = object_service_set_event_callback(
        ui_object_service_event,
        NULL
    );
    if (err != ESP_OK) {
        return err;
    }

    err = storage_service_set_event_callback(
        ui_storage_service_event,
        NULL
    );
    if (err != ESP_OK) {
        (void)object_service_set_event_callback(NULL, NULL);
        return err;
    }

    s_context.screen = UI_SCREEN_HOME;
    s_context.selected = 0;
    s_context.notice[0] = '\0';
    ui_i18n_set_locale(ui_i18n_nvs_load_locale());
    const uint64_t now_us = (uint64_t)esp_timer_get_time();
    ui_frame_scheduler_init(&s_frame_scheduler, now_us);
    s_refresh_generation = 0U;
    s_perf_started_us = (int64_t)now_us;
    s_render_max_us = 0U;
    ui_perf_pacer_init(&s_pacer, now_us);
    s_measurement_load_active = false;
    memset(&s_perf_log_state, 0, sizeof(s_perf_log_state));
    (void)ui_perf_policy_stage_take();

    if (!lvgl_port_lock(1000)) {
        ui_runtime_init_rollback();
        return ESP_ERR_TIMEOUT;
    }

    ui_render_current_locked();

    s_context.refresh_timer = lv_timer_create(
        ui_refresh_timer_callback,
        ui_perf_policy_update_interval_ms(false),
        NULL
    );

    lvgl_port_unlock();

    if (s_context.refresh_timer == NULL) {
        ui_runtime_init_rollback();
        return ESP_ERR_NO_MEM;
    }

    err = ui_event_dispatcher_start();
    if (err != ESP_OK) {
        ui_runtime_init_rollback();
        return err;
    }

    ui_storage_query_gate_open();

    /*
     * This release store is the interactive-runtime publication boundary.
     * Service callbacks, the LVGL timer and keypad ingress may only mutate UI
     * after all callbacks, timer state and APP_EVENT ingress are installed.
     */
    atomic_store_explicit(
        &s_context.runtime_ready,
        true,
        memory_order_release
    );

    ESP_LOGI(TAG, "Interactive LVGL UI ready");
    return ESP_OK;
}


void ui_prepare_shutdown(void)
{
    if (!s_context.port_ready || !atomic_load_explicit(&s_context.runtime_ready, memory_order_acquire)) {
        return;
    }

    ui_storage_query_gate_close_and_wait();

    /*
     * Stop new APP_EVENT ingress first. Then close service callback slots and
     * wait for callbacks that already snapped them. Only after those barriers
     * complete is it safe to publish runtime_ready=false and tear LVGL down.
     */
    ui_event_dispatcher_stop();
    ui_unregister_service_callbacks();

    atomic_store_explicit(
        &s_context.runtime_ready,
        false,
        memory_order_release
    );

    ui_delete_refresh_timer();
}


void ui_show_shutdown_progress(ui_shutdown_stage_t stage)
{
    static const struct {
        ui_i18n_key_t label;
        int progress;
    } stages[] = {
        [UI_SHUTDOWN_SAVING] = {UI_I18N_KEY_POWER_SHUTDOWN_SAVING, 10},
        [UI_SHUTDOWN_STOPPING_SERVICES] = {UI_I18N_KEY_POWER_SHUTDOWN_SERVICES, 35},
        [UI_SHUTDOWN_WAITING_FOR_PB2] = {UI_I18N_KEY_POWER_SHUTDOWN_PB2_WAIT, 75},
        [UI_SHUTDOWN_PB2_BLOCKED] = {UI_I18N_KEY_POWER_SHUTDOWN_PB2_BLOCKED, 75},
        [UI_SHUTDOWN_WRITES_BLOCKED] = {UI_I18N_KEY_POWER_SHUTDOWN_WRITES_BLOCKED, 35},
        [UI_SHUTDOWN_EMERGENCY_ARMED] = {UI_I18N_KEY_POWER_SHUTDOWN_EMERGENCY_ARMED, 75},
        [UI_SHUTDOWN_CONFIRMED] = {UI_I18N_KEY_POWER_SHUTDOWN_READY, 100},
    };
    if ((unsigned)stage >= sizeof(stages) / sizeof(stages[0]) || !s_context.port_ready || !lvgl_port_lock(500)) return;

    atomic_store_explicit(&s_context.runtime_ready, false, memory_order_release);
    lv_obj_t *screen = ui_create_screen_base_locked(ui_tr(UI_I18N_KEY_POWER_SHUTDOWN_TITLE), "");
    if (screen != NULL) {
        lv_obj_t *card = ui_create_card_locked(screen, 14, 54, 292, 162);
        if (card != NULL) {
            const bool blocked = stage == UI_SHUTDOWN_PB2_BLOCKED || stage == UI_SHUTDOWN_WRITES_BLOCKED ||
                                 stage == UI_SHUTDOWN_EMERGENCY_ARMED;
            lv_obj_t *label = ui_create_label_locked(card, 14, 18, 264, ui_tr(stages[stage].label),
                                                     blocked ? UI_COLOR_WARNING : UI_COLOR_TEXT);
            if (label != NULL) lv_label_set_long_mode(label, LV_LABEL_LONG_WRAP);
            lv_obj_t *bar = lv_bar_create(card);
            if (bar != NULL) {
                lv_obj_set_pos(bar, 14, 126);
                lv_obj_set_size(bar, 264, 12);
                lv_bar_set_range(bar, 0, 100);
                lv_bar_set_value(bar, stages[stage].progress, LV_ANIM_OFF);
            }
        }
    }
    lvgl_port_unlock();
}


void ui_shutdown(void)
{
    if (!s_context.port_ready) return;

    ui_prepare_shutdown();

    if (lvgl_port_lock(500)) {
        if (s_context.root != NULL) {
            lv_obj_clean(s_context.root);
            lv_obj_set_style_bg_color(
                s_context.root,
                lv_color_hex(0x000000),
                0
            );
        }
        lvgl_port_unlock();
    }

    ui_lvgl_deinit();

    ESP_LOGI(TAG, "UI stopped");
}


void ui_handle_keypad_event(
    keypad_key_t key,
    void *user_context
)
{
    (void)user_context;

    if (
        !atomic_load_explicit(
            &s_context.runtime_ready,
            memory_order_acquire
        )
    ) {
        return;
    }

    esp_err_t err = app_events_post(
        APP_EVENT_KEYPAD,
        (int32_t)key
    );

    if (err != ESP_OK) {
        ESP_LOGE(
            TAG,
            "Failed to queue key %s: %s",
            keypad_key_name(key),
            esp_err_to_name(err)
        );
    }
}

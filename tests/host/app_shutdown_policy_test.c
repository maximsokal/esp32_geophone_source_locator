#include <assert.h>
#include <setjmp.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "app_poweroff.h"
#include "app_shutdown.h"
#include "display.h"
#include "esp_err.h"
#include "freertos/task.h"
#include "ina3221_monitor.h"
#include "insights_bridge.h"
#include "keypad.h"
#include "measurement_service.h"
#include "nrf_topology_service.h"
#include "object_recovery.h"
#include "object_service.h"
#include "pb2_bridge_policy.h"
#include "pb2_uart_bridge.h"
#include "power_control.h"
#include "runtime_observability.h"
#include "sd_card.h"
#include "seismic_acquisition.h"
#include "seismic_recorder.h"
#include "sensor_bus.h"
#include "storage_manager.h"
#include "storage_service.h"
#include "ui.h"
#include "web_server.h"
#include "wifi_manager.h"

typedef struct {
    power_shutdown_reason_t reason;
    esp_err_t measurement_shutdown_err;
    pb2_shutdown_decision_t pb2_decision;
    esp_err_t pb2_request_err;

    int pb2_request_calls;
    int power_cut_calls;
    int idle_forever_calls;
    int full_teardown_calls_after_idle;

    int web_stop_calls;
    int wifi_stop_calls;
    bool web_mutation_gate_closed;
    unsigned web_writes_remaining;
    unsigned web_writer_checks;
    int topology_stop_calls;
    int ina_stop_calls;
    int sensor_bus_deinit_calls;
    int recorder_stop_calls;
    int remote_storage_stop_calls;
    int ui_shutdown_calls;
    int ui_prepare_shutdown_calls;
    int storage_service_shutdown_calls;
    int object_service_shutdown_calls;
    int acquisition_stop_calls;
    int storage_manager_shutdown_calls;
    int sd_unmount_calls;
    int display_set_enabled_calls;
    int display_deinit_calls;
    int runtime_observability_stop_calls;
    int shutdown_saving_screens;
    int shutdown_service_screens;
    int shutdown_waiting_screens;
    int shutdown_blocked_screens;
    int shutdown_confirmed_screens;
    bool confirm_pb2_on_second_wait;
    bool confirm_emergency;
    bool critical_while_blocked;
    bool critical_during_safe_wait;
    bool peer_reboots_before_power_cut;
    unsigned critical_wait_calls;
    bool hold_local_writes;
    bool bridge_shutdown_active;
    bool peer_missing;
    bool reconnect_in_diagnostics;
    bool safe_after_reconnect;
    bool input_enabled;
    unsigned shutdown_inputs;
    unsigned clock_ticks;
    char last_snapshot_tag[64];
} shutdown_test_state_t;

static shutdown_test_state_t g_state;
static jmp_buf g_idle_jmp;
static volatile bool g_idle_jmp_armed = false;

static void reset_state(power_shutdown_reason_t reason, esp_err_t measurement_err)
{
    memset(&g_state, 0, sizeof(g_state));
    g_state.reason = reason;
    g_state.measurement_shutdown_err = measurement_err;
    g_state.pb2_decision.allow_power_cut = true;
    g_state.pb2_decision.reason = "default";
    g_state.pb2_request_err = ESP_OK;
    g_idle_jmp_armed = false;
}

static void record_teardown_step(int *counter)
{
    (*counter)++;
    if (g_state.idle_forever_calls > 0) {
        g_state.full_teardown_calls_after_idle++;
    }
}

const char *esp_err_to_name(esp_err_t err)
{
    switch (err) {
        case ESP_OK: return "ESP_OK";
        case ESP_FAIL: return "ESP_FAIL";
        case ESP_ERR_INVALID_STATE: return "ESP_ERR_INVALID_STATE";
        case ESP_ERR_TIMEOUT: return "ESP_ERR_TIMEOUT";
        default: return "ESP_ERR_UNKNOWN";
    }
}

TickType_t xTaskGetTickCount(void) { return pdMS_TO_TICKS(g_state.clock_ticks); }
void vTaskDelay(TickType_t ticks) { g_state.clock_ticks += ticks * portTICK_PERIOD_MS; }

void power_control_set_shutdown_input(bool enabled, bool emergency_armed)
{
    g_state.input_enabled = enabled;
    (void)emergency_armed;
    if (!enabled && g_state.peer_reboots_before_power_cut) {
        g_state.peer_reboots_before_power_cut = false;
        g_state.pb2_decision.allow_power_cut = false;
    }
}
power_shutdown_action_t power_control_take_shutdown_action(void)
{
    assert(g_state.input_enabled);
    g_state.shutdown_inputs++;
    if (g_state.reconnect_in_diagnostics && g_state.shutdown_inputs == 1U) {
        g_state.peer_missing = false;
        return POWER_SHUTDOWN_ACTION_NONE;
    }
    assert(g_state.power_cut_calls == 0 && g_state.ui_shutdown_calls == 0);
    if (g_state.critical_while_blocked) g_state.reason = POWER_SHUTDOWN_REASON_LOW_BATTERY;
    if (g_state.confirm_pb2_on_second_wait) return POWER_SHUTDOWN_ACTION_RETRY;
    if (g_state.confirm_emergency && g_state.shutdown_inputs == 1U) return POWER_SHUTDOWN_ACTION_ARM_EMERGENCY;
    if (g_state.confirm_emergency && g_state.shutdown_inputs == 2U) return POWER_SHUTDOWN_ACTION_CONFIRM_EMERGENCY;
    if (!g_state.critical_while_blocked) longjmp(g_idle_jmp, 1);
    return POWER_SHUTDOWN_ACTION_NONE;
}

void power_control_wait_for_shutdown_request(void) {}
power_shutdown_reason_t power_control_shutdown_reason(void) { return g_state.reason; }
const char *power_control_shutdown_reason_name(power_shutdown_reason_t reason)
{
    switch (reason) {
        case POWER_SHUTDOWN_REASON_BUTTON: return "button";
        case POWER_SHUTDOWN_REASON_LOW_BATTERY: return "low_battery";
        default: return "none";
    }
}
void power_control_shutdown(void) { g_state.power_cut_calls++; }

#if CONFIG_PB2_REMOTE_STORAGE
static esp_err_t assert_power_off(void)
{
    assert(g_state.web_mutation_gate_closed && g_state.web_writes_remaining == 0);
    assert(g_state.remote_storage_stop_calls == 1);
    assert(g_state.bridge_shutdown_active && g_state.pb2_decision.allow_power_cut);
    assert(g_state.power_cut_calls == 0);
    g_state.power_cut_calls++;
    return ESP_OK;
}

esp_err_t power_control_shutdown_guarded(power_shutdown_guard_t guard)
{
    return guard(assert_power_off);
}

esp_err_t pb2_uart_bridge_commit_shutdown(esp_err_t (*begin_off)(void))
{
    return g_state.pb2_decision.allow_power_cut ? begin_off() : ESP_ERR_INVALID_STATE;
}
#endif

void app_poweroff_idle_forever(void)
{
    g_state.idle_forever_calls++;
    if (g_idle_jmp_armed) {
        g_idle_jmp_armed = false;
        longjmp(g_idle_jmp, 1);
    }
}

void pb2_uart_bridge_set_shutdown_active(bool active)
{
    g_state.bridge_shutdown_active = active;
}
void pb2_uart_bridge_get_stats(pb2_uart_bridge_stats_t *stats)
{
    *stats = (pb2_uart_bridge_stats_t){0};
    stats->peer_connected = !g_state.peer_missing;
}
esp_err_t pb2_uart_bridge_request_shutdown_via_task(uint32_t timeout_ms, pb2_shutdown_decision_t *out_decision)
{
#if CONFIG_PB2_REMOTE_STORAGE
    assert(timeout_ms == 0U || g_state.bridge_shutdown_active);
    assert(timeout_ms == (g_state.reason == POWER_SHUTDOWN_REASON_BUTTON ? (timeout_ms ? 100U : 0U) : 2000U));
    if (g_state.reason == POWER_SHUTDOWN_REASON_BUTTON) {
        assert(g_state.web_stop_calls == 0 && g_state.wifi_stop_calls == 0);
        assert(g_state.ina_stop_calls == 0 && g_state.sensor_bus_deinit_calls == 0);
        assert(g_state.storage_service_shutdown_calls == 0 && g_state.remote_storage_stop_calls == 1);
        assert(g_state.power_cut_calls == 0 && g_state.web_writes_remaining == 0);
    }
    if (timeout_ms != 0U) g_state.pb2_request_calls++;
    if (g_state.confirm_pb2_on_second_wait && g_state.shutdown_waiting_screens > 1) {
        *out_decision = pb2_bridge_eval_power_cut_safety(true, true, true, true, false);
        g_state.pb2_decision = *out_decision;
        return ESP_OK;
    }
    if (g_state.safe_after_reconnect && !g_state.peer_missing && g_state.bridge_shutdown_active) {
        g_state.pb2_decision = pb2_bridge_eval_power_cut_safety(true, true, true, true, false);
    }
    if (timeout_ms == 2000U) ++g_state.critical_wait_calls;
    if (!g_state.pb2_decision.allow_power_cut) vTaskDelay(pdMS_TO_TICKS(timeout_ms));
    if (g_state.critical_during_safe_wait && g_state.clock_ticks >= 300U) {
        g_state.reason = POWER_SHUTDOWN_REASON_LOW_BATTERY;
    }
#else
    assert(timeout_ms == 2000U);
    g_state.pb2_request_calls++;
#endif
    *out_decision = g_state.pb2_decision;
    return g_state.pb2_request_err;
}

void insights_bridge_shutdown(void) {}
void web_server_close_mutation_gate(void) { g_state.web_mutation_gate_closed = true; }
bool web_server_mutations_pending(void)
{
    assert(g_state.web_mutation_gate_closed);
    g_state.web_writer_checks++;
    if (g_state.hold_local_writes) return true;
    if (g_state.web_writes_remaining == 0) return false;
    g_state.web_writes_remaining--;
    return true;
}
esp_err_t web_server_stop(void) { record_teardown_step(&g_state.web_stop_calls); return ESP_OK; }
esp_err_t wifi_manager_stop(void) { record_teardown_step(&g_state.wifi_stop_calls); return ESP_OK; }
void keypad_stop_event_monitor(void) {}
esp_err_t nrf_topology_service_ranging_disable(void) { return ESP_OK; }
void nrf_topology_service_stop(void) { record_teardown_step(&g_state.topology_stop_calls); }
void ina3221_monitor_stop(void) { record_teardown_step(&g_state.ina_stop_calls); }
esp_err_t sensor_bus_deinit(void) { record_teardown_step(&g_state.sensor_bus_deinit_calls); return ESP_OK; }
void seismic_acquisition_prepare_shutdown(void) {}
void seismic_acquisition_stop(void) { record_teardown_step(&g_state.acquisition_stop_calls); }
void object_recovery_stop_background(void) {}
void object_recovery_request_stop_background(void) {}
bool object_recovery_is_running(void) { return false; }
bool object_service_is_busy(void) { return false; }
void object_service_shutdown(void) { record_teardown_step(&g_state.object_service_shutdown_calls); }
bool storage_service_is_busy(void) { return false; }
void storage_service_shutdown(void) { record_teardown_step(&g_state.storage_service_shutdown_calls); }
#if CONFIG_PB2_REMOTE_STORAGE
bool app_startup_remote_storage_running(void) { return false; }
void app_startup_stop_remote_storage(void)
{
    assert(g_state.recorder_stop_calls == (g_state.reason == POWER_SHUTDOWN_REASON_LOW_BATTERY ? 1 : 0));
    assert(g_state.storage_service_shutdown_calls == 0);
    record_teardown_step(&g_state.remote_storage_stop_calls);
}
#endif
esp_err_t storage_manager_shutdown(void) { record_teardown_step(&g_state.storage_manager_shutdown_calls); return ESP_OK; }
esp_err_t sd_card_unmount(void) { record_teardown_step(&g_state.sd_unmount_calls); return ESP_OK; }
esp_err_t display_set_enabled(bool enabled) { (void)enabled; record_teardown_step(&g_state.display_set_enabled_calls); return ESP_OK; }
void display_deinit(void) { record_teardown_step(&g_state.display_deinit_calls); }
void ui_shutdown(void) { record_teardown_step(&g_state.ui_shutdown_calls); }
void ui_prepare_shutdown(void) { record_teardown_step(&g_state.ui_prepare_shutdown_calls); }
void ui_show_shutdown_progress(ui_shutdown_stage_t stage)
{
    assert(g_state.ui_shutdown_calls == 0);
    assert(g_state.display_deinit_calls == 0);
    assert(g_state.power_cut_calls == 0);
    switch (stage) {
        case UI_SHUTDOWN_SAVING:
            assert(g_state.ui_prepare_shutdown_calls == (g_state.reason == POWER_SHUTDOWN_REASON_LOW_BATTERY ? 1 : 0));
            assert(g_state.recorder_stop_calls == 0);
            g_state.shutdown_saving_screens++;
            break;
        case UI_SHUTDOWN_STOPPING_SERVICES:
            assert(g_state.shutdown_saving_screens == 1);
            g_state.shutdown_service_screens++;
            break;
        case UI_SHUTDOWN_WAITING_FOR_PB2:
            assert(g_state.storage_manager_shutdown_calls == 0);
            g_state.shutdown_waiting_screens++;
            break;
        case UI_SHUTDOWN_PB2_BLOCKED:
        case UI_SHUTDOWN_WRITES_BLOCKED:
            g_state.shutdown_blocked_screens++;
            break;
        case UI_SHUTDOWN_EMERGENCY_ARMED:
            assert(g_state.confirm_emergency && g_state.shutdown_inputs == 1U);
            break;
        case UI_SHUTDOWN_CONFIRMED:
            g_state.shutdown_confirmed_screens++;
            break;
    }
}
esp_err_t measurement_service_get_snapshot(measurement_service_snapshot_t *out)
{
    if (out != NULL) {
        out->busy = false;
        out->state = MEASUREMENT_SERVICE_IDLE;
    }
    return ESP_OK;
}
esp_err_t measurement_service_stop_async(void) { return ESP_OK; }
esp_err_t measurement_service_shutdown(void) { return g_state.measurement_shutdown_err; }
esp_err_t seismic_recorder_get_snapshot(seismic_recorder_snapshot_t *out)
{
    if (out != NULL) {
        out->state = SEISMIC_RECORDER_IDLE;
    }
    return ESP_OK;
}
esp_err_t seismic_recorder_stop(void) { record_teardown_step(&g_state.recorder_stop_calls); return ESP_OK; }
esp_err_t seismic_recorder_wait_for_stop(void) { return ESP_OK; }
void runtime_observability_set_health_phase(runtime_task_id_t task, runtime_health_phase_t phase)
{
    (void)task;
    (void)phase;
}
void runtime_observability_beat(runtime_task_id_t task, uint32_t seq)
{
    (void)task;
    (void)seq;
}
void runtime_observability_log_snapshot(const char *tag)
{
    if (tag != NULL) {
        snprintf(g_state.last_snapshot_tag, sizeof(g_state.last_snapshot_tag), "%s", tag);
    }
}
void runtime_observability_stop(void) { record_teardown_step(&g_state.runtime_observability_stop_calls); }
esp_err_t main_barometer_worker_stop(void) { return ESP_OK; }
esp_err_t local_sensor_bus_deinit(void) { return ESP_OK; }
esp_err_t workflow_service_shutdown(void) { return ESP_OK; }

static void run_shutdown_until_idle(void)
{
    g_idle_jmp_armed = true;
    if (setjmp(g_idle_jmp) == 0) {
        app_shutdown_wait_and_run();
        assert(false && "app_shutdown_wait_and_run must enter app_poweroff_idle_forever");
    }
}

static void test_failed_measurement_shutdown_skips_dependency_teardown(void)
{
    reset_state(POWER_SHUTDOWN_REASON_LOW_BATTERY, ESP_FAIL);
    g_state.pb2_decision = pb2_bridge_eval_power_cut_safety(true, true, true, true, false);
    run_shutdown_until_idle();

    assert(g_state.idle_forever_calls == 1);
    assert(g_state.power_cut_calls == 1);
    assert(strcmp(g_state.last_snapshot_tag, "measurement-shutdown-failed") == 0);
    assert(g_state.topology_stop_calls == 0);
    assert(g_state.ina_stop_calls == 0);
    assert(g_state.sensor_bus_deinit_calls == 0);
    assert(g_state.recorder_stop_calls == 0);
    assert(g_state.ui_shutdown_calls == 0);
    assert(g_state.storage_service_shutdown_calls == 0);
    assert(g_state.object_service_shutdown_calls == 0);
    assert(g_state.acquisition_stop_calls == 0);
    assert(g_state.storage_manager_shutdown_calls == 0);
    assert(g_state.remote_storage_stop_calls == 0);
    assert(g_state.sd_unmount_calls == 0);
    assert(g_state.display_set_enabled_calls == 0);
    assert(g_state.display_deinit_calls == 0);
    assert(g_state.runtime_observability_stop_calls == 0);
    assert(g_state.full_teardown_calls_after_idle == 0);
}

static void test_normal_shutdown_runs_full_teardown_before_idle(void)
{
    reset_state(POWER_SHUTDOWN_REASON_BUTTON, ESP_OK);
#if CONFIG_PB2_REMOTE_STORAGE
    g_state.web_writes_remaining = 2;
#endif
    g_state.pb2_decision = pb2_bridge_eval_power_cut_safety(true, true, true, true, false);
    run_shutdown_until_idle();

    assert(g_state.idle_forever_calls == 1);
    assert(g_state.power_cut_calls == 1);
#if CONFIG_PB2_REMOTE_STORAGE
    assert(g_state.web_mutation_gate_closed);
    assert(g_state.remote_storage_stop_calls == 1);
    assert(g_state.ina_stop_calls == 0 && g_state.web_stop_calls == 0 && g_state.ui_shutdown_calls == 0);
    assert(g_state.pb2_request_calls == 1 && g_state.clock_ticks < 1000U);
#else
    assert(strcmp(g_state.last_snapshot_tag, "after-recorder-finalization") == 0);
    assert(g_state.topology_stop_calls == 1);
    assert(g_state.ina_stop_calls == 1);
    assert(g_state.sensor_bus_deinit_calls == 1);
    assert(g_state.recorder_stop_calls == 1);
    assert(g_state.ui_shutdown_calls == 1);
    assert(g_state.storage_service_shutdown_calls == 1);
    assert(g_state.object_service_shutdown_calls == 1);
    assert(g_state.acquisition_stop_calls == 1);
    assert(g_state.storage_manager_shutdown_calls == 1);
#if CONFIG_PB2_REMOTE_STORAGE
    assert(g_state.remote_storage_stop_calls == 1);
    assert(g_state.web_writer_checks == 3);
    assert(g_state.sd_unmount_calls == 0);
#else
    assert(g_state.remote_storage_stop_calls == 0);
    assert(g_state.sd_unmount_calls == 1);
#endif
    assert(g_state.display_set_enabled_calls == 1);
    assert(g_state.display_deinit_calls == 1);
    assert(g_state.runtime_observability_stop_calls == 1);
    assert(g_state.full_teardown_calls_after_idle == 0);
#endif
}

#if CONFIG_PB2_UART_BRIDGE_ENABLE
static void test_pb2_bridge_enabled_confirmed_cuts_power(void)
{
    reset_state(POWER_SHUTDOWN_REASON_BUTTON, ESP_OK);
    g_state.pb2_decision = pb2_bridge_eval_power_cut_safety(true, true, true, true, false);
    assert(g_state.pb2_decision.allow_power_cut);
    run_shutdown_until_idle();

    assert(g_state.pb2_request_calls == 1);
#if CONFIG_PB2_REMOTE_STORAGE
    assert(g_state.shutdown_waiting_screens >= 1);
    assert(g_state.shutdown_confirmed_screens == 1);
#endif
    assert(g_state.power_cut_calls == 1);
    assert(g_state.idle_forever_calls == 1);
}

static void test_pb2_bridge_enabled_rejected_keeps_power_on(void)
{
    reset_state(POWER_SHUTDOWN_REASON_BUTTON, ESP_OK);
    g_state.pb2_decision = pb2_bridge_eval_power_cut_safety(true, true, true, false, false);
    assert(!g_state.pb2_decision.allow_power_cut);
    run_shutdown_until_idle();

    assert(g_state.power_cut_calls == 0);
#if CONFIG_PB2_REMOTE_STORAGE
    assert(g_state.pb2_request_calls >= 1);
    assert(g_state.clock_ticks == 30000U);
    assert(g_state.shutdown_waiting_screens >= 1);
    assert(g_state.shutdown_blocked_screens == 1);
    assert(g_state.shutdown_confirmed_screens == 0);
    assert(g_state.idle_forever_calls == 0);
#else
    assert(g_state.pb2_request_calls == 1);
    assert(g_state.idle_forever_calls == 1);
#endif
    assert(g_state.full_teardown_calls_after_idle == 0);
}

static void test_pb2_bridge_enabled_timeout_keeps_power_on(void)
{
    reset_state(POWER_SHUTDOWN_REASON_BUTTON, ESP_OK);
    g_state.pb2_decision = pb2_bridge_eval_power_cut_safety(true, false, false, false, true);
    g_state.pb2_request_err = ESP_ERR_TIMEOUT;
#if CONFIG_PB2_REMOTE_STORAGE
    g_state.confirm_pb2_on_second_wait = true;
#endif
    assert(!g_state.pb2_decision.allow_power_cut);
    run_shutdown_until_idle();

#if CONFIG_PB2_REMOTE_STORAGE
    assert(g_state.pb2_request_calls >= 1);
    assert(g_state.clock_ticks == 30000U);
    assert(g_state.shutdown_waiting_screens >= 1);
    assert(g_state.shutdown_blocked_screens == 1);
    assert(g_state.shutdown_waiting_screens >= 1);
    assert(g_state.power_cut_calls == 1);
#else
    assert(g_state.pb2_request_calls == 1);
    assert(g_state.power_cut_calls == 0);
#endif
    assert(g_state.idle_forever_calls == 1);
}

static void test_pb2_bridge_enabled_critical_battery_overrides_rejection(void)
{
    reset_state(POWER_SHUTDOWN_REASON_LOW_BATTERY, ESP_OK);
    g_state.pb2_decision = pb2_bridge_eval_power_cut_safety(true, false, false, false, true);
    g_state.pb2_request_err = ESP_ERR_TIMEOUT;
    assert(!g_state.pb2_decision.allow_power_cut);
    run_shutdown_until_idle();

    assert(g_state.pb2_request_calls == 1);
    assert(g_state.shutdown_confirmed_screens == 0);
    assert(g_state.power_cut_calls == 1);
    assert(g_state.idle_forever_calls == 1);
}
#else
static void test_pb2_bridge_disabled_cuts_power_without_pb2_request(void)
{
    reset_state(POWER_SHUTDOWN_REASON_BUTTON, ESP_OK);
    run_shutdown_until_idle();

    assert(g_state.pb2_request_calls == 0);
    assert(g_state.power_cut_calls == 1);
    assert(g_state.idle_forever_calls == 1);
}
#endif

#if CONFIG_PB2_REMOTE_STORAGE
static void test_drain_timeout_keeps_diagnostics(void)
{
    reset_state(POWER_SHUTDOWN_REASON_BUTTON, ESP_OK);
    g_state.hold_local_writes = true;
    run_shutdown_until_idle();
    assert(g_state.clock_ticks == 60000U);
    assert(g_state.shutdown_blocked_screens == 1 && g_state.pb2_request_calls == 0);
    assert(g_state.ina_stop_calls == 0 && g_state.power_cut_calls == 0);
}

static void test_missing_peer_keeps_power_and_accepts_input_without_waiting_for_safe_timeout(void)
{
    reset_state(POWER_SHUTDOWN_REASON_BUTTON, ESP_OK);
    g_state.peer_missing = true;
    g_state.pb2_decision.allow_power_cut = false;
    run_shutdown_until_idle();
    assert(g_state.clock_ticks <= 100U && g_state.shutdown_blocked_screens == 1);
    assert(g_state.shutdown_confirmed_screens == 0);
    assert(g_state.input_enabled && g_state.power_cut_calls == 0 && g_state.idle_forever_calls == 0);
    assert(g_state.ina_stop_calls == 0 && g_state.ui_shutdown_calls == 0);
}

static void test_late_peer_can_confirm_after_diagnostics_without_another_button_press(void)
{
    reset_state(POWER_SHUTDOWN_REASON_BUTTON, ESP_OK);
    g_state.peer_missing = true;
    g_state.reconnect_in_diagnostics = true;
    g_state.safe_after_reconnect = true;
    g_state.pb2_decision.allow_power_cut = false;
    run_shutdown_until_idle();
    assert(g_state.shutdown_inputs == 1U && g_state.shutdown_blocked_screens == 1);
    assert(g_state.shutdown_confirmed_screens == 1);
    assert(g_state.power_cut_calls == 1 && g_state.pb2_decision.allow_power_cut);

    /* A recovered peer without SAFE must still leave power on. */
    reset_state(POWER_SHUTDOWN_REASON_BUTTON, ESP_OK);
    g_state.peer_missing = true;
    g_state.reconnect_in_diagnostics = true;
    g_state.pb2_decision.allow_power_cut = false;
    run_shutdown_until_idle();
    assert(g_state.shutdown_blocked_screens == 2 && g_state.power_cut_calls == 0);
    assert(g_state.input_enabled && g_state.idle_forever_calls == 0);
}

static void test_emergency_requires_two_actions(void)
{
    reset_state(POWER_SHUTDOWN_REASON_BUTTON, ESP_OK);
    g_state.pb2_decision.allow_power_cut = false;
    g_state.confirm_emergency = true;
    run_shutdown_until_idle();
    assert(g_state.shutdown_inputs == 2U && g_state.power_cut_calls == 1);

    reset_state(POWER_SHUTDOWN_REASON_BUTTON, ESP_OK);
    g_state.pb2_decision.allow_power_cut = false;
    g_state.peer_missing = true;
    g_state.confirm_emergency = true;
    run_shutdown_until_idle();
    assert(g_state.shutdown_inputs == 2U && g_state.power_cut_calls == 1);
}

static void test_peer_reboot_after_safe_keeps_power_on(void)
{
    reset_state(POWER_SHUTDOWN_REASON_BUTTON, ESP_OK);
    g_state.peer_reboots_before_power_cut = true;
    run_shutdown_until_idle();
    assert(!g_state.peer_reboots_before_power_cut);
    assert(g_state.power_cut_calls == 0 && g_state.shutdown_blocked_screens == 1);
    assert(g_state.ina_stop_calls == 0 && g_state.idle_forever_calls == 0);
}

static void test_critical_preempts_an_active_safe_wait(void)
{
    reset_state(POWER_SHUTDOWN_REASON_BUTTON, ESP_OK);
    g_state.pb2_decision.allow_power_cut = false;
    g_state.critical_during_safe_wait = true;
    run_shutdown_until_idle();
    assert(g_state.clock_ticks == 2300U);
    assert(g_state.critical_wait_calls == 1U && g_state.shutdown_blocked_screens == 0U);
    assert(g_state.power_cut_calls == 1 && g_state.storage_manager_shutdown_calls == 0);
}

static void test_critical_preempts_the_diagnostic_state(void)
{
    reset_state(POWER_SHUTDOWN_REASON_BUTTON, ESP_OK);
    g_state.pb2_decision.allow_power_cut = false;
    g_state.critical_while_blocked = true;
    run_shutdown_until_idle();
    assert(g_state.clock_ticks == 32100U && g_state.power_cut_calls == 1);
}
#endif

int main(void)
{
    test_failed_measurement_shutdown_skips_dependency_teardown();
#if CONFIG_PB2_REMOTE_STORAGE
    test_drain_timeout_keeps_diagnostics();
    test_missing_peer_keeps_power_and_accepts_input_without_waiting_for_safe_timeout();
    test_late_peer_can_confirm_after_diagnostics_without_another_button_press();
    test_emergency_requires_two_actions();
    test_peer_reboot_after_safe_keeps_power_on();
    test_critical_preempts_the_diagnostic_state();
    test_critical_preempts_an_active_safe_wait();
#endif
    test_normal_shutdown_runs_full_teardown_before_idle();
#if CONFIG_PB2_UART_BRIDGE_ENABLE
    test_pb2_bridge_enabled_confirmed_cuts_power();
    test_pb2_bridge_enabled_rejected_keeps_power_on();
    test_pb2_bridge_enabled_timeout_keeps_power_on();
    test_pb2_bridge_enabled_critical_battery_overrides_rejection();
    printf("app_shutdown_policy_test (CONFIG_PB2_UART_BRIDGE_ENABLE=1): PASS\n");
#else
    test_pb2_bridge_disabled_cuts_power_without_pb2_request();
    printf("app_shutdown_policy_test (CONFIG_PB2_UART_BRIDGE_ENABLE=0): PASS\n");
#endif
    return 0;
}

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
#include "main_barometer.h"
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
#include "workflow_service.h"

typedef enum {
    EV_WORKFLOW_SHUTDOWN = 1,
    EV_REMOTE_STORAGE_STOP = 2,
    EV_WEB_STOP = 3,
    EV_MEASUREMENT_SHUTDOWN = 4,
    EV_LOCAL_BUS_DEINIT = 5,
    EV_POWER_CUT = 6,
} shutdown_event_t;

static struct {
    power_shutdown_reason_t reason;
    esp_err_t workflow_err;
    esp_err_t workflow_second_err;
    bool retry_on_first_block;
    bool emergency_on_block;
    bool critical_on_block;
    int workflow_calls;
    int remote_storage_calls;
    int web_stop_calls;
    int measurement_calls;
    int local_bus_deinit_calls;
    int power_cut_calls;
    int shutdown_inputs;
    unsigned delay_count;
    shutdown_event_t log[32];
    size_t log_len;
    bool idle_armed;
} g_shut;

static jmp_buf g_idle_jmp;

static void log_event(shutdown_event_t ev)
{
    if (g_shut.log_len < sizeof(g_shut.log) / sizeof(g_shut.log[0])) {
        g_shut.log[g_shut.log_len++] = ev;
    }
}

static int find_event(shutdown_event_t ev)
{
    for (size_t i = 0; i < g_shut.log_len; ++i) {
        if (g_shut.log[i] == ev) return (int)i;
    }
    return -1;
}

static void reset_shut(power_shutdown_reason_t reason, esp_err_t workflow_err)
{
    memset(&g_shut, 0, sizeof(g_shut));
    g_shut.reason = reason;
    g_shut.workflow_err = workflow_err;
}

const char *esp_err_to_name(esp_err_t err)
{
    switch (err) {
        case ESP_OK: return "ESP_OK";
        case ESP_ERR_INVALID_STATE: return "ESP_ERR_INVALID_STATE";
        case ESP_ERR_TIMEOUT: return "ESP_ERR_TIMEOUT";
        default: return "ESP_FAIL";
    }
}

TickType_t xTaskGetTickCount(void) { return 0; }
void vTaskDelay(TickType_t ticks) {
    (void)ticks;
    /* Limit this deliberately unsuccessful ordinary shutdown scenario.
     * A correct implementation may stay in a diagnostic/retry wait. */
    if (g_shut.idle_armed &&
        g_shut.reason == POWER_SHUTDOWN_REASON_BUTTON &&
        g_shut.workflow_err != ESP_OK && ++g_shut.delay_count >= 32U) {
        g_shut.idle_armed = false;
        longjmp(g_idle_jmp, 1);
    }
}

void power_control_wait_for_shutdown_request(void) {}
power_shutdown_reason_t power_control_shutdown_reason(void) { return g_shut.reason; }
const char *power_control_shutdown_reason_name(power_shutdown_reason_t r) { return r == POWER_SHUTDOWN_REASON_LOW_BATTERY ? "low_battery" : "button"; }
void power_control_set_shutdown_input(bool enabled, bool emergency) { (void)enabled; (void)emergency; }
power_shutdown_action_t power_control_take_shutdown_action(void)
{
    g_shut.shutdown_inputs++;
    if (g_shut.critical_on_block) {
        g_shut.reason = POWER_SHUTDOWN_REASON_LOW_BATTERY;
        return POWER_SHUTDOWN_ACTION_NONE;
    }
    if (g_shut.retry_on_first_block && g_shut.shutdown_inputs == 1) {
        g_shut.workflow_err = g_shut.workflow_second_err;
        return POWER_SHUTDOWN_ACTION_RETRY;
    }
    if (g_shut.emergency_on_block && g_shut.shutdown_inputs == 1) {
        return POWER_SHUTDOWN_ACTION_ARM_EMERGENCY;
    }
    if (g_shut.emergency_on_block && g_shut.shutdown_inputs == 2) {
        return POWER_SHUTDOWN_ACTION_CONFIRM_EMERGENCY;
    }
    return POWER_SHUTDOWN_ACTION_NONE;
}
void power_control_shutdown(void) { g_shut.power_cut_calls++; log_event(EV_POWER_CUT); }
static esp_err_t do_power_off(void) { g_shut.power_cut_calls++; log_event(EV_POWER_CUT); return ESP_OK; }
esp_err_t power_control_shutdown_guarded(power_shutdown_guard_t guard) { return guard(do_power_off); }
void app_poweroff_idle_forever(void)
{
    if (g_shut.idle_armed) {
        g_shut.idle_armed = false;
        longjmp(g_idle_jmp, 1);
    }
}

void pb2_uart_bridge_set_shutdown_active(bool active) { (void)active; }
void pb2_uart_bridge_get_stats(pb2_uart_bridge_stats_t *s) { memset(s, 0, sizeof(*s)); s->peer_connected = true; }
esp_err_t pb2_uart_bridge_request_shutdown_via_task(uint32_t t, pb2_shutdown_decision_t *d)
{
    (void)t;
    *d = pb2_bridge_eval_power_cut_safety(true, true, true, true, false);
    return ESP_OK;
}
esp_err_t pb2_uart_bridge_commit_shutdown(esp_err_t (*begin_off)(void)) { return begin_off(); }

void insights_bridge_shutdown(void) {}
void web_server_close_mutation_gate(void) {}
bool web_server_mutations_pending(void) { return false; }
esp_err_t web_server_stop(void) { g_shut.web_stop_calls++; log_event(EV_WEB_STOP); return ESP_OK; }
esp_err_t wifi_manager_stop(void) { return ESP_OK; }
void keypad_stop_event_monitor(void) {}
esp_err_t nrf_topology_service_ranging_disable(void) { return ESP_OK; }
void nrf_topology_service_stop(void) {}
void ina3221_monitor_stop(void) {}
esp_err_t main_barometer_worker_stop(void) { return ESP_OK; }
esp_err_t local_sensor_bus_deinit(void) { g_shut.local_bus_deinit_calls++; log_event(EV_LOCAL_BUS_DEINIT); return ESP_OK; }
esp_err_t sensor_bus_deinit(void) { return ESP_OK; }
void seismic_acquisition_prepare_shutdown(void) {}
void seismic_acquisition_stop(void) {}
void object_recovery_stop_background(void) {}
void object_recovery_request_stop_background(void) {}
bool object_recovery_is_running(void) { return false; }
bool object_service_is_busy(void) { return false; }
void object_service_shutdown(void) {}
bool storage_service_is_busy(void) { return false; }
void storage_service_shutdown(void) {}
bool app_startup_remote_storage_running(void) { return false; }
void app_startup_stop_remote_storage(void) { g_shut.remote_storage_calls++; log_event(EV_REMOTE_STORAGE_STOP); }
esp_err_t storage_manager_shutdown(void) { return ESP_OK; }
esp_err_t sd_card_unmount(void) { return ESP_OK; }
esp_err_t display_set_enabled(bool e) { (void)e; return ESP_OK; }
void display_deinit(void) {}
void ui_shutdown(void) {}
void ui_prepare_shutdown(void) {}
void ui_show_shutdown_progress(ui_shutdown_stage_t s) { (void)s; }
esp_err_t measurement_service_get_snapshot(measurement_service_snapshot_t *o) { memset(o, 0, sizeof(*o)); return ESP_OK; }
esp_err_t measurement_service_stop_async(void) { return ESP_OK; }
esp_err_t measurement_service_shutdown(void) { g_shut.measurement_calls++; log_event(EV_MEASUREMENT_SHUTDOWN); return ESP_OK; }
esp_err_t seismic_recorder_get_snapshot(seismic_recorder_snapshot_t *o) { memset(o, 0, sizeof(*o)); return ESP_OK; }
esp_err_t seismic_recorder_stop(void) { return ESP_OK; }
esp_err_t seismic_recorder_wait_for_stop(void) { return ESP_OK; }
void runtime_observability_set_health_phase(runtime_task_id_t t, runtime_health_phase_t p) { (void)t; (void)p; }
void runtime_observability_beat(runtime_task_id_t t, uint32_t s) { (void)t; (void)s; }
void runtime_observability_log_snapshot(const char *tag) { (void)tag; }
void runtime_observability_stop(void) {}
esp_err_t workflow_service_shutdown(void) { g_shut.workflow_calls++; log_event(EV_WORKFLOW_SHUTDOWN); return g_shut.workflow_err; }

static void run_shutdown(void)
{
    g_shut.idle_armed = true;
    if (setjmp(g_idle_jmp) == 0) {
        app_shutdown_wait_and_run();
    }
}

int main(void)
{
    unsigned failures = 0U;

    /* 1. Ordinary PB2 shutdown must stop workflow_service BEFORE remote storage stop and power cut. */
    reset_shut(POWER_SHUTDOWN_REASON_BUTTON, ESP_OK);
    run_shutdown();
    const int wf_btn = find_event(EV_WORKFLOW_SHUTDOWN);
    const int rem_btn = find_event(EV_REMOTE_STORAGE_STOP);
    const int pwr_btn = find_event(EV_POWER_CUT);
    if (g_shut.workflow_calls != 1 || wf_btn < 0 || rem_btn < 0 || pwr_btn < 0 ||
        !(wf_btn < rem_btn && rem_btn < pwr_btn)) {
        printf("[RED] D2a_ordinary_pb2_shutdown_order: wf_calls=%d wf=%d rem=%d pwr=%d\n",
               g_shut.workflow_calls, wf_btn, rem_btn, pwr_btn);
        ++failures;
    } else {
        printf("[PASS] D2a_ordinary_pb2_shutdown_order\n");
    }

    /* 2. Critical-battery shutdown (workflow OK) stops workflow before measurement & local_sensor_bus_deinit. */
    reset_shut(POWER_SHUTDOWN_REASON_LOW_BATTERY, ESP_OK);
    run_shutdown();
    const int wf_crit = find_event(EV_WORKFLOW_SHUTDOWN);
    const int web_crit = find_event(EV_WEB_STOP);
    const int meas_crit = find_event(EV_MEASUREMENT_SHUTDOWN);
    const int bus_crit = find_event(EV_LOCAL_BUS_DEINIT);
    if (g_shut.workflow_calls != 1 || wf_crit < 0 || web_crit < 0 || meas_crit < 0 || bus_crit < 0 ||
        !(web_crit < wf_crit && wf_crit < meas_crit && meas_crit < bus_crit) || g_shut.power_cut_calls != 1) {
        printf("[RED] D2a_critical_battery_shutdown_order: wf=%d web=%d meas=%d bus=%d pwr=%d\n",
               wf_crit, web_crit, meas_crit, bus_crit, g_shut.power_cut_calls);
        ++failures;
    } else {
        printf("[PASS] D2a_critical_battery_shutdown_order\n");
    }

    /* 3. Critical-battery shutdown when workflow_service_shutdown fails must skip local_sensor_bus_deinit. */
    reset_shut(POWER_SHUTDOWN_REASON_LOW_BATTERY, ESP_ERR_INVALID_STATE);
    run_shutdown();
    if (g_shut.workflow_calls != 1 || g_shut.local_bus_deinit_calls != 0 || g_shut.power_cut_calls != 1) {
        printf("[RED] D2a_critical_battery_skips_bus_deinit_on_wf_error: wf_calls=%d bus_deinit=%d pwr=%d\n",
               g_shut.workflow_calls, g_shut.local_bus_deinit_calls, g_shut.power_cut_calls);
        ++failures;
    } else {
        printf("[PASS] D2a_critical_battery_skips_bus_deinit_on_wf_error\n");
    }

    /* No local workflow acknowledgement, no emergency confirmation,
     * no critical battery; PB2 SAFE alone must not authorize ordinary OFF. */
    reset_shut(POWER_SHUTDOWN_REASON_BUTTON, ESP_ERR_INVALID_STATE);
    run_shutdown();
    if (g_shut.power_cut_calls != 0) {
        printf("[RED] ordinary_workflow_error_bypasses_local_shutdown: wf=%d remote_stop=%d power_cut=%d\n",
               g_shut.workflow_calls, g_shut.remote_storage_calls, g_shut.power_cut_calls);
        ++failures;
    } else {
        puts("[PASS] ordinary_workflow_error_preserves_power_for_recovery");
    }

    /* Transient workflow error -> RETRY -> success cuts power after remote storage stop. */
    reset_shut(POWER_SHUTDOWN_REASON_BUTTON, ESP_ERR_INVALID_STATE);
    g_shut.retry_on_first_block = true;
    g_shut.workflow_second_err = ESP_OK;
    run_shutdown();
    if (g_shut.workflow_calls != 2 || g_shut.remote_storage_calls != 1 || g_shut.power_cut_calls != 1) {
        printf("[RED] D2a_transient_workflow_error_retry_succeeds: wf=%d rem=%d pwr=%d\n",
               g_shut.workflow_calls, g_shut.remote_storage_calls, g_shut.power_cut_calls);
        ++failures;
    } else {
        puts("[PASS] D2a_transient_workflow_error_retry_succeeds");
    }

    /* Emergency 2-step override during workflow error cuts power. */
    reset_shut(POWER_SHUTDOWN_REASON_BUTTON, ESP_ERR_INVALID_STATE);
    g_shut.emergency_on_block = true;
    run_shutdown();
    if (g_shut.power_cut_calls != 1 || g_shut.shutdown_inputs != 2) {
        printf("[RED] D2a_emergency_override_during_workflow_error: pwr=%d inputs=%d\n",
               g_shut.power_cut_calls, g_shut.shutdown_inputs);
        ++failures;
    } else {
        puts("[PASS] D2a_emergency_override_during_workflow_error");
    }

    /* Critical battery preemption during workflow-blocked wait cuts power. */
    reset_shut(POWER_SHUTDOWN_REASON_BUTTON, ESP_ERR_INVALID_STATE);
    g_shut.critical_on_block = true;
    run_shutdown();
    if (g_shut.power_cut_calls != 1) {
        printf("[RED] D2a_critical_battery_preempts_workflow_blocked: pwr=%d\n",
               g_shut.power_cut_calls);
        ++failures;
    } else {
        puts("[PASS] D2a_critical_battery_preempts_workflow_blocked");
    }

    return failures == 0U ? 0 : 1;
}

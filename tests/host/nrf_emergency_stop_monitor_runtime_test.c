#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <setjmp.h>
#include <string.h>

#include "app_task_config.h"
#include "esp_heap_caps.h"
#include "freertos/task.h"
#include "nrf_emergency_stop_monitor.h"
#include "nrf_topology_service.h"
#include "seismic_recorder.h"

static bool s_fail_caps;
static unsigned s_caps_attempts;
static TaskFunction_t s_captured_task;
static unsigned s_before_task_stages, s_task_failed_stages;
static jmp_buf s_monitor_exit;
static uint32_t s_ticket;
static unsigned s_delays, s_stops;
static unsigned s_case;

void runtime_observability_log_memory(const char *stage)
{
    if (strcmp(stage, "estop_before_task_create") == 0) ++s_before_task_stages;
    if (strcmp(stage, "estop_task_create_failed") == 0) ++s_task_failed_stages;
}

BaseType_t xTaskCreatePinnedToCore(TaskFunction_t entry, const char *name, unsigned stack_size,
                                  void *argument, unsigned priority, TaskHandle_t *task, int core)
{
    (void)entry; (void)name; (void)argument; (void)priority; (void)task; (void)core;
    return stack_size <= 3584U ? pdPASS : 0;
}

BaseType_t xTaskCreatePinnedToCoreWithCaps(TaskFunction_t entry, const char *name, unsigned stack_size,
                                          void *argument, unsigned priority, TaskHandle_t *task,
                                          int core, UBaseType_t caps)
{
    (void)name;
    assert(entry != NULL && argument == NULL && task != NULL);
    assert(stack_size == 4096U && priority == APP_TASK_PRIORITY_NRF_ESTOP_MONITOR &&
           core == APP_TASK_CORE_SERVICES && caps == (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    ++s_caps_attempts;
    if (s_fail_caps) return 0;
    s_captured_task = entry;
    *task = (TaskHandle_t)&s_captured_task;
    return pdPASS;
}

void vTaskDelay(TickType_t ticks)
{
    assert(ticks == pdMS_TO_TICKS(2000U));
    if (++s_delays > 2U) longjmp(s_monitor_exit, 1);
}
esp_err_t seismic_recorder_get_snapshot(seismic_recorder_snapshot_t *snapshot)
{
    *snapshot = (seismic_recorder_snapshot_t){.running = true, .state = SEISMIC_RECORDER_RECORDING,
        .object_id = "OBJ_0001", .session_id = "S001"};
    if (s_case == 4U && s_delays >= 2U) strcpy(snapshot->session_id, "S002");
    return ESP_OK;
}
esp_err_t seismic_recorder_stop(void) { return ESP_ERR_INVALID_STATE; }
esp_err_t seismic_recorder_stop_session(const char *object_id, const char *session_id)
{
    assert(strcmp(object_id, "OBJ_0001") == 0 && strcmp(session_id, "S001") == 0);
    ++s_stops;
    return ESP_OK;
}
esp_err_t nrf_topology_service_get_snapshot(nrf_topology_snapshot_t *snapshot)
{ (void)snapshot; return ESP_ERR_INVALID_STATE; }
esp_err_t nrf_topology_service_get_sensor_snapshot(uint8_t channel, nrf_remote_sensor_cache_t *snapshot)
{ (void)channel; (void)snapshot; return ESP_ERR_INVALID_STATE; }
esp_err_t nrf_topology_service_request_all_sensor_refresh(void) { return ESP_ERR_INVALID_STATE; }
esp_err_t nrf_topology_service_request_safety_refresh(uint32_t ticket) { s_ticket = ticket; return ESP_OK; }
esp_err_t nrf_topology_service_get_safety_sample(uint8_t channel, uint32_t ticket, nrf_remote_sensor_cache_t *cache)
{
    assert(ticket != 0U && ticket == s_ticket);
    if (channel != 2U || (s_case == 6U && s_delays == 2U)) return ESP_ERR_INVALID_STATE;
    const bool baseline = s_delays == 1U;
    *cache = (nrf_remote_sensor_cache_t){.identity_valid = true, .topology_current = true,
        .response_valid = true, .source_boot_id = 17U,
        .identity = {.node_id = 3U, .hardware_id_length = 1U, .hardware_id = {9U}},
        .sensor = {.sample_complete_uptime_ms = 2000U * s_delays,
            .valid_mask = NRF_UPSTREAM_SENSOR_VALID_ENV | NRF_UPSTREAM_SENSOR_VALID_IMU,
            .altitude_mm = baseline ? 5000 : 7000},
        .esp_receipt_uptime_ms = 2000U * s_delays, .env_receipt_uptime_ms = 2000U * s_delays};
    if (s_case == 2U && !baseline) {
        cache->sensor.valid_mask &= ~NRF_UPSTREAM_SENSOR_VALID_ENV;
        cache->sensor.altitude_mm = 0;
    }
    if (s_case == 3U && !baseline) {
        cache->sensor.valid_mask &= ~NRF_UPSTREAM_SENSOR_VALID_ENV;
        for (unsigned a = 0U; a < 3U; ++a) cache->sensor.accel_mg[a] = 301;
    }
    if (s_case == 5U && !baseline) cache->identity.hardware_id[0] = 8U;
    if (s_case == 7U && !baseline) cache->sensor.sample_complete_uptime_ms = 1000U;
    if (s_case == 8U && !baseline) cache->env_receipt_uptime_ms -= 2000U;
    return ESP_OK;
}

int main(void)
{
    assert(nrf_emergency_stop_monitor_start() == ESP_OK);
    assert(s_caps_attempts == 1U && s_captured_task != NULL);
    assert(s_before_task_stages == 1U && s_task_failed_stages == 0U);
    s_fail_caps = true;
    assert(nrf_emergency_stop_monitor_start() == ESP_ERR_NO_MEM);
    assert(s_caps_attempts == 2U);
    assert(s_before_task_stages == 2U && s_task_failed_stages == 1U);
    s_fail_caps = false;
    assert(nrf_emergency_stop_monitor_start() == ESP_OK);
    assert(s_caps_attempts == 3U && s_captured_task != NULL);
    assert(s_before_task_stages == 3U && s_task_failed_stages == 1U);
    for (s_case = 1U; s_case <= 8U; ++s_case) {
        s_delays = s_stops = 0U;
        if (setjmp(s_monitor_exit) == 0) s_captured_task(NULL);
        assert(s_stops == ((s_case == 1U || s_case == 3U) ? 1U : 0U));
    }
    return 0;
}

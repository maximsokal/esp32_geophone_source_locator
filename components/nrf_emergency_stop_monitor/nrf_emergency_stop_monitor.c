#include "nrf_emergency_stop_monitor.h"

#include <stdio.h>
#include <string.h>

#include "app_task_config.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"
#include "nrf_emergency_stop_policy.h"
#include "nrf_topology_service.h"
#include "runtime_observability.h"
#include "seismic_recorder.h"

#define NRF_EMERGENCY_STOP_MONITOR_ACTIVE_PERIOD_MS 2000U
#define NRF_EMERGENCY_STOP_MONITOR_IDLE_PERIOD_MS   1000U


static const char *TAG = "NRF_ESTOP";


typedef struct {
    nrf_emergency_stop_channel_sample_t baseline;
    uint64_t last_sample_ms;
    uint32_t boot_id;
    uint8_t node_id;
    uint8_t hardware_id_length;
    uint8_t hardware_id[NRF_UPSTREAM_PROTOCOL_HW_ID_MAX];
} safety_channel_t;

static bool recording_is_active(const seismic_recorder_snapshot_t *recorder)
{
    return recorder->running && recorder->state == SEISMIC_RECORDER_RECORDING &&
        recorder->object_id[0] != '\0' && recorder->session_id[0] != '\0';
}

static bool same_recording(const seismic_recorder_snapshot_t *a,
                           const seismic_recorder_snapshot_t *b)
{
    return strcmp(a->object_id, b->object_id) == 0 && strcmp(a->session_id, b->session_id) == 0;
}

static bool channel_triggered(safety_channel_t *channel, const nrf_remote_sensor_cache_t *cache)
{
    const nrf_topology_node_snapshot_t *identity = &cache->identity;
    const uint64_t sample_ms = cache->sensor.sample_complete_uptime_ms;
    if (sample_ms == 0U || !cache->response_valid || !cache->topology_current || !cache->identity_valid ||
        identity->hardware_id_length == 0U || identity->hardware_id_length > sizeof(channel->hardware_id)) {
        return false;
    }
    if (channel->node_id != identity->node_id || channel->boot_id != cache->source_boot_id ||
        channel->hardware_id_length != identity->hardware_id_length ||
        memcmp(channel->hardware_id, identity->hardware_id, identity->hardware_id_length) != 0) {
        *channel = (safety_channel_t){
            .node_id = identity->node_id, .boot_id = cache->source_boot_id,
            .hardware_id_length = identity->hardware_id_length,
        };
        memcpy(channel->hardware_id, identity->hardware_id, identity->hardware_id_length);
    }
    if (sample_ms <= channel->last_sample_ms) return false;
    channel->last_sample_ms = sample_ms;

    const uint32_t valid = cache->sensor.valid_mask & ~cache->sensor.fault_mask;
    nrf_emergency_stop_channel_sample_t current = {
        .env_valid = (valid & NRF_UPSTREAM_SENSOR_VALID_ENV) != 0U &&
            cache->env_receipt_uptime_ms == cache->esp_receipt_uptime_ms,
        .imu_valid = (valid & NRF_UPSTREAM_SENSOR_VALID_IMU) != 0U,
        .altitude_mm = cache->sensor.altitude_mm,
    };
    memcpy(current.accel_mg, cache->sensor.accel_mg, sizeof(current.accel_mg));
    if (nrf_emergency_stop_channel_triggered(&channel->baseline, &current)) return true;
    if (current.env_valid && !channel->baseline.env_valid) {
        channel->baseline.altitude_mm = current.altitude_mm;
        channel->baseline.env_valid = true;
    }
    if (current.imu_valid && !channel->baseline.imu_valid) {
        memcpy(channel->baseline.accel_mg, current.accel_mg, sizeof(current.accel_mg));
        channel->baseline.imu_valid = true;
    }
    return false;
}

static void monitor_task(void *argument)
{
    (void)argument;
    uint32_t ticket = 0U;
    seismic_recorder_snapshot_t active_session = {0};
    safety_channel_t channels[NRF_TOPOLOGY_REMOTE_COUNT] = {0};

    for (;;) {
        seismic_recorder_snapshot_t recorder;
        if (seismic_recorder_get_snapshot(&recorder) != ESP_OK || !recording_is_active(&recorder)) {
            (void)nrf_topology_service_request_safety_refresh(0U);
            active_session.session_id[0] = '\0';
            vTaskDelay(pdMS_TO_TICKS(NRF_EMERGENCY_STOP_MONITOR_IDLE_PERIOD_MS));
            continue;
        }

        if (!same_recording(&active_session, &recorder)) {
            memset(channels, 0, sizeof(channels));
            active_session = recorder;
        }

        if (++ticket == 0U) ++ticket;
        (void)nrf_topology_service_request_safety_refresh(ticket);
        vTaskDelay(pdMS_TO_TICKS(NRF_EMERGENCY_STOP_MONITOR_ACTIVE_PERIOD_MS));

        seismic_recorder_snapshot_t current_session;
        if (seismic_recorder_get_snapshot(&current_session) != ESP_OK ||
            !recording_is_active(&current_session) || !same_recording(&active_session, &current_session)) {
            (void)nrf_topology_service_request_safety_refresh(0U);
            continue;
        }

        for (uint8_t channel = 0U; channel < NRF_TOPOLOGY_REMOTE_COUNT; ++channel) {
            nrf_remote_sensor_cache_t sample;
            if (nrf_topology_service_get_safety_sample(channel, ticket, &sample) != ESP_OK ||
                !channel_triggered(&channels[channel], &sample)) continue;

            /* The recorder compares the object and session while holding its own stop lock. */
            if (seismic_recorder_stop_session(active_session.object_id, active_session.session_id) == ESP_OK) {
                ESP_LOGE(TAG, "EMERGENCY STOP: pod channel=%u moved; stopping whole recording object=%s session=%s",
                         (unsigned)channel, active_session.object_id, active_session.session_id);
            }
            (void)nrf_topology_service_request_safety_refresh(0U);
            break;
        }
    }
}

esp_err_t nrf_emergency_stop_monitor_start(void)
{
    TaskHandle_t task = NULL;
    runtime_observability_log_memory("estop_before_task_create");
    const BaseType_t created = xTaskCreatePinnedToCoreWithCaps(
        monitor_task,
        "nrf_estop_monitor",
        APP_TASK_STACK_NRF_ESTOP_MONITOR,
        NULL,
        APP_TASK_PRIORITY_NRF_ESTOP_MONITOR,
        &task,
        APP_TASK_CORE_SERVICES,
        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT
    );
    if (created != pdPASS) {
        runtime_observability_log_memory("estop_task_create_failed");
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "Emergency stop monitor started on core=%d stack_bytes=%u stack_caps=spiram|8bit",
             APP_TASK_CORE_SERVICES, (unsigned)APP_TASK_STACK_NRF_ESTOP_MONITOR);
    return ESP_OK;
}

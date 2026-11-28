#include "app_pod_status_bridge.h"
#include "app_pod_status_inventory_policy.h"
#include "app_build_identity.h"
#include "app_shutdown.h"
#include "app_startup.h"
#include "app_startup_module_policy.h"
#include "main_barometer.h"
#include "board_config.h"
#include "device_status.h"
#include "hw_inventory.h"
#include "ina3221_monitor.h"
#include "nrf_emergency_stop_monitor.h"
#include "nrf_topology_service.h"
#include "pb2_uart_bridge.h"
#include "sdkconfig.h"

#if CONFIG_APP_TEST_STARTUP_HEAP_PRESSURE
#include "app_test_startup_heap.h"
#endif
#if CONFIG_APP_TEST_RECORDING_SCENARIO
#include "app_test_recording.h"
#endif

#include "esp_log.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"


static const char *TAG =
    "APP";

#define APP_MAIN_TOPOLOGY_PROBE_WAIT_MS 2000U


static void app_main_report_topology_inventory(esp_err_t topology_start_err)
{
    const TickType_t started = xTaskGetTickCount();
    const TickType_t wait_ticks = pdMS_TO_TICKS(APP_MAIN_TOPOLOGY_PROBE_WAIT_MS);
    const TickType_t poll_ticks = pdMS_TO_TICKS(10U);
    bool topology_resolved = topology_start_err != ESP_OK;
    bool power_monitor_resolved = false;

    while (
        (TickType_t)(xTaskGetTickCount() - started) < wait_ticks &&
        (!topology_resolved || !power_monitor_resolved)
    ) {
        if (!topology_resolved) {
            nrf_topology_snapshot_t snapshot;
            if (nrf_topology_service_get_snapshot(&snapshot) == ESP_OK) {
                topology_resolved =
                    app_pod_status_bridge_report_topology_inventory(&snapshot);
            }
        }

        if (!power_monitor_resolved) {
            ina3221_monitor_rail_t rail;
            const esp_err_t rail_err =
                ina3221_monitor_get_rail(
                    INA3221_MONITOR_RAIL_BATTERY,
                    &rail);

            if (rail_err == ESP_OK && rail.available) {
                power_monitor_resolved = true;
                /* The monitor exposes invalid samples without distinguishing
                 * a missing INA3221 from a device fault to the main component. */
                hw_inventory_report(
                    HW_MODULE_POWER_MONITOR,
                    rail.valid ? HW_STATE_PRESENT : HW_STATE_ABSENT,
                    rail.valid ? "first sample ok" : "no valid sample");

                device_status_snapshot_t status;
                if (device_status_get_snapshot(&status) == ESP_OK) {
                    const device_main_status_t *main_status = &status.main;
                    const app_startup_barometer_verdict_t verdict =
                        app_startup_barometer_inventory(
                            main_barometer_polling_requested(),
                            main_status->bmp280_present,
                            main_status->bmp280_present && main_status->bmp280_valid);
                    hw_inventory_report(HW_MODULE_BAROMETER, verdict.state, verdict.reason);
                }
            }
        }

        if (topology_resolved && power_monitor_resolved) {
            break;
        }

        const TickType_t elapsed =
            (TickType_t)(xTaskGetTickCount() - started);
        if (elapsed >= wait_ticks) {
            break;
        }

        const TickType_t remaining_ticks = wait_ticks - elapsed;
        vTaskDelay(poll_ticks < remaining_ticks ? poll_ticks : remaining_ticks);
    }

    hw_inventory_log_summary();

    hw_module_id_t first_missing = HW_MODULE_COUNT;
    if (hw_inventory_required_missing(&first_missing)) {
        ESP_LOGW(
            TAG,
            "BOOT_DEGRADED required module missing: %s",
            hw_inventory_module_name(first_missing));
    }
}


#if CONFIG_PB2_UART_BRIDGE_ENABLE
#include "localization_run_record.h"
#include "localization_run_store.h"
#include "seismic_recorder.h"
#include <string.h>

static char s_pb2_active_obj_id[SEISMIC_RECORDER_OBJECT_ID_SIZE] = {0};
static char s_pb2_active_sess_id[SEISMIC_RECORDER_SESSION_ID_SIZE] = {0};
static uint32_t s_pb2_last_geom_rev = 0U;

static uint32_t pb2_fnv1a_u32(const char *s)
{
    uint32_t h = 2166136261U;
    if (s == NULL) return 2U;
    while (*s != '\0') {
        h ^= (uint8_t)(*s++);
        h *= 16777619U;
    }
    return (h < 2U) ? 2U : h;
}

static void pb2_bridge_on_localization(const pb2_localization_result_t *res, void *ctx)
{
    (void)ctx;
    if (res == NULL || res->valid == 0U) {
        return;
    }
    /* Persist into existing localization_run_store state provider (NEVER overwrite pod/geophone positions!) */
    if (s_pb2_active_obj_id[0] != '\0' && s_pb2_active_sess_id[0] != '\0') {
        localization_run_record_t rec;
        memset(&rec, 0, sizeof(rec));
        rec.schema_version = LOCALIZATION_RUN_SCHEMA_VERSION;
        snprintf(rec.object_id, sizeof(rec.object_id), "%s", s_pb2_active_obj_id);
        snprintf(rec.session_id, sizeof(rec.session_id), "%s", s_pb2_active_sess_id);
        snprintf(rec.method_name, sizeof(rec.method_name), "%s", "pb2_pru1_tdoa");
        rec.method_version = 1U;
        rec.kind = LOCALIZATION_RUN_KIND_INDIVIDUAL_METHOD;
        rec.channel_mask_used = 0x0FU;
        rec.dimensionality = LOCALIZATION_DIMENSIONALITY_CAPABLE_3D;
        rec.geometry_computed_at_ms = res->geometry_revision;
        rec.solved = true;
        rec.converged = true;
        rec.iterations = res->iterations;
        rec.rms_residual_us = (double)res->rms_residual_us;
        rec.source_position.x_m = (double)res->source_x_m;
        rec.source_position.y_m = (double)res->source_y_m;
        rec.source_position.z_m = (double)res->source_z_m;
        (void)localization_run_store_write(rec.object_id, rec.session_id, &rec);
    }
    ESP_LOGI(TAG, "PB2_LOC epoch=%lu geom_rev=%lu pos=(%.2f, %.2f, %.2f)m rms=%.1fus",
             (unsigned long)res->session_epoch,
             (unsigned long)res->geometry_revision,
             res->source_x_m, res->source_y_m, res->source_z_m, res->rms_residual_us);
}

static void pb2_bridge_publish_active_geometry(bool force_send)
{
    seismic_recorder_snapshot_t rsnap;
    if (seismic_recorder_get_snapshot(&rsnap) != ESP_OK || rsnap.session_id[0] == '\0') {
        return;
    }

    object_store_geometry_t ogeom;
    seismic_recorder_localization_geometry_source_t gsrc =
        SEISMIC_RECORDER_LOCALIZATION_GEOMETRY_CHANNEL_SOUNDING;
    if (seismic_recorder_read_session_localization_geometry(
            rsnap.object_id, rsnap.session_id, &ogeom, &gsrc, NULL) != ESP_OK) {
        return;
    }

    uint64_t max_computed_ms = 0ULL;
    for (size_t p = 0U; p < OBJECT_STORE_POD_COUNT; ++p) {
        if (ogeom.pods[p].computed_at_ms > max_computed_ms) {
            max_computed_ms = ogeom.pods[p].computed_at_ms;
        }
    }
    const uint32_t sess_epoch = pb2_fnv1a_u32(rsnap.session_id);
    const uint32_t geom_rev = (uint32_t)(max_computed_ms & 0xFFFFFFFFULL);
    const bool session_changed = (strcmp(s_pb2_active_sess_id, rsnap.session_id) != 0);
    const bool geom_changed = (geom_rev != s_pb2_last_geom_rev);

    if (!force_send && !session_changed && !geom_changed) {
        return;
    }

    snprintf(s_pb2_active_obj_id, sizeof(s_pb2_active_obj_id), "%s", rsnap.object_id);
    snprintf(s_pb2_active_sess_id, sizeof(s_pb2_active_sess_id), "%s", rsnap.session_id);
    s_pb2_last_geom_rev = geom_rev;
    pb2_uart_bridge_set_epochs(0U, sess_epoch);

    pb2_geometry_update_t g;
    memset(&g, 0, sizeof(g));
    g.session_epoch = sess_epoch;
    g.geometry_revision = (geom_rev != 0U) ? geom_rev : 1U;
    g.geometry_source = (gsrc == SEISMIC_RECORDER_LOCALIZATION_GEOMETRY_CHANNEL_SOUNDING)
        ? PB2_GEOMETRY_SRC_BLE_CS
        : PB2_GEOMETRY_SRC_APRILTAG_3D;
    g.sensor_count = 4U;
    g.propagation_speed_mps = 1000.0f;

    /* MAIN (origin 0,0,0) + 3 remote pods */
    size_t valid_count = 1U;
    g.channel_to_sensor[0] = 0U;
    for (size_t p = 0U; p < 3U && p < OBJECT_STORE_POD_COUNT; ++p) {
        g.channel_to_sensor[p + 1U] = (uint8_t)(p + 1U);
        if (ogeom.pods[p].computed) {
            g.sensor_positions_m[p + 1U][0] = (float)ogeom.pods[p].x_mm * 0.001f;
            g.sensor_positions_m[p + 1U][1] = (float)ogeom.pods[p].y_mm * 0.001f;
            g.sensor_positions_m[p + 1U][2] = (float)ogeom.pods[p].z_mm * 0.001f;
            ++valid_count;
        }
    }
    g.valid = (valid_count == 4U) ? 1U : 0U;
    if (pb2_uart_bridge_send_geometry_update(&g) == ESP_OK) {
        pb2_uart_bridge_clear_reconnect_flag();
    }
}

static void pb2_uart_bridge_task(void *arg)
{
    (void)arg;
    (void)pb2_uart_bridge_send_hello();
    uint32_t hb_ticks = 0U;
    for (;;) {
        const uint64_t now_ms = (uint64_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
        pb2_uart_bridge_tick(now_ms);
        (void)pb2_uart_bridge_poll_once();

        pb2_uart_bridge_stats_t bstats;
        pb2_uart_bridge_get_stats(&bstats);
        pb2_bridge_publish_active_geometry(bstats.reconnect_pending_geometry);

        if (++hb_ticks >= 50U) {
            hb_ticks = 0U;
            (void)pb2_uart_bridge_send_heartbeat(now_ms);
        }
        vTaskDelay(pdMS_TO_TICKS(20U));
    }
}
#endif

void app_main(void)
{
    ESP_ERROR_CHECK(board_gpio_isr_service_install());
    ESP_LOGI(TAG, "ISR service owner: board_config (IRAM)");

    ESP_LOGI(
        TAG,
        "ESP32 Geophone Source Locator"
    );
    /* Not the ESP-IDF "App version" line above: that one stays stale across incremental builds (CS-IDENTITY-01). */
    ESP_LOGI(TAG, "FW_IDENTITY %s", app_build_identity);

    app_startup_run();

#if CONFIG_APP_TEST_STARTUP_HEAP_PRESSURE
    (void)app_test_startup_heap_prepare();
#endif

    /*
     * Topology discovery is deliberately outside app_startup_run(): the local
     * TFT/keypad interactive boundary and startup timing are already complete.
     * The service itself is asynchronous and optional during hardware bring-up.
     */
    const esp_err_t topology_err =
        nrf_topology_service_start();
#if CONFIG_APP_TEST_STARTUP_HEAP_PRESSURE
    ESP_LOGI(TAG, "TEST_STARTUP_HEAP service=topology result=%s", esp_err_to_name(topology_err));
#endif
    if (topology_err != ESP_OK) {
        ESP_LOGW(
            TAG,
            "nRF topology service unavailable: %s",
            esp_err_to_name(topology_err)
        );
    }

    /*
     * Whole-object emergency-stop watch (MAX-118): reads the same topology
     * sensor cache, so it is started right after that service, also
     * non-fatal to boot.
     */
    const esp_err_t estop_err =
        nrf_emergency_stop_monitor_start();
#if CONFIG_APP_TEST_STARTUP_HEAP_PRESSURE
    ESP_LOGI(TAG, "TEST_STARTUP_HEAP service=estop result=%s", esp_err_to_name(estop_err));
#endif
    if (estop_err != ESP_OK) {
        ESP_LOGW(
            TAG,
            "nRF emergency-stop monitor unavailable: %s",
            esp_err_to_name(estop_err)
        );
    }

    /*
     * MAX-118: surface the barometer data nrf_topology_service already
     * caches (MAX-114) through device_status, so the Measurements screen and
     * Web status API have live per-pod altitude to show. Non-fatal like the
     * other topology-cache consumers above.
     */
    const esp_err_t pod_status_bridge_err =
        app_pod_status_bridge_start();
#if CONFIG_APP_TEST_STARTUP_HEAP_PRESSURE
    ESP_LOGI(TAG, "TEST_STARTUP_HEAP service=pod_bridge result=%s", esp_err_to_name(pod_status_bridge_err));
    app_test_startup_heap_release();
#endif
    if (pod_status_bridge_err != ESP_OK) {
        ESP_LOGW(
            TAG,
            "Pod status bridge unavailable: %s",
            esp_err_to_name(pod_status_bridge_err)
        );
    }

#if CONFIG_APP_TEST_RECORDING_SCENARIO
    app_test_recording_scenario_start();
#endif

    app_main_report_topology_inventory(topology_err);

#if CONFIG_PB2_UART_BRIDGE_ENABLE
    if (pb2_uart_bridge_init() == ESP_OK) {
        pb2_uart_bridge_set_localization_callback(pb2_bridge_on_localization, NULL);
        if (xTaskCreate(pb2_uart_bridge_task, "pb2_uart_bridge", 4096U, NULL, 3, NULL) != pdPASS) {
            ESP_LOGW(TAG, "Failed to start pb2_uart_bridge task");
        }
    } else {
        ESP_LOGW(TAG, "pb2_uart_bridge_init failed; continuing standalone");
    }
#endif

    app_shutdown_wait_and_run();
}

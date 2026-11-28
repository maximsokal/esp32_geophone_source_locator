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
static void pb2_bridge_on_localization(const pb2_localization_result_t *res, void *ctx)
{
    (void)ctx;
    if (res == NULL || res->valid == 0U) {
        return;
    }
    /* Publish PB2 localization summary into existing device_status state provider */
    (void)device_status_set_pod_local_position(0U, res->source_x_m, res->source_y_m, true);
    ESP_LOGI(TAG, "PB2_LOC epoch=%lu pos=(%.2f, %.2f, %.2f)m rms=%.1fus",
             (unsigned long)res->session_epoch,
             res->source_x_m, res->source_y_m, res->source_z_m, res->rms_residual_us);
}

static void pb2_uart_bridge_task(void *arg)
{
    (void)arg;
    (void)pb2_uart_bridge_send_hello();
    uint32_t hb_ticks = 0U;
    for (;;) {
        (void)pb2_uart_bridge_poll_once();
        if (++hb_ticks >= 50U) {
            hb_ticks = 0U;
            (void)pb2_uart_bridge_send_heartbeat((uint64_t)(xTaskGetTickCount() * portTICK_PERIOD_MS));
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

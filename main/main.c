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
#include "power_control.h"
#include "pb2_debug_bridge.h"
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
#if CONFIG_PB2_REMOTE_STORAGE
#include "freertos/queue.h"
#include "freertos/idf_additions.h"
#include "esp_heap_caps.h"
#endif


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
#include "cJSON.h"
#include "localization_config.h"
#include "localization_run_record.h"
#include "localization_run_store.h"
#include "object_store.h"
#include "pb2_bridge_policy.h"
#include "localization_search_volume.h"
#include "seismic_recorder_search_volume.h"
#include "seismic_recorder.h"
#include <string.h>
#if CONFIG_PB2_REMOTE_STORAGE
#include "app_pb2_live_localization.h"
#include "esp_timer.h"
#endif

static char s_pb2_active_obj_id[SEISMIC_RECORDER_OBJECT_ID_SIZE] = {0};
static char s_pb2_active_sess_id[SEISMIC_RECORDER_SESSION_ID_SIZE] = {0};
static uint32_t s_pb2_sent_geom_rev = 0U;
static uint32_t s_pb2_active_geom_rev = 0U;
/* Issue #50: the search volume of the session PB2 is solving, around the sensor positions sent to it; NONE without a session volume. Only the
 * pb2_uart_bridge task touches it (publishing and the result callback both run there). */
static localization_search_volume_t s_pb2_search_volume;
/* How far above the highest sensor, or from a side or the bottom, still counts as on it. */
#define PB2_SEARCH_TOLERANCE_M 0.5
static uint64_t s_pb2_last_geom_attempt_ms = 0ULL;
static bool s_pb2_had_valid_geom = false;

#if CONFIG_PB2_REMOTE_STORAGE
typedef struct {
    pb2_localization_result_t result;
    uint32_t generation;
} pb2_live_location_t;

static QueueHandle_t s_pb2_location_queue;
static QueueHandle_t s_pb2_geometry_queue;
static QueueHandle_t s_pb2_stats_queue;
static uint32_t s_pb2_active_session_epoch;
static uint64_t s_pb2_active_geometry_time_ms;

static void pb2_bridge_queue_localization(const pb2_localization_result_t *result, void *arg)
{
    (void)arg;
    const pb2_live_location_t entry = { *result, pb2_uart_bridge_rpc_generation() };
    xQueueOverwrite(s_pb2_location_queue, &entry);
}
#endif

static esp_err_t pb2_app_send_geometry(const pb2_geometry_update_t *geom)
{
#if CONFIG_PB2_REMOTE_STORAGE
    return xQueueOverwrite(s_pb2_geometry_queue, geom) == pdPASS ? ESP_OK : ESP_FAIL;
#else
    return pb2_uart_bridge_send_geometry_update(geom);
#endif
}

static void pb2_app_geometry_sent(void)
{
#if !CONFIG_PB2_REMOTE_STORAGE
    pb2_uart_bridge_clear_reconnect_flag();
#endif
}

#define PB2_GEOM_REPUBLISH_COOLDOWN_MS 1000ULL

static float pb2_read_object_propagation_speed_mps(const char *object_id)
{
    if (object_id == NULL || object_id[0] == '\0') {
        return 0.0f;
    }
    char *json = NULL;
    if (object_store_get_calc_settings_json_cached(object_id, &json) != ESP_OK || json == NULL) {
        return 0.0f;
    }
    float speed_mps = 0.0f;
    cJSON *root = cJSON_Parse(json);
    if (root != NULL) {
        localization_calculate_config_t calc_cfg;
        uint32_t budget_ms = 0U;
        if (localization_config_from_json(root, &calc_cfg, &budget_ms) == ESP_OK &&
            calc_cfg.propagation_speed_mps > 0.0) {
            speed_mps = (float)calc_cfg.propagation_speed_mps;
        }
        cJSON_Delete(root);
    }
    cJSON_free(json);
    return speed_mps;
}

static void pb2_bridge_on_localization(const pb2_localization_result_t *res, void *ctx)
{
    pb2_uart_bridge_stats_t bstats;
#if CONFIG_PB2_REMOTE_STORAGE
    const uint32_t generation = *(const uint32_t *)ctx;
    if (generation != pb2_uart_bridge_rpc_generation() ||
        !pb2_live_session_matches(s_pb2_active_obj_id, s_pb2_active_sess_id, res->session_epoch) ||
        res->session_epoch != s_pb2_active_session_epoch || res->geometry_revision != s_pb2_active_geom_rev ||
        xQueuePeek(s_pb2_stats_queue, &bstats, 0) != pdTRUE || !bstats.peer_connected || !bstats.geometry_acked) return;
#else
    (void)ctx;
    pb2_uart_bridge_get_stats(&bstats);
#endif

    pb2_adapted_loc_record_t adapted;
    if (!pb2_bridge_adapt_localization_result(
            s_pb2_active_obj_id,
            s_pb2_active_sess_id,
            bstats.session_epoch,
            bstats.active_geometry_revision,
            res,
            &adapted)) {
        return;
    }

    /* Persist into existing localization_run_store state provider (NEVER overwrite pod/geophone positions!) */
    localization_run_record_t rec;
    memset(&rec, 0, sizeof(rec));
    rec.schema_version = LOCALIZATION_RUN_SCHEMA_VERSION;
    snprintf(rec.object_id, sizeof(rec.object_id), "%s", adapted.object_id);
    snprintf(rec.session_id, sizeof(rec.session_id), "%s", adapted.session_id);
    snprintf(rec.method_name, sizeof(rec.method_name), "%s", adapted.method_name);
    rec.method_version = 1U;
    rec.kind = LOCALIZATION_RUN_KIND_INDIVIDUAL_METHOD;
    rec.channel_mask_used = 0x0FU;
    rec.dimensionality = LOCALIZATION_DIMENSIONALITY_CAPABLE_3D;
#if CONFIG_PB2_REMOTE_STORAGE
    rec.computed_at_ms = (uint64_t)esp_timer_get_time() / 1000U;
    rec.geometry_computed_at_ms = s_pb2_active_geometry_time_ms;
#else
    rec.geometry_computed_at_ms = adapted.geometry_revision;
#endif
    rec.solved = adapted.solved;
    rec.converged = adapted.converged;
    rec.iterations = adapted.iterations;
    rec.rms_residual_us = adapted.rms_residual_us;
    rec.source_position.x_m = adapted.source_x_m;
    rec.source_position.y_m = adapted.source_y_m;
    rec.source_position.z_m = adapted.source_z_m;
    /* PB2 searches without bounds: its position is checked here against the session's search volume before it is kept as a solution. */
    if (s_pb2_search_volume.reference != LOCALIZATION_SEARCH_VOLUME_NONE) {
        bool at_boundary = false;
        const bool admitted = localization_search_volume_admits_result(
            &s_pb2_search_volume, &rec.source_position, PB2_SEARCH_TOLERANCE_M, &at_boundary
        );
        rec.search.expanded = true;
        rec.search.volume_reference = (uint8_t)s_pb2_search_volume.reference;
        rec.search.horizontal_m = (float)s_pb2_search_volume.horizontal_m;
        rec.search.below_m = (float)s_pb2_search_volume.below_m;
        rec.search.at_boundary = admitted && at_boundary;
        if (!admitted) {
            rec.solved = false;
            rec.failure_class = LOCALIZATION_FAILURE_CLASS_MOVE_SENSORS;
            snprintf(rec.rejection_reason, sizeof(rec.rejection_reason), "%s",
                     "PB2 position is outside the session search volume");
            ESP_LOGW(TAG, "PB2_LOC outside the search volume: pos=(%.2f, %.2f, %.2f)m",
                     res->source_x_m, res->source_y_m, res->source_z_m);
        }
    }
#if CONFIG_PB2_REMOTE_STORAGE
    if (pb2_store_live_localization(&rec, res->session_epoch, generation) != ESP_OK) return;
#else
    (void)localization_run_store_write(rec.object_id, rec.session_id, &rec);
#endif

    ESP_LOGI(TAG, "PB2_LOC epoch=%lu geom_rev=%lu pos=(%.2f, %.2f, %.2f)m rms=%.1fus",
             (unsigned long)res->session_epoch,
             (unsigned long)res->geometry_revision,
             res->source_x_m, res->source_y_m, res->source_z_m, res->rms_residual_us);
}

static void pb2_bridge_keep_search_volume(const char *object_id, const char *session_id, const object_store_geometry_t *geometry)
{
    memset(&s_pb2_search_volume, 0, sizeof(s_pb2_search_volume));
    double horizontal_m = 0.0;
    double below_m = 0.0;
    if (seismic_recorder_read_session_search_volume(object_id, session_id, &horizontal_m, &below_m) != ESP_OK) {
        return;
    }
    localization_point3d_t sensors[OBJECT_STORE_POD_COUNT];
    size_t count = 0U;
    for (size_t p = 0U; p < OBJECT_STORE_POD_COUNT; ++p) {
        if (geometry->pods[p].computed) {
            sensors[count++] = (localization_point3d_t) {
                geometry->pods[p].x_mm / 1000.0, geometry->pods[p].y_mm / 1000.0, geometry->pods[p].z_mm / 1000.0,
            };
        }
    }
    if (!localization_search_volume_from_sensors(sensors, count, horizontal_m, below_m, &s_pb2_search_volume)) {
        memset(&s_pb2_search_volume, 0, sizeof(s_pb2_search_volume));
    }
}

static void pb2_bridge_publish_active_geometry(const pb2_uart_bridge_stats_t *bstats, uint64_t now_ms)
{
    const bool force_send = (bstats != NULL && bstats->reconnect_pending_geometry);
    seismic_recorder_snapshot_t rsnap;
    const bool have_snapshot = seismic_recorder_get_snapshot(&rsnap) == ESP_OK;
#if CONFIG_PB2_REMOTE_STORAGE
    const bool active = have_snapshot && pb2_live_session_active(&rsnap);
#else
    const bool active = have_snapshot && rsnap.session_id[0] != '\0';
#endif
    if (!active) {
        if (s_pb2_had_valid_geom) {
            pb2_geometry_update_t inv;
            pb2_bridge_build_geometry_update(
#if CONFIG_PB2_REMOTE_STORAGE
                s_pb2_active_session_epoch,
#else
                (bstats != NULL) ? bstats->session_epoch : 0U,
#endif
                s_pb2_active_geom_rev + 1U,
                PB2_GEOMETRY_SRC_NONE,
                NULL,
                0.0f,
                &inv);
            if (pb2_app_send_geometry(&inv) == ESP_OK) {
                s_pb2_had_valid_geom = false;
                s_pb2_sent_geom_rev = 0U;
                s_pb2_active_geom_rev = 0U;
#if CONFIG_PB2_REMOTE_STORAGE
                s_pb2_active_session_epoch = 0U;
                s_pb2_active_obj_id[0] = '\0';
                s_pb2_active_sess_id[0] = '\0';
                memset(&s_pb2_search_volume, 0, sizeof(s_pb2_search_volume));
#endif
                pb2_app_geometry_sent();
            }
        }
        return;
    }

#if CONFIG_PB2_REMOTE_STORAGE
    static uint64_t last_geometry_read_ms;
    static uint32_t last_geometry_epoch;
    const bool same_session = last_geometry_epoch == rsnap.remote_session_epoch;
    if (same_session &&
        (now_ms - last_geometry_read_ms < PB2_GEOM_REPUBLISH_COOLDOWN_MS ||
         (!force_send && bstats != NULL && bstats->geometry_acked))) {
        return;
    }
    last_geometry_read_ms = now_ms;
    last_geometry_epoch = rsnap.remote_session_epoch;
#endif

    object_store_geometry_t ogeom;
    seismic_recorder_localization_geometry_source_t gsrc =
        SEISMIC_RECORDER_LOCALIZATION_GEOMETRY_CHANNEL_SOUNDING;
    if (seismic_recorder_read_session_localization_geometry(
            rsnap.object_id, rsnap.session_id, &ogeom, &gsrc, NULL) != ESP_OK) {
        if (s_pb2_had_valid_geom) {
            pb2_geometry_update_t inv;
            pb2_bridge_build_geometry_update(
#if CONFIG_PB2_REMOTE_STORAGE
                rsnap.remote_session_epoch,
#else
                pb2_bridge_derive_session_epoch(rsnap.session_id),
#endif
                s_pb2_active_geom_rev + 1U,
                PB2_GEOMETRY_SRC_NONE,
                NULL,
                0.0f,
                &inv);
            if (pb2_app_send_geometry(&inv) == ESP_OK) {
                s_pb2_had_valid_geom = false;
                s_pb2_sent_geom_rev = 0U;
                s_pb2_active_geom_rev = 0U;
                pb2_app_geometry_sent();
            }
        }
        return;
    }

    uint64_t max_computed_ms = 0ULL;
    pb2_pod_geom_input_t pods[PB2_PROTO_CHANNEL_COUNT];
    for (size_t p = 0U; p < OBJECT_STORE_POD_COUNT && p < PB2_PROTO_CHANNEL_COUNT; ++p) {
        pods[p].computed = ogeom.pods[p].computed;
        pods[p].x_mm = ogeom.pods[p].x_mm;
        pods[p].y_mm = ogeom.pods[p].y_mm;
        pods[p].z_mm = ogeom.pods[p].z_mm;
        pods[p].computed_at_ms = ogeom.pods[p].computed_at_ms;
        if (ogeom.pods[p].computed_at_ms > max_computed_ms) {
            max_computed_ms = ogeom.pods[p].computed_at_ms;
        }
    }

#if CONFIG_PB2_REMOTE_STORAGE
    const uint32_t sess_epoch = rsnap.remote_session_epoch;
    const uint32_t raw_rev = (uint32_t)max_computed_ms ^ (bstats != NULL ? bstats->boot_epoch : 0U);
#else
    const uint32_t sess_epoch = pb2_bridge_derive_session_epoch(rsnap.session_id);
    const uint32_t raw_rev = (uint32_t)max_computed_ms;
#endif
    const uint32_t geom_rev = (raw_rev != 0U) ? raw_rev : 1U;
    const float speed_mps = pb2_read_object_propagation_speed_mps(rsnap.object_id);
    const pb2_geometry_source_t wire_src =
        (gsrc == SEISMIC_RECORDER_LOCALIZATION_GEOMETRY_CHANNEL_SOUNDING)
            ? PB2_GEOMETRY_SRC_BLE_CS
            : PB2_GEOMETRY_SRC_APRILTAG_3D;

    pb2_geometry_update_t g;
    pb2_bridge_build_geometry_update(sess_epoch, geom_rev, wire_src, pods, speed_mps, &g);

    const bool session_changed = strcmp(s_pb2_active_sess_id, rsnap.session_id) != 0 ||
                                 strcmp(s_pb2_active_obj_id, rsnap.object_id) != 0
#if CONFIG_PB2_REMOTE_STORAGE
                                 || s_pb2_active_session_epoch != sess_epoch
#endif
                                 ;
    const bool geom_changed = (geom_rev != s_pb2_sent_geom_rev);
    const bool acked = (bstats != NULL && bstats->geometry_acked &&
                        bstats->active_geometry_revision == geom_rev);
    const bool pending = (bstats != NULL && bstats->geometry_pending);

    if (g.valid == 0U) {
        if (s_pb2_had_valid_geom) {
            if (pb2_app_send_geometry(&g) == ESP_OK) {
                s_pb2_had_valid_geom = false;
                s_pb2_sent_geom_rev = 0U;
                s_pb2_active_geom_rev = 0U;
                pb2_app_geometry_sent();
            }
        }
        return;
    }

    if (!pb2_bridge_should_publish_geometry(
            force_send,
            session_changed,
            geom_changed,
            acked,
            pending,
            now_ms,
            s_pb2_last_geom_attempt_ms,
            PB2_GEOM_REPUBLISH_COOLDOWN_MS)) {
        return;
    }

    snprintf(s_pb2_active_obj_id, sizeof(s_pb2_active_obj_id), "%s", rsnap.object_id);
    snprintf(s_pb2_active_sess_id, sizeof(s_pb2_active_sess_id), "%s", rsnap.session_id);
    pb2_bridge_keep_search_volume(rsnap.object_id, rsnap.session_id, &ogeom);
#if CONFIG_PB2_REMOTE_STORAGE
    if (!pb2_live_session_matches(rsnap.object_id, rsnap.session_id, sess_epoch)) return;
#else
    pb2_uart_bridge_set_epochs(0U, sess_epoch);
#endif
    s_pb2_last_geom_attempt_ms = now_ms;

    if (pb2_app_send_geometry(&g) == ESP_OK) {
        s_pb2_sent_geom_rev = geom_rev;
        s_pb2_active_geom_rev = geom_rev;
        s_pb2_had_valid_geom = true;
#if CONFIG_PB2_REMOTE_STORAGE
        s_pb2_active_session_epoch = sess_epoch;
        s_pb2_active_geometry_time_ms = max_computed_ms;
#endif
        pb2_app_geometry_sent();
    }
}

static void pb2_uart_bridge_task(void *arg)
{
    (void)arg;
    (void)pb2_uart_bridge_send_hello();
    TickType_t last_heartbeat = xTaskGetTickCount();
#if CONFIG_PB2_REMOTE_STORAGE
    bool geometry_pending = false;
    pb2_geometry_update_t geometry;
#endif
    for (;;) {
        const uint64_t now_ms = (uint64_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
        pb2_uart_bridge_tick(now_ms);
        (void)pb2_uart_bridge_service_pending_shutdown_request();
        (void)pb2_uart_bridge_poll_once();

        pb2_uart_bridge_stats_t bstats;
        pb2_uart_bridge_get_stats(&bstats);
#if CONFIG_PB2_REMOTE_STORAGE
        if (pb2_uart_bridge_service_hello()) app_startup_notify_remote_storage();
#else
        if (bstats.reconnect_pending_hello) {
            if (pb2_uart_bridge_send_hello() == ESP_OK) {
                pb2_uart_bridge_clear_reconnect_hello_flag();
            }
        }
#endif
#if CONFIG_PB2_REMOTE_STORAGE
        xQueueOverwrite(s_pb2_stats_queue, &bstats);
        if (xQueueReceive(s_pb2_geometry_queue, &geometry, 0) == pdTRUE) geometry_pending = true;
        if (geometry_pending && geometry.valid) {
            seismic_recorder_snapshot_t snapshot;
            if (seismic_recorder_get_snapshot(&snapshot) != ESP_OK || !pb2_live_session_active(&snapshot) ||
                snapshot.remote_session_epoch != geometry.session_epoch) {
                geometry_pending = false;
            }
        }
        if (geometry_pending && bstats.peer_connected && !power_control_is_shutdown_requested()) {
            pb2_uart_bridge_set_epochs(0U, geometry.session_epoch);
            if (pb2_uart_bridge_send_geometry_update(&geometry) == ESP_OK) {
                pb2_uart_bridge_clear_reconnect_flag();
                geometry_pending = false;
            }
        }
#else
        pb2_bridge_publish_active_geometry(&bstats, now_ms);
#endif

        const TickType_t tick = xTaskGetTickCount();
        if (tick - last_heartbeat >= pdMS_TO_TICKS(PB2_HELLO_INTERVAL_MS)) {
            last_heartbeat = tick;
            (void)pb2_uart_bridge_send_heartbeat(now_ms);
        }
#if CONFIG_PB2_REMOTE_STORAGE
        pb2_uart_bridge_service_rpc();
        vTaskDelay(1U);
#else
        vTaskDelay(pdMS_TO_TICKS(20U));
#endif
    }
}

#if CONFIG_PB2_REMOTE_STORAGE
static void pb2_policy_task(void *arg)
{
    (void)arg;
    for (;;) {
        pb2_live_location_t location;
        const bool has_location = xQueueReceive(s_pb2_location_queue, &location, pdMS_TO_TICKS(50U)) == pdTRUE;
        pb2_uart_bridge_log_diagnostics();
        if (power_control_is_shutdown_requested()) continue;
        if (has_location) {
            pb2_bridge_on_localization(&location.result, &location.generation);
        }
        pb2_uart_bridge_stats_t stats;
        if (xQueuePeek(s_pb2_stats_queue, &stats, 0) == pdTRUE) {
            pb2_bridge_publish_active_geometry(&stats, (uint64_t)xTaskGetTickCount() * portTICK_PERIOD_MS);
        }
    }
}
#endif
#endif

void app_main(void)
{
#if CONFIG_PB2_DEBUG_BRIDGE
    const esp_err_t debug_bridge_err = pb2_debug_bridge_start();
    if (debug_bridge_err != ESP_OK) {
        ESP_LOGW(TAG, "PocketBeagle debug bridge unavailable: %s", esp_err_to_name(debug_bridge_err));
    }
#endif
    ESP_ERROR_CHECK(board_gpio_isr_service_install());
    ESP_LOGI(TAG, "ISR service owner: board_config (IRAM)");

    ESP_LOGI(
        TAG,
        "ESP32 Geophone Source Locator"
    );
    /* Not the ESP-IDF "App version" line above: that one stays stale across incremental builds (CS-IDENTITY-01). */
    ESP_LOGI(TAG, "FW_IDENTITY %s", app_build_identity);

#if CONFIG_PB2_REMOTE_STORAGE
    s_pb2_location_queue = xQueueCreate(1, sizeof(pb2_live_location_t));
    s_pb2_geometry_queue = xQueueCreate(1, sizeof(pb2_geometry_update_t));
    s_pb2_stats_queue = xQueueCreate(1, sizeof(pb2_uart_bridge_stats_t));
    bool usb_started = false;
    if (s_pb2_location_queue && s_pb2_geometry_queue && s_pb2_stats_queue &&
        pb2_uart_bridge_init() == ESP_OK) {
        pb2_uart_bridge_set_localization_callback(pb2_bridge_queue_localization, NULL);
        usb_started = xTaskCreate(pb2_uart_bridge_task, "pb2_usb", 4096U, NULL, 3, NULL) == pdPASS;
        if (!usb_started) {
            pb2_uart_bridge_set_localization_callback(NULL, NULL);
            pb2_uart_bridge_deinit();
        }
    }
    if (!usb_started) {
        if (s_pb2_location_queue) vQueueDelete(s_pb2_location_queue);
        if (s_pb2_geometry_queue) vQueueDelete(s_pb2_geometry_queue);
        if (s_pb2_stats_queue) vQueueDelete(s_pb2_stats_queue);
        ESP_LOGE(TAG, "PocketBeagle USB is unavailable");
    }
#endif
    app_startup_run();

#if CONFIG_APP_TEST_STARTUP_HEAP_PRESSURE
    (void)app_test_startup_heap_prepare();
#endif

    /*
     * Start sensor discovery asynchronously. The standalone UI is already up;
     * on PB2, discovery runs in parallel with Linux and storage bring-up.
     */
#if CONFIG_APP_SPLIT_SENSOR_I2C
    const esp_err_t barometer_err = main_barometer_worker_start();
    if (barometer_err != ESP_OK) {
        ESP_LOGW(TAG, "Enclosure barometer unavailable: %s", esp_err_to_name(barometer_err));
    }
#endif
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

#if CONFIG_PB2_REMOTE_STORAGE
    if (usb_started && xTaskCreateWithCaps(pb2_policy_task, "pb2_policy", 4096U, NULL, 3,
                                          NULL, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        ESP_LOGE(TAG, "PocketBeagle localization task unavailable");
    }
#elif CONFIG_PB2_UART_BRIDGE_ENABLE
    if (pb2_uart_bridge_init() == ESP_OK) {
        pb2_uart_bridge_set_localization_callback(pb2_bridge_on_localization, NULL);
        if (xTaskCreate(pb2_uart_bridge_task, "pb2_uart_bridge", 4096U, NULL, 3, NULL) != pdPASS) {
            ESP_LOGW(TAG, "Failed to start pb2_uart_bridge task");
        }
    } else {
        ESP_LOGW(TAG, "pb2_uart_bridge_init failed; continuing standalone");
    }
#endif

#if CONFIG_PB2_REMOTE_STORAGE
    app_startup_wait_for_remote_ui();
#endif
    app_shutdown_wait_and_run();
}

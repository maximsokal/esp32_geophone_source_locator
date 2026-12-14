#include "app_startup.h"

#include "app_startup_status.h"
#include "app_startup_module_policy.h"
#include "app_storage_boot.h"
#include "app_storage_boot_ui.h"

#include <stddef.h>
#include <stdint.h>
#include "sdkconfig.h"

#if CONFIG_PB2_REMOTE_STORAGE
#include <stdatomic.h>
#include "app_task_config.h"
#include "esp_heap_caps.h"
#include "pb2_remote_fs.h"
#include "pb2_uart_bridge.h"
#endif

#include "adc_service.h"
#include "app_events.h"
#include "device_status.h"
#include "display.h"
#include "ina3221_monitor.h"
#include "insights_bridge.h"
#include "hw_inventory.h"
#include "keypad.h"
#include "localization_job.h"
#include "localization_calculate.h"
#include "measurement_service.h"
#include "object_recovery.h"
#include "object_service.h"
#include "workflow_service.h"
#include "object_store.h"
#include "power_control.h"
#include "seismic_acquisition.h"
#include "seismic_buffer.h"
#include "seismic_recorder.h"
#include "sensor_bus.h"
#include "spi_bus.h"
#include "status_indicator.h"
#include "storage_manager.h"
#include "storage_service.h"
#include "ui.h"
#include "ranging_radio_pause.h"
#include "web_server.h"
#include "wifi_manager.h"
#include "runtime_observability.h"
#include "app_keypad_config.h"
#include "cjson_alloc_guard.h"

#if CONFIG_APP_TEST_WDT_TRIGGER
#include "app_test_wdt.h"
#endif

#include "esp_err.h"
#include "esp_log.h"

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#if CONFIG_PB2_REMOTE_STORAGE
#include "freertos/idf_additions.h"
#endif

#define APP_STARTUP_STACK_HWM_TARGET_BYTES 1024U

static const char *TAG =
    "APP";


static esp_err_t app_startup_prepare_recording_search_volume(
    const char *object_id, const char *session_id, seismic_recorder_search_volume_t *out
)
{
    const esp_err_t err = seismic_recorder_write_session_search_volume(object_id, session_id);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "REC_SEARCH_VOLUME not saved: %s", esp_err_to_name(err));
        return err;
    }
    return localization_calculate_prepare_recording_search_volume(object_id, session_id, out);
}


static app_startup_module_policy_t app_startup_snapshot_module_policy(void)
{
    hw_module_info_t modules[HW_MODULE_COUNT];
    const size_t count = hw_inventory_snapshot(modules, HW_MODULE_COUNT);
    return app_startup_module_policy_from_inventory(modules, count);
}


/* MAX-183: runs on the INA3221 monitor task. */
static void app_startup_request_low_battery_shutdown(void)
{
    const esp_err_t err =
        power_control_request_shutdown(POWER_SHUTDOWN_REASON_LOW_BATTERY);
    if (err != ESP_OK) {
        ESP_LOGE(
            TAG,
            "Low-battery shutdown request failed: %s",
            esp_err_to_name(err)
        );
    }
}


static void app_startup_log_stack_hwm(void)
{
    const UBaseType_t free_bytes =
        uxTaskGetStackHighWaterMark(NULL);

    if (free_bytes < APP_STARTUP_STACK_HWM_TARGET_BYTES) {
        ESP_LOGW(
            TAG,
            "STACK_HWM task=main free=%u target=%u",
            (unsigned)free_bytes,
            (unsigned)APP_STARTUP_STACK_HWM_TARGET_BYTES
        );
    } else {
        ESP_LOGI(
            TAG,
            "STACK_HWM task=main free=%u target=%u",
            (unsigned)free_bytes,
            (unsigned)APP_STARTUP_STACK_HWM_TARGET_BYTES
        );
    }
}


static void app_startup_log_elapsed(
    const char *stage,
    uint32_t started_ms
)
{
    const uint32_t elapsed_ms =
        esp_log_timestamp() -
        started_ms;

    ESP_LOGI(
        TAG,
        "BOOT_TIMING: %s=%u ms",
        stage,
        (unsigned)elapsed_ms
    );
}


static void app_startup_background_recovery_complete(
    esp_err_t recovery_result,
    void *user_context
)
{
    (void)user_context;

    /* Recovery can remove or repair historical objects outside object_store's
     * mutation API. Drop its RAM projection before reopening the already
     * deferred Web refresh so that refresh becomes the one authoritative
     * rebuild instead of publishing stale profile entries for up to 60 s. */
    const esp_err_t cache_err =
        object_store_invalidate_profile_cache();
    if (cache_err != ESP_OK) {
        ESP_LOGW(
            TAG,
            "Object profile cache invalidation after recovery failed: %s",
            esp_err_to_name(cache_err)
        );
    }

    const esp_err_t status_event_err =
        app_events_post_best_effort(
            APP_EVENT_STORAGE_RECOVERY_FINISHED,
            (int32_t)recovery_result
        );
    if (status_event_err != ESP_OK) {
        ESP_LOGW(
            TAG,
            "Background recovery UI completion event dropped: %s",
            esp_err_to_name(status_event_err)
        );
    }

    if (recovery_result != ESP_OK) {
        ESP_LOGW(
            TAG,
            "Background object/session recovery completed with error before Web cache refresh: %s",
            esp_err_to_name(recovery_result)
        );
    }

    const esp_err_t refresh_err =
        web_server_enable_status_cache_refresh();
    if (refresh_err != ESP_OK) {
        ESP_LOGW(
            TAG,
            "Deferred Web status cache refresh request failed: %s",
            esp_err_to_name(refresh_err)
        );
    }
}


#if !CONFIG_PB2_REMOTE_STORAGE
static void app_startup_recorder_recovery_requested(
    const char *object_id,
    const char *session_id,
    void *user_context
)
{
    (void)user_context;

    ESP_LOGW(
        TAG,
        "Recorder terminal metadata commit failed; queueing session recovery object=%s session=%s",
        object_id != NULL ? object_id : "?",
        session_id != NULL ? session_id : "?"
    );

    /* Keep a cache refresh from publishing the stale `recording` placeholder
     * while recovery is pending. The completion callback is the single point
     * that reopens the refresh gate and queues a fresh archive snapshot. */
    web_server_defer_status_cache_refresh();

    (void)app_events_post_best_effort(
        APP_EVENT_STORAGE_RECOVERY_STARTED,
        0
    );

    const esp_err_t recovery_err =
        object_recovery_start_background_with_callback(
            app_startup_background_recovery_complete,
            NULL
        );
    if (recovery_err != ESP_OK) {
        ESP_LOGW(
            TAG,
            "Recorder recovery request could not start background worker: %s",
            esp_err_to_name(recovery_err)
        );
        app_startup_background_recovery_complete(
            recovery_err,
            NULL
        );
        return;
    }

    /* If the request arrived while a previous worker was already executing
     * its completion callback, start_background waits for that bounded teardown
     * and creates a successor. The old callback may have reopened the cache in
     * the meantime, so close the gate once more after successful handoff. For
     * normal coalesced rescans this is simply an idempotent second defer. */
    web_server_defer_status_cache_refresh();
}
#endif


#if CONFIG_PB2_REMOTE_STORAGE
static atomic_bool s_remote_storage_running;
static atomic_bool s_remote_storage_stop;
static bool s_remote_vfs_registered;
static StaticSemaphore_t s_remote_waiters_mutex_storage;
static _Atomic(SemaphoreHandle_t) s_remote_waiters_mutex;
static TaskHandle_t s_remote_storage_waiter;
static atomic_uint s_remote_ui_generation;
static uint32_t s_remote_startup_started_ms;
static TaskHandle_t s_remote_ui_waiter;

/* Serialize a give with unregistering the task before it can exit. */
static void app_startup_set_remote_waiter(TaskHandle_t *slot, TaskHandle_t task)
{
    SemaphoreHandle_t mutex = atomic_load(&s_remote_waiters_mutex);
    if (!mutex) return;
    xSemaphoreTake(mutex, portMAX_DELAY);
    *slot = task;
    xSemaphoreGive(mutex);
}

static void app_startup_wake_remote_waiter(TaskHandle_t *slot)
{
    SemaphoreHandle_t mutex = atomic_load(&s_remote_waiters_mutex);
    if (!mutex) return;
    xSemaphoreTake(mutex, portMAX_DELAY);
    if (*slot) xTaskNotifyGive(*slot);
    xSemaphoreGive(mutex);
}

void app_startup_notify_remote_storage(void)
{
    app_startup_wake_remote_waiter(&s_remote_storage_waiter);
}

static void app_startup_register_remote_storage(void)
{
    atomic_store(&s_remote_waiters_mutex, xSemaphoreCreateMutexStatic(&s_remote_waiters_mutex_storage));
    const esp_err_t err = pb2_remote_fs_register();
    s_remote_vfs_registered = err == ESP_OK;
    hw_inventory_report(HW_MODULE_SD_CARD, s_remote_vfs_registered ? HW_STATE_UNKNOWN : HW_STATE_FAULT,
                        s_remote_vfs_registered ? "waiting for PocketBeagle storage" : "USB VFS unavailable");
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "PB2 storage registration failed: %s", esp_err_to_name(err));
    }
}

static bool app_startup_remote_storage_stopping(void)
{
    return atomic_load(&s_remote_storage_stop) || power_control_is_shutdown_requested();
}

static void app_startup_remote_recovery_complete(esp_err_t result, void *context)
{
    const uint32_t generation = (uint32_t)(uintptr_t)context;
    if (app_startup_remote_storage_stopping() || !pb2_remote_fs_available() ||
        generation != pb2_uart_bridge_rpc_generation()) {
        return;
    }
    if (result == ESP_OK) result = object_store_reload();
    app_startup_background_recovery_complete(result, NULL);
}

static esp_err_t app_startup_restore_remote_storage(bool *recording)
{
    storage_manager_begin_remote_restore();
    esp_err_t err = storage_manager_init();
    if (err == ESP_OK) err = seismic_recorder_init();
    if (err == ESP_OK) err = object_store_reload();
    if (err == ESP_OK && !app_startup_remote_storage_stopping()) {
        err = pb2_remote_record_recover_state(recording);
    }
    storage_manager_end_remote_restore();
    return err;
}

static void app_startup_remote_storage_task(void *context)
{
    (void)context;
    app_startup_set_remote_waiter(&s_remote_storage_waiter, xTaskGetCurrentTaskHandle());
    bool ready = false;
    bool storage_info_pending = false;
    uint32_t ready_generation = 0;
    while (!app_startup_remote_storage_stopping()) {
        if (ready && (!pb2_remote_fs_available() || ready_generation != pb2_uart_bridge_rpc_generation())) {
            ready = false;
            atomic_store(&s_remote_ui_generation, 0U);
            web_server_defer_status_cache_refresh();
            (void)storage_manager_shutdown();
            object_recovery_stop_background();
            (void)object_store_reset();
            hw_inventory_report(HW_MODULE_SD_CARD, HW_STATE_ABSENT, "PocketBeagle storage disconnected");
            storage_info_pending = true;
            app_startup_background_recovery_complete(ESP_ERR_INVALID_STATE, NULL);
        }
        const uint32_t generation = pb2_uart_bridge_rpc_generation();
        const esp_err_t info_result = pb2_remote_fs_refresh(NULL, NULL);
        if (!ready && info_result == ESP_OK && !app_startup_remote_storage_stopping() &&
            generation == pb2_uart_bridge_rpc_generation()) {
            bool recording = false;
            const esp_err_t err = app_startup_restore_remote_storage(&recording);
            if (err == ESP_OK && !app_startup_remote_storage_stopping() &&
                pb2_remote_fs_available() && generation == pb2_uart_bridge_rpc_generation()) {
                ready = true;
                ready_generation = generation;
                web_server_defer_status_cache_refresh();
                storage_manager_publish_remote(generation);
                hw_inventory_report(HW_MODULE_SD_CARD, HW_STATE_PRESENT, "PocketBeagle microSD over USB");
                atomic_store(&s_remote_ui_generation, generation);
                app_startup_wake_remote_waiter(&s_remote_ui_waiter);
                storage_info_pending = true;
                runtime_observability_log_snapshot("pb2-storage-ready");
                if (!recording && !app_startup_remote_storage_stopping()) {
                    (void)app_events_post_best_effort(APP_EVENT_STORAGE_RECOVERY_STARTED, 0);
                    const esp_err_t recovery = object_recovery_start_background_with_callback(
                        app_startup_remote_recovery_complete, (void *)(uintptr_t)generation);
                    if (recovery != ESP_OK) app_startup_background_recovery_complete(recovery, NULL);
                } else {
                    app_startup_background_recovery_complete(ESP_OK, NULL);
                }
            } else {
                (void)storage_manager_shutdown();
                (void)object_store_reset();
                hw_inventory_report(HW_MODULE_SD_CARD, HW_STATE_UNKNOWN, "restoring PocketBeagle storage");
            }
        }
        if (storage_info_pending) {
            storage_info_pending = storage_service_info_async() != ESP_OK;
        }
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(500));
    }
    app_startup_set_remote_waiter(&s_remote_storage_waiter, NULL);
    atomic_store(&s_remote_storage_running, false);
    vTaskDeleteWithCaps(NULL);
}
#endif


void app_startup_stop_remote_storage(void)
{
#if CONFIG_PB2_REMOTE_STORAGE
    atomic_store(&s_remote_storage_stop, true);
    app_startup_notify_remote_storage();
#endif
}


bool app_startup_remote_storage_running(void)
{
#if CONFIG_PB2_REMOTE_STORAGE
    return atomic_load(&s_remote_storage_running);
#else
    return false;
#endif
}


static void app_startup_initialize_core(void)
{
    /*
     * Create sensor_bus's state mutex before any task exists that could
     * call into sensor_bus_init()/get_handles()/get_tca9548a()/deinit()
     * concurrently (the INA3221 monitor task, later the nRF topology
     * service task). This function runs synchronously on the single boot
     * task, so there is no bootstrap race here even though the lock is
     * lazily created (nothing else can be racing it yet).
     */
#if CONFIG_APP_SPLIT_SENSOR_I2C
    const esp_err_t topology_lock_err = sensor_bus_lock_init();
    if (topology_lock_err != ESP_OK) ESP_LOGE(TAG, "I2C0 lock: %s", esp_err_to_name(topology_lock_err));
    const esp_err_t local_lock_err = local_sensor_bus_lock_init();
    if (local_lock_err != ESP_OK) ESP_LOGE(TAG, "I2C1 lock: %s", esp_err_to_name(local_lock_err));
#else
    ESP_ERROR_CHECK(sensor_bus_lock_init());
#endif

    ESP_ERROR_CHECK(
        app_events_init()
    );

    ESP_ERROR_CHECK(
        power_control_init()
    );

    ESP_ERROR_CHECK(
        device_status_init()
    );

    const esp_err_t status_indicator_err =
        status_indicator_init();
    if (status_indicator_err != ESP_OK) {
        ESP_LOGW(
            TAG,
            "Status indicator subscriber unavailable: %s",
            esp_err_to_name(status_indicator_err)
        );
    }

    ESP_ERROR_CHECK(
        seismic_buffer_init()
    );

    ESP_ERROR_CHECK(
        seismic_acquisition_init()
    );

    /*
     * RESET/CONVST are intentionally left floating (not driven) from boot
     * until power permits a bounded preflight or an explicit capture start. Driving
     * them low unconditionally was tried and reverted: the AD7606 is
     * physically powered independent of the driver, and a measured VIO
     * back-feed path exists when its own 5V is disconnected -- actively
     * sinking current into that path from RESET/CONVST is a real hazard,
     * not a safe idle state, until AD7606 presence/power can be confirmed
     * first. Do not reintroduce this without gating it on that.
     */
#if APP_KEYPAD_ENABLED
    ESP_ERROR_CHECK(
        adc_service_init()
    );

    ESP_ERROR_CHECK(
        keypad_init()
    );
#endif

    const uint32_t spi_started_ms =
        esp_log_timestamp();

    ESP_ERROR_CHECK(
        app_spi_bus_init()
    );

    app_startup_log_elapsed(
        "spi_bus_init",
        spi_started_ms
    );
}


#if !CONFIG_PB2_REMOTE_STORAGE
static void app_startup_start_interactive_ui(uint32_t startup_started_ms);
#endif

static void app_startup_initialize_services(
    uint32_t startup_started_ms,
    const app_startup_module_policy_t *module_policy
)
{
    uint32_t stage_started_ms =
        esp_log_timestamp();

#if APP_DISPLAY_ENABLED
    ESP_ERROR_CHECK(
        app_storage_boot_ui_ensure_display_initialized()
    );
#endif

    app_startup_log_elapsed(
        "display_init",
        stage_started_ms
    );

    stage_started_ms =
        esp_log_timestamp();

#if APP_DISPLAY_ENABLED
    ESP_ERROR_CHECK(
        app_storage_boot_ui_ensure_initialized()
    );

    runtime_observability_log_snapshot("after-lvgl");
#endif

    app_startup_log_elapsed(
        "boot_screen",
        stage_started_ms
    );

#if APP_DISPLAY_ENABLED && CONFIG_PB2_REMOTE_STORAGE
    ui_boot_set_stage("POCKETBEAGLE USB...");
#elif APP_DISPLAY_ENABLED
    ui_boot_set_stage(
        module_policy->storage_allowed
            ? "STORAGE..."
            : "STORAGE UNAVAILABLE"
    );
#endif

    stage_started_ms =
        esp_log_timestamp();

#if CONFIG_PB2_REMOTE_STORAGE
    (void)module_policy;
#else
    if (module_policy->storage_allowed) {
        esp_err_t storage_err = storage_manager_init();
        if (storage_err != ESP_OK) {
            app_storage_boot_recover_storage_manager_failure(storage_err);
        }
    } else {
        ESP_LOGW(TAG, "SD card is not PRESENT; skipping storage manager initialization");
    }

    app_startup_log_elapsed(
        "storage_manager_init",
        stage_started_ms
    );

    /*
     * Only the active object is recovery-critical for interactive startup.
     * Repair it before object_store_init() restores active state, but do not
     * walk every historical object here: a large archive used to keep the
     * boot screen and keypad gate blocked for tens of seconds.
     */
    if (module_policy->storage_allowed) {
#if APP_DISPLAY_ENABLED
        ui_boot_set_stage(
            "ACTIVE OBJECT..."
        );
#endif

        stage_started_ms =
            esp_log_timestamp();

        ESP_ERROR_CHECK(
            object_recovery_run_active()
        );

        app_startup_log_elapsed(
            "object_recovery_active",
            stage_started_ms
        );

#if APP_DISPLAY_ENABLED
        ui_boot_set_stage(
            "OBJECT STORE..."
        );
#endif

        stage_started_ms =
            esp_log_timestamp();

        ESP_ERROR_CHECK(
            object_store_init()
        );

        app_startup_log_elapsed(
            "object_store_init",
            stage_started_ms
        );

        stage_started_ms =
            esp_log_timestamp();

        ESP_ERROR_CHECK(
            seismic_recorder_init()
        );
        ESP_ERROR_CHECK(
            seismic_recorder_set_recovery_request_callback(
                app_startup_recorder_recovery_requested,
                NULL
            )
        );

        app_startup_log_elapsed(
            "seismic_recorder_init",
            stage_started_ms
        );
    } else {
        ESP_LOGW(TAG, "Skipping SD-backed active-object recovery, object store, and recorder startup");
    }
#endif

#if APP_DISPLAY_ENABLED
    ui_boot_set_stage(
        "NETWORK + UI..."
    );
#endif

    stage_started_ms =
        esp_log_timestamp();

    ESP_ERROR_CHECK(
        object_service_init()
    );

    seismic_recorder_set_search_volume_prepare(app_startup_prepare_recording_search_volume);
    ESP_ERROR_CHECK(
        measurement_service_init()
    );

    ESP_ERROR_CHECK(
        workflow_service_init()
    );

    /* "Calculate source" runs on its own worker (never on the HTTPS task);
     * it must exist before the web server accepts requests. */
    ESP_ERROR_CHECK(
        localization_job_init()
    );

    ESP_ERROR_CHECK(
        storage_service_init()
    );

    runtime_observability_log_snapshot("after-service-tasks");

    ESP_ERROR_CHECK(
        wifi_manager_init()
    );

    const esp_err_t insights_err =
        insights_bridge_init();
    if (insights_err != ESP_OK) {
        ESP_LOGW(TAG, "ESP Insights bridge unavailable: %s",
            esp_err_to_name(insights_err));
    }

    /* Probe after power telemetry starts below; continuous acquisition still
     * requires a live preview or recording request. */

    /* On PB2 only register the network handlers and prepare the offline
     * cache here. STA and setup AP both wait for the first usable snapshot. */
#if !CONFIG_PB2_REMOTE_STORAGE || CONFIG_APP_PB2_BENCH_WITHOUT_BOARD
    ESP_ERROR_CHECK(
        wifi_manager_start()
    );

    runtime_observability_log_snapshot("after-wifi");
#else
    ESP_LOGI(TAG, "BOOT_PHASE wifi_start=deferred waiting=pb2_storage_cache");
#endif

    ESP_ERROR_CHECK(
        web_server_start()
    );

    /* The distance measurement switches the Wi-Fi radio off and back on (the access point is next to the MAIN nRF). The radio
     * runs normally without this task, so a failure to create it is reported, not fatal. */
    {
        const esp_err_t radio_pause_err = ranging_radio_pause_init();
        if (radio_pause_err != ESP_OK) {
            ESP_LOGW(TAG, "Wi-Fi pause for the distance measurement unavailable: %s", esp_err_to_name(radio_pause_err));
        }
    }

    /*
     * Tried and reverted (2026-09-20): running wifi_manager_init()/start()
     * first, before display_init()/ui_boot_init()/storage/service tasks, on
     * the theory that Core 0 being near-saturated (LVGL + three service
     * tasks, ~94-100% busy per RUNTIME_CPU snapshots) by the time
     * esp_wifi_start()/phy_init() ran was extending or worsening the current
     * draw window. Three back-to-back captures with that order still hit the
     * identical brownout at the identical `phy_init: phy_version ...` line,
     * with the identical rst:0x3/rtc_brownout_isr_handler signature, now
     * with zero Core 0 contention (display_init() never even ran, since
     * Wi-Fi always crashed first) -- which rules out CPU/task-scheduling
     * contention as the limiting factor. Do not retry this reorder without
     * new evidence; the boot order below is not the cause.
     */

    /*
     * Standalone profile only. Keep the dynamic LVGL timer and UI event ingress out of
     * esp_wifi_start()/phy_init(). With the display enabled, the boot screen
     * is already visible while ui_init() starts the 42 ms render timer and
     * allows TFT DMA activity.
     * Starting that runtime work before the radio transition creates an
     * avoidable shared-rail load peak exactly at the brownout boundary.
     * web_server_start() is also deliberately after Wi-Fi: it creates the
     * status-cache and lifecycle tasks, while its relevant IP/AP handlers are
     * registered before those asynchronous transitions complete and it
     * performs an immediate state check for an already-running interface.
     */
#if !CONFIG_PB2_REMOTE_STORAGE
    app_startup_start_interactive_ui(startup_started_ms);
#endif

    /*
     * Standalone and bench start the radio first. Do not let the I2C
     * worker open the shared sensor bus or perform conversions while
     * esp_wifi_start() is bringing up the PHY: that creates an avoidable
     * startup load peak exactly at the brownout boundary. The monitor remains
     * non-fatal and starts immediately after the radio transition completes.
     */
    const uint32_t power_monitor_started_ms =
        esp_log_timestamp();

    /* MAX-183: a confirmed critical battery that outlasts the grace period
     * starts the same safe shutdown as the power button. */
    ina3221_monitor_set_critical_battery_handler(
        app_startup_request_low_battery_shutdown
    );

#if CONFIG_PB2_REMOTE_STORAGE && !CONFIG_APP_PB2_BENCH_WITHOUT_BOARD
    /* Keep battery monitoring and sensor discovery live while Linux boots. */
    ESP_LOGI(TAG, "BOOT_PHASE wifi_start=deferred i2c_start=allowed");
#else
    ESP_LOGI(TAG, "BOOT_PHASE wifi_start=complete i2c_start=allowed");
#endif
    const esp_err_t power_monitor_err =
        ina3221_monitor_start();

    if (power_monitor_err != ESP_OK) {
        ESP_LOGW(
            TAG,
            "INA3221 monitor unavailable: %s",
            esp_err_to_name(
                power_monitor_err
            )
        );
    }

    /* Power telemetry may arrive later; the measurement worker retries a
     * power-deferred probe without starting the continuous source. */
    const esp_err_t probe_err = seismic_acquisition_probe();
    if (probe_err != ESP_OK && probe_err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "Seismic preflight unavailable: %s", esp_err_to_name(probe_err));
    }

    app_startup_log_elapsed(
#if CONFIG_PB2_REMOTE_STORAGE && !CONFIG_APP_PB2_BENCH_WITHOUT_BOARD
        "sensor_bus_i2c_start_before_wifi",
#else
        "sensor_bus_i2c_start_after_wifi",
#endif
        power_monitor_started_ms
    );

    app_startup_log_elapsed(
        "runtime_services",
        stage_started_ms
    );
}


#if !CONFIG_PB2_REMOTE_STORAGE
static void app_startup_start_interactive_ui(uint32_t startup_started_ms)
{
#if APP_DISPLAY_ENABLED
    esp_err_t display_result = ui_init();
    while (display_result == ESP_ERR_TIMEOUT) {
        if (power_control_is_shutdown_requested()) return;
        vTaskDelay(1U);
        display_result = ui_init();
    }
    ESP_ERROR_CHECK(display_result);
#endif
#if APP_KEYPAD_ENABLED
    ESP_ERROR_CHECK(keypad_start_event_monitor(ui_handle_keypad_event, NULL));
#endif

    app_startup_log_elapsed("interactive_ready", startup_started_ms);
}
#endif


void app_startup_run(void)
{
    /* cJSON's allocator hooks are process-wide and must not change while another
     * task may already be inside cJSON, so install them before any task that
     * could use it exists. Later installs (object recovery, web server) are
     * no-ops; only the allocator behind the hooks is switched, atomically. */
    cjson_alloc_guard_install();

    hw_inventory_init();

    const uint32_t startup_started_ms =
        esp_log_timestamp();

    if (!runtime_observability_start()) {
        ESP_LOGW(TAG, "Runtime observability unavailable");
    }

    app_startup_initialize_core();

    app_storage_boot_ui_register();

    const uint32_t sd_started_ms =
        esp_log_timestamp();

#if CONFIG_PB2_REMOTE_STORAGE
#if CONFIG_APP_PB2_BENCH_WITHOUT_BOARD
    ESP_LOGW(TAG, "BENCH: PocketBeagle must be physically removed");
#endif
    app_startup_register_remote_storage();
#else
    app_storage_boot_run_diagnostic();
#endif

    app_startup_log_elapsed(
        "sd_boot_diagnostic",
        sd_started_ms
    );

    const app_startup_module_policy_t module_policy =
        app_startup_snapshot_module_policy();
#if !CONFIG_PB2_REMOTE_STORAGE
    if (!module_policy.storage_allowed) {
        ESP_LOGW(TAG, "Storage-dependent boot services will be skipped; UI and network startup continue");
    }
#endif

    /*
     * On the healthy-card path, prepare/seed the immutable React bundle
     * before the shared boot display is initialized. A recovery prompt may
     * initialize the display earlier so the user can see the failure and
     * format progress. Runtime HTTP delivery itself is flash-only.
     */
    const uint32_t webui_started_ms =
        esp_log_timestamp();

    ESP_ERROR_CHECK(
        web_server_prepare_webui()
    );

    app_startup_log_elapsed(
        "webui_prepare",
        webui_started_ms
    );

    /* web_server_start() creates the asynchronous object/session status cache
     * and historically queued a 32-object FATFS walk here. Close its refresh
     * gate before service startup so neither interactive_ready nor
     * startup_total includes an archive-wide cache scan. Recovery completion
     * will reopen and explicitly queue the first archive-wide cache refresh. */
#if CONFIG_PB2_REMOTE_STORAGE
    if (s_remote_vfs_registered) web_server_defer_status_cache_refresh();
#else
    if (module_policy.storage_allowed) {
        web_server_defer_status_cache_refresh();
    }
#endif

    app_startup_initialize_services(
        startup_started_ms,
        &module_policy
    );

    /*
     * GPIO21 must not be able to latch shutdown while storage preparation and
     * service startup are still running. Arm after the interactive UI, keypad
     * delivery and acquisition startup on local storage profiles. The PB2
     * profile has finished all synchronous local services here. Full historical
     * object recovery is background work and is safe to cancel during shutdown.
     */
    const uint32_t power_arm_started_ms =
        esp_log_timestamp();

    ESP_ERROR_CHECK(
        power_control_arm_shutdown_button()
    );

    app_startup_log_elapsed(
        "power_button_arm",
        power_arm_started_ms
    );

#if CONFIG_PB2_REMOTE_STORAGE
    app_startup_log_elapsed("local_services_ready", startup_started_ms);
    s_remote_startup_started_ms = startup_started_ms;
#if APP_DISPLAY_ENABLED
    ui_boot_set_stage("POCKETBEAGLE STORAGE...");
#endif
#else
    app_startup_log_success();
#endif

#if CONFIG_APP_TEST_WDT_TRIGGER
    app_test_wdt_start();
#endif

    (void)insights_bridge_publish_runtime();

    runtime_observability_log_snapshot("boot");

#if !CONFIG_PB2_REMOTE_STORAGE
    app_startup_log_elapsed("startup_total", startup_started_ms);
#endif

    /*
     * Explicit deterministic HWM sample for the task running app_main(),
     * taken right after the complete synchronous startup path instead of
     * depending on whether "main" happens to appear in the periodic
     * runtime-observability top-N sample.
     */
    app_startup_log_stack_hwm();

    /*
     * Start the expensive archive-wide recovery only after startup_total has
     * been committed to the log and the UI/keypad have already been
     * interactive since interactive_ready. The first Web object/session cache
     * refresh remains gated until this worker completes, preventing two
     * archive-wide SD scans from alternating TFT quiesce windows and making
     * keypad events stale.
     */
#if CONFIG_PB2_REMOTE_STORAGE
    if (s_remote_vfs_registered) {
        atomic_store(&s_remote_storage_running, true);
        if (xTaskCreatePinnedToCoreWithCaps(app_startup_remote_storage_task, "pb2_storage",
                APP_TASK_STACK_OBJECT_RECOVERY, NULL, APP_TASK_PRIORITY_STORAGE_SERVICE, NULL,
                APP_TASK_CORE_SERVICES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
            atomic_store(&s_remote_storage_running, false);
            hw_inventory_report(HW_MODULE_SD_CARD, HW_STATE_FAULT, "PocketBeagle storage task unavailable");
            (void)web_server_enable_status_cache_refresh();
        }
    }
#else
    if (module_policy.storage_allowed) {
        const esp_err_t recovery_status_err =
            app_events_post_best_effort(
                APP_EVENT_STORAGE_RECOVERY_STARTED,
                0
            );
        if (recovery_status_err != ESP_OK) {
            ESP_LOGW(
                TAG,
                "Background recovery UI start event dropped: %s",
                esp_err_to_name(recovery_status_err)
            );
        }

        const esp_err_t recovery_err =
            object_recovery_start_background_with_callback(
                app_startup_background_recovery_complete,
                NULL
            );
        if (recovery_err != ESP_OK) {
            ESP_LOGW(
                TAG,
                "Background object recovery unavailable: %s",
                esp_err_to_name(recovery_err)
            );

            /* Do not leave the Web object/session cache permanently disabled when
             * the optional recovery worker cannot be created. */
            app_startup_background_recovery_complete(
                recovery_err,
                NULL
            );
        }
    } else {
        const esp_err_t refresh_err = web_server_enable_status_cache_refresh();
        if (refresh_err != ESP_OK) {
            ESP_LOGW(
                TAG,
                "Web status cache refresh request failed in degraded storage mode: %s",
                esp_err_to_name(refresh_err)
            );
        }
    }
#endif
}


#if CONFIG_PB2_REMOTE_STORAGE
static bool app_startup_remote_ui_admitted(unsigned generation)
{
    return generation != 0U &&
           !app_startup_remote_storage_stopping() &&
           pb2_remote_fs_available() &&
           storage_manager_is_ready() &&
           generation == pb2_uart_bridge_rpc_generation();
}

void app_startup_wait_for_remote_ui(void)
{
    TaskHandle_t current_task = xTaskGetCurrentTaskHandle();
#if APP_DISPLAY_ENABLED
    bool ui_ready = false;
#endif
#if APP_KEYPAD_ENABLED
    bool keypad_ready = false;
#endif
    bool interactive = false;
    app_startup_set_remote_waiter(&s_remote_ui_waiter, current_task);
    while (!app_startup_remote_storage_stopping()) {
        const unsigned generation = atomic_load(&s_remote_ui_generation);
        if (!app_startup_remote_ui_admitted(generation)) {
            (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(100));
            continue;
        }
#if APP_DISPLAY_ENABLED
        if (!ui_ready) {
            esp_err_t display_result = ui_init();
            while (display_result == ESP_ERR_TIMEOUT &&
                   app_startup_remote_ui_admitted(generation)) {
                vTaskDelay(1U);
                display_result = ui_init();
            }
            if (!app_startup_remote_ui_admitted(generation)) {
                continue;
            }
            ESP_ERROR_CHECK(display_result);
            ui_ready = true;
        }
#endif
#if APP_KEYPAD_ENABLED
        if (!app_startup_remote_ui_admitted(generation)) {
            continue;
        }
        if (!keypad_ready) {
            ESP_ERROR_CHECK(keypad_start_event_monitor(ui_handle_keypad_event, NULL));
            keypad_ready = true;
        }
#endif
        if (!app_startup_remote_ui_admitted(generation)) {
            continue;
        }
        if (!interactive) {
            app_startup_log_elapsed("interactive_ready", s_remote_startup_started_ms);
            app_startup_log_success();
            interactive = true;
        }
#if !CONFIG_APP_PB2_BENCH_WITHOUT_BOARD
        if (!web_server_boot_cache_ready()) {
            (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(100));
            continue;
        }
        if (!app_startup_remote_ui_admitted(generation)) continue;
        ESP_LOGI(TAG, "BOOT_PHASE pb2_storage_cache=ready generation=%u wifi_start=allowed", generation);
        const esp_err_t wifi_err = wifi_manager_start();
        if (wifi_err != ESP_OK) {
            ESP_LOGW(TAG, "Deferred Wi-Fi start failed: %s", esp_err_to_name(wifi_err));
            (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000));
            continue;
        }
        runtime_observability_log_snapshot("after-wifi");
#endif
        app_startup_log_elapsed("startup_total", s_remote_startup_started_ms);
        break;
    }
    app_startup_set_remote_waiter(&s_remote_ui_waiter, NULL);
    (void)ulTaskNotifyTake(pdTRUE, 0);
}
#else
void app_startup_wait_for_remote_ui(void)
{
}
#endif

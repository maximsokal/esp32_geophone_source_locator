#include <stdbool.h>
#include <string.h>

/* Cooperative fixture executes one task at a time. */
#define _Atomic(type) type
#define atomic_load(pointer) (*(pointer))
#define atomic_store(pointer, value) (*(pointer) = (value))
typedef bool atomic_bool;
typedef unsigned atomic_uint;
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <setjmp.h>

#define CONFIG_PB2_REMOTE_STORAGE 1
#define CONFIG_APP_SPLIT_SENSOR_I2C 1
#define APP_DISPLAY_ENABLED 1
#define APP_KEYPAD_ENABLED 1
#define ESP_OK 0
#define ESP_ERR_INVALID_STATE 1
#define ESP_ERR_TIMEOUT 2
#define pdTRUE 1
#define pdPASS 1
#define pdMS_TO_TICKS(ms) (ms)
#define portMAX_DELAY UINT32_MAX
#define HW_MODULE_SD_CARD 1
#define HW_STATE_UNKNOWN 0
#define HW_STATE_FAULT 3
#define HW_STATE_PRESENT 1
#define HW_STATE_ABSENT 2
#define MALLOC_CAP_SPIRAM 1
#define MALLOC_CAP_8BIT 2
#define APP_TASK_STACK_OBJECT_RECOVERY 1
#define APP_TASK_PRIORITY_STORAGE_SERVICE 1
#define APP_TASK_CORE_SERVICES 1
#define APP_EVENT_STORAGE_RECOVERY_STARTED 1
#define ESP_ERROR_CHECK(call) do { if ((call) != ESP_OK) exit(86); } while (0)
#define ESP_LOGW(...) ((void)0)
#define ESP_LOGI(...) ((void)0)
#define ESP_LOGE(...) ((void)0)
#define vTaskDelay(t) (ticks += (t))
#define xTaskGetTickCount() ticks
#define esp_log_timestamp() ticks

typedef int esp_err_t;
typedef unsigned TickType_t;
typedef void *TaskHandle_t;
typedef void *SemaphoreHandle_t;
typedef int StaticSemaphore_t;
typedef int app_startup_module_policy_t;
typedef int pb2_live_location_t;
typedef int pb2_geometry_update_t;
typedef int pb2_uart_bridge_stats_t;

static const char *TAG = "APP";
static void *s_pb2_location_queue, *s_pb2_geometry_queue, *s_pb2_stats_queue;
static unsigned ticks, generation = 1, displays, keypads, interactive, local_ready;
static unsigned display_attempts, display_timeouts;
static unsigned local_time, ui_time;
static unsigned fs_generation, s_remote_generation;
static bool late, absent, peer, fs_ready, s_ready, in_worker, exposed_before_restore, shutdown_requested;
static const char *last_boot_stage;
static jmp_buf finished_worker;
static void (*remote_worker)(void *);
static void run_remote_worker(void);

static bool storage_manager_is_ready(void);
static unsigned pb2_remote_fs_generation(void) { return fs_ready && fs_generation == generation ? generation : 0; }
static bool pb2_remote_fs_available(void) { return pb2_remote_fs_generation() != 0; }
static TaskHandle_t s_remote_restore_task;
static SemaphoreHandle_t s_operation_mutex = &ticks;
static unsigned s_operation_depth, lock_depth;
#define STORAGE_MANAGER_OPERATION_WAIT_MS 1
#define xSemaphoreTakeRecursive(m, t) (++lock_depth, pdTRUE)
#define xSemaphoreGiveRecursive(m) (--lock_depth)

/* Only RTOS/allocation dependencies of the production recorder init are simulated. */
#define ESP_ERR_NO_MEM 3
typedef int BaseType_t;
static void *s_mutex, *s_events, *s_remote_record_mutex, *s_task, *s_cache_storage;
static unsigned s_cache_capacity, s_profile, s_cadence_start, s_participation, s_last_batch_log_us;
static bool s_starting;
static struct { bool initialized; int state, last_error; } s_snapshot;
#define SEISMIC_RECORDER_IDLE 0
#define xSemaphoreCreateMutex() (&ticks)
#define xEventGroupCreate() (&ticks)
#define xEventGroupSetBits(...) ((void)0)
#define vEventGroupDelete(p) ((void)(p))
#define vSemaphoreDelete(p) ((void)(p))
#define heap_caps_free(p) ((void)(p))
#define seismic_recorder_free_batch_buffers() ((void)0)
#define seismic_recorder_task_create(...) (s_task = &ticks, pdPASS)
static unsigned pb2_uart_bridge_rpc_generation(void) { return generation; }
static bool power_control_is_shutdown_requested(void) { return shutdown_requested; }
static TaskHandle_t xTaskGetCurrentTaskHandle(void) { return in_worker ? &generation : &ticks; }
static SemaphoreHandle_t xSemaphoreCreateMutexStatic(void *p) { return p; }
static void xSemaphoreTake(void *p, unsigned t) { (void)p; (void)t; }
static void xSemaphoreGive(void *p) { (void)p; }
static void xTaskNotifyGive(TaskHandle_t p) { (void)p; }
static bool cache_retry, cache_shutdown, stale_generation;
static unsigned refresh_requests;
static struct { bool cache_ready, cache_refreshing; } s_arbitration;
static unsigned ulTaskNotifyTake(int clear, TickType_t interval)
{
    (void)clear;
    if (in_worker && interval) longjmp(finished_worker, 1);
    ticks += interval;
    if (stale_generation && generation == 1U && ticks >= 3000U) ++generation;
    if ((absent || cache_shutdown || stale_generation) && ticks >= 5000U) {
        shutdown_requested = true;
        return 0;
    }
    if (!absent && !peer && ticks >= (late ? 2500U : 1900U)) {
        peer = true;
        if (late) {
            /* A mounted filesystem alone must not admit a non-worker recorder. */
            s_ready = fs_ready = true;
            fs_generation = generation;
            if (seismic_recorder_init() != ESP_ERR_INVALID_STATE || s_mutex || lock_depth) exit(7);
            s_ready = fs_ready = false;
        }
        run_remote_worker();
    }
    /* A previous snapshot is visible before recovery. The first rebuild
     * remains busy until 3200 ms. Simulate one failed idle refresh too. */
    s_arbitration.cache_ready = ticks < 2900U ||
        (!cache_shutdown && ticks >= 3200U && (!cache_retry || refresh_requests >= 2U));
    s_arbitration.cache_refreshing = ticks >= 2900U && ticks < 3200U;
    if (ticks > 20000) exit(99);
    return 0;
}
static void vTaskDeleteWithCaps(void *p) { (void)p; }
static void *xQueueCreate(unsigned n, unsigned size) { (void)n; (void)size; return &ticks; }
static void vQueueDelete(void *p) { (void)p; }
static int xTaskCreate(void (*f)(void *), const char *n, unsigned s, void *a, int priority, void *h)
{ (void)f; (void)n; (void)s; (void)a; (void)priority; (void)h; return pdPASS; }
#define xTaskCreateWithCaps(f,n,s,a,p,h,c) xTaskCreate(f,n,s,a,p,h)
static int xTaskCreatePinnedToCoreWithCaps(void (*f)(void *), const char *n, unsigned s,
                                          void *a, int p, void *h, int core, int caps)
{
    (void)n; (void)s; (void)a; (void)p; (void)h; (void)core; (void)caps;
    remote_worker = f;
    return pdPASS;
}
static void pb2_uart_bridge_task(void *a) { (void)a; }
static void pb2_policy_task(void *a) { (void)a; }
static void pb2_bridge_queue_localization(void) {}
static void pb2_uart_bridge_set_localization_callback(void (*f)(void), void *a) { (void)f; (void)a; }
static esp_err_t pb2_uart_bridge_init(void) { return ESP_OK; }
static void pb2_uart_bridge_deinit(void) {}
static esp_err_t pb2_remote_fs_register(void) { return ESP_OK; }
static esp_err_t pb2_remote_fs_refresh(void *r, void *w)
{ (void)r; (void)w; fs_ready = peer; fs_generation = generation; return peer ? ESP_OK : ESP_ERR_INVALID_STATE; }
static void hw_inventory_init(void) {}
static void hw_inventory_report(int module, int state, const char *reason)
{ (void)module; (void)state; (void)reason; }
static esp_err_t storage_manager_init(void) { s_ready = true; return ESP_OK; }
static esp_err_t storage_manager_shutdown(void) { s_ready = false; return ESP_OK; }
static esp_err_t seismic_recorder_init(void);
static esp_err_t storage_manager_operation_begin(void);
static void storage_manager_operation_end(void);
static esp_err_t object_store_reload(void)
{
    if (!s_snapshot.initialized || lock_depth || s_operation_depth) return ESP_ERR_INVALID_STATE;
    in_worker = false;
    if (storage_manager_is_ready() || storage_manager_operation_begin() != ESP_ERR_INVALID_STATE)
        exposed_before_restore = true;
    in_worker = true;
    return ESP_OK;
}
static esp_err_t pb2_remote_record_recover_state(bool *recording)
{
    if (!s_remote_record_mutex || !pb2_remote_fs_generation() || storage_manager_is_ready())
        return ESP_ERR_INVALID_STATE;
    *recording = false;
    return ESP_OK;
}
static esp_err_t object_store_reset(void) { return ESP_OK; }
static esp_err_t storage_service_info_async(void) { return ESP_OK; }
static void object_recovery_stop_background(void) {}
static esp_err_t object_recovery_start_background_with_callback(void (*f)(esp_err_t, void *), void *c)
{ (void)f; (void)c; return ESP_OK; }
static esp_err_t app_events_post_best_effort(int event, int value)
{ (void)event; (void)value; return ESP_OK; }
static void app_startup_background_recovery_complete(esp_err_t e, void *c) { (void)e; (void)c; }
static unsigned wifi_starts;
static bool web_status_cache_arbitration_refresh_enabled(void) { return ticks >= 2900U; }
static bool web_status_cache_arbitration_lock(void *state) { return state == &s_arbitration; }
static void web_status_cache_arbitration_unlock(void *state) { (void)state; }
static int64_t esp_timer_get_time(void) { return ticks * 1000LL; }
static int web_status_json_objects_request_refresh(void)
{
    if (ticks < 3200U || (refresh_requests && ticks < 8200U)) exit(43);
    ++refresh_requests;
    return ESP_OK;
}
static int wifi_manager_start(void)
{
    if (!interactive || !fs_ready || shutdown_requested || ticks < 3200U ||
        !s_arbitration.cache_ready || s_arbitration.cache_refreshing || fs_generation != generation) exit(41);
    ++wifi_starts;
    return ESP_OK;
}
static void web_server_defer_status_cache_refresh(void) {}
static int web_server_enable_status_cache_refresh(void) { return ESP_OK; }
static void runtime_observability_log_snapshot(const char *s) { (void)s; }
static esp_err_t board_gpio_isr_service_install(void) { return ESP_OK; }
static esp_err_t main_barometer_worker_start(void) { return ESP_OK; }
static esp_err_t nrf_topology_service_start(void) { return ESP_OK; }
static esp_err_t nrf_emergency_stop_monitor_start(void) { return ESP_OK; }
static esp_err_t app_pod_status_bridge_start(void) { return ESP_OK; }
/* On the original app_main path neither INA nor topology responds to its synchronous probe. */
static void hw_inventory_log_summary(void) {}

static void cjson_alloc_guard_install(void) {}
static bool runtime_observability_start(void) { return true; }
static void app_startup_initialize_core(void) {}
static void app_storage_boot_ui_register(void) {}
static int app_startup_snapshot_module_policy(void) { return 0; }
static esp_err_t web_server_prepare_webui(void) { return ESP_OK; }
static esp_err_t power_control_arm_shutdown_button(void) { return ESP_OK; }
static int insights_bridge_publish_runtime(void) { return ESP_OK; }
static void app_startup_log_stack_hwm(void) {}
static void app_startup_log_success(void) {}
static void app_startup_log_elapsed(const char *s, uint32_t start)
{
    if (!strcmp(s, "local_services_ready")) { ++local_ready; local_time = ticks - start; }
    if (!strcmp(s, "interactive_ready")) { ++interactive; ui_time = ticks - start; }
}
static void ui_boot_set_stage(const char *s) { last_boot_stage = s; }
static esp_err_t ui_init(void)
{
    ++display_attempts;
    if (display_timeouts > 0) {
        --display_timeouts;
        return ESP_ERR_TIMEOUT;
    }
    ++displays;
    return ESP_OK;
}
static void ui_handle_keypad_event(int key, void *c) { (void)key; (void)c; }
static esp_err_t keypad_start_event_monitor(void (*f)(int, void *), void *c)
{ (void)f; (void)c; ++keypads; return ESP_OK; }
static void app_shutdown_wait_and_run(void) {}

#include "app_main_startup_extracted.inc"

static void run_remote_worker(void)
{
    in_worker = true;
    if (!setjmp(finished_worker)) remote_worker(NULL);
    in_worker = false;
}

int main(int argc, char **argv)
{
    absent = argc == 2 && !strcmp(argv[1], "absent");
    late = argc == 2 && !strcmp(argv[1], "late");
    const bool lvgl_busy = argc == 2 && !strcmp(argv[1], "lvgl-busy");
    if (lvgl_busy) display_timeouts = 2;
    cache_retry = argc == 2 && !strcmp(argv[1], "cache-retry");
    cache_shutdown = argc == 2 && !strcmp(argv[1], "cache-shutdown");
    stale_generation = argc == 2 && !strcmp(argv[1], "stale-generation");
    app_main();
    if (wifi_starts != (absent || cache_shutdown || stale_generation ? 0U : 1U)) return 42;
    if (cache_retry && (refresh_requests != 2U || ticks < 8200U)) return 44;
    if ((cache_shutdown || stale_generation) && !shutdown_requested) return 45;
    if (absent) {
        printf("local_services_ready=%u interactive=%u displays=%u keypads=%u stage=%s\n",
               local_time, interactive, displays, keypads, last_boot_stage ? last_boot_stage : "");
        if (local_ready != 1 || interactive != 0 || displays != 0 || keypads != 0 || !remote_worker) return 1;
        if (!last_boot_stage || strcmp(last_boot_stage, "POCKETBEAGLE STORAGE...") != 0) return 2;
        if (storage_manager_is_ready()) return 3;
        return 0;
    }
    printf("local_services_ready=%u interactive_ready=%u delta=%u\n", local_time, ui_time, ui_time - local_time);
    if (local_ready != 1 || interactive != 1 || displays != 1 || keypads != 1 || !remote_worker) return 1;
    if (!last_boot_stage || strcmp(last_boot_stage, "POCKETBEAGLE STORAGE...") != 0) return 2;
    if (lvgl_busy) return display_attempts == 3 && ui_time - local_time == 102 ? 0 : 6;
    if (!late) return 0;
    printf("premature_write_admission=%d storage_ready=%d\n", exposed_before_restore, storage_manager_is_ready());
    if (lock_depth || s_operation_depth || s_remote_restore_task || exposed_before_restore ||
        !storage_manager_is_ready() || displays != 1 || keypads != 1) return 4;
    if (storage_manager_operation_begin() != ESP_OK) return 6;
    storage_manager_operation_end();
    ++generation;
    if (storage_manager_is_ready() || storage_manager_operation_begin() != ESP_ERR_INVALID_STATE) return 5;
    return 0;
}

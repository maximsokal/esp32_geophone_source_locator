#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "device_status.h"
#include "sensor_bus_errors.h"

#include "../../components/ina3221_monitor/ina3221_monitor.c"

#ifndef INA3221_MONITOR_HAS_DEVICE_ERROR_POLICY
/* Scratch-baseline adapter for the pre-MAX-440 source snapshot. */
static bool ina3221_monitor_device_error_invalidates(
    uint32_t consecutive_device_errors,
    bool has_last_good_sample,
    uint64_t last_good_age_ms
)
{
    return !has_last_good_sample || consecutive_device_errors >= 3U ||
        last_good_age_ms >= 5000U;
}
#endif

void sensor_bus_log_diag_summary(uint32_t now_ms)
{
    (void)now_ms;
}

static hw_module_state_t monitor_state;

void hw_inventory_report(hw_module_id_t id, hw_module_state_t state, const char *reason)
{
    assert(id == HW_MODULE_POWER_MONITOR && reason != NULL);
    monitor_state = state;
}

static int s_task_token;
static TaskFunction_t s_worker_entry;
static void *s_worker_argument;
static bool s_fail_task_create;
static unsigned s_task_create_calls;
static unsigned s_notify_give_calls;
static unsigned s_notify_take_calls;
static TickType_t s_last_wait_ticks;
static int64_t s_fake_time_us;
static unsigned s_delay_calls;
static unsigned s_delete_calls;
static unsigned s_critical_enters;
static unsigned s_critical_exits;

typedef enum {
    DELAY_ACTION_NONE = 0,
    DELAY_ACTION_REGISTER_THEN_CLEAR,
    DELAY_ACTION_CLEAR_ON_FIRST,
} delay_action_t;

static delay_action_t s_delay_action;
static bool s_stop_on_wait;

static esp_err_t s_open_result;
static esp_err_t s_read_result;
static esp_err_t s_read_results[64];
static unsigned s_read_result_count;
static unsigned s_read_result_index;
static unsigned s_open_calls;
static uint64_t s_open_times_ms[16];
static unsigned s_read_calls;
static unsigned s_close_calls;
static int64_t s_quiet_start_us;
static int64_t s_quiet_end_us;
static bool s_quiet_on_next_read;
static bool s_quiet_on_next_open;

static unsigned s_classify_calls;
static unsigned s_classifier_update_calls;
static unsigned s_make_decision_calls;

static unsigned s_set_power_calls;
static unsigned s_set_channel_calls;
static unsigned s_set_battery_calls;
static bool s_last_power_valid;
static bool s_all_channels_invalid;
static bool s_last_battery_present;
static bool s_last_battery_percent_valid;
static bool s_last_usb_present;
static bool s_last_charging;
static device_power_source_t s_last_source;
static float s_last_power_voltage;
static float s_last_power_current;
static bool s_fake_battery_present = true;
static uint64_t s_fake_wait_advance_us = 1000000U;
static unsigned s_busy_log_calls;
static unsigned s_pause_log_calls;
static unsigned s_resume_log_calls;
static char s_resume_log[128];
static char s_last_busy_log[128];
static device_power_state_t s_power_state_at_busy;
static ina3221_monitor_rail_t s_rail_at_busy;
static device_power_state_t s_power_state_after_device_error;
static ina3221_monitor_rail_t s_rail_after_device_error;
static bool s_sensor_bus_owned;
static unsigned s_limits_warning_calls;

esp_err_t sensor_bus_owner_try_acquire(void)
{
    assert(!s_sensor_bus_owned);
    s_sensor_bus_owned = true;
    return ESP_OK;
}

void sensor_bus_owner_release(void)
{
    assert(s_sensor_bus_owned);
    s_sensor_bus_owned = false;
}

bool sensor_bus_quiet_active(void)
{
    return s_quiet_end_us > s_quiet_start_us &&
        s_fake_time_us >= s_quiet_start_us && s_fake_time_us < s_quiet_end_us;
}

void ina3221_test_log(const char *tag, const char *format, ...)
{
    (void)tag;
    if (format != NULL && strstr(format, "action=limits_unprogrammed") != NULL) {
        assert(!s_sensor_bus_owned);
        ++s_limits_warning_calls;
    }
    if (format != NULL && strstr(format, "INA3221_PAUSED") != NULL) ++s_pause_log_calls;
    if (format != NULL && strstr(format, "INA3221_RESUMED") != NULL) {
        va_list args;
        va_start(args, format);
        (void)vsnprintf(s_resume_log, sizeof(s_resume_log), format, args);
        va_end(args);
        ++s_resume_log_calls;
    }
    if (format == NULL || strstr(format, "INA3221_BUS_BUSY_SKIPPED") == NULL) {
        return;
    }

    va_list arguments;
    va_start(arguments, format);
    (void)vsnprintf(s_last_busy_log, sizeof(s_last_busy_log), format, arguments);
    va_end(arguments);
    ++s_busy_log_calls;
}

/* MAX-180/183 */
static ina3221_power_state_t s_fake_source_state = INA3221_POWER_STATE_USB_CHARGING;
static float s_fake_battery_v = 4.0f;
static unsigned s_critical_handler_calls;
static int64_t s_critical_handler_time_us;
static device_power_state_t s_status_power_state;
static device_low_battery_phase_t s_status_low_battery;
static uint32_t s_status_shutdown_in_s;
static int32_t s_alerts[16];
static unsigned s_alert_count;

esp_err_t app_events_post_best_effort(app_event_type_t type, int32_t value)
{
    assert(type == APP_EVENT_POWER_BATTERY_ALERT);
    assert(s_alert_count < 16U);
    s_alerts[s_alert_count++] = value;
    return ESP_OK;
}

static device_battery_soc_quality_t s_status_soc_quality;

esp_err_t device_status_set_battery_soc_quality(device_battery_soc_quality_t quality)
{
    s_status_soc_quality = quality;
    return ESP_OK;
}

esp_err_t device_status_set_main(const device_main_status_t *main_status)
{
    assert(main_status != NULL);
    return ESP_OK;
}

esp_err_t device_status_set_power_state(
    device_power_state_t state,
    bool battery_full,
    device_low_battery_phase_t low_battery,
    uint32_t shutdown_in_s
)
{
    (void)battery_full;
    s_status_power_state = state;
    s_status_low_battery = low_battery;
    s_status_shutdown_in_s = shutdown_in_s;
    return ESP_OK;
}

/* MAX-245 */
static float s_ad7606_current_a = 0.10f;
static unsigned s_stop_after_waits;
/* Called from inside the worker's wait number s_wait_hook_at (1-based). */
static void (*s_wait_hook)(void);
static unsigned s_wait_hook_at;
static unsigned s_program_limits_calls;
static bool s_program_limits_valid;
static esp_err_t s_program_limits_result;
static device_power_overcurrent_t s_status_overcurrent[INA3221_POLICY_CHANNEL_COUNT];
static bool s_status_overcurrent_latched[INA3221_POLICY_CHANNEL_COUNT];

esp_err_t ina3221_driver_program_limits(ina3221_driver_t *driver, const ina3221_limits_t *limits)
{
    assert(driver != NULL && driver->ready);
    ++s_program_limits_calls;
    s_program_limits_valid = ina3221_limits_valid(limits, 0.1f);
    return s_program_limits_result;
}

const char *ina3221_policy_channel_name(size_t channel_index)
{
    (void)channel_index;
    return "stub";
}

esp_err_t device_status_set_power_channel_overcurrent(
    size_t channel_index,
    device_power_overcurrent_t overcurrent,
    bool latched
)
{
    assert(channel_index < INA3221_POLICY_CHANNEL_COUNT);
    s_status_overcurrent[channel_index] = overcurrent;
    s_status_overcurrent_latched[channel_index] = latched;
    return ESP_OK;
}

void test_port_enter_critical(portMUX_TYPE *mux)
{
    assert(mux != NULL);
    assert(mux->depth == 0U);
    mux->depth = 1U;
    ++s_critical_enters;
}

void test_port_exit_critical(portMUX_TYPE *mux)
{
    assert(mux != NULL);
    assert(mux->depth == 1U);
    mux->depth = 0U;
    ++s_critical_exits;
}

BaseType_t xTaskCreatePinnedToCore(
    TaskFunction_t task,
    const char *name,
    uint32_t stack_depth,
    void *argument,
    UBaseType_t priority,
    TaskHandle_t *created_task,
    BaseType_t core_id
)
{
    ++s_task_create_calls;
    assert(task != NULL);
    assert(strcmp(name, "ina3221") == 0);
    assert(stack_depth == APP_TASK_STACK_INA3221);
    assert(priority == APP_TASK_PRIORITY_INA3221);
    assert(core_id == APP_TASK_CORE_SERVICES);
    assert(created_task != NULL);

    if (s_fail_task_create) {
        return pdFALSE;
    }

    s_worker_entry = task;
    s_worker_argument = argument;
    *created_task = &s_task_token;
    return pdPASS;
}

TaskHandle_t xTaskGetCurrentTaskHandle(void)
{
    return &s_task_token;
}

BaseType_t xTaskNotifyGive(TaskHandle_t task)
{
    assert(task == &s_task_token);
    ++s_notify_give_calls;
    return pdTRUE;
}

uint32_t ulTaskNotifyTake(BaseType_t clear_on_exit, TickType_t ticks_to_wait)
{
    assert(clear_on_exit == pdTRUE);
    assert(
        ticks_to_wait == pdMS_TO_TICKS(50U) ||
        ticks_to_wait == pdMS_TO_TICKS(1000U) ||
        ticks_to_wait == pdMS_TO_TICKS(20U)
    );
    s_last_wait_ticks = ticks_to_wait;
    ++s_notify_take_calls;
    if (s_wait_hook != NULL && s_notify_take_calls == s_wait_hook_at) {
        s_wait_hook();
    }

    if (s_stop_after_waits != 0U && s_notify_take_calls < s_stop_after_waits) {
        s_fake_time_us += (int64_t)s_fake_wait_advance_us;
        return 0U;
    }
    if (s_stop_on_wait || s_stop_after_waits != 0U) {
        portENTER_CRITICAL(&s_state_lock);
        s_stop_requested = true;
        portEXIT_CRITICAL(&s_state_lock);
        return 1U;
    }

    return 0U;
}

int64_t esp_timer_get_time(void)
{
    return s_fake_time_us;
}

void vTaskDelay(TickType_t ticks)
{
    assert(ticks == pdMS_TO_TICKS(10U));
    ++s_delay_calls;

    if (s_delay_action == DELAY_ACTION_REGISTER_THEN_CLEAR) {
        if (s_delay_calls == 1U) {
            assert(ina3221_monitor_register_current_task());
        }
        else if (s_delay_calls == 2U) {
            ina3221_monitor_clear_current_task();
        }
    }
    else if (
        s_delay_action == DELAY_ACTION_CLEAR_ON_FIRST &&
        s_delay_calls == 1U
    ) {
        ina3221_monitor_clear_current_task();
    }
}

void vTaskDelete(TaskHandle_t task)
{
    assert(task == NULL);
    ++s_delete_calls;
}

esp_err_t ina3221_driver_open(ina3221_driver_t *driver)
{
    assert(driver != NULL);
    assert(s_open_calls < sizeof(s_open_times_ms) / sizeof(s_open_times_ms[0]));
    s_open_times_ms[s_open_calls] = (uint64_t)(s_fake_time_us / 1000);
    ++s_open_calls;
    if (s_quiet_on_next_open) {
        s_quiet_on_next_open = false;
        s_quiet_start_us = s_fake_time_us;
        s_quiet_end_us = s_fake_time_us + INT64_C(2000000);
        return SENSOR_BUS_ERR_MUTEX_BUSY;
    }
    if (s_open_result == ESP_OK) {
        driver->ready = true;
    }
    return s_open_result;
}

void ina3221_driver_close(ina3221_driver_t *driver)
{
    assert(driver != NULL);
    ++s_close_calls;
    driver->ready = false;
}

esp_err_t ina3221_driver_read_channels(
    ina3221_driver_t *driver,
    ina3221_channel_sample_t channels[INA3221_POLICY_CHANNEL_COUNT]
)
{
    assert(driver != NULL);
    assert(channels != NULL);
    assert(driver->ready);
    ++s_read_calls;
    if (s_quiet_on_next_read) {
        s_quiet_on_next_read = false;
        s_quiet_start_us = s_fake_time_us;
        s_quiet_end_us = s_fake_time_us + INT64_C(2000000);
    }
    if (sensor_bus_quiet_active()) return SENSOR_BUS_ERR_MUTEX_BUSY;

    esp_err_t read_result = s_read_result;
    if (s_read_result_index < s_read_result_count) {
        read_result = s_read_results[s_read_result_index++];
    }
    if (read_result != ESP_OK) {
        return read_result;
    }

    channels[0] = (ina3221_channel_sample_t) {
        .valid = true,
        .bus_voltage_v = 4.0f,
        .current_a = -0.25f,
    };
    channels[1] = (ina3221_channel_sample_t) {
        .valid = true,
        .bus_voltage_v = 5.1f,
        .current_a = 0.30f,
    };
    channels[2] = (ina3221_channel_sample_t) {
        .valid = true,
        .bus_voltage_v = 5.0f,
        .current_a = s_ad7606_current_a,
    };
    return ESP_OK;
}

ina3221_power_state_t ina3221_policy_classify_instant(
    const ina3221_channel_sample_t channels[INA3221_POLICY_CHANNEL_COUNT]
)
{
    assert(channels != NULL);
    ++s_classify_calls;
    return s_fake_source_state;
}

ina3221_power_state_t ina3221_policy_classifier_update(
    ina3221_power_classifier_t *classifier,
    ina3221_power_state_t instantaneous_state
)
{
    assert(classifier != NULL);
    ++s_classifier_update_calls;
    classifier->initialized = true;
    classifier->stable_state = instantaneous_state;
    return instantaneous_state;
}

void ina3221_policy_make_decision(
    const ina3221_channel_sample_t channels[INA3221_POLICY_CHANNEL_COUNT],
    ina3221_power_state_t stable_state,
    ina3221_power_decision_t *decision
)
{
    assert(channels != NULL);
    assert(decision != NULL);
    assert(stable_state == s_fake_source_state);
    ++s_make_decision_calls;

    *decision = (ina3221_power_decision_t) {
        .state = stable_state,
        .battery_present = s_fake_battery_present,
        .battery_percent_valid = true,
        .battery_voltage_v = s_fake_battery_v,
        .battery_current_a = -0.25f,
        .battery_percent_estimate = 75.0f,
        .usb_present = true,
        .charging = true,
    };
}

const char *ina3221_policy_state_name(ina3221_power_state_t state)
{
    (void)state;
    return "stub";
}

esp_err_t device_status_set_power(float voltage_v, float current_a, bool valid)
{
    ++s_set_power_calls;
    s_last_power_voltage = voltage_v;
    s_last_power_current = current_a;
    s_last_power_valid = valid;
    return ESP_OK;
}

esp_err_t device_status_set_power_channel(
    size_t channel_index,
    float voltage_v,
    float current_a,
    bool valid
)
{
    assert(channel_index < INA3221_POLICY_CHANNEL_COUNT);
    (void)voltage_v;
    (void)current_a;
    ++s_set_channel_calls;
    if (valid) {
        s_all_channels_invalid = false;
    }
    return ESP_OK;
}

esp_err_t device_status_set_power_battery(
    float battery_voltage_v,
    float battery_current_a,
    float battery_percent_estimate,
    bool battery_present,
    bool battery_percent_valid,
    bool usb_present,
    bool charging,
    device_power_source_t source
)
{
    (void)battery_voltage_v;
    (void)battery_current_a;
    (void)battery_percent_estimate;
    ++s_set_battery_calls;
    s_last_battery_present = battery_present;
    s_last_battery_percent_valid = battery_percent_valid;
    s_last_usb_present = usb_present;
    s_last_charging = charging;
    s_last_source = source;
    return ESP_OK;
}

static void reset_fakes(void)
{
    s_worker_entry = NULL;
    s_worker_argument = NULL;
    s_fail_task_create = false;
    s_task_create_calls = 0U;
    s_notify_give_calls = 0U;
    s_notify_take_calls = 0U;
    s_last_wait_ticks = 0U;
    s_fake_time_us = 0;
    s_fake_wait_advance_us = 1000000U;
    s_delay_calls = 0U;
    s_delete_calls = 0U;
    s_critical_enters = 0U;
    s_critical_exits = 0U;
    s_delay_action = DELAY_ACTION_NONE;
    s_stop_on_wait = false;

    s_open_result = ESP_OK;
    s_read_result = ESP_OK;
    memset(s_read_results, 0, sizeof(s_read_results));
    s_read_result_count = 0U;
    s_read_result_index = 0U;
    s_open_calls = 0U;
    memset(s_open_times_ms, 0, sizeof(s_open_times_ms));
    s_read_calls = 0U;
    s_close_calls = 0U;
    s_quiet_start_us = 0;
    s_quiet_end_us = 0;
    s_quiet_on_next_read = false;
    s_quiet_on_next_open = false;

    s_classify_calls = 0U;
    s_classifier_update_calls = 0U;
    s_make_decision_calls = 0U;

    s_set_power_calls = 0U;
    s_set_channel_calls = 0U;
    s_set_battery_calls = 0U;
    s_last_power_valid = false;
    s_all_channels_invalid = true;
    s_last_battery_present = false;
    s_last_battery_percent_valid = false;
    s_last_usb_present = false;
    s_last_charging = false;
    s_last_source = DEVICE_POWER_SOURCE_UNKNOWN;
    s_last_power_voltage = 0.0f;
    s_last_power_current = 0.0f;
    s_fake_battery_present = true;
    s_busy_log_calls = 0U;
    s_pause_log_calls = 0U;
    s_resume_log_calls = 0U;
    s_resume_log[0] = '\0';
    s_last_busy_log[0] = '\0';
    s_power_state_at_busy = DEVICE_POWER_STATE_UNKNOWN;
    memset(&s_rail_at_busy, 0, sizeof(s_rail_at_busy));
    s_power_state_after_device_error = DEVICE_POWER_STATE_UNKNOWN;
    memset(&s_rail_after_device_error, 0, sizeof(s_rail_after_device_error));

    s_task = NULL;
    s_starting = false;
    s_stop_requested = false;
    s_fast_sampling_deadline_us = 0;
    s_state_lock.depth = 0U;

    s_ad7606_current_a = 0.10f;
    s_fake_source_state = INA3221_POWER_STATE_USB_CHARGING;
    s_fake_battery_v = 4.0f;
    s_critical_handler_calls = 0U;
    s_critical_handler_time_us = 0;
    s_status_power_state = DEVICE_POWER_STATE_UNKNOWN;
    s_status_low_battery = DEVICE_LOW_BATTERY_NORMAL;
    s_status_shutdown_in_s = 0U;
    s_status_soc_quality = DEVICE_BATTERY_SOC_INVALID;
    s_alert_count = 0U;
    ina3221_monitor_set_critical_battery_handler(NULL);
    s_stop_after_waits = 0U;
    s_wait_hook = NULL;
    s_wait_hook_at = 0U;
    s_program_limits_calls = 0U;
    s_program_limits_valid = false;
    s_program_limits_result = ESP_OK;
    s_limits_warning_calls = 0U;
    memset(s_status_overcurrent, 0, sizeof(s_status_overcurrent));
    memset(s_status_overcurrent_latched, 0, sizeof(s_status_overcurrent_latched));
    memset(s_rails, 0, sizeof(s_rails));
    s_overcurrent_clear_mask = 0U;
}


static void set_fake_read_results(const esp_err_t *results, unsigned count)
{
    assert(results != NULL);
    assert(count <= sizeof(s_read_results) / sizeof(s_read_results[0]));
    memcpy(s_read_results, results, count * sizeof(s_read_results[0]));
    s_read_result_count = count;
    s_read_result_index = 0U;
}


static void capture_power_state_during_busy(void)
{
    s_power_state_at_busy = s_status_power_state;
    assert(ina3221_monitor_get_rail(
        INA3221_MONITOR_RAIL_BATTERY, &s_rail_at_busy
    ) == ESP_OK);
}


static void capture_after_device_error(void)
{
    s_power_state_after_device_error = s_status_power_state;
    assert(ina3221_monitor_get_rail(
        INA3221_MONITOR_RAIL_AD7606_5V, &s_rail_after_device_error
    ) == ESP_OK);
}

static void assert_lock_balanced(void)
{
    assert(s_state_lock.depth == 0U);
    assert(s_critical_enters == s_critical_exits);
}

static void test_create_failure_rolls_back_and_retries(void)
{
    reset_fakes();
    s_fail_task_create = true;

    assert(ina3221_monitor_start() == ESP_ERR_NO_MEM);
    assert(s_task_create_calls == 1U);
    assert(!s_starting);
    assert(s_task == NULL);
    assert(!s_stop_requested);

    s_fail_task_create = false;
    assert(ina3221_monitor_start() == ESP_OK);
    assert(s_task_create_calls == 2U);
    assert(s_starting);
    assert(s_task == NULL);
    assert(s_worker_entry != NULL);
    assert_lock_balanced();
}

static void test_start_is_idempotent_during_creation_handoff(void)
{
    reset_fakes();

    assert(ina3221_monitor_start() == ESP_OK);
    assert(ina3221_monitor_start() == ESP_OK);
    assert(s_task_create_calls == 1U);
    assert(s_starting);
    assert_lock_balanced();
}

static void test_start_is_rejected_while_stop_is_active(void)
{
    reset_fakes();
    s_task = &s_task_token;
    s_stop_requested = true;

    assert(ina3221_monitor_start() == ESP_ERR_INVALID_STATE);
    assert(s_task_create_calls == 0U);
    assert_lock_balanced();
}

static void test_stop_handles_delayed_worker_registration(void)
{
    reset_fakes();
    assert(ina3221_monitor_start() == ESP_OK);
    assert(s_starting);

    s_delay_action = DELAY_ACTION_REGISTER_THEN_CLEAR;
    ina3221_monitor_stop();

    assert(s_delay_calls == 2U);
    assert(s_notify_give_calls == 0U);
    assert(s_task == NULL);
    assert(!s_starting);
    assert(!s_stop_requested);

    assert(ina3221_monitor_start() == ESP_OK);
    assert(s_task_create_calls == 2U);
    assert_lock_balanced();
}

static void test_stop_notifies_running_worker_once(void)
{
    reset_fakes();
    assert(ina3221_monitor_start() == ESP_OK);
    assert(!ina3221_monitor_register_current_task());
    assert(s_task == &s_task_token);
    assert(!s_starting);

    s_delay_action = DELAY_ACTION_CLEAR_ON_FIRST;
    ina3221_monitor_stop();

    assert(s_notify_give_calls == 1U);
    assert(s_delay_calls == 1U);
    assert(s_task == NULL);
    assert(!s_stop_requested);

    assert(ina3221_monitor_start() == ESP_OK);
    assert(s_task_create_calls == 2U);
    assert_lock_balanced();
}

static void test_worker_publishes_normal_sample_and_cleans_up(void)
{
    reset_fakes();
    assert(ina3221_monitor_start() == ESP_OK);
    s_stop_on_wait = true;

    s_worker_entry(s_worker_argument);

    assert(s_open_calls == 1U);
    assert(s_read_calls == 1U);
    assert(s_close_calls == 1U);
    assert(s_classify_calls == 1U);
    assert(s_classifier_update_calls == 1U);
    assert(s_make_decision_calls == 1U);
    assert(s_set_channel_calls == 3U);
    assert(s_set_power_calls == 1U);
    assert(s_last_power_valid);
    assert(s_last_power_voltage > 5.0f);
    assert(s_last_power_current > 0.0f);
    assert(s_set_battery_calls == 1U);
    assert(s_last_battery_present);
    assert(s_last_battery_percent_valid);
    assert(s_last_usb_present);
    assert(s_last_charging);
    assert(s_last_source == DEVICE_POWER_SOURCE_USB);
    assert(s_notify_take_calls == 1U);
    assert(s_delete_calls == 1U);
    assert(s_task == NULL);
    assert(!s_starting);
    assert_lock_balanced();

    /* MAX-242: the AD7606 rail reading is published with its timestamp. */
    ina3221_monitor_rail_t rail;
    assert(ina3221_monitor_get_rail(INA3221_MONITOR_RAIL_AD7606_5V, &rail) == ESP_OK);
    assert(rail.available && rail.valid);
    assert(rail.sampled_at_us == s_fake_time_us);
    assert(ina3221_monitor_get_rail(3U, &rail) == ESP_ERR_INVALID_ARG);
    assert(ina3221_monitor_get_rail(0U, NULL) == ESP_ERR_INVALID_ARG);
    assert_lock_balanced();
}

static void test_open_failure_publishes_invalid_and_stops_on_notification(void)
{
    reset_fakes();
    s_open_result = ESP_FAIL;
    assert(ina3221_monitor_start() == ESP_OK);
    s_stop_on_wait = true;

    s_worker_entry(s_worker_argument);

    assert(s_open_calls == 1U);
    assert(s_read_calls == 0U);
    assert(s_set_power_calls == 1U);
    assert(!s_last_power_valid);
    assert(s_set_channel_calls == 3U);
    assert(s_all_channels_invalid);
    assert(s_set_battery_calls == 1U);
    assert(!s_last_battery_present);
    assert(!s_last_battery_percent_valid);
    assert(!s_last_usb_present);
    assert(!s_last_charging);
    assert(s_last_source == DEVICE_POWER_SOURCE_UNKNOWN);
    assert(s_notify_take_calls == 1U);
    assert(s_delete_calls == 1U);
    assert(s_task == NULL);
    assert_lock_balanced();
}

static void test_absent_ina_retries_at_least_five_seconds_apart(void)
{
    reset_fakes();
    monitor_state = HW_STATE_UNKNOWN;
    s_open_result = ESP_ERR_INVALID_STATE; /* IDF 5.5 wrapper NACK */
    assert(ina3221_monitor_start() == ESP_OK);
    s_stop_after_waits = 7U;

    s_worker_entry(s_worker_argument);

    assert(monitor_state == HW_STATE_ABSENT);
    assert(s_open_calls == 2U);
    assert(s_open_times_ms[1] - s_open_times_ms[0] >= 5000U);
    assert(s_read_calls == 0U);
    assert(s_close_calls == 1U);
}

static void test_read_failure_invalidates_and_closes_driver(void)
{
    reset_fakes();
    s_read_result = ESP_FAIL;
    assert(ina3221_monitor_start() == ESP_OK);
    s_stop_on_wait = true;

    s_worker_entry(s_worker_argument);

    assert(s_open_calls == 1U);
    assert(s_read_calls == 1U);
    assert(s_close_calls == 2U);
    assert(s_set_power_calls == 1U);
    assert(!s_last_power_valid);
    assert(s_set_channel_calls == 3U);
    assert(s_all_channels_invalid);
    assert(s_set_battery_calls == 1U);
    assert(s_status_power_state == DEVICE_POWER_STATE_UNKNOWN);
    assert(s_notify_take_calls == 1U);
    assert(s_delete_calls == 1U);
    assert(s_task == NULL);
    assert_lock_balanced();

    /* A failed read publishes an available-but-invalid rail, never the
     * previous good voltage. */
    ina3221_monitor_rail_t rail;
    assert(ina3221_monitor_get_rail(INA3221_MONITOR_RAIL_AD7606_5V, &rail) == ESP_OK);
    assert(rail.available && !rail.valid);
    assert_lock_balanced();
}


static void test_I6_device_NACK_error_policy_pinned(void)
{
    reset_fakes();
    s_fake_source_state = INA3221_POWER_STATE_USB;
    s_fake_battery_present = false;
    const esp_err_t results[] = { ESP_OK, ESP_FAIL };
    set_fake_read_results(results, sizeof(results) / sizeof(results[0]));
    assert(ina3221_monitor_start() == ESP_OK);
    s_stop_after_waits = 2U;
    s_worker_entry(s_worker_argument);

    assert(s_read_calls == 2U);
    assert(s_close_calls == 2U); /* error close plus normal worker cleanup */
    assert(s_classifier_update_calls == 1U);
    assert(s_status_power_state == DEVICE_POWER_STATE_USB_ONLY_NO_BATTERY);
    assert(s_last_source == DEVICE_POWER_SOURCE_USB);
    assert(s_set_battery_calls == 1U);
    ina3221_monitor_rail_t rail;
    assert(ina3221_monitor_get_rail(INA3221_MONITOR_RAIL_BATTERY, &rail) == ESP_OK);
    assert(rail.available && rail.valid && rail.stale && rail.age_ms == 1000U);
    assert_lock_balanced();
}


static void test_I3_three_consecutive_device_errors_invalidate_after_backoff(void)
{
    assert(!ina3221_monitor_device_error_invalidates(1U, true, 1000U));
    assert(!ina3221_monitor_device_error_invalidates(2U, true, 2000U));
    assert(ina3221_monitor_device_error_invalidates(3U, true, 3000U));

    reset_fakes();
    const esp_err_t results[] = { ESP_OK, ESP_FAIL, ESP_FAIL, ESP_FAIL };
    set_fake_read_results(results, sizeof(results) / sizeof(results[0]));
    assert(ina3221_monitor_start() == ESP_OK);
    s_wait_hook = capture_after_device_error;
    s_wait_hook_at = 2U;
    s_stop_after_waits = 12U;
    s_worker_entry(s_worker_argument);

    assert(s_read_calls == 4U);
    assert(s_open_calls == 3U);
    assert(s_open_times_ms[1] - s_open_times_ms[0] >= 5000U);
    assert(s_open_times_ms[2] - s_open_times_ms[1] >= 5000U);
    assert(s_close_calls == 4U);
    assert(s_classifier_update_calls == 1U);
    assert(s_power_state_after_device_error != DEVICE_POWER_STATE_UNKNOWN);
    assert(s_rail_after_device_error.valid && s_rail_after_device_error.stale);
    assert(s_rail_after_device_error.age_ms == 1000U);
    assert(s_status_power_state == DEVICE_POWER_STATE_UNKNOWN);
    ina3221_monitor_rail_t rail;
    assert(ina3221_monitor_get_rail(INA3221_MONITOR_RAIL_AD7606_5V, &rail) == ESP_OK);
    assert(!rail.valid && rail.stale && rail.age_ms >= 5000U);
    assert_lock_balanced();
}


static void test_I1_single_mutex_busy_does_not_invalidate_or_close_driver(void)
{
    reset_fakes();
    const esp_err_t results[] = { ESP_OK, SENSOR_BUS_ERR_MUTEX_BUSY };
    set_fake_read_results(results, sizeof(results) / sizeof(results[0]));
    assert(ina3221_monitor_start() == ESP_OK);
    s_stop_after_waits = 2U;
    s_worker_entry(s_worker_argument);

    assert(s_read_calls == 2U);
    assert(s_close_calls == 1U); /* normal worker cleanup only */
    assert(s_classifier_update_calls == 1U);
    assert(s_set_power_calls == 1U);
    assert(s_last_power_valid);

    ina3221_monitor_rail_t rail;
    assert(ina3221_monitor_get_rail(INA3221_MONITOR_RAIL_AD7606_5V, &rail) == ESP_OK);
    assert(rail.available && rail.valid && rail.stale);
    assert(rail.age_ms == 1000U);
    assert(rail.bus_voltage_v == 5.0f);
    assert(rail.current_a == s_ad7606_current_a);
    assert_lock_balanced();
}


static void test_I2_owner_hold_budget_error_treated_like_busy(void)
{
    reset_fakes();
    const esp_err_t results[] = { ESP_OK, SENSOR_BUS_ERR_OWNER_HOLD_BUDGET };
    set_fake_read_results(results, sizeof(results) / sizeof(results[0]));
    assert(ina3221_monitor_start() == ESP_OK);
    s_stop_after_waits = 2U;
    s_worker_entry(s_worker_argument);

    assert(s_read_calls == 2U);
    assert(s_close_calls == 1U);
    assert(s_classifier_update_calls == 1U);
    ina3221_monitor_rail_t rail;
    assert(ina3221_monitor_get_rail(INA3221_MONITOR_RAIL_BATTERY, &rail) == ESP_OK);
    assert(rail.valid && rail.stale && rail.age_ms == 1000U);
    assert_lock_balanced();
}


static void test_I4_stale_limit_10s(void)
{
    ina3221_monitor_rail_t rail;
    const esp_err_t results[] = { ESP_OK, SENSOR_BUS_ERR_MUTEX_BUSY };

    reset_fakes();
    set_fake_read_results(results, sizeof(results) / sizeof(results[0]));
    s_fake_wait_advance_us = 9999000U;
    assert(ina3221_monitor_start() == ESP_OK);
    s_stop_after_waits = 2U;
    s_worker_entry(s_worker_argument);
    assert(ina3221_monitor_get_rail(INA3221_MONITOR_RAIL_BATTERY, &rail) == ESP_OK);
    assert(rail.available && rail.valid && rail.stale);
    assert(rail.age_ms == 9999U);
    assert_lock_balanced();

    reset_fakes();
    set_fake_read_results(results, sizeof(results) / sizeof(results[0]));
    s_fake_wait_advance_us = 10000000U;
    assert(ina3221_monitor_start() == ESP_OK);
    s_stop_after_waits = 2U;
    s_worker_entry(s_worker_argument);
    assert(ina3221_monitor_get_rail(INA3221_MONITOR_RAIL_BATTERY, &rail) == ESP_OK);
    assert(rail.available && !rail.valid && rail.stale);
    assert(rail.age_ms == 10000U);
    assert_lock_balanced();
}


static void test_I5_busy_then_ok_clears_stale_and_keeps_power_state(void)
{
    reset_fakes();
    s_fake_source_state = INA3221_POWER_STATE_USB;
    s_fake_battery_present = false;
    const esp_err_t results[] = {
        ESP_OK, ESP_OK, ESP_OK, ESP_OK, ESP_OK,
        SENSOR_BUS_ERR_MUTEX_BUSY,
        ESP_OK,
    };
    set_fake_read_results(results, sizeof(results) / sizeof(results[0]));
    assert(ina3221_monitor_start() == ESP_OK);
    s_wait_hook = capture_power_state_during_busy;
    s_wait_hook_at = 6U;
    s_stop_after_waits = 7U;
    s_worker_entry(s_worker_argument);

    assert(s_power_state_at_busy == DEVICE_POWER_STATE_USB_ONLY_NO_BATTERY);
    assert(s_rail_at_busy.valid && s_rail_at_busy.stale);
    assert(s_rail_at_busy.age_ms == 1000U);
    assert(s_status_power_state == DEVICE_POWER_STATE_USB_ONLY_NO_BATTERY);
    assert(s_read_calls == 7U);
    assert(s_close_calls == 1U);

    ina3221_monitor_rail_t rail;
    assert(ina3221_monitor_get_rail(INA3221_MONITOR_RAIL_BATTERY, &rail) == ESP_OK);
    assert(rail.valid && !rail.stale && rail.age_ms == 0U);
    assert_lock_balanced();
}


static void test_I7_period_retry_and_fast_period_tolerances(void)
{
    reset_fakes();
    assert(ina3221_monitor_start() == ESP_OK);
    s_stop_after_waits = 2U;
    s_worker_entry(s_worker_argument);
    assert(s_fake_time_us >= 950000 && s_fake_time_us <= 1050000);
    assert(s_last_wait_ticks == pdMS_TO_TICKS(1000U));

    reset_fakes();
    s_open_result = ESP_FAIL;
    assert(ina3221_monitor_start() == ESP_OK);
    s_stop_after_waits = 7U;
    s_worker_entry(s_worker_argument);
    assert(s_open_calls == 2U);
    assert(s_open_times_ms[1] - s_open_times_ms[0] >= 5000U);

    reset_fakes();
    s_read_result = ESP_FAIL;
    assert(ina3221_monitor_start() == ESP_OK);
    s_stop_after_waits = 7U;
    s_worker_entry(s_worker_argument);
    assert(s_read_calls == 2U);
    assert(s_open_calls == 2U);
    assert(s_open_times_ms[1] - s_open_times_ms[0] >= 5000U);

    reset_fakes();
    ina3221_monitor_request_fast_sampling(100U);
    s_fake_wait_advance_us = 20000U;
    assert(ina3221_monitor_start() == ESP_OK);
    s_stop_after_waits = 2U;
    s_worker_entry(s_worker_argument);
    assert(s_last_wait_ticks == pdMS_TO_TICKS(20U));
    assert(s_fake_time_us >= 19000 && s_fake_time_us <= 21000);
    assert_lock_balanced();
}


static void test_I8_busy_skip_log_has_counter_age_and_rate_limit(void)
{
    reset_fakes();
    const esp_err_t results[] = {
        ESP_OK,
        SENSOR_BUS_ERR_MUTEX_BUSY, SENSOR_BUS_ERR_MUTEX_BUSY,
        SENSOR_BUS_ERR_MUTEX_BUSY, SENSOR_BUS_ERR_MUTEX_BUSY,
        SENSOR_BUS_ERR_MUTEX_BUSY, SENSOR_BUS_ERR_MUTEX_BUSY,
    };
    set_fake_read_results(results, sizeof(results) / sizeof(results[0]));
    assert(ina3221_monitor_start() == ESP_OK);
    s_stop_after_waits = 7U;
    s_worker_entry(s_worker_argument);

    assert(s_busy_log_calls == 2U);
    assert(strstr(s_last_busy_log, "consecutive=6") != NULL);
    assert(strstr(s_last_busy_log, "age_ms=6000") != NULL);
    assert(s_close_calls == 1U);
    assert(s_classifier_update_calls == 1U);
    assert_lock_balanced();
}

static void test_fast_sampling_request_without_running_task_stores_deadline_only(void)
{
    reset_fakes();
    s_fake_time_us = 10;

    ina3221_monitor_request_fast_sampling(1);

    assert(s_notify_give_calls == 0U);
    assert(ina3221_monitor_fast_sampling_active());
    assert_lock_balanced();
}

static void test_fast_sampling_wakes_worker_and_uses_fast_period(void)
{
    reset_fakes();
    assert(ina3221_monitor_start() == ESP_OK);
    assert(!ina3221_monitor_register_current_task());
    assert(s_task == &s_task_token);

    s_fake_time_us = 1000;
    assert(!ina3221_monitor_fast_sampling_active());

    ina3221_monitor_request_fast_sampling(500);

    assert(s_notify_give_calls == 1U);
    assert(ina3221_monitor_fast_sampling_active());

    s_stop_on_wait = true;
    s_worker_entry(s_worker_argument);

    assert(s_last_wait_ticks == pdMS_TO_TICKS(20U));

    s_fake_time_us = 501000;
    assert(!ina3221_monitor_fast_sampling_active());
    assert_lock_balanced();
}

static void test_limits_are_programmed_after_open(void)
{
    reset_fakes();
    assert(ina3221_monitor_start() == ESP_OK);
    s_stop_on_wait = true;
    s_worker_entry(s_worker_argument);
    assert(s_program_limits_calls == 1U);
    assert(s_program_limits_valid);
    /* Normal currents: nothing reported. */
    for (size_t i = 0; i < INA3221_POLICY_CHANNEL_COUNT; ++i) {
        assert(s_status_overcurrent[i] == DEVICE_POWER_OVERCURRENT_NONE);
    }
    assert_lock_balanced();
}

static void test_limit_write_failure_keeps_sampling(void)
{
    reset_fakes();
    s_program_limits_result = ESP_FAIL;
    assert(ina3221_monitor_start() == ESP_OK);
    s_stop_on_wait = true;
    s_worker_entry(s_worker_argument);
    assert(s_open_calls == 1U && s_program_limits_calls == 1U);
    assert(s_limits_warning_calls == 1U);
    assert(s_read_calls == 1U && s_last_power_valid);
    assert(!s_sensor_bus_owned);
    assert_lock_balanced();
}

static void test_ad7606_overcurrent_latches_and_is_published(void)
{
    reset_fakes();
    s_ad7606_current_a = 0.40f; /* above the 250 mA critical default */
    assert(ina3221_monitor_start() == ESP_OK);
    s_stop_after_waits = 3U;    /* three samples */
    s_worker_entry(s_worker_argument);
    assert(s_read_calls == 3U);

    ina3221_monitor_rail_t rail;
    assert(ina3221_monitor_get_rail(INA3221_MONITOR_RAIL_AD7606_5V, &rail) == ESP_OK);
    assert(rail.overcurrent_level == (int)INA3221_OVERCURRENT_CRITICAL);
    assert(rail.overcurrent_latched);
    assert(rail.overcurrent_latched_current_a > 0.39f);
    assert(s_status_overcurrent[2] == DEVICE_POWER_OVERCURRENT_CRITICAL);
    assert(s_status_overcurrent_latched[2]);
    /* Other rails untouched. */
    assert(!s_status_overcurrent_latched[0] && !s_status_overcurrent_latched[1]);

    /* Explicit clear: published state clears at once... */
    assert(ina3221_monitor_clear_overcurrent(INA3221_MONITOR_RAIL_AD7606_5V) == ESP_OK);
    assert(ina3221_monitor_get_rail(INA3221_MONITOR_RAIL_AD7606_5V, &rail) == ESP_OK);
    assert(!rail.overcurrent_latched && rail.overcurrent_level == 0);
    assert(!s_status_overcurrent_latched[2]);
    assert(ina3221_monitor_clear_overcurrent(3U) == ESP_ERR_INVALID_ARG);
    assert_lock_balanced();
}

static void clear_and_heal_ad7606(void)
{
    assert(ina3221_monitor_clear_overcurrent(INA3221_MONITOR_RAIL_AD7606_5V) == ESP_OK);
    s_ad7606_current_a = 0.05f; /* fault removed */
}

static void test_overcurrent_clear_reaches_the_running_worker(void)
{
    /* One run: two faulty samples latch, then (between samples) the latch
     * is cleared and the fault removed. The worker must drop its own
     * latch, otherwise the next sample would publish it again. */
    reset_fakes();
    s_ad7606_current_a = 0.40f;
    assert(ina3221_monitor_start() == ESP_OK);
    s_wait_hook = clear_and_heal_ad7606;
    s_wait_hook_at = 2U;          /* after sample 2 (latched) */
    s_stop_after_waits = 4U;      /* samples 3 and 4 are healthy */
    s_worker_entry(s_worker_argument);
    assert(s_read_calls == 4U);

    ina3221_monitor_rail_t rail;
    assert(ina3221_monitor_get_rail(INA3221_MONITOR_RAIL_AD7606_5V, &rail) == ESP_OK);
    assert(!rail.overcurrent_latched);
    assert(rail.overcurrent_level == (int)INA3221_OVERCURRENT_NONE);
    assert(!s_status_overcurrent_latched[2]);
    assert_lock_balanced();
}

static void critical_handler(void)
{
    ++s_critical_handler_calls;
    s_critical_handler_time_us = s_fake_time_us;
}

static void plug_usb(void)
{
    s_fake_source_state = INA3221_POWER_STATE_USB_CHARGING;
}

static void fail_next_power_read(void)
{
    s_read_result = ESP_FAIL;
}

static void test_read_failure_clears_last_power_state(void)
{
    reset_fakes();
    ina3221_monitor_set_critical_battery_handler(critical_handler);
    s_fake_source_state = INA3221_POWER_STATE_BATTERY;
    s_fake_battery_v = 3.90f;
    assert(ina3221_monitor_start() == ESP_OK);
    s_wait_hook = fail_next_power_read;
    s_wait_hook_at = 1U;
    s_stop_after_waits = 11U; /* wait through the 10 s last-good expiry */
    s_worker_entry(s_worker_argument);

    /* Good read, the failing read, and one more failing read after the 5 s retry backoff. */
    assert(s_read_calls == 3U);
    assert(s_status_power_state == DEVICE_POWER_STATE_UNKNOWN);
    assert(s_status_low_battery == DEVICE_LOW_BATTERY_NORMAL);
    assert(s_critical_handler_calls == 0U);
    assert(s_alert_count == 0U);
    assert(!s_last_battery_percent_valid);
    assert(!s_last_battery_present);
    assert(s_last_source == DEVICE_POWER_SOURCE_UNKNOWN);
    assert(s_status_soc_quality == DEVICE_BATTERY_SOC_INVALID);
    assert_lock_balanced();
}

static void test_repeated_read_failures_do_not_request_shutdown(void)
{
    reset_fakes();
    ina3221_monitor_set_critical_battery_handler(critical_handler);
    s_fake_source_state = INA3221_POWER_STATE_BATTERY;
    s_fake_battery_v = 3.20f;
    s_read_result = ESP_FAIL;
    assert(ina3221_monitor_start() == ESP_OK);
    s_stop_after_waits = 12U;
    s_worker_entry(s_worker_argument);

    assert(s_read_calls > 1U);
    assert(s_status_power_state == DEVICE_POWER_STATE_UNKNOWN);
    assert(s_status_low_battery == DEVICE_LOW_BATTERY_NORMAL);
    assert(s_critical_handler_calls == 0U);
    assert(s_alert_count == 0U);
    assert_lock_balanced();
}

static void test_repeated_read_failures_do_not_cancel_critical_countdown(void)
{
    reset_fakes();
    ina3221_monitor_set_critical_battery_handler(critical_handler);
    s_fake_source_state = INA3221_POWER_STATE_BATTERY;
    s_fake_battery_v = 3.20f;
    assert(ina3221_monitor_start() == ESP_OK);
    s_wait_hook = fail_next_power_read;
    s_wait_hook_at = 5U;
    s_stop_after_waits = 15U;
    s_worker_entry(s_worker_argument);

    assert(s_read_calls > 5U);
    assert(s_critical_handler_calls == 1U);
    assert(s_critical_handler_time_us == 14000000);
    assert(s_status_power_state == DEVICE_POWER_STATE_UNKNOWN);
    assert(s_status_low_battery == DEVICE_LOW_BATTERY_SHUTDOWN);
    assert(s_alert_count == 2U);
    assert(s_alerts[0] == APP_POWER_ALERT_CRITICAL_GRACE);
    assert(s_alerts[1] == APP_POWER_ALERT_SHUTDOWN);
    assert_lock_balanced();
}

static void test_critical_battery_requests_shutdown_after_grace(void)
{
    reset_fakes();
    ina3221_monitor_set_critical_battery_handler(critical_handler);
    s_fake_source_state = INA3221_POWER_STATE_BATTERY;
    s_fake_battery_v = 3.20f; /* below the 3.30 V default critical */
    assert(ina3221_monitor_start() == ESP_OK);
    s_stop_after_waits = 20U; /* 20 samples, 1 s apart */
    s_worker_entry(s_worker_argument);

    /* Critical confirmed on the 5th sample (t = 4 s), then 10 s of grace:
     * exactly one shutdown request, at t = 14 s. */
    assert(s_critical_handler_calls == 1U);
    assert(s_critical_handler_time_us == 14000000);
    assert(s_status_power_state == DEVICE_POWER_STATE_BATTERY_CRITICAL);
    assert(s_status_low_battery == DEVICE_LOW_BATTERY_SHUTDOWN);
    assert(s_alert_count == 2U);
    assert(s_alerts[0] == APP_POWER_ALERT_CRITICAL_GRACE);
    assert(s_alerts[1] == APP_POWER_ALERT_SHUTDOWN);
    assert_lock_balanced();
}

static void test_usb_during_grace_cancels_the_shutdown(void)
{
    reset_fakes();
    ina3221_monitor_set_critical_battery_handler(critical_handler);
    s_fake_source_state = INA3221_POWER_STATE_BATTERY;
    s_fake_battery_v = 3.20f;
    assert(ina3221_monitor_start() == ESP_OK);
    s_wait_hook = plug_usb;
    s_wait_hook_at = 8U;      /* USB plugged in 3-4 s into the grace */
    s_stop_after_waits = 25U;
    s_worker_entry(s_worker_argument);

    assert(s_critical_handler_calls == 0U);
    assert(s_status_low_battery == DEVICE_LOW_BATTERY_NORMAL);
    assert(s_status_power_state == DEVICE_POWER_STATE_USB_CHARGING);
    assert(s_alert_count == 2U);
    assert(s_alerts[0] == APP_POWER_ALERT_CRITICAL_GRACE);
    assert(s_alerts[1] == APP_POWER_ALERT_CANCELLED);
    assert_lock_balanced();
}

static void test_healthy_battery_never_alerts(void)
{
    reset_fakes();
    ina3221_monitor_set_critical_battery_handler(critical_handler);
    s_fake_source_state = INA3221_POWER_STATE_BATTERY;
    s_fake_battery_v = 3.90f;
    assert(ina3221_monitor_start() == ESP_OK);
    s_stop_after_waits = 30U;
    s_worker_entry(s_worker_argument);
    assert(s_critical_handler_calls == 0U);
    assert(s_alert_count == 0U);
    assert(s_status_power_state == DEVICE_POWER_STATE_BATTERY);
    assert(s_status_shutdown_in_s == 0U);
    /* MAX-181: capacity unknown on the host (no Kconfig): the percentage
     * is a labelled voltage-only estimate. */
    assert(s_status_soc_quality == DEVICE_BATTERY_SOC_VOLTAGE_ONLY);
}

static bool run_requested_max440_test(const char *name)
{
    if (strcmp(name, "I1") == 0) test_I1_single_mutex_busy_does_not_invalidate_or_close_driver();
    else if (strcmp(name, "I2") == 0) test_I2_owner_hold_budget_error_treated_like_busy();
    else if (strcmp(name, "I3") == 0) test_I3_three_consecutive_device_errors_invalidate_after_backoff();
    else if (strcmp(name, "I6") == 0) test_I6_device_NACK_error_policy_pinned();
    else if (strcmp(name, "I4") == 0) test_I4_stale_limit_10s();
    else if (strcmp(name, "I5") == 0) test_I5_busy_then_ok_clears_stale_and_keeps_power_state();
    else if (strcmp(name, "I7") == 0) test_I7_period_retry_and_fast_period_tolerances();
    else if (strcmp(name, "I8") == 0) test_I8_busy_skip_log_has_counter_age_and_rate_limit();
    else return false;
    return true;
}


/* MAIN's barometer is polled by the nrf_topology task: this worker has no
 * barometer, so its idle wait is its own sampling period and nothing else. */
static void test_idle_wait_is_the_sampling_period_only(void)
{
    reset_fakes();
    s_stop_on_wait = true;
    assert(ina3221_monitor_start() == ESP_OK);
    s_worker_entry(s_worker_argument);
    assert(s_last_wait_ticks == pdMS_TO_TICKS(INA3221_MONITOR_PERIOD_MS));
}

static void test_quiet_pauses_reads_and_resumes_with_fresh_sample(void)
{
    reset_fakes();
    s_quiet_start_us = INT64_C(1000000);
    s_quiet_end_us = INT64_C(61000000);
    s_stop_after_waits = 62U;
    s_wait_hook = capture_power_state_during_busy;
    s_wait_hook_at = 12U;
    assert(ina3221_monitor_start() == ESP_OK);
    s_worker_entry(s_worker_argument);
    assert(s_pause_log_calls == 1U);
    assert(s_resume_log_calls == 1U);
    assert(strstr(s_resume_log, "skipped=60") != NULL);
    assert(s_open_calls == 1U);
    assert(s_read_calls == 2U);
    assert(s_close_calls == 1U);
    assert(s_busy_log_calls == 0U);
    assert(s_rail_at_busy.available && !s_rail_at_busy.valid && s_rail_at_busy.stale);
    assert(s_rail_at_busy.age_ms >= 10000U);
    assert(s_power_state_at_busy == DEVICE_POWER_STATE_UNKNOWN);
    ina3221_monitor_rail_t rail;
    assert(ina3221_monitor_get_rail(INA3221_MONITOR_RAIL_BATTERY, &rail) == ESP_OK);
    assert(rail.valid && rail.age_ms == 0U);
    assert_lock_balanced();
}

static void start_quiet_during_next_read(void)
{
    s_quiet_on_next_read = true;
}

static void test_quiet_start_race_is_not_reported_as_contention(void)
{
    reset_fakes();
    s_wait_hook = start_quiet_during_next_read;
    s_wait_hook_at = 1U;
    s_stop_after_waits = 4U;
    assert(ina3221_monitor_start() == ESP_OK);
    s_worker_entry(s_worker_argument);
    assert(s_open_calls == 1U && s_read_calls == 3U && s_close_calls == 1U);
    assert(s_busy_log_calls == 0U);
    assert(s_pause_log_calls == 1U && s_resume_log_calls == 1U);
    assert(strstr(s_resume_log, "skipped=2") != NULL);
    assert_lock_balanced();
}

static void test_quiet_start_during_open_does_not_delay_recovery(void)
{
    reset_fakes();
    s_quiet_on_next_open = true;
    s_stop_after_waits = 3U;
    assert(ina3221_monitor_start() == ESP_OK);
    s_worker_entry(s_worker_argument);
    assert(s_open_calls == 2U && s_read_calls == 1U);
    assert(s_pause_log_calls == 1U && s_resume_log_calls == 1U);
    assert(strstr(s_resume_log, "skipped=2") != NULL);
    assert_lock_balanced();
}

static void test_critical_countdown_continues_during_quiet(void)
{
    reset_fakes();
    ina3221_monitor_set_critical_battery_handler(critical_handler);
    s_fake_source_state = INA3221_POWER_STATE_BATTERY;
    s_fake_battery_v = 3.20f;
    s_quiet_start_us = INT64_C(10000000);
    s_quiet_end_us = INT64_C(30000000);
    s_stop_after_waits = 25U;
    assert(ina3221_monitor_start() == ESP_OK);
    s_worker_entry(s_worker_argument);
    assert(s_critical_handler_calls == 1U);
    if (s_critical_handler_time_us != INT64_C(14000000))
        fprintf(stderr, "quiet critical shutdown at %lld us, expected 14000000\n", (long long)s_critical_handler_time_us);
    assert(s_critical_handler_time_us == INT64_C(14000000));
    assert(s_status_low_battery == DEVICE_LOW_BATTERY_SHUTDOWN);
    assert_lock_balanced();
}

static void hold_bus_during_next_read(void)
{
    s_read_result = SENSOR_BUS_ERR_MUTEX_BUSY;
}

static void test_critical_countdown_continues_during_bus_contention(void)
{
    reset_fakes();
    ina3221_monitor_set_critical_battery_handler(critical_handler);
    s_fake_source_state = INA3221_POWER_STATE_BATTERY;
    s_fake_battery_v = 3.20f;
    s_wait_hook = hold_bus_during_next_read;
    s_wait_hook_at = 10U;
    s_stop_after_waits = 25U;
    assert(ina3221_monitor_start() == ESP_OK);
    s_worker_entry(s_worker_argument);
    assert(s_critical_handler_calls == 1U);
    assert(s_critical_handler_time_us == INT64_C(14000000));
    assert(s_status_low_battery == DEVICE_LOW_BATTERY_SHUTDOWN);
    assert_lock_balanced();
}

static void test_critical_countdown_continues_during_device_retry_backoff(void)
{
    reset_fakes();
    ina3221_monitor_set_critical_battery_handler(critical_handler);
    s_fake_source_state = INA3221_POWER_STATE_BATTERY;
    s_fake_battery_v = 3.20f;
    s_wait_hook = fail_next_power_read;
    s_wait_hook_at = 10U;
    s_stop_after_waits = 25U;
    assert(ina3221_monitor_start() == ESP_OK);
    s_worker_entry(s_worker_argument);
    assert(s_critical_handler_calls == 1U);
    assert(s_critical_handler_time_us == INT64_C(14000000));
    assert(s_status_low_battery == DEVICE_LOW_BATTERY_SHUTDOWN);
    assert_lock_balanced();
}

static void test_fast_sampling_respects_quiet_and_recovers(void)
{
    reset_fakes();
    s_fake_wait_advance_us = 20000U;
    s_quiet_start_us = INT64_C(20000);
    s_quiet_end_us = INT64_C(100000);
    ina3221_monitor_request_fast_sampling(500U);
    s_stop_after_waits = 6U;
    assert(ina3221_monitor_start() == ESP_OK);
    s_worker_entry(s_worker_argument);
    assert(s_read_calls == 2U && s_open_calls == 1U);
    assert(s_last_wait_ticks == pdMS_TO_TICKS(20U));
    assert(s_pause_log_calls == 1U && s_resume_log_calls == 1U);
    assert(strstr(s_resume_log, "skipped=4") != NULL);
    assert_lock_balanced();
}

static void test_busy_and_hold_budget_are_logged_as_distinct_causes(void)
{
    reset_fakes();
    const esp_err_t results[] = { ESP_OK, SENSOR_BUS_ERR_MUTEX_BUSY, SENSOR_BUS_ERR_OWNER_HOLD_BUDGET };
    set_fake_read_results(results, sizeof(results) / sizeof(results[0]));
    s_stop_after_waits = 3U;
    assert(ina3221_monitor_start() == ESP_OK);
    s_worker_entry(s_worker_argument);
    assert(s_busy_log_calls == 2U);
    assert(strstr(s_last_busy_log, "reason=owner_hold_budget") != NULL);
    assert(s_open_calls == 1U && s_close_calls == 1U);
    assert_lock_balanced();
}

static void release_busy_open(void)
{
    s_open_result = ESP_OK;
}

static void test_busy_during_open_retries_without_device_failure_backoff(void)
{
    const esp_err_t errors[] = { SENSOR_BUS_ERR_MUTEX_BUSY, SENSOR_BUS_ERR_OWNER_HOLD_BUDGET };
    for (size_t i = 0U; i < sizeof(errors) / sizeof(errors[0]); ++i) {
        reset_fakes();
        s_open_result = errors[i];
        s_wait_hook = release_busy_open;
        s_wait_hook_at = 1U;
        s_stop_after_waits = 2U;
        assert(ina3221_monitor_start() == ESP_OK);
        s_worker_entry(s_worker_argument);
        assert(s_open_calls == 2U && s_read_calls == 1U);
        assert(s_busy_log_calls == 1U);
        assert_lock_balanced();
    }
}

int main(int argc, char **argv)
{
    if (argc == 2) {
        return run_requested_max440_test(argv[1]) ? 0 : 2;
    }

    test_create_failure_rolls_back_and_retries();
    test_start_is_idempotent_during_creation_handoff();
    test_start_is_rejected_while_stop_is_active();
    test_stop_handles_delayed_worker_registration();
    test_stop_notifies_running_worker_once();
    test_idle_wait_is_the_sampling_period_only();
    test_quiet_pauses_reads_and_resumes_with_fresh_sample();
    test_quiet_start_race_is_not_reported_as_contention();
    test_quiet_start_during_open_does_not_delay_recovery();
    test_critical_countdown_continues_during_quiet();
    test_critical_countdown_continues_during_bus_contention();
    test_critical_countdown_continues_during_device_retry_backoff();
    test_fast_sampling_respects_quiet_and_recovers();
    test_busy_and_hold_budget_are_logged_as_distinct_causes();
    test_busy_during_open_retries_without_device_failure_backoff();
    test_worker_publishes_normal_sample_and_cleans_up();
    test_open_failure_publishes_invalid_and_stops_on_notification();
    test_absent_ina_retries_at_least_five_seconds_apart();
    test_read_failure_invalidates_and_closes_driver();
    test_I1_single_mutex_busy_does_not_invalidate_or_close_driver();
    test_I2_owner_hold_budget_error_treated_like_busy();
    test_I3_three_consecutive_device_errors_invalidate_after_backoff();
    test_I6_device_NACK_error_policy_pinned();
    test_I4_stale_limit_10s();
    test_I5_busy_then_ok_clears_stale_and_keeps_power_state();
    test_I7_period_retry_and_fast_period_tolerances();
    test_I8_busy_skip_log_has_counter_age_and_rate_limit();
    test_read_failure_clears_last_power_state();
    test_fast_sampling_request_without_running_task_stores_deadline_only();
    test_fast_sampling_wakes_worker_and_uses_fast_period();
    test_limits_are_programmed_after_open();
    test_limit_write_failure_keeps_sampling();
    test_ad7606_overcurrent_latches_and_is_published();
    test_overcurrent_clear_reaches_the_running_worker();
    test_repeated_read_failures_do_not_request_shutdown();
    test_repeated_read_failures_do_not_cancel_critical_countdown();
    test_critical_battery_requests_shutdown_after_grace();
    test_usb_during_grace_cancels_the_shutdown();
    test_healthy_battery_never_alerts();
    return 0;
}

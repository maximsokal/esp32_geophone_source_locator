#include "sensor_bus.h"
#include "sensor_bus_diag.h"
#include "sensor_bus_lines.h"
#include "sensor_bus_probe_diag.h"
#include "sensor_bus_timeout.h"
#include "board_config.h"

#include <stdlib.h>
#include <limits.h>
#include <string.h>

#include "driver/i2c_master.h"
#include "esp_err.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#define SENSOR_BUS_DEVICE_LIMIT 16U
#define SENSOR_BUS_WRITE_STACK_BYTES 32U

#define SENSOR_BUS_TCA9548A_ADDR_MIN 0x70U
#define SENSOR_BUS_TCA9548A_ADDR_MAX 0x77U
#define SENSOR_BUS_BMP280_ADDR_MIN 0x76U
#define SENSOR_BUS_BMP280_ADDR_MAX 0x77U
/* espressif__i2c_bus v2 currently builds its i2c_master config with 7. */
#define SENSOR_BUS_I2C_GLITCH_IGNORE_COUNT 7U

static const char s_tca_diag_source[] = "tca9548a";
static const char s_nrf_diag_source[] = "nrf_topology";

typedef struct {
    i2c_bus_device_handle_t bus_device;
    i2c_master_dev_handle_t master_device;
    uint8_t address;
    bool used;
} sensor_bus_device_entry_t;

typedef struct {
    const char *tag;
    i2c_port_t port;
    int sda_pin;
    int scl_pin;
    bool owns_ina;
    bool stopped;
    i2c_bus_handle_t bus;
    i2c_master_bus_handle_t unwrapped_controller;
    i2c_bus_device_handle_t ina3221;
    i2c_bus_device_handle_t tca9548a;
    uint8_t tca9548a_address;
    sensor_bus_device_entry_t devices[SENSOR_BUS_DEVICE_LIMIT];
    SemaphoreHandle_t lock;
    sensor_bus_diag_state_t diag_state;
    sensor_bus_diag_stats_t diag_stats;
    portMUX_TYPE diag_lock;
    portMUX_TYPE owner_stats_lock;
    TaskHandle_t owner_task;
    uint32_t owner_depth;
    int64_t owner_started_us;
    uint32_t owner_session_depth;
    uint32_t owner_saved_priority;
    int64_t owner_session_started_us;
    uint64_t owner_session_wait_us;
    int64_t owner_deadline_us;
    bool owner_hold_budget_exceeded;
    bool owner_close_in_progress;
    sensor_bus_owner_stats_t owner_stats;
    uint32_t owner_logged_busy_count;
    struct {
        int64_t started_us;
        uint64_t max_wait_us;
        uint64_t max_hold_us;
        uint32_t sessions;
        uint32_t busy_start;
        bool active;
    } owner_summary;
    sensor_bus_recovery_status_t recovery;
    bool controller_reset_required;
#if SENSOR_BUS_HAS_TCA_RESET
    bool tca_reset_ready;
    uint8_t tca_reset_attempts;
    int64_t last_tca_reset_us;
#endif
    bool quiet_active;
    TaskHandle_t quiet_owner;
    int64_t quiet_started_us;
    int64_t quiet_deadline_us;
    uint32_t quiet_skipped;
} sensor_bus_state_t;

static sensor_bus_state_t s_topology = {
    .tag = "sensor_bus",
    .port = I2C_NUM_0,
    .sda_pin = BOARD_SENSOR_I2C_SDA_GPIO,
    .scl_pin = BOARD_SENSOR_I2C_SCL_GPIO,
    .owns_ina = !CONFIG_APP_SPLIT_SENSOR_I2C,
    .diag_lock = portMUX_INITIALIZER_UNLOCKED,
    .owner_stats_lock = portMUX_INITIALIZER_UNLOCKED,
    .tca9548a_address = NULL_I2C_DEV_ADDR,
};

#if CONFIG_APP_SPLIT_SENSOR_I2C
static sensor_bus_state_t s_local = {
    .tag = "sensor_bus_local",
    .port = I2C_NUM_1,
    .sda_pin = BOARD_LOCAL_I2C_SDA_GPIO,
    .scl_pin = BOARD_LOCAL_I2C_SCL_GPIO,
    .owns_ina = true,
    .diag_lock = portMUX_INITIALIZER_UNLOCKED,
    .owner_stats_lock = portMUX_INITIALIZER_UNLOCKED,
    .tca9548a_address = NULL_I2C_DEV_ADDR,
};
#endif

static void sensor_bus_read_lines(const sensor_bus_state_t *state, bool *sda, bool *scl)
{
#if CONFIG_APP_SPLIT_SENSOR_I2C
    if (state == &s_local) {
        local_sensor_bus_lines_read(sda, scl);
        return;
    }
#else
    (void)state;
#endif
    sensor_bus_lines_read(sda, scl);
}

static esp_err_t sensor_bus_bitbang_io(const sensor_bus_state_t *state, i2c_line_io_t *io)
{
#if CONFIG_APP_SPLIT_SENSOR_I2C
    if (state == &s_local) {
        return local_sensor_bus_lines_bitbang_io(io);
    }
#else
    (void)state;
#endif
    return sensor_bus_lines_bitbang_io(io);
}

/* A healthy session holds the bus for <10 ms with no wait; only outliers earn an INFO line. */
#define SENSOR_BUS_OWNER_LOG_WAIT_MS 5U
#define SENSOR_BUS_OWNER_LOG_HOLD_MS 25U
#define SENSOR_BUS_OWNER_LOG_FORMAT \
    "I2C_BUS_OWNER owner=%s waiter_task=%s wait_ms=%llu hold_ms=%llu busy_count=%lu"

/* A live bus is judged stuck only if a line reads low on every sample over
 * ~1 ms: at 100 kHz a transfer of another task toggles SCL every 5 us, so a
 * normal transaction or clock stretch cannot look stuck. */
#define SENSOR_BUS_STUCK_SAMPLES 10U
#define SENSOR_BUS_STUCK_SAMPLE_US 100U

#ifndef CONFIG_APP_I2C_PROBE_DIAGNOSTICS
#define CONFIG_APP_I2C_PROBE_DIAGNOSTICS 0
#endif

#if CONFIG_APP_I2C_PROBE_DIAGNOSTICS
static esp_err_t sensor_bus_probe_transfer(
    void *context,
    const uint8_t *tx,
    size_t tx_len,
    uint8_t *rx,
    size_t rx_len)
{
    const uint8_t address = *(const uint8_t *)context;
    (void)tx;
    (void)tx_len;
    (void)rx;
    (void)rx_len;
    return sensor_bus_lines_probe(s_topology.bus, address);
}

static esp_err_t sensor_bus_read_byte_transfer(
    void *context,
    const uint8_t *tx,
    size_t tx_len,
    uint8_t *rx,
    size_t rx_len)
{
    (void)tx;
    (void)tx_len;
    if (rx == NULL || rx_len == 0U) {
        return ESP_ERR_INVALID_ARG;
    }
    return sensor_bus_read_byte(
        (i2c_bus_device_handle_t)context, NULL_I2C_MEM_ADDR, rx);
}

static esp_err_t sensor_bus_write_byte_transfer(
    void *context,
    const uint8_t *tx,
    size_t tx_len,
    uint8_t *rx,
    size_t rx_len)
{
    (void)rx;
    (void)rx_len;
    if (tx == NULL || tx_len == 0U) {
        return ESP_ERR_INVALID_ARG;
    }
    return sensor_bus_write_byte(
        (i2c_bus_device_handle_t)context, NULL_I2C_MEM_ADDR, tx[0]);
}
#endif

static esp_err_t sensor_bus_ensure_controller_clean_locked(sensor_bus_state_t *state)
{
    if (!state->controller_reset_required) {
        return ESP_OK;
    }
    if (state->bus == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    const esp_err_t err = sensor_bus_lines_controller_reset(state->bus);
    if (err != ESP_OK) {
        return ESP_ERR_TIMEOUT;
    }
    state->controller_reset_required = false;
    return ESP_OK;
}

static esp_err_t sensor_bus_reset_after_transfer_error_locked(sensor_bus_state_t *state, esp_err_t transfer_err)
{
    if (transfer_err != ESP_ERR_TIMEOUT && transfer_err != ESP_ERR_INVALID_STATE) {
        return transfer_err;
    }
    state->controller_reset_required = true;
    return sensor_bus_ensure_controller_clean_locked(state) == ESP_OK
        ? transfer_err : ESP_ERR_TIMEOUT;
}

static esp_err_t sensor_bus_probe_address_raw(sensor_bus_state_t *state, uint8_t address, int channel)
{
    const esp_err_t reset_err = sensor_bus_ensure_controller_clean_locked(state);
    if (reset_err != ESP_OK) {
        return reset_err;
    }
#if CONFIG_APP_I2C_PROBE_DIAGNOSTICS
    if (state == &s_topology) return sensor_bus_probe_diag_transaction(
        SENSOR_BUS_PROBE_PHASE_PROBE, address, channel,
        NULL, 0U, NULL, 0U, false, 0U,
        sensor_bus_probe_transfer, &address);
#else
    (void)channel;
#endif
    return sensor_bus_lines_probe(state->bus, address);
}

static esp_err_t sensor_bus_read_byte_diagnostic(
    i2c_bus_device_handle_t device,
    uint8_t address,
    int channel,
    bool expected_valid,
    uint8_t expected,
    uint8_t *value)
{
#if CONFIG_APP_I2C_PROBE_DIAGNOSTICS
    return sensor_bus_probe_diag_transaction(
        SENSOR_BUS_PROBE_PHASE_TCA_VERIFY, address, channel,
        NULL, 0U, value, 1U, expected_valid, expected,
        sensor_bus_read_byte_transfer, device);
#else
    (void)address;
    (void)channel;
    (void)expected_valid;
    (void)expected;
    return sensor_bus_read_byte(device, NULL_I2C_MEM_ADDR, value);
#endif
}

static esp_err_t sensor_bus_write_byte_diagnostic(
    i2c_bus_device_handle_t device,
    uint8_t address,
    int channel,
    sensor_bus_probe_phase_t phase,
    uint8_t value)
{
#if CONFIG_APP_I2C_PROBE_DIAGNOSTICS
    return sensor_bus_probe_diag_transaction(
        phase, address, channel, &value, 1U, NULL, 0U, true, value,
        sensor_bus_write_byte_transfer, device);
#else
    (void)address;
    (void)channel;
    (void)phase;
    return sensor_bus_write_byte(device, NULL_I2C_MEM_ADDR, value);
#endif
}

static esp_err_t sensor_bus_device_delete_locked(sensor_bus_state_t *state, i2c_bus_device_handle_t *device)
{
    if (device == NULL || *device == NULL) {
        return ESP_OK;
    }

    sensor_bus_device_entry_t *entry = NULL;
    for (size_t i = 0U; i < SENSOR_BUS_DEVICE_LIMIT; ++i) {
        if (state->devices[i].used && state->devices[i].bus_device == *device) {
            entry = &state->devices[i];
            break;
        }
    }
    if (entry != NULL && entry->master_device != NULL) {
        const esp_err_t remove_err = i2c_master_bus_rm_device(entry->master_device);
        if (remove_err != ESP_OK) {
            return remove_err;
        }
        entry->master_device = NULL;
    }

    if (entry == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    memset(entry, 0, sizeof(*entry));
    *device = NULL;
    return ESP_OK;
}

static esp_err_t sensor_bus_device_create_locked(sensor_bus_state_t *state,
    i2c_bus_handle_t bus,
    uint8_t address,
    uint32_t speed_hz,
    uint32_t scl_wait_us,
    i2c_bus_device_handle_t *device)
{
    if (state->stopped) return ESP_ERR_INVALID_STATE;
    if (bus == NULL || bus != state->bus || device == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    *device = NULL;

    sensor_bus_device_entry_t *entry = NULL;
    for (size_t i = 0U; i < SENSOR_BUS_DEVICE_LIMIT; ++i) {
        if (!state->devices[i].used) {
            entry = &state->devices[i];
            break;
        }
    }
    if (entry == NULL) {
        return ESP_ERR_NO_MEM;
    }

    const uint32_t speed = speed_hz == 0U ? SENSOR_BUS_I2C_SPEED_HZ : speed_hz;
    i2c_master_bus_handle_t master_bus = i2c_bus_get_internal_bus_handle(bus);
    if (master_bus == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    const i2c_device_config_t config = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = address,
        .scl_speed_hz = speed,
        .scl_wait_us = scl_wait_us,
    };
    i2c_master_dev_handle_t master_device = NULL;
    const esp_err_t add_err = i2c_master_bus_add_device(
        master_bus, &config, &master_device);
    if (add_err != ESP_OK) {
        return add_err;
    }

    *entry = (sensor_bus_device_entry_t) {
        .bus_device = entry,
        .master_device = master_device,
        .address = address,
        .used = true,
    };
    *device = entry;
    return ESP_OK;
}

static void sensor_bus_clear_tca_cache(sensor_bus_state_t *state)
{
    state->tca9548a = NULL;
    state->tca9548a_address = NULL_I2C_DEV_ADDR;
}

static esp_err_t sensor_bus_cleanup_owned_devices(sensor_bus_state_t *state)
{
    esp_err_t err = sensor_bus_device_delete_locked(state, &state->tca9548a);
    sensor_bus_clear_tca_cache(state);

    const esp_err_t ina_err = sensor_bus_device_delete_locked(state, &state->ina3221);
    if (err == ESP_OK) {
        err = ina_err;
    }
    for (size_t i = 0U; i < SENSOR_BUS_DEVICE_LIMIT; ++i) {
        if (state->devices[i].used && state->devices[i].bus_device != NULL) {
            const i2c_bus_device_handle_t owned_device = state->devices[i].bus_device;
            i2c_bus_device_handle_t device = owned_device;
            const esp_err_t delete_err = sensor_bus_device_delete_locked(state, &device);
            if (err == ESP_OK) {
                err = delete_err;
            }
            if (delete_err == ESP_OK) {
                if (state->ina3221 == owned_device) {
                    state->ina3221 = NULL;
                }
                if (state->tca9548a == owned_device) {
                    sensor_bus_clear_tca_cache(state);
                }
            }
        }
    }
    return err;
}

static void sensor_bus_copy_task_name(
    char destination[SENSOR_BUS_TASK_NAME_SIZE],
    TaskHandle_t task)
{
    const char *name = task != NULL ? pcTaskGetName(task) : NULL;
    if (name == NULL || name[0] == '\0') {
        name = "unknown";
    }
    (void)strncpy(destination, name, SENSOR_BUS_TASK_NAME_SIZE - 1U);
    destination[SENSOR_BUS_TASK_NAME_SIZE - 1U] = '\0';
}

/* True when the lease is active for another task. An expired lease is cleared here.
 * count_skip is set only by a real transaction attempt, not by a log-suppression check. */
static bool sensor_bus_quiet_blocks_current_task(sensor_bus_state_t *state, bool count_skip)
{
    const TaskHandle_t current_task = xTaskGetCurrentTaskHandle();
    const int64_t now_us = sensor_bus_lines_now_us();
    bool blocks = false;
    bool expired = false;
    uint32_t skipped = 0U;

    portENTER_CRITICAL(&state->owner_stats_lock);
    if (state->quiet_active) {
        if (now_us >= state->quiet_deadline_us) {
            state->quiet_active = false;
            state->quiet_owner = NULL;
            expired = true;
            skipped = state->quiet_skipped;
        } else {
            blocks = state->quiet_owner != current_task;
            if (blocks && count_skip && state->quiet_skipped < UINT32_MAX) {
                ++state->quiet_skipped;
            }
        }
    }
    portEXIT_CRITICAL(&state->owner_stats_lock);
    if (expired) {
        ESP_LOGW(state->tag, "I2C_BUS_QUIET expired without sensor_bus_quiet_end; bus released skipped=%lu",
                 (unsigned long)skipped);
    }
    return blocks;
}

static esp_err_t sensor_bus_lock_with_timeout(sensor_bus_state_t *state,
    uint64_t *waited_for_mutex_us,
    TickType_t timeout_ticks)
{
    const TaskHandle_t current_task = xTaskGetCurrentTaskHandle();
    const int64_t wait_started_us = sensor_bus_lines_now_us();
    char task_name[SENSOR_BUS_TASK_NAME_SIZE];
    uint64_t waited_us = 0U;

    if (state->lock == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    /* Not counted as a busy miss: a quiet bus is intended, not contention. */
    if (sensor_bus_quiet_blocks_current_task(state, true)) {
        if (waited_for_mutex_us != NULL) {
            *waited_for_mutex_us = 0U;
        }
        return SENSOR_BUS_ERR_MUTEX_BUSY;
    }

    sensor_bus_copy_task_name(task_name, current_task);
    if (xSemaphoreTakeRecursive(state->lock, timeout_ticks) != pdTRUE) {
        const int64_t wait_finished_us = sensor_bus_lines_now_us();
        waited_us = wait_finished_us >= wait_started_us
            ? (uint64_t)(wait_finished_us - wait_started_us) : 0U;
        portENTER_CRITICAL(&state->owner_stats_lock);
        ++state->owner_stats.busy_count;
        state->owner_stats.last_waited_for_mutex_us = waited_us;
        (void)memcpy(state->owner_stats.last_waiter_task, task_name, sizeof(task_name));
        state->owner_stats.last_waiter_task[sizeof(state->owner_stats.last_waiter_task) - 1U] = '\0';
        portEXIT_CRITICAL(&state->owner_stats_lock);
        if (waited_for_mutex_us != NULL) {
            *waited_for_mutex_us = waited_us;
        }
        return SENSOR_BUS_ERR_MUTEX_BUSY;
    }

    const int64_t wait_finished_us = sensor_bus_lines_now_us();
    waited_us = wait_finished_us >= wait_started_us
        ? (uint64_t)(wait_finished_us - wait_started_us) : 0U;
    portENTER_CRITICAL(&state->owner_stats_lock);
    state->owner_stats.last_waited_for_mutex_us = waited_us;
    (void)memcpy(state->owner_stats.last_waiter_task, task_name, sizeof(task_name));
    state->owner_stats.last_waiter_task[sizeof(state->owner_stats.last_waiter_task) - 1U] = '\0';
    if (state->owner_task == current_task) {
        ++state->owner_depth;
    } else {
        state->owner_task = current_task;
        state->owner_depth = 1U;
        state->owner_started_us = wait_finished_us;
        (void)memcpy(state->owner_stats.holder_task, task_name, sizeof(task_name));
        state->owner_stats.holder_task[sizeof(state->owner_stats.holder_task) - 1U] = '\0';
    }
    portEXIT_CRITICAL(&state->owner_stats_lock);
    if (waited_for_mutex_us != NULL) {
        *waited_for_mutex_us = waited_us;
    }
    return ESP_OK;
}

static esp_err_t sensor_bus_lock_with_wait(sensor_bus_state_t *state, uint64_t *waited_for_mutex_us)
{
    return sensor_bus_lock_with_timeout(
        state, waited_for_mutex_us, pdMS_TO_TICKS(SENSOR_BUS_MUTEX_WAIT_MS));
}

static void sensor_bus_unlock(sensor_bus_state_t *state)
{
    if (state->lock != NULL) {
        const TaskHandle_t current_task = xTaskGetCurrentTaskHandle();
        const int64_t now_us = sensor_bus_lines_now_us();
        portENTER_CRITICAL(&state->owner_stats_lock);
        if (state->owner_task == current_task && state->owner_depth > 0U) {
            --state->owner_depth;
            if (state->owner_depth == 0U) {
                state->owner_stats.last_hold_us = now_us >= state->owner_started_us
                    ? (uint64_t)(now_us - state->owner_started_us) : 0U;
                state->owner_task = NULL;
                state->owner_started_us = 0;
                /* holder_task names who holds the bus now. A stale name made every
                 * late waiter look blocked by the last user (2026-10-29 log). */
                state->owner_stats.holder_task[0] = '\0';
            }
        }
        portEXIT_CRITICAL(&state->owner_stats_lock);
        (void)xSemaphoreGiveRecursive(state->lock);
    }
}

static bool sensor_bus_owner_budget_blocks(sensor_bus_state_t *state,
    const sensor_bus_device_entry_t *entry,
    bool close_write,
    bool *close_read,
    uint32_t transaction_timeout_ms)
{
    const TaskHandle_t current_task = xTaskGetCurrentTaskHandle();
    const bool tca_device = entry != NULL && entry->address == state->tca9548a_address;
    const int64_t now_us = sensor_bus_lines_now_us();
    bool blocked = false;
    if (close_read != NULL) {
        *close_read = false;
    }

    portENTER_CRITICAL(&state->owner_stats_lock);
    if (state->owner_session_depth != 0U && state->owner_task == current_task) {
        if (state->owner_hold_budget_exceeded) {
            if (close_write && tca_device) {
                state->owner_close_in_progress = true;
            } else {
                *close_read = tca_device && state->owner_close_in_progress;
                blocked = !*close_read;
            }
        } else if (close_write && tca_device) {
            const uint64_t elapsed_us = now_us >= state->owner_session_started_us
                ? (uint64_t)(now_us - state->owner_session_started_us) : 0U;
            if (elapsed_us + (uint64_t)SENSOR_BUS_MUX_CLOSE_RESERVE_MS * 1000U >
                (uint64_t)SENSOR_BUS_OWNER_MAX_HOLD_MS * 1000U) {
                state->owner_hold_budget_exceeded = true;
            }
            state->owner_close_in_progress = true;
        } else if (state->owner_close_in_progress && tca_device) {
            /* The readback is the second half of the mux-close operation. */
            *close_read = true;
        } else {
            const uint64_t elapsed_us = now_us >= state->owner_session_started_us
                ? (uint64_t)(now_us - state->owner_session_started_us) : 0U;
            const uint64_t next_step_us =
                ((uint64_t)transaction_timeout_ms +
                 (uint64_t)SENSOR_BUS_MUX_CLOSE_RESERVE_MS) * 1000U;
            if (elapsed_us + next_step_us >
                (uint64_t)SENSOR_BUS_OWNER_MAX_HOLD_MS * 1000U) {
                state->owner_hold_budget_exceeded = true;
                blocked = true;
            }
        }
    }
    portEXIT_CRITICAL(&state->owner_stats_lock);
    return blocked;
}

static esp_err_t sensor_bus_owner_budget_after_transaction(sensor_bus_state_t *state,
    const sensor_bus_device_entry_t *entry,
    bool close_write,
    bool close_read,
    esp_err_t err)
{
    const TaskHandle_t current_task = xTaskGetCurrentTaskHandle();
    const bool tca_device = entry != NULL && entry->address == state->tca9548a_address;
    const int64_t now_us = sensor_bus_lines_now_us();
    bool exceeded = false;

    portENTER_CRITICAL(&state->owner_stats_lock);
    if (state->owner_session_depth != 0U && state->owner_task == current_task) {
        if (close_read && tca_device) {
            state->owner_close_in_progress = false;
        } else if (!close_write) {
            const uint64_t elapsed_us = now_us >= state->owner_session_started_us
                ? (uint64_t)(now_us - state->owner_session_started_us) : 0U;
            if (elapsed_us + (uint64_t)SENSOR_BUS_MUX_CLOSE_RESERVE_MS * 1000U >
                (uint64_t)SENSOR_BUS_OWNER_MAX_HOLD_MS * 1000U) {
                state->owner_hold_budget_exceeded = true;
            }
        }
        exceeded = state->owner_hold_budget_exceeded;
    }
    portEXIT_CRITICAL(&state->owner_stats_lock);

    if (err == ESP_OK && exceeded && !close_write && !close_read) {
        return SENSOR_BUS_ERR_OWNER_HOLD_BUDGET;
    }
    return err;
}

static esp_err_t sensor_bus_get_owner_stats_on(sensor_bus_state_t *state, sensor_bus_owner_stats_t *stats);

static void sensor_bus_log_mutex_busy(sensor_bus_state_t *state, uint64_t waited_us)
{
    sensor_bus_owner_stats_t stats = {0};
    char waiter_name[SENSOR_BUS_TASK_NAME_SIZE];
    /* A quiet lease refuses on purpose: counted in the I2C_BUS_QUIET end summary, not warned per client. */
    if (sensor_bus_quiet_blocks_current_task(state, false)) return;
    (void)sensor_bus_get_owner_stats_on(state, &stats);
    /* Runs in the waiter's own task; last_waiter_task is overwritten by every
     * successful take, so it may already name someone else. */
    sensor_bus_copy_task_name(waiter_name, xTaskGetCurrentTaskHandle());
    ESP_LOGW(state->tag,
             "I2C_TIMEOUT_DIAG src=bus_owner addr=0x00 dev=unknown ch=direct err=mutex_busy waited_for_mutex_us=%llu waiter_task=%s holder_task=%s recover_attempts=%lu",
             (unsigned long long)waited_us,
             waiter_name,
             stats.holder_task[0] != '\0' ? stats.holder_task : "none",
             (unsigned long)stats.recover_attempts);
}

static esp_err_t sensor_bus_lock(sensor_bus_state_t *state)
{
    uint64_t waited_us = 0U;
    const esp_err_t err = sensor_bus_lock_with_wait(state, &waited_us);
    if (err == SENSOR_BUS_ERR_MUTEX_BUSY) sensor_bus_log_mutex_busy(state, waited_us);
    return err;
}

static const char *sensor_bus_default_diag_source(
    uint8_t address,
    bool is_probe)
{
    if (address == 0x38U || address == 0x76U || address == 0x77U) {
        return "main_barometer";
    }
    if (address == 0x40U) {
        return "ina3221";
    }
    if (address >= 0x30U && address <= 0x32U) {
        return "nrf_topology";
    }
    if (address >= 0x70U && address <= 0x75U) {
        return s_tca_diag_source;
    }
    return is_probe ? "probe" : "bus";
}

static sensor_bus_diag_result_t sensor_bus_diag_result_class(
    esp_err_t err,
    bool hardware_timeout_mapping,
    bool invalid_state_nack)
{
    if (err == ESP_OK) {
        return SENSOR_BUS_DIAG_RESULT_OK;
    }
    if (invalid_state_nack) {
        return SENSOR_BUS_DIAG_RESULT_NACK_INVALID_STATE;
    }
    if (err == ESP_ERR_NOT_FOUND || err == ESP_FAIL) {
        return SENSOR_BUS_DIAG_RESULT_NACK;
    }
    if (err == ESP_ERR_TIMEOUT || hardware_timeout_mapping) {
        return SENSOR_BUS_DIAG_RESULT_TIMEOUT;
    }
    return SENSOR_BUS_DIAG_RESULT_OTHER;
}

static void sensor_bus_record_result(sensor_bus_state_t *state,
    uint8_t address,
    const char *source,
    int channel,
    esp_err_t err,
    bool hardware_timeout_mapping,
    bool invalid_state_nack)
{
    const char *caller = source != NULL ? source : "bus";
    const sensor_bus_diag_result_t result = sensor_bus_diag_result_class(
        err, hardware_timeout_mapping, invalid_state_nack);
    const bool failed = result != SENSOR_BUS_DIAG_RESULT_OK;
    bool sda_high = false;
    bool scl_high = false;
    if (failed) {
        sensor_bus_read_lines(state, &sda_high, &scl_high);
    }

    const uint32_t now_ms =
        (uint32_t)(sensor_bus_lines_now_us() / INT64_C(1000));
    portENTER_CRITICAL(&state->diag_lock);
    (void)sensor_bus_diag_record_result(
        &state->diag_stats, now_ms, address, channel, (int)err, result,
        failed ? (sda_high ? 1 : 0) : -1,
        failed ? (scl_high ? 1 : 0) : -1,
        caller);
    const bool log_timeout = result == SENSOR_BUS_DIAG_RESULT_TIMEOUT &&
        sensor_bus_diag_rate_limit_allow(&state->diag_state, now_ms, caller);
    portEXIT_CRITICAL(&state->diag_lock);

    if (log_timeout) {
        char line[192];
        if (sensor_bus_diag_format(
                line, sizeof(line), caller, address, channel,
                esp_err_to_name(err),
                failed ? (sda_high ? 1 : 0) : -1,
                failed ? (scl_high ? 1 : 0) : -1)) {
            ESP_LOGW(state->tag, "%s", line);
        }
    }
}

static esp_err_t sensor_bus_lock_init_on(sensor_bus_state_t *state)
{
    if (state->lock == NULL) {
        state->lock = xSemaphoreCreateRecursiveMutex();
    }
    if (state->lock != NULL) state->stopped = false;
    return state->lock != NULL ? ESP_OK : ESP_ERR_NO_MEM;
}

static void sensor_bus_owner_note_acquired(sensor_bus_state_t *state, uint64_t waited_us)
{
    const TaskHandle_t current_task = xTaskGetCurrentTaskHandle();
    const int64_t now_us = sensor_bus_lines_now_us();
    portENTER_CRITICAL(&state->owner_stats_lock);
    if (state->owner_task == current_task) {
        if (state->owner_session_depth == 0U) {
            state->owner_saved_priority =
                sensor_bus_lines_boost_task_priority(SENSOR_BUS_SESSION_PRIORITY);
            state->owner_session_started_us = now_us;
            state->owner_session_wait_us = waited_us;
            state->owner_hold_budget_exceeded = false;
            state->owner_close_in_progress = false;
        }
        ++state->owner_session_depth;
    }
    portEXIT_CRITICAL(&state->owner_stats_lock);
}

static esp_err_t sensor_bus_owner_acquire_with_timeout(sensor_bus_state_t *state, TickType_t timeout_ticks, bool log_busy)
{
    uint64_t waited_us = 0U;
    const esp_err_t err = sensor_bus_lock_with_timeout(state, &waited_us, timeout_ticks);
    if (err != ESP_OK) {
        if (log_busy && err == SENSOR_BUS_ERR_MUTEX_BUSY) sensor_bus_log_mutex_busy(state, waited_us);
        return err;
    }
    sensor_bus_owner_note_acquired(state, waited_us);
    return ESP_OK;
}

static esp_err_t sensor_bus_owner_acquire_on(sensor_bus_state_t *state)
{
    return sensor_bus_owner_acquire_with_timeout(
        state, pdMS_TO_TICKS(SENSOR_BUS_MUTEX_WAIT_MS), true);
}

static esp_err_t sensor_bus_owner_try_acquire_on(sensor_bus_state_t *state)
{
    return sensor_bus_owner_acquire_with_timeout(state, 0U, false);
}

static esp_err_t sensor_bus_owner_set_deadline_us_on(sensor_bus_state_t *state, int64_t deadline_us)
{
    if (deadline_us <= 0) return ESP_ERR_INVALID_ARG;
    esp_err_t err = ESP_ERR_INVALID_STATE;
    portENTER_CRITICAL(&state->owner_stats_lock);
    if (state->owner_task == xTaskGetCurrentTaskHandle() && state->owner_session_depth != 0U) {
        state->owner_deadline_us = deadline_us;
        err = ESP_OK;
    }
    portEXIT_CRITICAL(&state->owner_stats_lock);
    return err;
}

/* Called under s_lock. Other clients keep their existing transfer timeout. */
static uint32_t sensor_bus_owner_timeout_ms(sensor_bus_state_t *state, uint32_t timeout_ms)
{
    if (state->owner_deadline_us != 0 && state->owner_task == xTaskGetCurrentTaskHandle()) {
        const int64_t remaining_us = state->owner_deadline_us - sensor_bus_lines_now_us();
        const uint64_t remaining_ms = remaining_us > 0 ? (uint64_t)remaining_us / 1000U : 0U;
        if (remaining_ms < timeout_ms) timeout_ms = (uint32_t)remaining_ms;
        if (timeout_ms < 1000U / configTICK_RATE_HZ) return 0U;
    }
    return timeout_ms;
}

static void sensor_bus_owner_release_on(sensor_bus_state_t *state)
{
    const TaskHandle_t current_task = xTaskGetCurrentTaskHandle();
    const int64_t now_us = sensor_bus_lines_now_us();
    bool outermost = false;
    bool budget_exceeded = false;
    bool busy_count_changed = false;
    bool emit_summary = false;
    uint32_t summary_sessions = 0U;
    uint32_t summary_busy = 0U;
    uint64_t summary_max_wait_us = 0U;
    uint64_t summary_max_hold_us = 0U;
    uint32_t saved_priority = UINT32_MAX;
    sensor_bus_owner_stats_t released_stats = {0};
    portENTER_CRITICAL(&state->owner_stats_lock);
    outermost = state->owner_task == current_task && state->owner_session_depth == 1U;
    if (outermost) {
        saved_priority = state->owner_saved_priority;
        released_stats = state->owner_stats;
        released_stats.last_waited_for_mutex_us = state->owner_session_wait_us;
        (void)memcpy(released_stats.last_waiter_task, released_stats.holder_task,
            sizeof(released_stats.last_waiter_task));
        released_stats.last_waiter_task[sizeof(released_stats.last_waiter_task) - 1U] = '\0';
        released_stats.last_hold_us = now_us >= state->owner_started_us
            ? (uint64_t)(now_us - state->owner_started_us) : 0U;
        budget_exceeded = state->owner_hold_budget_exceeded ||
            released_stats.last_hold_us > (uint64_t)SENSOR_BUS_OWNER_MAX_HOLD_MS * 1000U;
        busy_count_changed = released_stats.busy_count != state->owner_logged_busy_count;
        state->owner_logged_busy_count = released_stats.busy_count;
        if (!state->owner_summary.active || now_us < state->owner_summary.started_us) {
            memset(&state->owner_summary, 0, sizeof(state->owner_summary));
            state->owner_summary.active = true;
            state->owner_summary.started_us = now_us;
            state->owner_summary.busy_start = released_stats.busy_count;
        }
        if (state->owner_summary.sessions != UINT32_MAX) ++state->owner_summary.sessions;
        if (released_stats.last_waited_for_mutex_us > state->owner_summary.max_wait_us) {
            state->owner_summary.max_wait_us = released_stats.last_waited_for_mutex_us;
        }
        if (released_stats.last_hold_us > state->owner_summary.max_hold_us) {
            state->owner_summary.max_hold_us = released_stats.last_hold_us;
        }
        if ((uint64_t)(now_us - state->owner_summary.started_us) >= UINT64_C(1000000)) {
            emit_summary = true;
            summary_sessions = state->owner_summary.sessions;
            summary_busy = released_stats.busy_count - state->owner_summary.busy_start;
            summary_max_wait_us = state->owner_summary.max_wait_us;
            summary_max_hold_us = state->owner_summary.max_hold_us;
            state->owner_summary.started_us = now_us;
            state->owner_summary.busy_start = released_stats.busy_count;
            state->owner_summary.sessions = 0U;
            state->owner_summary.max_wait_us = 0U;
            state->owner_summary.max_hold_us = 0U;
        }
        state->owner_session_depth = 0U;
        state->owner_session_started_us = 0;
        state->owner_session_wait_us = 0U;
        state->owner_deadline_us = 0;
        state->owner_hold_budget_exceeded = false;
        state->owner_close_in_progress = false;
    } else if (state->owner_task == current_task && state->owner_session_depth > 1U) {
        --state->owner_session_depth;
    }
    portEXIT_CRITICAL(&state->owner_stats_lock);
    sensor_bus_unlock(state);
    if (outermost) {
        sensor_bus_lines_restore_task_priority(saved_priority);
        if (emit_summary) {
            ESP_LOGI(state->tag, "I2C_BUS_OWNER_SUMMARY sessions=%lu busy=%lu max_wait_us=%llu max_hold_us=%llu",
                     (unsigned long)summary_sessions, (unsigned long)summary_busy,
                     (unsigned long long)summary_max_wait_us, (unsigned long long)summary_max_hold_us);
        }
        if (budget_exceeded) {
            ESP_LOGW(state->tag,
                     "TCA_HOLD_BUDGET_EXCEEDED hold_ms=%llu max_hold_ms=%u",
                     (unsigned long long)(released_stats.last_hold_us / 1000U),
                     (unsigned)SENSOR_BUS_OWNER_MAX_HOLD_MS);
        }
        /* This runs once per external window read on the topology task, so a
         * blocking UART write here stalls Core 0 (task watchdog, 2026-10-27).
         * Healthy sessions go to DEBUG; anomalies stay visible at INFO. */
        const uint64_t wait_ms = released_stats.last_waited_for_mutex_us / 1000U;
        const uint64_t hold_ms = released_stats.last_hold_us / 1000U;
        const bool anomalous = busy_count_changed || budget_exceeded ||
            wait_ms >= SENSOR_BUS_OWNER_LOG_WAIT_MS ||
            hold_ms >= SENSOR_BUS_OWNER_LOG_HOLD_MS;
        const char *holder = released_stats.holder_task[0] != '\0'
            ? released_stats.holder_task : "unknown";
        const char *waiter = released_stats.last_waiter_task[0] != '\0'
            ? released_stats.last_waiter_task : "unknown";
        if (anomalous) {
            ESP_LOGI(state->tag, SENSOR_BUS_OWNER_LOG_FORMAT, holder, waiter,
                     (unsigned long long)wait_ms, (unsigned long long)hold_ms,
                     (unsigned long)released_stats.busy_count);
        } else {
            ESP_LOGD(state->tag, SENSOR_BUS_OWNER_LOG_FORMAT, holder, waiter,
                     (unsigned long long)wait_ms, (unsigned long long)hold_ms,
                     (unsigned long)released_stats.busy_count);
        }
    }
}

static esp_err_t sensor_bus_quiet_begin_on(sensor_bus_state_t *state, uint32_t max_ms)
{
    if (max_ms == 0U || max_ms > SENSOR_BUS_QUIET_MAX_MS) {
        return ESP_ERR_INVALID_ARG;
    }
    /* Taking the lock first drains any transfer another task still has in flight. */
    uint64_t waited_us = 0U;
    const esp_err_t lock_err = sensor_bus_lock_with_wait(state, &waited_us);
    if (lock_err != ESP_OK) {
        return lock_err;
    }
    const TaskHandle_t current_task = xTaskGetCurrentTaskHandle();
    const int64_t now_us = sensor_bus_lines_now_us();
    portENTER_CRITICAL(&state->owner_stats_lock);
    state->quiet_active = true;
    state->quiet_owner = current_task;
    state->quiet_started_us = now_us;
    state->quiet_deadline_us = now_us + (int64_t)max_ms * 1000;
    state->quiet_skipped = 0U;
    portEXIT_CRITICAL(&state->owner_stats_lock);
    sensor_bus_unlock(state);
    ESP_LOGI(state->tag, "I2C_BUS_QUIET begin max_ms=%lu", (unsigned long)max_ms);
    return ESP_OK;
}

static void sensor_bus_quiet_end_on(sensor_bus_state_t *state)
{
    const TaskHandle_t current_task = xTaskGetCurrentTaskHandle();
    const int64_t now_us = sensor_bus_lines_now_us();
    bool ended = false;
    int64_t started_us = 0;
    uint32_t skipped = 0U;

    portENTER_CRITICAL(&state->owner_stats_lock);
    if (state->quiet_active && state->quiet_owner == current_task) {
        started_us = state->quiet_started_us;
        skipped = state->quiet_skipped;
        state->quiet_active = false;
        state->quiet_owner = NULL;
        ended = true;
    }
    portEXIT_CRITICAL(&state->owner_stats_lock);
    if (ended) {
        ESP_LOGI(state->tag, "I2C_BUS_QUIET end quiet_ms=%llu skipped=%lu",
                 (unsigned long long)(now_us >= started_us ? (now_us - started_us) / 1000 : 0),
                 (unsigned long)skipped);
    }
}

static bool sensor_bus_quiet_active_on(sensor_bus_state_t *state)
{
    bool active;
    portENTER_CRITICAL(&state->owner_stats_lock);
    active = state->quiet_active && sensor_bus_lines_now_us() < state->quiet_deadline_us;
    portEXIT_CRITICAL(&state->owner_stats_lock);
    return active;
}

static bool sensor_bus_owner_hold_budget_exceeded_on(sensor_bus_state_t *state)
{
    const TaskHandle_t current_task = xTaskGetCurrentTaskHandle();
    bool exceeded;
    portENTER_CRITICAL(&state->owner_stats_lock);
    exceeded = state->owner_task == current_task && state->owner_session_depth != 0U &&
        state->owner_hold_budget_exceeded;
    portEXIT_CRITICAL(&state->owner_stats_lock);
    return exceeded;
}

static esp_err_t sensor_bus_get_owner_stats_on(sensor_bus_state_t *state, sensor_bus_owner_stats_t *stats)
{
    if (stats == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    portENTER_CRITICAL(&state->owner_stats_lock);
    *stats = state->owner_stats;
    portEXIT_CRITICAL(&state->owner_stats_lock);
    return ESP_OK;
}

/* Caller holds s_lock. */
static void sensor_bus_record_recovery(sensor_bus_state_t *state, i2c_line_result_t result, int64_t now_us)
{
    portENTER_CRITICAL(&state->owner_stats_lock);
    state->owner_stats.recover_attempts = ++state->recovery.attempts;
    state->recovery.last_result = result;
    state->recovery.last_attempt_us = now_us;
    if (result == I2C_LINES_RECOVERED) {
        ++state->recovery.recoveries;
    }
    if (result == I2C_LINES_SDA_STUCK || result == I2C_LINES_SCL_STUCK) {
        ++state->recovery.failures;
        ++state->recovery.consecutive_failures;
    } else {
        state->recovery.consecutive_failures = 0U;
    }
    portEXIT_CRITICAL(&state->owner_stats_lock);
}

/* Caller holds s_lock and no I2C driver owns the pins. The levels are sampled
 * with the pins already open-drain + pull-up, before any clock is generated. */
static i2c_line_report_t sensor_bus_bitbang_clear_report_locked(sensor_bus_state_t *state,
    bool *sda_before, bool *scl_before, bool *levels_valid)
{
    i2c_line_report_t report = { .result = I2C_LINES_SCL_STUCK, .clocks = 0U };
    i2c_line_io_t io;
    if (sensor_bus_bitbang_io(state, &io) != ESP_OK) {
        return report;
    }
    if (sda_before != NULL && scl_before != NULL && levels_valid != NULL) {
        *sda_before = io.read_sda(io.context);
        *scl_before = io.read_scl(io.context);
        *levels_valid = true;
    }
    return i2c_line_recover(&io);
}

/* Caller holds s_lock and no I2C driver owns the pins. */
static i2c_line_result_t sensor_bus_bitbang_clear_locked(sensor_bus_state_t *state)
{
    return sensor_bus_bitbang_clear_report_locked(state, NULL, NULL, NULL).result;
}

/* Caller holds s_lock and I2C0 exists. */
static void sensor_bus_sample_live_lines(sensor_bus_state_t *state, bool *sda_stuck, bool *scl_stuck)
{
    *sda_stuck = true;
    *scl_stuck = true;
    for (uint32_t i = 0U; i < SENSOR_BUS_STUCK_SAMPLES; ++i) {
        if (i > 0U) {
            sensor_bus_lines_delay_us(SENSOR_BUS_STUCK_SAMPLE_US);
        }
        bool sda_high = false;
        bool scl_high = false;
        sensor_bus_read_lines(state, &sda_high, &scl_high);
        *sda_stuck = *sda_stuck && !sda_high;
        *scl_stuck = *scl_stuck && !scl_high;
    }
}

/* Caller holds s_lock and I2C0 exists. */
static i2c_line_result_t sensor_bus_live_clear_locked(sensor_bus_state_t *state)
{
    bool sda_stuck = false;
    bool scl_stuck = false;
    sensor_bus_sample_live_lines(state, &sda_stuck, &scl_stuck);
    if (scl_stuck) {
        return I2C_LINES_SCL_STUCK;  /* never clock against a held SCL */
    }
    if (!sda_stuck) {
        return I2C_LINES_IDLE;
    }
    if (sensor_bus_lines_controller_reset(state->bus) != ESP_OK) {
        return I2C_LINES_SDA_STUCK;
    }
    sensor_bus_sample_live_lines(state, &sda_stuck, &scl_stuck);
    if (scl_stuck) {
        return I2C_LINES_SCL_STUCK;
    }
    return sda_stuck ? I2C_LINES_SDA_STUCK : I2C_LINES_RECOVERED;
}

typedef struct {
    esp_err_t err;
    bool hardware_timeout_mapping;
    bool invalid_state_nack;
} sensor_bus_classification_t;

/* Caller holds s_lock and I2C0 exists. */
static sensor_bus_classification_t sensor_bus_classify_locked(sensor_bus_state_t *state,
    uint8_t address,
    esp_err_t transfer_err,
    int channel)
{
    sensor_bus_classification_t result = {
        .err = transfer_err == ESP_FAIL ? ESP_ERR_NOT_FOUND : transfer_err,
    };
    if (transfer_err != ESP_ERR_INVALID_STATE) {
        return result;
    }
    const esp_err_t probe_err = sensor_bus_probe_address_raw(state, address, channel);
    if (probe_err == ESP_ERR_NOT_FOUND) {
        result.err = ESP_ERR_NOT_FOUND;
        result.invalid_state_nack = true;
        return result;
    }
    /* ACK: the target is there and the transfer itself failed. */
    result.err = probe_err == ESP_OK ? transfer_err : probe_err;
    result.hardware_timeout_mapping = probe_err == ESP_OK;
    return result;
}

/* Caller holds s_lock. Confirm the writable TCA control register and leave
 * the mux in exactly the state it had before discovery. */
static bool sensor_bus_verify_tca_candidate_locked(sensor_bus_state_t *state,
    i2c_bus_device_handle_t device,
    uint8_t address)
{
    uint8_t original_mask = 0U;
    esp_err_t err = sensor_bus_read_byte_diagnostic(
        device, address, -1, false, 0U, &original_mask);
    sensor_bus_record_result(
        state, address, s_tca_diag_source, -1, err, false, false);
    if (err != ESP_OK) {
        ESP_LOGW(state->tag,
                 "I2C_DEVICE_WARN src=tca9548a addr=0x%02X dev=%s reason=initial_control_read_failed err=%s",
                 address,
                 sensor_bus_diag_device_name(address, s_tca_diag_source),
                 esp_err_to_name(err));
        return false;
    }

    const uint8_t test_mask = (uint8_t)(original_mask ^ 0x01U);
    err = sensor_bus_write_byte_diagnostic(
        device, address, -1, SENSOR_BUS_PROBE_PHASE_TCA_SELECT, test_mask);
    sensor_bus_record_result(
        state, address, s_tca_diag_source, -1, err, false, false);
    bool valid = err == ESP_OK;
    const char *reason = "control write failed";
    if (valid) {
        uint8_t readback = 0U;
        err = sensor_bus_read_byte_diagnostic(
            device, address, -1, true, test_mask, &readback);
        sensor_bus_record_result(
            state, address, s_tca_diag_source, -1, err, false, false);
        if (err != ESP_OK) {
            valid = false;
            reason = "control readback failed";
        } else if (readback != test_mask) {
            valid = false;
            reason = "control readback mismatch";
        }
    }

    const esp_err_t restore_err = sensor_bus_write_byte_diagnostic(
        device, address, -1, SENSOR_BUS_PROBE_PHASE_TCA_CLOSE,
        original_mask);
    sensor_bus_record_result(
        state, address, s_tca_diag_source, -1, restore_err, false, false);
    uint8_t restored_mask = 0U;
    const bool restore_read_attempted = restore_err == ESP_OK;
    const esp_err_t restore_read_err = restore_read_attempted
        ? sensor_bus_read_byte_diagnostic(
            device, address, -1, true, original_mask, &restored_mask)
        : restore_err;
    if (restore_read_attempted) {
        sensor_bus_record_result(
            state, address, s_tca_diag_source, -1, restore_read_err, false, false);
    }
    if (restore_read_err != ESP_OK || restored_mask != original_mask) {
        valid = false;
        reason = "control restore failed";
    }

    if (!valid) {
        ESP_LOGW(state->tag,
                 "I2C_DEVICE_WARN src=tca9548a addr=0x%02X dev=%s reason=%s err=%s",
                 address,
                 sensor_bus_diag_device_name(address, s_tca_diag_source),
                 reason,
                 esp_err_to_name(err));
    }
    return valid;
}

static esp_err_t sensor_bus_delete_unwrapped_controller_locked(sensor_bus_state_t *state)
{
    if (state->unwrapped_controller == NULL) {
        return ESP_OK;
    }
    const esp_err_t err = i2c_del_master_bus(state->unwrapped_controller);
    if (err == ESP_OK) {
        state->unwrapped_controller = NULL;
    }
    return err;
}

/* Caller must already hold s_lock. */
#if SENSOR_BUS_HAS_TCA_RESET
static esp_err_t sensor_bus_reset_tca_locked(sensor_bus_state_t *state)
{
    const int64_t now_us = sensor_bus_lines_now_us();
    if (!state->tca_reset_ready || state->stopped || state->tca_reset_attempts >= 3U ||
        !i2c_line_recovery_backoff_allows(now_us, state->last_tca_reset_us, state->tca_reset_attempts)) {
        return ESP_ERR_INVALID_STATE;
    }
    ++state->tca_reset_attempts;
    state->last_tca_reset_us = now_us;
    esp_err_t err = sensor_bus_lines_pulse_tca_reset();
#if CONFIG_APP_I2C_PROBE_DIAGNOSTICS
    sensor_bus_probe_diag_reset_event((unsigned)state->tca_reset_attempts, -1, err);
#else
    ESP_LOGW(state->tag, "TCA_RESET attempt=%u result=%s",
             (unsigned)state->tca_reset_attempts, esp_err_to_name(err));
#endif
    if (err != ESP_OK || state->bus == NULL) return err;

    bool sda_stuck = false, scl_stuck = false;
    sensor_bus_sample_live_lines(state, &sda_stuck, &scl_stuck);
    if (scl_stuck) return ESP_ERR_TIMEOUT;
    if (sda_stuck || state->controller_reset_required) {
        state->controller_reset_required = true;
        err = sensor_bus_ensure_controller_clean_locked(state);
        if (err != ESP_OK) return err;
        sensor_bus_sample_live_lines(state, &sda_stuck, &scl_stuck);
    }
    return (sda_stuck || scl_stuck) ? ESP_ERR_TIMEOUT : ESP_OK;
}

esp_err_t sensor_bus_pulse_tca_reset(void)
{
    if (s_topology.owner_task != xTaskGetCurrentTaskHandle() || s_topology.owner_session_depth == 0U) {
        return ESP_ERR_INVALID_STATE;
    }
    const esp_err_t err = sensor_bus_reset_tca_locked(&s_topology);
    if (err == ESP_OK) {
        /* Reserve one TCA readback while retaining the existing exclusive owner.
         * A routed transfer may have spent its deadline and close reserve. */
        const int64_t deadline_us = sensor_bus_lines_now_us() +
            (int64_t)SENSOR_BUS_TRANSACTION_TIMEOUT_MS * 1000;
        portENTER_CRITICAL(&s_topology.owner_stats_lock);
        s_topology.owner_deadline_us = deadline_us;
        s_topology.owner_close_in_progress = true;
        portEXIT_CRITICAL(&s_topology.owner_stats_lock);
    }
    return err;
}

void sensor_bus_tca_reset_confirmed(void)
{
    if (s_topology.owner_task == xTaskGetCurrentTaskHandle() && s_topology.owner_session_depth != 0U) {
        s_topology.tca_reset_attempts = 0U;
    }
}
#endif

static esp_err_t sensor_bus_init_locked(sensor_bus_state_t *state)
{
    if (state->stopped) return ESP_ERR_INVALID_STATE;
    if (state->bus != NULL && (!state->owns_ina || state->ina3221 != NULL)) {
        return ESP_OK;
    }

    const esp_err_t pending_err = sensor_bus_delete_unwrapped_controller_locked(state);
    if (pending_err != ESP_OK) {
        return pending_err;
    }

    (void)sensor_bus_cleanup_owned_devices(state);
    if (state->bus != NULL) {
        (void)i2c_bus_delete(&state->bus);
    }

    /* MAX-243: a target reset mid-transfer can hold SDA low across our own
     * reboot; clear it while the pins are still free. A stuck line is only
     * recorded -- the bus is still created, and its transfers fail and are
     * reported by their consumers. */
    bool sda_before = false;
    bool scl_before = false;
    bool levels_valid = false;
#if SENSOR_BUS_HAS_TCA_RESET
    if (state == &s_topology && !state->tca_reset_ready) {
        const esp_err_t reset_gpio_err = sensor_bus_lines_enable_tca_reset();
        if (reset_gpio_err != ESP_OK) return reset_gpio_err;
        state->tca_reset_ready = true;
    }
#endif
    i2c_line_report_t clear_report =
        sensor_bus_bitbang_clear_report_locked(
            state, &sda_before, &scl_before, &levels_valid);
#if SENSOR_BUS_HAS_TCA_RESET
    if (state == &s_topology &&
        (clear_report.result == I2C_LINES_SCL_STUCK || clear_report.result == I2C_LINES_SDA_STUCK) &&
        sensor_bus_reset_tca_locked(state) == ESP_OK) {
        clear_report = sensor_bus_bitbang_clear_report_locked(state, NULL, NULL, NULL);
    }
#endif
    sensor_bus_record_recovery(state, clear_report.result, sensor_bus_lines_now_us());

    const i2c_config_t config = {
        .mode = I2C_MODE_MASTER,
        .sda_io_num = state->sda_pin,
        .sda_pullup_en = GPIO_PULLUP_ENABLE,
        .scl_io_num = state->scl_pin,
        .scl_pullup_en = GPIO_PULLUP_ENABLE,
        .master.clk_speed = SENSOR_BUS_I2C_SPEED_HZ,
    };

    /* i2c_bus 1.5.2 logs a spurious missing-port error before creating a bus.
     * Create it once here, then let the wrapper adopt and own its deletion. */
    const i2c_master_bus_config_t controller_config = {
        .i2c_port = state->port,
        .sda_io_num = config.sda_io_num,
        .scl_io_num = config.scl_io_num,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = SENSOR_BUS_I2C_GLITCH_IGNORE_COUNT,
        .flags.enable_internal_pullup = true,
    };
    const esp_err_t controller_err =
        i2c_new_master_bus(&controller_config, &state->unwrapped_controller);
    if (controller_err != ESP_OK) {
        return controller_err;
    }
    state->bus = i2c_bus_create(state->port, &config);
    if (state->bus == NULL) {
        const esp_err_t cleanup_err = sensor_bus_delete_unwrapped_controller_locked(state);
        return cleanup_err == ESP_OK ? ESP_ERR_NO_MEM : cleanup_err;
    }
    state->unwrapped_controller = NULL;
    state->controller_reset_required = false;

    /* Tells an externally held bus (low before our driver touched it) from one
     * left low by the driver (high before, low after). */
    bool sda_after = false;
    bool scl_after = false;
    sensor_bus_read_lines(state, &sda_after, &scl_after);
    ESP_LOGI(state->tag,
             "I2C_INIT_LINES before=SDA%d/SCL%d%s clear=%s clocks=%u after=SDA%d/SCL%d",
             sda_before ? 1 : 0,
             scl_before ? 1 : 0,
             levels_valid ? "" : "(unread)",
             i2c_line_result_name(clear_report.result),
             (unsigned)clear_report.clocks,
             sda_after ? 1 : 0,
             scl_after ? 1 : 0);

    ESP_LOGI(state->tag,
             "I2C_TIMEOUT_CONFIG mutex_wait_ms=%u transaction_timeout_ms=%u owner_max_hold_ms=%u",
             (unsigned)SENSOR_BUS_MUTEX_WAIT_MS,
             (unsigned)SENSOR_BUS_TRANSACTION_TIMEOUT_MS,
             (unsigned)SENSOR_BUS_OWNER_MAX_HOLD_MS);

#if CONFIG_APP_I2C_PROBE_DIAGNOSTICS
    ESP_LOGI(state->tag,
             "I2C_CONFIG sda_gpio=%d scl_gpio=%d speed_hz=%lu sda_pullup=%u scl_pullup=%u glitch_ignore_cnt=%u timeout_mutex_ms=%u timeout_transfer_ms=%u timeout_owner_hold_ms=%u probe_timeout_ms=%u",
             (int)config.sda_io_num,
             (int)config.scl_io_num,
             (unsigned long)config.master.clk_speed,
             config.sda_pullup_en == GPIO_PULLUP_ENABLE ? 1U : 0U,
             config.scl_pullup_en == GPIO_PULLUP_ENABLE ? 1U : 0U,
             (unsigned)SENSOR_BUS_I2C_GLITCH_IGNORE_COUNT,
             (unsigned)SENSOR_BUS_MUTEX_WAIT_MS,
             (unsigned)SENSOR_BUS_TRANSACTION_TIMEOUT_MS,
             (unsigned)SENSOR_BUS_OWNER_MAX_HOLD_MS,
             (unsigned)SENSOR_BUS_LINES_PROBE_TIMEOUT_MS);
#endif

#if CONFIG_APP_SPLIT_SENSOR_I2C && defined(ESP_PLATFORM)
    if (state == &s_local) {
        static const uint8_t k_local_addrs[6] = { 0x40U, 0x41U, 0x42U, 0x43U, 0x76U, 0x77U };
        const char *status[6];
        for (size_t i = 0U; i < 6U; ++i) {
            const esp_err_t probe_err = sensor_bus_lines_probe(state->bus, k_local_addrs[i]);
            if (probe_err == ESP_OK) {
                status[i] = "ACK";
            } else if (probe_err == ESP_ERR_NOT_FOUND) {
                status[i] = "NACK";
            } else {
                status[i] = esp_err_to_name(probe_err);
                (void)sensor_bus_lines_controller_reset(state->bus);
            }
        }
        ESP_LOGI(state->tag,
                 "I2C1_SCAN sda=%d scl=%d 0x40=%s 0x41=%s 0x42=%s 0x43=%s 0x76=%s 0x77=%s",
                 (int)state->sda_pin,
                 (int)state->scl_pin,
                 status[0], status[1], status[2], status[3], status[4], status[5]);
    }
#endif

    if (!state->owns_ina) return ESP_OK;

    const esp_err_t device_err = sensor_bus_device_create_locked(
        state, state->bus, BOARD_INA3221_I2C_ADDRESS, SENSOR_BUS_I2C_SPEED_HZ, 0U, &state->ina3221);
    if (device_err != ESP_OK) {
        (void)i2c_bus_delete(&state->bus);
        return device_err;
    }

    return ESP_OK;
}

static esp_err_t sensor_bus_init_on(sensor_bus_state_t *state)
{
    const esp_err_t lock_err = sensor_bus_lock(state);
    if (lock_err != ESP_OK) {
        return lock_err;
    }
    const esp_err_t err = sensor_bus_init_locked(state);
    sensor_bus_unlock(state);
    return err;
}

static esp_err_t sensor_bus_get_handles_on(sensor_bus_state_t *state, sensor_bus_handles_t *handles)
{
    if (handles == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    const esp_err_t lock_err = sensor_bus_lock(state);
    if (lock_err != ESP_OK) {
        return lock_err;
    }

    const esp_err_t err = sensor_bus_init_locked(state);
    if (err == ESP_OK) {
        handles->bus = state->bus;
        handles->ina3221 = state->ina3221;
    }

    sensor_bus_unlock(state);
    return err;
}

#if SENSOR_BUS_HAS_TCA_RESET
static esp_err_t sensor_bus_get_fixed_tca_locked(sensor_bus_state_t *state)
{
    const uint8_t address = BOARD_TCA9548A_I2C_ADDRESS;
    esp_err_t err = sensor_bus_probe_address_raw(state, address, -1);
    if (err == ESP_ERR_TIMEOUT && sensor_bus_reset_tca_locked(state) == ESP_OK) {
        err = sensor_bus_probe_address_raw(state, address, -1);
    }
    if (err != ESP_OK) return err;

    i2c_bus_device_handle_t device = NULL;
    err = sensor_bus_device_create_locked(state, state->bus, address, SENSOR_BUS_I2C_SPEED_HZ, 0U, &device);
    if (err != ESP_OK) return err;

    uint8_t mask = 0xFFU;
    err = sensor_bus_read_byte_diagnostic(device, address, -1, false, 0U, &mask);
    if (err == ESP_OK && mask != 0U) {
        err = sensor_bus_write_byte_diagnostic(device, address, -1, SENSOR_BUS_PROBE_PHASE_TCA_CLOSE, 0U);
        if (err == ESP_OK) err = sensor_bus_read_byte_diagnostic(device, address, -1, true, 0U, &mask);
    }
    if ((err != ESP_OK || mask != 0U) && sensor_bus_reset_tca_locked(state) == ESP_OK) {
        err = sensor_bus_read_byte_diagnostic(device, address, -1, true, 0U, &mask);
    }
    if (err != ESP_OK || mask != 0U) {
        const esp_err_t cleanup = sensor_bus_device_delete_locked(state, &device);
        if (cleanup != ESP_OK) return cleanup;
        return err != ESP_OK ? err : ESP_ERR_INVALID_RESPONSE;
    }
    state->tca9548a = device;
    state->tca9548a_address = address;
    state->tca_reset_attempts = 0U;
    return ESP_OK;
}
#endif

static esp_err_t sensor_bus_get_tca9548a_on(sensor_bus_state_t *state, i2c_bus_device_handle_t *device, uint8_t *address)
{
    if (device == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    *device = NULL;
    if (address != NULL) {
        *address = NULL_I2C_DEV_ADDR;
    }

    const esp_err_t lock_err = sensor_bus_lock(state);
    if (lock_err != ESP_OK) {
        return lock_err;
    }

    esp_err_t err = sensor_bus_init_locked(state);
    if (err != ESP_OK) {
        sensor_bus_unlock(state);
        return err;
    }

#if SENSOR_BUS_HAS_TCA_RESET
    if (state->tca9548a == NULL) {
        err = sensor_bus_get_fixed_tca_locked(state);
        if (err != ESP_OK) {
            sensor_bus_unlock(state);
            return err;
        }
    }
#endif
    if (state->tca9548a != NULL) {
        *device = state->tca9548a;
        if (address != NULL) {
            *address = state->tca9548a_address;
        }
        sensor_bus_unlock(state);
        return ESP_OK;
    }

    i2c_bus_device_handle_t found = NULL;
    uint8_t found_address = NULL_I2C_DEV_ADDR;

    for (uint8_t candidate_address = SENSOR_BUS_TCA9548A_ADDR_MIN;
         candidate_address <= SENSOR_BUS_TCA9548A_ADDR_MAX;
         ++candidate_address) {
        /* BMP280 shares the main bus and may occupy either address. */
        if (candidate_address >= SENSOR_BUS_BMP280_ADDR_MIN &&
            candidate_address <= SENSOR_BUS_BMP280_ADDR_MAX) {
            continue;
        }

        const esp_err_t address_probe_err =
            sensor_bus_probe_address_raw(state, candidate_address, -1);
        sensor_bus_record_result(
            state, candidate_address, s_tca_diag_source, -1,
            address_probe_err, false, false);
        if (address_probe_err == ESP_ERR_NOT_FOUND) {
            continue;
        }
        if (address_probe_err != ESP_OK) {
            err = address_probe_err;
            goto fail;
        }

        i2c_bus_device_handle_t candidate = NULL;
        err = sensor_bus_device_create_locked(
            state, state->bus, candidate_address, SENSOR_BUS_I2C_SPEED_HZ, 0U, &candidate);
        if (err != ESP_OK) {
            goto fail;
        }

        /* MAX-248: a NACK is ESP_ERR_NOT_FOUND after classification,
         * whatever code the backend used for it. */
        uint8_t response = 0U;
        const esp_err_t transfer_err = sensor_bus_read_byte_diagnostic(
            candidate, candidate_address, -1, false, 0U, &response);
        const sensor_bus_classification_t classified = sensor_bus_classify_locked(
            state, candidate_address, transfer_err, -1);
        sensor_bus_record_result(state, candidate_address, s_tca_diag_source, -1,
            classified.invalid_state_nack ? transfer_err : classified.err,
            classified.hardware_timeout_mapping, classified.invalid_state_nack);
        const esp_err_t probe_err = classified.err;

        if (probe_err == ESP_OK &&
            sensor_bus_verify_tca_candidate_locked(state, candidate, candidate_address)) {
            if (found != NULL) {
                const esp_err_t candidate_delete_err =
                    sensor_bus_device_delete_locked(state, &candidate);
                const esp_err_t found_delete_err =
                    sensor_bus_device_delete_locked(state, &found);
                sensor_bus_unlock(state);
                if (candidate_delete_err != ESP_OK) {
                    return candidate_delete_err;
                }
                if (found_delete_err != ESP_OK) {
                    return found_delete_err;
                }
                return ESP_ERR_INVALID_STATE;
            }
            found = candidate;
            found_address = candidate_address;
            continue;
        }

        const esp_err_t delete_err = sensor_bus_device_delete_locked(state, &candidate);
        if (delete_err != ESP_OK) {
            err = delete_err;
            goto fail;
        }
        if (probe_err != ESP_ERR_NOT_FOUND && probe_err != ESP_OK) {
            err = probe_err;
            goto fail;
        }
    }

    if (found == NULL) {
        sensor_bus_unlock(state);
        return ESP_ERR_NOT_FOUND;
    }

    state->tca9548a = found;
    state->tca9548a_address = found_address;
    *device = state->tca9548a;
    if (address != NULL) {
        *address = state->tca9548a_address;
    }
    sensor_bus_unlock(state);
    return ESP_OK;

fail:
    if (found != NULL) {
        const esp_err_t cleanup_err = sensor_bus_device_delete_locked(state, &found);
        sensor_bus_unlock(state);
        if (cleanup_err != ESP_OK) {
            return cleanup_err;
        }
        return err;
    }
    sensor_bus_unlock(state);
    return err;
}

static esp_err_t sensor_bus_device_create_with_scl_wait_on(sensor_bus_state_t *state,
    i2c_bus_handle_t bus,
    uint8_t address,
    uint32_t speed_hz,
    uint32_t scl_wait_us,
    i2c_bus_device_handle_t *device)
{
    if (device == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    *device = NULL;
    const esp_err_t lock_err = sensor_bus_lock(state);
    if (lock_err != ESP_OK) {
        return lock_err;
    }
    const esp_err_t err = sensor_bus_device_create_locked(
        state, bus, address, speed_hz, scl_wait_us, device);
    sensor_bus_unlock(state);
    return err;
}

static esp_err_t sensor_bus_device_create_on(sensor_bus_state_t *state,
    i2c_bus_handle_t bus,
    uint8_t address,
    uint32_t speed_hz,
    i2c_bus_device_handle_t *device)
{
    return sensor_bus_device_create_with_scl_wait_on(state, bus, address, speed_hz, 0U, device);
}

static esp_err_t sensor_bus_device_delete_on(sensor_bus_state_t *state, i2c_bus_device_handle_t *device)
{
    const esp_err_t lock_err = sensor_bus_lock(state);
    if (lock_err != ESP_OK) {
        return lock_err;
    }
    const esp_err_t err = sensor_bus_device_delete_locked(state, device);
    sensor_bus_unlock(state);
    return err;
}

static sensor_bus_device_entry_t *sensor_bus_find_device_locked(sensor_bus_state_t *state,
    i2c_bus_device_handle_t device)
{
    for (size_t i = 0U; i < SENSOR_BUS_DEVICE_LIMIT; ++i) {
        if (state->devices[i].used && state->devices[i].bus_device == device) {
            return &state->devices[i];
        }
    }
    return NULL;
}

static void sensor_bus_log_timeout_diag(sensor_bus_state_t *state,
    uint8_t address,
    uint64_t waited_for_mutex_us,
    uint64_t transfer_us,
    bool mutex_busy)
{
    sensor_bus_owner_stats_t stats = {0};
    char holder_name[SENSOR_BUS_TASK_NAME_SIZE];
    const char *source = address != 0U
        ? sensor_bus_default_diag_source(address, false) : "bus_owner";
    /* See sensor_bus_log_mutex_busy(state): a quiet-lease refusal is not contention. */
    if (mutex_busy && sensor_bus_quiet_blocks_current_task(state, false)) return;
    (void)sensor_bus_get_owner_stats_on(state, &stats);
    if (mutex_busy) {
        (void)strncpy(holder_name, stats.holder_task, sizeof(holder_name) - 1U);
        holder_name[sizeof(holder_name) - 1U] = '\0';
        if (holder_name[0] == '\0') {
            (void)strcpy(holder_name, "none");
        }
    } else {
        sensor_bus_copy_task_name(holder_name, xTaskGetCurrentTaskHandle());
    }
    ESP_LOGW(state->tag,
             "I2C_TIMEOUT_DIAG src=%s addr=0x%02X dev=%s ch=direct err=%s waited_for_mutex_us=%llu transfer_us=%llu holder_task=%s recover_attempts=%lu",
             source,
             (unsigned)address,
             sensor_bus_diag_device_name(address, source),
             mutex_busy ? "mutex_busy" : esp_err_to_name(ESP_ERR_TIMEOUT),
             (unsigned long long)waited_for_mutex_us,
             (unsigned long long)transfer_us,
             holder_name,
             (unsigned long)stats.recover_attempts);
}

static esp_err_t sensor_bus_find_native_device(sensor_bus_state_t *state,
    i2c_bus_device_handle_t device,
    sensor_bus_device_entry_t **entry)
{
    if (state->stopped) return ESP_ERR_INVALID_STATE;
    if (device == NULL || entry == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    *entry = sensor_bus_find_device_locked(state, device);
    return *entry != NULL && (*entry)->master_device != NULL
        ? ESP_OK : ESP_ERR_INVALID_STATE;
}

/* See sensor_bus_timeout.h: the fixed 20 ms is only guaranteed for 10 ms at a 100 Hz tick. */
static uint32_t sensor_bus_default_timeout_ms(size_t wire_data_bytes)
{
    return sensor_bus_transfer_timeout_ms(
        wire_data_bytes, SENSOR_BUS_I2C_SPEED_HZ, configTICK_RATE_HZ,
        SENSOR_BUS_TRANSACTION_TIMEOUT_MS);
}

/* See SENSOR_BUS_SEGMENTED_TRANSFER_BYTES: only multi-segment transfers need the boost. */
static uint32_t sensor_bus_segment_priority_boost(size_t wire_bytes)
{
    return wire_bytes >= SENSOR_BUS_SEGMENTED_TRANSFER_BYTES
        ? sensor_bus_lines_boost_task_priority(SENSOR_BUS_SEGMENTED_TRANSFER_PRIORITY)
        : UINT32_MAX;
}

static void sensor_bus_segment_priority_restore(uint32_t previous_priority)
{
    if (previous_priority != UINT32_MAX) {
        sensor_bus_lines_restore_task_priority(previous_priority);
    }
}

static esp_err_t sensor_bus_read_bytes_internal(sensor_bus_state_t *state,
    i2c_bus_device_handle_t device,
    uint8_t mem_address,
    size_t data_len,
    uint8_t *data,
    uint32_t timeout_ms,
    bool log_timeout)
{
    if (data == NULL || data_len == 0U || timeout_ms == 0U ||
        timeout_ms > (uint32_t)INT_MAX) {
        return ESP_ERR_INVALID_ARG;
    }
    uint64_t waited_us = 0U;
    const esp_err_t lock_err = sensor_bus_lock_with_wait(state, &waited_us);
    if (lock_err != ESP_OK) {
        if (lock_err == SENSOR_BUS_ERR_MUTEX_BUSY) {
            sensor_bus_log_timeout_diag(state, 0U, waited_us, 0U, true);
        }
        return lock_err;
    }

    sensor_bus_device_entry_t *entry = NULL;
    uint8_t timeout_address = 0U;
    uint64_t timeout_transfer_us = 0U;
    bool report_timeout = false;
    esp_err_t err = sensor_bus_find_native_device(state, device, &entry);
    if (err == ESP_OK) {
        bool close_read = false;
        timeout_ms = sensor_bus_owner_timeout_ms(state, timeout_ms);
        if (timeout_ms == 0U || sensor_bus_owner_budget_blocks(
                state, entry, false, &close_read, timeout_ms)) {
            err = SENSOR_BUS_ERR_OWNER_HOLD_BUDGET;
        } else {
            err = sensor_bus_ensure_controller_clean_locked(state);
            if (err == ESP_OK) {
                const int64_t transfer_started_us = sensor_bus_lines_now_us();
                const uint32_t previous_priority = sensor_bus_segment_priority_boost(
                    data_len + (mem_address == NULL_I2C_MEM_ADDR ? 0U : 2U));
                if (mem_address == NULL_I2C_MEM_ADDR) {
                    err = i2c_master_receive(
                        entry->master_device, data, data_len,
                        (int)timeout_ms);
                } else {
                    err = i2c_master_transmit_receive(
                        entry->master_device, &mem_address, 1U, data, data_len,
                        (int)timeout_ms);
                }
                sensor_bus_segment_priority_restore(previous_priority);
                const int64_t transfer_finished_us = sensor_bus_lines_now_us();
                if (err == ESP_ERR_TIMEOUT && log_timeout) {
                    report_timeout = true;
                    timeout_address = entry->address;
                    timeout_transfer_us = transfer_finished_us >= transfer_started_us
                        ? (uint64_t)(transfer_finished_us - transfer_started_us) : 0U;
                }
                err = sensor_bus_reset_after_transfer_error_locked(state, err);
                err = sensor_bus_owner_budget_after_transaction(
                    state, entry, false, close_read, err);
            }
        }
    }
    sensor_bus_unlock(state);
    if (report_timeout) {
        sensor_bus_log_timeout_diag(state, timeout_address, waited_us, timeout_transfer_us, false);
    }
    return err;
}

static esp_err_t sensor_bus_read_bytes_on(sensor_bus_state_t *state,
    i2c_bus_device_handle_t device,
    uint8_t mem_address,
    size_t data_len,
    uint8_t *data)
{
    return sensor_bus_read_bytes_internal(
        state, device, mem_address, data_len, data,
        sensor_bus_default_timeout_ms(
            data_len + (mem_address == NULL_I2C_MEM_ADDR ? 0U : 2U)),
        true);
}

static esp_err_t sensor_bus_read_bytes_with_timeout_on(sensor_bus_state_t *state,
    i2c_bus_device_handle_t device,
    uint8_t mem_address,
    size_t data_len,
    uint8_t *data,
    uint32_t timeout_ms)
{
    return sensor_bus_read_bytes_internal(
        state, device, mem_address, data_len, data, timeout_ms, false);
}

static esp_err_t sensor_bus_read_byte_on(sensor_bus_state_t *state,
    i2c_bus_device_handle_t device,
    uint8_t mem_address,
    uint8_t *data)
{
    return sensor_bus_read_bytes_on(state, device, mem_address, 1U, data);
}

static esp_err_t sensor_bus_write_bytes_on(sensor_bus_state_t *state,
    i2c_bus_device_handle_t device,
    uint8_t mem_address,
    size_t data_len,
    const uint8_t *data)
{
    if (data_len > 0U && data == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    const bool has_mem_address = mem_address != NULL_I2C_MEM_ADDR;
    if ((data_len == 0U && !has_mem_address) ||
        (has_mem_address && data_len == SIZE_MAX)) {
        return ESP_ERR_INVALID_SIZE;
    }

    uint8_t stack_buffer[SENSOR_BUS_WRITE_STACK_BYTES];
    const size_t tx_len = data_len + (has_mem_address ? 1U : 0U);
    uint8_t *tx = tx_len <= sizeof(stack_buffer)
        ? stack_buffer : malloc(tx_len);
    if (tx == NULL) {
        return ESP_ERR_NO_MEM;
    }
    if (has_mem_address) {
        tx[0] = mem_address;
        if (data_len > 0U) {
            memcpy(&tx[1], data, data_len);
        }
    } else if (data_len > 0U) {
        memcpy(tx, data, data_len);
    }

    uint64_t waited_us = 0U;
    const esp_err_t lock_err = sensor_bus_lock_with_wait(state, &waited_us);
    if (lock_err != ESP_OK) {
        if (tx != stack_buffer) {
            free(tx);
        }
        if (lock_err == SENSOR_BUS_ERR_MUTEX_BUSY) {
            sensor_bus_log_timeout_diag(state, 0U, waited_us, 0U, true);
        }
        return lock_err;
    }

    sensor_bus_device_entry_t *entry = NULL;
    uint8_t timeout_address = 0U;
    uint64_t timeout_transfer_us = 0U;
    bool report_timeout = false;
    esp_err_t err = sensor_bus_find_native_device(state, device, &entry);
    if (err == ESP_OK) {
        const uint32_t timeout_ms = sensor_bus_owner_timeout_ms(state, sensor_bus_default_timeout_ms(tx_len));
        const bool close_write = entry->address == state->tca9548a_address &&
            !has_mem_address && data_len == 1U && data[0] == 0U;
        bool close_read = false;
        if (timeout_ms == 0U || sensor_bus_owner_budget_blocks(
                state, entry, close_write, &close_read,
                timeout_ms)) {
            err = SENSOR_BUS_ERR_OWNER_HOLD_BUDGET;
        } else {
            err = sensor_bus_ensure_controller_clean_locked(state);
            if (err == ESP_OK) {
                const int64_t transfer_started_us = sensor_bus_lines_now_us();
                const uint32_t previous_priority = sensor_bus_segment_priority_boost(tx_len);
                err = i2c_master_transmit(
                    entry->master_device, tx, tx_len,
                    (int)timeout_ms);
                sensor_bus_segment_priority_restore(previous_priority);
                const int64_t transfer_finished_us = sensor_bus_lines_now_us();
                if (err == ESP_ERR_TIMEOUT) {
                    report_timeout = true;
                    timeout_address = entry->address;
                    timeout_transfer_us = transfer_finished_us >= transfer_started_us
                        ? (uint64_t)(transfer_finished_us - transfer_started_us) : 0U;
                }
                err = sensor_bus_reset_after_transfer_error_locked(state, err);
                err = sensor_bus_owner_budget_after_transaction(
                    state, entry, close_write, close_read, err);
            }
        }
    }
    sensor_bus_unlock(state);
    if (report_timeout) {
        sensor_bus_log_timeout_diag(state, timeout_address, waited_us, timeout_transfer_us, false);
    }
    if (tx != stack_buffer) {
        free(tx);
    }
    return err;
}

static esp_err_t sensor_bus_write_byte_on(sensor_bus_state_t *state,
    i2c_bus_device_handle_t device,
    uint8_t mem_address,
    uint8_t data)
{
    return sensor_bus_write_bytes_on(state, device, mem_address, 1U, &data);
}

static esp_err_t sensor_bus_probe_address_with_context_on(sensor_bus_state_t *state,
    uint8_t address,
    const char *source,
    int channel)
{
    const esp_err_t lock_err = sensor_bus_lock(state);
    if (lock_err != ESP_OK) {
        return lock_err;
    }

    esp_err_t err = sensor_bus_init_locked(state);
    if (err == ESP_OK) {
        err = sensor_bus_probe_address_raw(state, address, channel);
        if (err == ESP_OK || source == NULL ||
            strcmp(source, s_nrf_diag_source) != 0) {
            sensor_bus_record_result(
                state, address, source, channel, err, false, false);
        }
    }
    sensor_bus_unlock(state);
    return err;
}

static esp_err_t sensor_bus_probe_address_on(sensor_bus_state_t *state, uint8_t address)
{
    return sensor_bus_probe_address_with_context_on(
        state, address, sensor_bus_default_diag_source(address, true), -1);
}

static esp_err_t sensor_bus_classify_transfer_error_with_context_on(sensor_bus_state_t *state,
    uint8_t address,
    esp_err_t transfer_err,
    const char *source,
    int channel)
{
    if (transfer_err == ESP_OK) {
        sensor_bus_record_result(state, address, source, channel, ESP_OK, false, false);
        return ESP_OK;
    }
    /* A refused lock (contention or quiet lease) or an exhausted owner budget never addressed the device: it is
     * not a transfer result, and counting it would show healthy devices as failing (INA3221 "other=3 scl=0"). */
    if (transfer_err == SENSOR_BUS_ERR_MUTEX_BUSY || transfer_err == SENSOR_BUS_ERR_OWNER_HOLD_BUDGET) {
        return transfer_err;
    }
    if (transfer_err != ESP_ERR_INVALID_STATE) {
        const esp_err_t classified_err = transfer_err == ESP_FAIL
            ? ESP_ERR_NOT_FOUND : transfer_err;
        sensor_bus_record_result(
            state, address, source, channel, classified_err, false, false);
        return classified_err;
    }
    const esp_err_t lock_err = sensor_bus_lock(state);
    if (lock_err != ESP_OK) {
        return transfer_err;
    }
    const sensor_bus_classification_t classified = state->bus != NULL
        ? sensor_bus_classify_locked(state, address, transfer_err, channel)
        : (sensor_bus_classification_t){.err = transfer_err};
    sensor_bus_unlock(state);
    sensor_bus_record_result(state, address, source, channel,
        classified.invalid_state_nack ? transfer_err : classified.err,
        classified.hardware_timeout_mapping, classified.invalid_state_nack);
    return classified.err;
}

static esp_err_t sensor_bus_classify_transfer_error_on(sensor_bus_state_t *state, uint8_t address, esp_err_t transfer_err)
{
    return sensor_bus_classify_transfer_error_with_context_on(
        state, address, transfer_err, sensor_bus_default_diag_source(address, false), -1);
}

static void sensor_bus_record_transfer_result_with_context_on(sensor_bus_state_t *state,
    uint8_t address,
    esp_err_t transfer_err,
    const char *source,
    int channel)
{
    sensor_bus_record_result(
        state, address, source, channel, transfer_err, false, false);
}

static esp_err_t sensor_bus_recover_on(sensor_bus_state_t *state, i2c_line_result_t *result)
{
    const esp_err_t lock_err = sensor_bus_lock(state);
    if (lock_err != ESP_OK) {
        return lock_err;
    }
    if (state->stopped) {
        sensor_bus_unlock(state);
        return ESP_ERR_INVALID_STATE;
    }

    const int64_t now_us = sensor_bus_lines_now_us();
    if (!i2c_line_recovery_backoff_allows(
            now_us, state->recovery.last_attempt_us, state->recovery.consecutive_failures)) {
        sensor_bus_unlock(state);
        return ESP_ERR_INVALID_STATE;
    }

    const i2c_line_result_t line_result = state->bus != NULL
        ? sensor_bus_live_clear_locked(state)
        : sensor_bus_bitbang_clear_locked(state);
    sensor_bus_record_recovery(state, line_result, now_us);
    sensor_bus_unlock(state);

    if (result != NULL) {
        *result = line_result;
    }
    return line_result == I2C_LINES_IDLE || line_result == I2C_LINES_RECOVERED
        ? ESP_OK
        : ESP_ERR_TIMEOUT;
}

static esp_err_t sensor_bus_get_recovery_status_on(sensor_bus_state_t *state, sensor_bus_recovery_status_t *status)
{
    if (status == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    portENTER_CRITICAL(&state->owner_stats_lock);
    *status = state->recovery;
    portEXIT_CRITICAL(&state->owner_stats_lock);
    return ESP_OK;
}

static const char *sensor_bus_diag_error_name(int err, void *context)
{
    (void)context;
    return esp_err_to_name((esp_err_t)err);
}

static void sensor_bus_diag_print_line(const char *line, void *context)
{
    const sensor_bus_state_t *state = context;
    (void)state;
    ESP_LOGW(state->tag, "%s", line);
}

static void sensor_bus_log_diag_summary_on(sensor_bus_state_t *state, uint32_t now_ms)
{
    sensor_bus_diag_summary_t summary;
    portENTER_CRITICAL(&state->diag_lock);
    const bool should_emit = sensor_bus_diag_summary_capture(
        &state->diag_stats, now_ms, &summary);
    portEXIT_CRITICAL(&state->diag_lock);
    if (!should_emit) {
        return;
    }

    sensor_bus_recovery_status_t recovery = { 0 };
    (void)sensor_bus_get_recovery_status_on(state, &recovery);
    bool sda_high = false;
    bool scl_high = false;
    sensor_bus_read_lines(state, &sda_high, &scl_high);
    (void)sensor_bus_diag_emit_summary(
        &summary,
        recovery.attempts,
        recovery.recoveries,
        recovery.failures,
        recovery.consecutive_failures,
        sda_high ? 1 : 0,
        scl_high ? 1 : 0,
        sensor_bus_diag_error_name,
        sensor_bus_diag_print_line,
        state);
}

static esp_err_t sensor_bus_deinit_on(sensor_bus_state_t *state)
{
    const esp_err_t lock_err = sensor_bus_lock(state);
    if (lock_err != ESP_OK) {
        return lock_err;
    }

    if (CONFIG_APP_SPLIT_SENSOR_I2C) state->stopped = true;
    esp_err_t err = sensor_bus_cleanup_owned_devices(state);
    if (state->bus != NULL && (!CONFIG_APP_SPLIT_SENSOR_I2C || err == ESP_OK)) {
        const esp_err_t bus_err = i2c_bus_delete(&state->bus);
        if (err == ESP_OK) {
            err = bus_err;
        }
    }
    if (state->bus == NULL) {
        state->controller_reset_required = false;
#if SENSOR_BUS_HAS_TCA_RESET
        if (state == &s_topology) {
            state->tca_reset_attempts = 0U;
            state->last_tca_reset_us = 0;
        }
#endif
    }
    const esp_err_t pending_err = sensor_bus_delete_unwrapped_controller_locked(state);
    if (err == ESP_OK) {
        err = pending_err;
    }

    sensor_bus_unlock(state);
    return err;
}

/* Public I2C0 entry points retain the topology contract. */
esp_err_t sensor_bus_lock_init(void)
{
    return sensor_bus_lock_init_on(&s_topology);
}

esp_err_t sensor_bus_owner_acquire(void)
{
    return sensor_bus_owner_acquire_on(&s_topology);
}

esp_err_t sensor_bus_owner_try_acquire(void)
{
    return sensor_bus_owner_try_acquire_on(&s_topology);
}

esp_err_t sensor_bus_owner_set_deadline_us(int64_t deadline_us)
{
    return sensor_bus_owner_set_deadline_us_on(&s_topology, deadline_us);
}

void sensor_bus_owner_release(void)
{
    sensor_bus_owner_release_on(&s_topology);
}

esp_err_t sensor_bus_quiet_begin(uint32_t max_ms)
{
    return sensor_bus_quiet_begin_on(&s_topology, max_ms);
}

void sensor_bus_quiet_end(void)
{
    sensor_bus_quiet_end_on(&s_topology);
}

bool sensor_bus_quiet_active(void)
{
    return sensor_bus_quiet_active_on(&s_topology);
}

bool sensor_bus_owner_hold_budget_exceeded(void)
{
    return sensor_bus_owner_hold_budget_exceeded_on(&s_topology);
}

esp_err_t sensor_bus_get_owner_stats(sensor_bus_owner_stats_t *stats)
{
    return sensor_bus_get_owner_stats_on(&s_topology, stats);
}

esp_err_t sensor_bus_init(void)
{
    return sensor_bus_init_on(&s_topology);
}

esp_err_t sensor_bus_get_handles(sensor_bus_handles_t *handles)
{
    return sensor_bus_get_handles_on(&s_topology, handles);
}

esp_err_t sensor_bus_get_tca9548a(i2c_bus_device_handle_t *device, uint8_t *address)
{
    return sensor_bus_get_tca9548a_on(&s_topology, device, address);
}

esp_err_t sensor_bus_device_create_with_scl_wait(
    i2c_bus_handle_t bus,
    uint8_t address,
    uint32_t speed_hz,
    uint32_t scl_wait_us,
    i2c_bus_device_handle_t *device)
{
    return sensor_bus_device_create_with_scl_wait_on(&s_topology, bus, address, speed_hz, scl_wait_us, device);
}

esp_err_t sensor_bus_device_create(
    i2c_bus_handle_t bus,
    uint8_t address,
    uint32_t speed_hz,
    i2c_bus_device_handle_t *device)
{
    return sensor_bus_device_create_on(&s_topology, bus, address, speed_hz, device);
}

esp_err_t sensor_bus_device_delete(i2c_bus_device_handle_t *device)
{
    return sensor_bus_device_delete_on(&s_topology, device);
}

esp_err_t sensor_bus_read_bytes(
    i2c_bus_device_handle_t device,
    uint8_t mem_address,
    size_t data_len,
    uint8_t *data)
{
    return sensor_bus_read_bytes_on(&s_topology, device, mem_address, data_len, data);
}

esp_err_t sensor_bus_read_bytes_with_timeout(
    i2c_bus_device_handle_t device,
    uint8_t mem_address,
    size_t data_len,
    uint8_t *data,
    uint32_t timeout_ms)
{
    return sensor_bus_read_bytes_with_timeout_on(&s_topology, device, mem_address, data_len, data, timeout_ms);
}

esp_err_t sensor_bus_read_byte(
    i2c_bus_device_handle_t device,
    uint8_t mem_address,
    uint8_t *data)
{
    return sensor_bus_read_byte_on(&s_topology, device, mem_address, data);
}

esp_err_t sensor_bus_write_bytes(
    i2c_bus_device_handle_t device,
    uint8_t mem_address,
    size_t data_len,
    const uint8_t *data)
{
    return sensor_bus_write_bytes_on(&s_topology, device, mem_address, data_len, data);
}

esp_err_t sensor_bus_write_byte(
    i2c_bus_device_handle_t device,
    uint8_t mem_address,
    uint8_t data)
{
    return sensor_bus_write_byte_on(&s_topology, device, mem_address, data);
}

esp_err_t sensor_bus_probe_address_with_context(
    uint8_t address,
    const char *source,
    int channel)
{
    return sensor_bus_probe_address_with_context_on(&s_topology, address, source, channel);
}

esp_err_t sensor_bus_probe_address(uint8_t address)
{
    return sensor_bus_probe_address_on(&s_topology, address);
}

esp_err_t sensor_bus_classify_transfer_error_with_context(
    uint8_t address,
    esp_err_t transfer_err,
    const char *source,
    int channel)
{
    return sensor_bus_classify_transfer_error_with_context_on(&s_topology, address, transfer_err, source, channel);
}

esp_err_t sensor_bus_classify_transfer_error(uint8_t address, esp_err_t transfer_err)
{
    return sensor_bus_classify_transfer_error_on(&s_topology, address, transfer_err);
}

void sensor_bus_record_transfer_result_with_context(
    uint8_t address,
    esp_err_t transfer_err,
    const char *source,
    int channel)
{
    sensor_bus_record_transfer_result_with_context_on(&s_topology, address, transfer_err, source, channel);
}

esp_err_t sensor_bus_recover(i2c_line_result_t *result)
{
    return sensor_bus_recover_on(&s_topology, result);
}

esp_err_t sensor_bus_get_recovery_status(sensor_bus_recovery_status_t *status)
{
    return sensor_bus_get_recovery_status_on(&s_topology, status);
}

void sensor_bus_log_diag_summary(uint32_t now_ms)
{
    sensor_bus_log_diag_summary_on(&s_topology, now_ms);
}

esp_err_t sensor_bus_deinit(void)
{
    return sensor_bus_deinit_on(&s_topology);
}

#if CONFIG_APP_SPLIT_SENSOR_I2C
esp_err_t local_sensor_bus_lock_init(void)
{
    return sensor_bus_lock_init_on(&s_local);
}

esp_err_t local_sensor_bus_owner_try_acquire(void)
{
    return sensor_bus_owner_try_acquire_on(&s_local);
}

void local_sensor_bus_owner_release(void)
{
    sensor_bus_owner_release_on(&s_local);
}

esp_err_t local_sensor_bus_get_owner_stats(sensor_bus_owner_stats_t *stats)
{
    return sensor_bus_get_owner_stats_on(&s_local, stats);
}

esp_err_t local_sensor_bus_get_handles(sensor_bus_handles_t *handles)
{
    return sensor_bus_get_handles_on(&s_local, handles);
}

esp_err_t local_sensor_bus_device_create(
    i2c_bus_handle_t bus,
    uint8_t address,
    uint32_t speed_hz,
    i2c_bus_device_handle_t *device)
{
    return sensor_bus_device_create_on(&s_local, bus, address, speed_hz, device);
}

esp_err_t local_sensor_bus_device_delete(i2c_bus_device_handle_t *device)
{
    return sensor_bus_device_delete_on(&s_local, device);
}

esp_err_t local_sensor_bus_read_bytes(
    i2c_bus_device_handle_t device,
    uint8_t mem_address,
    size_t data_len,
    uint8_t *data)
{
    return sensor_bus_read_bytes_on(&s_local, device, mem_address, data_len, data);
}

esp_err_t local_sensor_bus_write_bytes(
    i2c_bus_device_handle_t device,
    uint8_t mem_address,
    size_t data_len,
    const uint8_t *data)
{
    return sensor_bus_write_bytes_on(&s_local, device, mem_address, data_len, data);
}

esp_err_t local_sensor_bus_probe_address_with_context(
    uint8_t address,
    const char *source,
    int channel)
{
    return sensor_bus_probe_address_with_context_on(&s_local, address, source, channel);
}

esp_err_t local_sensor_bus_probe_address(uint8_t address)
{
    return sensor_bus_probe_address_on(&s_local, address);
}

esp_err_t local_sensor_bus_classify_transfer_error_with_context(
    uint8_t address,
    esp_err_t transfer_err,
    const char *source,
    int channel)
{
    return sensor_bus_classify_transfer_error_with_context_on(&s_local, address, transfer_err, source, channel);
}

esp_err_t local_sensor_bus_classify_transfer_error(uint8_t address, esp_err_t transfer_err)
{
    return sensor_bus_classify_transfer_error_on(&s_local, address, transfer_err);
}

esp_err_t local_sensor_bus_recover(i2c_line_result_t *result)
{
    return sensor_bus_recover_on(&s_local, result);
}

esp_err_t local_sensor_bus_get_recovery_status(sensor_bus_recovery_status_t *status)
{
    return sensor_bus_get_recovery_status_on(&s_local, status);
}

void local_sensor_bus_log_diag_summary(uint32_t now_ms)
{
    sensor_bus_log_diag_summary_on(&s_local, now_ms);
}

esp_err_t local_sensor_bus_deinit(void)
{
    return sensor_bus_deinit_on(&s_local);
}
#endif

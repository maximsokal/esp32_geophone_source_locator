#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "i2c_bus.h"
#include "i2c_line_recovery.h"
#include "sensor_bus_errors.h"

#ifdef ESP_PLATFORM
#include "sdkconfig.h"
#endif
#ifndef CONFIG_APP_SPLIT_SENSOR_I2C
#define CONFIG_APP_SPLIT_SENSOR_I2C 0
#endif
#ifndef SENSOR_BUS_HAS_TCA_RESET
#define SENSOR_BUS_HAS_TCA_RESET CONFIG_APP_SPLIT_SENSOR_I2C
#endif


/*
 * Shared sensor I2C0 contract.
 *
 * The pins and electrical pull-up policy remain board-owned in board_config.h.
 * This component is the only application owner that creates or deletes I2C0.
 * Consumers borrow returned device handles and must not delete them.
 */
/* Shared bus clock; set by APP_SENSOR_I2C_SPEED_HZ (menuconfig "I2C bus"). Slow experiments lengthen
 * every transfer, so wire-time budgets must always be derived from this value, never from 100 kHz. */
#ifndef CONFIG_APP_SENSOR_I2C_SPEED_HZ
#define CONFIG_APP_SENSOR_I2C_SPEED_HZ 100000
#endif
#define SENSOR_BUS_I2C_SPEED_HZ  ((uint32_t)CONFIG_APP_SENSOR_I2C_SPEED_HZ)
#define SENSOR_BUS_TRANSACTION_TIMEOUT_MS 20U
#define SENSOR_BUS_MUX_CLOSE_RESERVE_MS (2U * SENSOR_BUS_TRANSACTION_TIMEOUT_MS)
#define SENSOR_BUS_MUTEX_WAIT_MS 200U
#define SENSOR_BUS_OWNER_MAX_HOLD_MS 150U

/*
 * Transfers of this many bytes or more are executed in FIFO-sized segments by
 * the IDF master driver (single shot only below FIFO_LEN - 1 = 31 bytes), and
 * the blocking driver needs the calling task to run at each segment boundary.
 * The caller is raised to the priority below for such a transfer only; it stays
 * under the app event loop (6) and the web server and acquisition tasks.
 */
#define SENSOR_BUS_SEGMENTED_TRANSFER_BYTES 31U
#define SENSOR_BUS_SEGMENTED_TRANSFER_PRIORITY 5U

/*
 * A bus-owner session (outermost owner acquire to release) runs at this priority.
 * The nRF topology task is priority 2 on a service core that runs at 97.5 % busy;
 * logs show even 1-byte TCA9548A transfers timing out before their commands were
 * issued because the task was not scheduled for the whole timeout. The session is
 * short and almost all of it is spent waiting for the bus, so the boost costs the
 * UI little. It stays below the app event loop (6).
 */
#define SENSOR_BUS_SESSION_PRIORITY SENSOR_BUS_SEGMENTED_TRANSFER_PRIORITY

#define SENSOR_BUS_TASK_NAME_SIZE 16U


typedef struct
{
    i2c_bus_handle_t bus;
    i2c_bus_device_handle_t ina3221;

} sensor_bus_handles_t;

typedef struct {
    uint32_t busy_count;
    uint32_t recover_attempts;
    uint64_t last_waited_for_mutex_us;
    uint64_t last_hold_us;
    char holder_task[SENSOR_BUS_TASK_NAME_SIZE];
    char last_waiter_task[SENSOR_BUS_TASK_NAME_SIZE];
} sensor_bus_owner_stats_t;


/*
 * Create the state mutex that serializes every other function in this file.
 * Must be called exactly once, synchronously, before any task that might
 * call sensor_bus_init()/get_handles()/get_tca9548a()/deinit() is started
 * (main/app_startup.c calls this from the single-threaded boot path). This
 * avoids a lazy-init race on the mutex itself: nothing below may create the
 * lock on first use, because "first use" can happen concurrently from the
 * INA3221 monitor task and the nRF topology service task.
 */
esp_err_t sensor_bus_lock_init(void);

/* Priority-inheriting, bounded-wait owner lock. The owner may call other
 * sensor_bus APIs recursively while holding it. Use it across a TCA
 * select -> downstream transfer(s) -> close sequence. */
esp_err_t sensor_bus_owner_acquire(void);
/* Background clients use this to skip a session instead of waiting behind an owner. */
esp_err_t sensor_bus_owner_try_acquire(void);
/* Only the current owner may shorten/extend its driver deadline; release clears it. */
esp_err_t sensor_bus_owner_set_deadline_us(int64_t deadline_us);
void sensor_bus_owner_release(void);
bool sensor_bus_owner_hold_budget_exceeded(void);
esp_err_t sensor_bus_get_owner_stats(sensor_bus_owner_stats_t *stats);

/*
 * Quiet lease: while it lasts, no task except the one that began it touches the
 * bus. Other tasks get SENSOR_BUS_ERR_MUTEX_BUSY at once (their existing "skip,
 * not a device fault" path) and never wait. The nRF nodes use the quiet time for
 * Bluetooth Channel Sounding and cannot also serve I2C. begin returns only after
 * every in-flight transfer has finished. The lease ends with sensor_bus_quiet_end()
 * or by itself after max_ms, so a task that dies cannot silence the bus for good.
 */
#define SENSOR_BUS_QUIET_MAX_MS 600000U
esp_err_t sensor_bus_quiet_begin(uint32_t max_ms);
void sensor_bus_quiet_end(void);
bool sensor_bus_quiet_active(void);

/* Create the shared I2C0 bus and the currently contracted INA3221 device. */
esp_err_t sensor_bus_init(void);

/*
 * Return borrowed handles. This lazily initializes the shared bus so existing
 * startup ordering does not need a second application startup hook.
 */
esp_err_t sensor_bus_get_handles(
    sensor_bus_handles_t *handles
);

/*
 * Lazily discover the optional TCA9548A only in 0x70..0x77 and return its
 * borrowed sensor_bus-owned handle. Exactly one responding candidate is
 * required. The caller must not delete the returned handle.
 */
esp_err_t sensor_bus_get_tca9548a(
    i2c_bus_device_handle_t *device,
    uint8_t *address
);

/* Opaque sensor_bus-owned handles preserve the existing consumer type, while
 * transfers use the IDF master API with millisecond timeouts. */
esp_err_t sensor_bus_device_create(
    i2c_bus_handle_t bus,
    uint8_t address,
    uint32_t speed_hz,
    i2c_bus_device_handle_t *device);
/*
 * Same as sensor_bus_device_create(), with the longest time the target may hold
 * SCL low before the controller aborts the transfer. 0 keeps the driver default
 * (about 2 ms). Software targets such as the nRF TWIS stretch the clock until an
 * interrupt has prepared the response, so their devices need a longer allowance;
 * the transfer's own software timeout still bounds a target that never answers.
 */
esp_err_t sensor_bus_device_create_with_scl_wait(
    i2c_bus_handle_t bus,
    uint8_t address,
    uint32_t speed_hz,
    uint32_t scl_wait_us,
    i2c_bus_device_handle_t *device);
esp_err_t sensor_bus_device_delete(i2c_bus_device_handle_t *device);
esp_err_t sensor_bus_read_byte(
    i2c_bus_device_handle_t device,
    uint8_t mem_address,
    uint8_t *data);
esp_err_t sensor_bus_write_byte(
    i2c_bus_device_handle_t device,
    uint8_t mem_address,
    uint8_t data);
esp_err_t sensor_bus_read_bytes(
    i2c_bus_device_handle_t device,
    uint8_t mem_address,
    size_t data_len,
    uint8_t *data);
/* Per-call timeout for slow responders. This path does not emit a timeout
 * diagnostic for each failed poll; callers should classify only after their
 * protocol-level readiness policy allows it. */
esp_err_t sensor_bus_read_bytes_with_timeout(
    i2c_bus_device_handle_t device,
    uint8_t mem_address,
    size_t data_len,
    uint8_t *data,
    uint32_t timeout_ms);
esp_err_t sensor_bus_write_bytes(
    i2c_bus_device_handle_t device,
    uint8_t mem_address,
    size_t data_len,
    const uint8_t *data);

/* Short (20 ms) address-only probe on the shared bus. A NACK is
 * ESP_ERR_NOT_FOUND; a busy/stuck bus is reported as ESP_ERR_TIMEOUT. */
esp_err_t sensor_bus_probe_address(uint8_t address);

/* Context variants add source/channel to timeout diagnostics; -1 means direct.
 * The source pointer must remain stable for rate limiting. */
esp_err_t sensor_bus_probe_address_with_context(
    uint8_t address,
    const char *source,
    int channel
);

/*
 * MAX-248: map a failed transfer to "nobody answered at this address".
 *
 * The i2c_bus v2 backend (ESP-IDF >= 5.3) returns ESP_ERR_INVALID_STATE
 * for a NACK -- the same code as a hardware timeout -- while the legacy
 * driver returned ESP_FAIL. Given the failed transfer's error, this
 * returns ESP_ERR_NOT_FOUND when the address NACKs (legacy ESP_FAIL, or an
 * address-only probe that finds nobody), and otherwise the error that
 * describes the fault: the original error when the address ACKs (target
 * present, transfer failed), or the probe's error (e.g. ESP_ERR_TIMEOUT
 * for a busy/stuck bus). ESP_OK and non-bus errors pass through untouched.
 */
esp_err_t sensor_bus_classify_transfer_error(
    uint8_t address,
    esp_err_t transfer_err
);

esp_err_t sensor_bus_classify_transfer_error_with_context(
    uint8_t address,
    esp_err_t transfer_err,
    const char *source,
    int channel
);

/* Record a raw result without probing; raw INVALID_STATE remains unclassified. */
void sensor_bus_record_transfer_result_with_context(
    uint8_t address,
    esp_err_t transfer_err,
    const char *source,
    int channel
);

/*
 * MAX-243 stuck-bus handling (NXP UM10204 bus clear).
 *
 * Before I2C0 is created, sensor_bus_init() bit-bangs a bus clear on the
 * still-free pins. After a transfer timeout a consumer calls
 * sensor_bus_recover(): SDA held low -> controller bus clear (up to 9 SCL
 * clocks + STOP); SCL held low -> reported as a target fault WITHOUT
 * clocking (only a reset/power cycle of that target clears it). Attempts
 * are rate-limited by i2c_line_recovery_backoff_allows(); a refused
 * attempt returns ESP_ERR_INVALID_STATE without touching the bus.
 *
 * Returns ESP_OK when both lines are high afterwards (IDLE or RECOVERED),
 * ESP_ERR_TIMEOUT when a line stays stuck. `result` may be NULL.
 */
typedef struct
{
    uint32_t attempts;
    uint32_t recoveries;
    uint32_t failures;
    uint32_t consecutive_failures;
    i2c_line_result_t last_result;
    int64_t last_attempt_us;

} sensor_bus_recovery_status_t;

esp_err_t sensor_bus_recover(
    i2c_line_result_t *result
);

esp_err_t sensor_bus_get_recovery_status(
    sensor_bus_recovery_status_t *status
);

/* Emit at most one bounded summary block per 10 s, only after recent failures. */
void sensor_bus_log_diag_summary(uint32_t now_ms);

/*
 * Release the shared bus after every consumer has stopped. Owned device
 * handles are deleted before the I2C0 bus itself.
 */
esp_err_t sensor_bus_deinit(void);

#if SENSOR_BUS_HAS_TCA_RESET
/* The caller owns I2C0 across the pulse and verified mux readback. */
esp_err_t sensor_bus_pulse_tca_reset(void);
void sensor_bus_tca_reset_confirmed(void);
#endif

/* Local INA3221/BMP280 bus. Legacy harnesses share I2C0. */
#if CONFIG_APP_SPLIT_SENSOR_I2C
esp_err_t local_sensor_bus_lock_init(void);
esp_err_t local_sensor_bus_get_handles(sensor_bus_handles_t *handles);
esp_err_t local_sensor_bus_owner_try_acquire(void);
void local_sensor_bus_owner_release(void);
esp_err_t local_sensor_bus_device_create(i2c_bus_handle_t bus, uint8_t address,
                                         uint32_t speed_hz, i2c_bus_device_handle_t *device);
esp_err_t local_sensor_bus_device_delete(i2c_bus_device_handle_t *device);
esp_err_t local_sensor_bus_read_bytes(i2c_bus_device_handle_t device, uint8_t mem_address,
                                     size_t data_len, uint8_t *data);
esp_err_t local_sensor_bus_write_bytes(i2c_bus_device_handle_t device, uint8_t mem_address,
                                      size_t data_len, const uint8_t *data);
esp_err_t local_sensor_bus_probe_address(uint8_t address);
esp_err_t local_sensor_bus_probe_address_with_context(uint8_t address, const char *source, int channel);
esp_err_t local_sensor_bus_classify_transfer_error(uint8_t address, esp_err_t transfer_err);
esp_err_t local_sensor_bus_classify_transfer_error_with_context(uint8_t address, esp_err_t transfer_err,
                                                              const char *source, int channel);
void local_sensor_bus_log_diag_summary(uint32_t now_ms);
esp_err_t local_sensor_bus_recover(i2c_line_result_t *result);
esp_err_t local_sensor_bus_get_owner_stats(sensor_bus_owner_stats_t *stats);
esp_err_t local_sensor_bus_get_recovery_status(sensor_bus_recovery_status_t *status);
esp_err_t local_sensor_bus_deinit(void);
#else
#define local_sensor_bus_get_handles sensor_bus_get_handles
#define local_sensor_bus_owner_try_acquire sensor_bus_owner_try_acquire
#define local_sensor_bus_owner_release sensor_bus_owner_release
#define local_sensor_bus_device_create sensor_bus_device_create
#define local_sensor_bus_device_delete sensor_bus_device_delete
#define local_sensor_bus_read_bytes sensor_bus_read_bytes
#define local_sensor_bus_write_bytes sensor_bus_write_bytes
#define local_sensor_bus_probe_address sensor_bus_probe_address
#define local_sensor_bus_probe_address_with_context sensor_bus_probe_address_with_context
#define local_sensor_bus_classify_transfer_error sensor_bus_classify_transfer_error
#define local_sensor_bus_classify_transfer_error_with_context sensor_bus_classify_transfer_error_with_context
#define local_sensor_bus_log_diag_summary sensor_bus_log_diag_summary
#endif

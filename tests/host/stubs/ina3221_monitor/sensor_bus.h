#pragma once

#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"

/* Same constant the real header derives from Kconfig; the monitor only prints it. */
#define SENSOR_BUS_I2C_SPEED_HZ 100000U

typedef void *i2c_bus_handle_t;
typedef void *i2c_bus_device_handle_t;

void sensor_bus_log_diag_summary(uint32_t now_ms);
bool sensor_bus_quiet_active(void);
esp_err_t sensor_bus_owner_try_acquire(void);
void sensor_bus_owner_release(void);

/* This lifecycle fixture models the legacy shared bus. */
#define local_sensor_bus_log_diag_summary sensor_bus_log_diag_summary
#define local_sensor_bus_owner_try_acquire sensor_bus_owner_try_acquire
#define local_sensor_bus_owner_release sensor_bus_owner_release

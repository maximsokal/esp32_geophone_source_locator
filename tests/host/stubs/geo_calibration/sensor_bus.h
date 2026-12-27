#pragma once
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
typedef void *i2c_bus_device_handle_t;
typedef struct { void *bus; } sensor_bus_handles_t;
#define SENSOR_BUS_I2C_SPEED_HZ 100000
#define NULL_I2C_MEM_ADDR 255
int local_sensor_bus_get_handles(sensor_bus_handles_t *h);
int local_sensor_bus_probe_address(uint8_t address);
int local_sensor_bus_device_create(void *bus, uint8_t address, unsigned hz, void **device);
int local_sensor_bus_device_delete(void **device);
int local_sensor_bus_write_bytes(void *device, uint8_t reg, size_t count, const uint8_t *bytes);

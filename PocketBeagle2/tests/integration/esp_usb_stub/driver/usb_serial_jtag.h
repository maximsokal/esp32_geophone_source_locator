#pragma once
#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
typedef struct {
    size_t rx_buffer_size;
    size_t tx_buffer_size;
} usb_serial_jtag_driver_config_t;
esp_err_t usb_serial_jtag_driver_install(usb_serial_jtag_driver_config_t *config);
esp_err_t usb_serial_jtag_driver_uninstall(void);
bool usb_serial_jtag_is_connected(void);
int usb_serial_jtag_write_bytes(const void *data, size_t size, TickType_t wait);
int usb_serial_jtag_read_bytes(void *data, size_t size, TickType_t wait);

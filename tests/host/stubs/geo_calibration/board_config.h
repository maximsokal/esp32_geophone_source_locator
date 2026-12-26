#pragma once
#include <stdint.h>
#define BOARD_CAL_GEO_GPIO 38
#define BOARD_CAL_AMP_GPIO 46
#define BOARD_CAL_POL_GPIO 3
#define GPIO_MODE_OUTPUT 2
#define ESP_OK 0
typedef int esp_err_t;
typedef struct { uint64_t pin_bit_mask; unsigned mode; } gpio_config_t;
int gpio_set_level(int pin, unsigned value);
int gpio_config(const gpio_config_t *config);

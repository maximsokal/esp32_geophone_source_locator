#pragma once

#include <stdint.h>

typedef uint32_t TickType_t;

#define portTICK_PERIOD_MS 10U
#define pdMS_TO_TICKS(ms) ((TickType_t)((ms) / portTICK_PERIOD_MS))

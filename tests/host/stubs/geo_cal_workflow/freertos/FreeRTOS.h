#pragma once

#include <assert.h>
#include <stdint.h>

typedef int BaseType_t;
typedef uint32_t TickType_t;
typedef int portMUX_TYPE;

#ifndef CONFIG_FREERTOS_HZ
#define CONFIG_FREERTOS_HZ 100U
#endif
#define configTICK_RATE_HZ CONFIG_FREERTOS_HZ

#define pdTRUE 1
#define pdFALSE 0
#define pdPASS 1
#define portMAX_DELAY ((TickType_t)0xffffffffU)
#define pdMS_TO_TICKS(ms) ((TickType_t)(((uint64_t)(ms) * configTICK_RATE_HZ) / 1000U))

#define portMUX_INITIALIZER_UNLOCKED 0
#define portENTER_CRITICAL(p) assert(++*(p) == 1)
#define portEXIT_CRITICAL(p) assert(--*(p) == 0)

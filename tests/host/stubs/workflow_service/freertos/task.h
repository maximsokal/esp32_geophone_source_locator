#pragma once

#include "FreeRTOS.h"

#define INCLUDE_vTaskDelay 1

typedef void *TaskHandle_t;
TickType_t xTaskGetTickCount(void);
void vTaskDelay(TickType_t ticks);
void vTaskDelayUntil(TickType_t *last_wake, TickType_t period);
void vTaskDelete(TaskHandle_t task);
void taskYIELD(void);
unsigned uxTaskGetStackHighWaterMark(TaskHandle_t task);

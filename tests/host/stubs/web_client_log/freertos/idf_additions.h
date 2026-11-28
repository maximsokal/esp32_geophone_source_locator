#pragma once

#include <stdint.h>

#include "freertos/task.h"

BaseType_t xTaskCreatePinnedToCoreWithCaps(
    TaskFunction_t entry, const char *name, uint32_t stack, void *argument,
    UBaseType_t priority, TaskHandle_t *task, BaseType_t core, UBaseType_t caps);

#pragma once
#include "../seismic_recorder_start/esp_heap_caps.h"

void *heap_caps_calloc(size_t count, size_t size, unsigned capabilities);

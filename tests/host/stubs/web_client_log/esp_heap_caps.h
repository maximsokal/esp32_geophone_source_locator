#pragma once

#include <stddef.h>
#include <string.h>

#if defined(_MSC_VER)
#define strtok_r strtok_s
#endif

#define MALLOC_CAP_SPIRAM 1U
#define MALLOC_CAP_8BIT   2U

void *heap_caps_malloc(size_t size, unsigned caps);
void heap_caps_free(void *pointer);

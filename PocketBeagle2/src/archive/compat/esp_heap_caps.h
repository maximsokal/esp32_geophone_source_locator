#pragma once
#include <stdlib.h>
#include <stdint.h>
#include <stdio.h>
#define MALLOC_CAP_SPIRAM 1
#define MALLOC_CAP_8BIT 2
#define heap_caps_malloc(n, caps) malloc(n)
#define heap_caps_calloc(n, size, caps) calloc(n, size)
#define heap_caps_free free

// Linux virtual allocations do not require contiguous physical pages. Reserve 32 MiB
// for acquisition, file service and the OS beyond the shared kernel's own safety margin.
static inline size_t heap_caps_get_largest_free_block(unsigned caps)
{
    (void)caps;
    FILE *info = fopen("/proc/meminfo", "r");
    if (!info) return 0;
    char line[128];
    unsigned long long available = 0;
    while (fgets(line, sizeof(line), info)) {
        if (sscanf(line, "MemAvailable: %llu kB", &available) == 1) break;
    }
    fclose(info);
    return available > 32768 ? (size_t)((available - 32768) * 1024ULL) : 0;
}

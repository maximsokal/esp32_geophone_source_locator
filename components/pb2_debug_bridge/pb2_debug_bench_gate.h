#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    char prefix[24];
    size_t prefix_len;
    bool linux_ready;
} pb2_debug_bench_gate_t;

bool pb2_debug_bench_receive(pb2_debug_bench_gate_t *gate, const uint8_t *data, size_t size);
void pb2_debug_bench_lose_sync(pb2_debug_bench_gate_t *gate);

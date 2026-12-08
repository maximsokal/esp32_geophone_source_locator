#pragma once

#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint8_t *data;
    size_t capacity;
    size_t head;
    size_t size;
    uint64_t evicted;
} pb2_debug_stream_t;

void pb2_debug_stream_push(pb2_debug_stream_t *stream, const uint8_t *data, size_t size);
size_t pb2_debug_stream_copy(const pb2_debug_stream_t *stream, uint8_t *data, size_t size);
void pb2_debug_stream_consume(pb2_debug_stream_t *stream, size_t size);

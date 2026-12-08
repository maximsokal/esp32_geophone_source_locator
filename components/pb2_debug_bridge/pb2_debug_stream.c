#include "pb2_debug_stream.h"

#include <string.h>

static size_t smaller(size_t a, size_t b)
{
    return a < b ? a : b;
}

void pb2_debug_stream_consume(pb2_debug_stream_t *stream, size_t size)
{
    size = smaller(size, stream->size);
    stream->head = (stream->head + size) % stream->capacity;
    stream->size -= size;
}

void pb2_debug_stream_push(pb2_debug_stream_t *stream, const uint8_t *data, size_t size)
{
    if (size > stream->capacity) {
        const size_t skip = size - stream->capacity;
        stream->evicted += skip;
        data += skip;
        size -= skip;
    }

    const size_t free = stream->capacity - stream->size;
    if (size > free) {
        stream->evicted += size - free;
        pb2_debug_stream_consume(stream, size - free);
    }

    const size_t tail = (stream->head + stream->size) % stream->capacity;
    const size_t first = smaller(size, stream->capacity - tail);
    memcpy(stream->data + tail, data, first);
    memcpy(stream->data, data + first, size - first);
    stream->size += size;
}

size_t pb2_debug_stream_copy(const pb2_debug_stream_t *stream, uint8_t *data, size_t size)
{
    size = smaller(size, stream->size);
    const size_t first = smaller(size, stream->capacity - stream->head);
    memcpy(data, stream->data + stream->head, first);
    memcpy(data + first, stream->data, size - first);
    return size;
}

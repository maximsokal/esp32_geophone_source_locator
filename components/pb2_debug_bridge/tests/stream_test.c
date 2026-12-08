#include "pb2_debug_stream.h"

#include <assert.h>
#include <string.h>

int main(void)
{
    uint8_t storage[19];
    pb2_debug_stream_t stream = {.data = storage, .capacity = sizeof(storage)};
    uint8_t expected[sizeof(storage)];
    uint8_t output[sizeof(storage)];
    uint8_t input[256];
    for (size_t i = 0; i < sizeof(input); ++i) {
        input[i] = (uint8_t)i;
    }

    for (size_t i = 0; i < sizeof(input); ++i) {
        pb2_debug_stream_push(&stream, input + i, 1);
        assert(pb2_debug_stream_copy(&stream, output, 1) == 1);
        assert(output[0] == input[i]);
        pb2_debug_stream_consume(&stream, 1);
    }
    assert(stream.evicted == 0);

    pb2_debug_stream_push(&stream, input, sizeof(storage) - 3);
    pb2_debug_stream_consume(&stream, 4);
    pb2_debug_stream_push(&stream, input + 30, 12);
    assert(stream.evicted == 5);
    memcpy(expected, input + 9, 7);
    memcpy(expected + 7, input + 30, 12);
    assert(pb2_debug_stream_copy(&stream, output, sizeof(output)) == sizeof(output));
    assert(memcmp(expected, output, sizeof(output)) == 0);
    pb2_debug_stream_consume(&stream, 7);
    assert(pb2_debug_stream_copy(&stream, output, sizeof(output)) == 12);
    assert(memcmp(input + 30, output, 12) == 0);

    for (unsigned i = 0; i < 4096; ++i) {
        pb2_debug_stream_push(&stream, input, sizeof(input));
    }
    assert(stream.evicted == 5 + 12 + 4096 * sizeof(input) - sizeof(storage));
    assert(pb2_debug_stream_copy(&stream, output, sizeof(output)) == sizeof(output));
    assert(memcmp(input + sizeof(input) - sizeof(output), output, sizeof(output)) == 0);
    pb2_debug_stream_consume(&stream, sizeof(output));
    assert(pb2_debug_stream_copy(&stream, output, sizeof(output)) == 0);

    for (size_t i = 0; i < (1U << 20); i += 16) {
        const uint8_t *chunk = input + (i % sizeof(input));
        pb2_debug_stream_push(&stream, chunk, 16);
        assert(pb2_debug_stream_copy(&stream, output, 5) == 5);
        assert(memcmp(chunk, output, 5) == 0);
        pb2_debug_stream_consume(&stream, 5);
        assert(pb2_debug_stream_copy(&stream, output, sizeof(output)) == 11);
        assert(memcmp(chunk + 5, output, 11) == 0);
        pb2_debug_stream_consume(&stream, 11);
    }
    assert(stream.evicted == 5 + 12 + 4096 * sizeof(input) - sizeof(storage));
}

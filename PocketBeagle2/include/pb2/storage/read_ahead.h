#pragma once

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>

// One zero-initialized cache per pinned, immutable file. The fstat size
// bounds all fills. EOF before that size is an I/O failure, not a torn tail.
typedef struct {
    uint64_t base;
    size_t buffered;
    unsigned char buffer[32U * 1024U];
} pb2_read_ahead_t;

static inline bool pb2_read_exact(pb2_read_ahead_t *cache, int fd, uint64_t file_size,
                                  uint64_t offset, void *buffer, size_t bytes)
{
    if (offset > file_size || bytes > file_size - offset) return false;
    while (bytes) {
        if (offset < cache->base || offset - cache->base >= cache->buffered) {
            const uint64_t remaining = file_size - offset;
            const size_t fetch = remaining < sizeof(cache->buffer) ? (size_t)remaining : sizeof(cache->buffer);
            ssize_t n = pread(fd, cache->buffer, fetch, (off_t)offset);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return false;
            cache->base = offset;
            cache->buffered = (size_t)n;
        }
        const size_t index = (size_t)(offset - cache->base);
        const size_t available = cache->buffered - index;
        const size_t take = bytes < available ? bytes : available;
        memcpy(buffer, cache->buffer + index, take);
        buffer = (char *)buffer + take;
        offset += take;
        bytes -= take;
    }
    return true;
}

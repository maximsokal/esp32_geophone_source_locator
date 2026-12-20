#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    PB2_PREVIEW_OFFLINE, PB2_PREVIEW_WAITING, PB2_PREVIEW_LIVE, PB2_PREVIEW_STALE
} pb2_preview_state_t;

typedef struct {
    uint8_t input;
    float min_uv, max_uv, rms_uv;
} pb2_preview_channel_t;

typedef struct {
    pb2_preview_state_t state;
    uint64_t published_frames;
    uint64_t last_source_index;
    uint32_t source_stride;
    uint32_t generation, age_ms, rate_hz, samples, source_rate_hz;
    uint64_t gaps;
    uint8_t invalid_map;
    pb2_preview_channel_t channels[4];
} pb2_preview_status_t;

/* A generation spans contiguous preview data in one USB session. */
void pb2_preview_get_status(pb2_preview_status_t *out);

#ifdef __cplusplus
}
#endif

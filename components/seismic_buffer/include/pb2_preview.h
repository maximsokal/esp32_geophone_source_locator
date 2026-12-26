#pragma once

#include <stdint.h>
#include <stdbool.h>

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

/* Optional one-second dual-DOUT diagnostics, never a channel assignment. */
typedef enum {
    PB2_CABLE_IDLE, PB2_CABLE_WAIT, PB2_CABLE_UNCLEAR, PB2_CABLE_QUIET, PB2_CABLE_DROP
} pb2_cable_result_t;

typedef struct {
    char id[17];  /* up to 8 bytes, uppercase hex, last seen on this TCA port */
    uint32_t step;
    uint64_t down_at;
    pb2_cable_result_t result;
    uint8_t input;
    uint16_t before, after;
} pb2_cable_event_t;

typedef struct {
    uint32_t generation;
    uint64_t first, last;
    int16_t low[8], latest[8], high[8];
    pb2_cable_event_t cables[4];
} pb2_adc8_t;

/* Input and output pointers are borrowed for one call. Publish copies from pb2_policy
 * (NULL invalidates). Read returns false for stale/foreign data. Indices count ADC
 * frames. All signed levels and unsigned peak-to-peak spans use raw ADC codes. */
void pb2_adc8_publish(const pb2_adc8_t *window);
bool pb2_adc8_read(const pb2_preview_status_t *preview, pb2_adc8_t *out);

/* A generation spans contiguous preview data in one USB session. */
void pb2_preview_get_status(pb2_preview_status_t *out);

/* Normalized to the nominal x1000 amplifier output. ADC8 remains raw.
 * scale is uV/code, offset in uV. Order is V1, V2, V5, V6. */
typedef struct {
    bool valid;
    float scale[4], offset[4];
} pb2_correction_t;

/* Copy in/out of caller-owned storage. NULL on set clears all corrections. */
void pb2_preview_set_correction(const pb2_correction_t *correction);
void pb2_preview_get_correction(pb2_correction_t *out);

#ifdef __cplusplus
}
#endif

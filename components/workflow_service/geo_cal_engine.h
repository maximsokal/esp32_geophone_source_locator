#pragma once

#include "geophone_calibration.h"
#include "pb2_preview.h"

typedef enum {
    GC_REF, GC_ZERO, GC_P1, GC_P2, GC_P3, GC_P4, GC_N1, GC_N2, GC_N3, GC_N4,
    GC_TOP, GC_BOTTOM, GC_REST, GC_STEP, GC_PATH_ZERO, GC_PATH, GC_RELEASE, GC_RETURN, GC_COUNT
} geo_phase_t;

/* DAC millivolts, the two relay banks and GPIO polarity. */
typedef struct {
    uint16_t mv;
    bool amp, geo, pol, power_down;
} geo_drive_t;

/* Caller-owned run. Indices refer to 500 Hz ADC frames. x/y are mV. */
typedef struct {
    geo_cal_result_t result;
    geo_phase_t phase;
    uint32_t generation;
    uint64_t settle_index, previous_end;
    float x[4][8], y[4][8], baseline[4], excitation_mv[4];
} geo_engine_t;

extern const geo_drive_t geo_sequence[GC_COUNT];
/* Reset the supplied engine for one contiguous PB2 preview generation. */
void geo_engine_begin(geo_engine_t *engine, uint32_t generation, uint64_t index);
/* Borrows a raw ADC8 window. True on phase change or failure. Drive the next
 * level before feeding more windows while the result is still running. */
bool geo_engine_window(geo_engine_t *engine, const pb2_adc8_t *window, uint64_t index);

/* Arm before the DAC write. last_index counts 500 Hz ADC frames.
 * Only the serialized workflow task owns the capture. */
void geo_timing_arm(geo_phase_t phase, uint64_t last_index);
/* Nonblocking. Borrows the current run's result for this call and appends
 * at most one simultaneous edge. Reported relative delays are in us. */
void geo_timing_poll(geo_timing_result_t *result);

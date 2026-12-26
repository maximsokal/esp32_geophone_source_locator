#pragma once

#include <stdint.h>

typedef enum {
    GEO_CAL_PENDING, GEO_CAL_RUNNING, GEO_CAL_FAILED, GEO_CAL_UNAVAILABLE, GEO_CAL_CALIBRATED
} geo_cal_state_t;

typedef enum {
    GEO_OK, GEO_AMP, GEO_SHORT, GEO_COIL_OPEN, GEO_CABLE_OPEN, GEO_RESISTANCE, GEO_MOTION, GEO_PATH
} geo_cal_fault_t;

/* Relative AD620/ADC timing on the shared TEST_P input, not propagation time. */
typedef enum {
    GEO_TIMING_UNKNOWN, GEO_TIMING_OK, GEO_TIMING_SKEW
} geo_timing_status_t;

typedef struct {
    geo_timing_status_t status;
    unsigned edges;
    int delay_us[4];  /* relative to G1, positive means later */
    unsigned spread_us;
} geo_timing_result_t;

/* Electrical results only. Gain is V/V, noise is peak-to-peak, voltage
 * fields in mV, resistance of the complete shunted pair in ohms. */
typedef struct {
    geo_cal_fault_t fault;
    float gain, offset_mv, noise_mv, resistance_ohm, peak_mv;
    float nonlinearity_mv, clip_positive_mv, clip_negative_mv, steady_mv, path_mv;
} geo_cal_channel_t;

/* Copied by value. Percent complete and channels ordered G1 through G4. */
typedef struct {
    geo_cal_state_t state;
    unsigned progress;
    geo_cal_channel_t channels[4];
    geo_timing_result_t timing;
} geo_cal_result_t;

/* Copy the latest RAM result into caller-owned storage. */
void geo_cal_snapshot(geo_cal_result_t *result);

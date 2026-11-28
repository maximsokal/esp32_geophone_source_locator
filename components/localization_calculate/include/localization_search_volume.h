#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "localization.h"
#include "scan_occupancy.h"

/*
 * The seismic source search volume beyond the visible surface (Issue #50).
 *
 * The scanned envelope, extended `horizontal_m` on both sides in X and Y and `below_m` downward, in the scan (project) frame; without a usable scan,
 * the box of the sensors extended the same way, in the sensor frame. The added space is an implicit UNKNOWN: nothing is stored for it, nothing in it is
 * presented as measured material, and measured FREE and OCCUPIED keep their meaning inside it. scan_occupancy_classify is unchanged.
 *
 * The solvers search it in two passes: the near pass over today's bounds, unchanged; the far pass over the whole volume, split into spatially separate
 * tiles that share one computation budget, the best of them refined again. A far solution replaces a near one only when it fits the same observations
 * significantly better. Pure: no file I/O, no RTOS, no allocation.
 */

#define LOCALIZATION_SEARCH_VOLUME_VERSION 1U
#define LOCALIZATION_SEARCH_VOLUME_HORIZONTAL_M 20.0
#define LOCALIZATION_SEARCH_VOLUME_BELOW_M 20.0
#define LOCALIZATION_SEARCH_VOLUME_MAX_EXTENT_M 100.0

#define LOCALIZATION_SEARCH_TILES_PER_AXIS 3U
#define LOCALIZATION_SEARCH_TILE_COUNT (LOCALIZATION_SEARCH_TILES_PER_AXIS * LOCALIZATION_SEARCH_TILES_PER_AXIS)
/* How many of the tiles' minima are refined a second time. */
#define LOCALIZATION_SEARCH_REFINED_MINIMA 3U
/* 95 % point of chi-square with one degree of freedom: a difference below it does not tell two solutions apart. */
#define LOCALIZATION_SEARCH_SIGNIFICANT_CHI_SQUARE 3.84

typedef enum
{
    LOCALIZATION_SEARCH_VOLUME_NONE = 0,
    LOCALIZATION_SEARCH_VOLUME_SCAN_ENVELOPE,
    LOCALIZATION_SEARCH_VOLUME_SENSORS,

} localization_search_volume_reference_t;

typedef struct
{
    localization_search_volume_reference_t reference;
    double horizontal_m;
    double below_m;
    /* The box in the reference frame: the scan frame for the envelope, the sensor frame for the sensors. */
    double box_min[3];
    double box_max[3];
    /* Row-major rigid transform sensor frame -> reference frame (identity for the sensors). */
    double sensor_to_frame[16];

} localization_search_volume_t;

typedef struct
{
    localization_point3d_t min_corner;
    localization_point3d_t max_corner;

} localization_search_box_t;

/* One solution of one search region, comparable with the others: lower `objective` is better, for the same observations. */
typedef struct
{
    bool valid;
    localization_point3d_t position;
    double objective;
    size_t observations;

} localization_search_candidate_t;

typedef enum
{
    LOCALIZATION_DETERMINABILITY_NOT_APPLICABLE = 0,
    LOCALIZATION_DETERMINABILITY_DETERMINED,
    /* 2D solve (three REMOTE geophones): the coordinate was never searched. */
    LOCALIZATION_DETERMINABILITY_NOT_COMPUTED_PLANAR,
    /* Searched, but moving the solution along it changes no arrival difference by more than the timing noise. */
    LOCALIZATION_DETERMINABILITY_NOT_DETERMINABLE,

} localization_determinability_t;

bool localization_search_volume_extent_valid(double horizontal_m, double below_m);

/* The envelope of a scan whose registration the caller has already accepted. False without an envelope or with invalid extents. */
bool localization_search_volume_from_envelope(
    const scan_occupancy_t *occupancy,
    double horizontal_m,
    double below_m,
    localization_search_volume_t *out
);

bool localization_search_volume_from_sensors(
    const localization_point3d_t *positions,
    size_t count,
    double horizontal_m,
    double below_m,
    localization_search_volume_t *out
);

bool localization_search_volume_contains(
    const localization_search_volume_t *volume,
    const localization_point3d_t *sensor_point
);

/*
 * A position another solver reports (PocketBeagle2), which searched without these bounds: false when it is outside the volume, allowing
 * `top_tolerance_m` above it. `at_boundary_out` (optional): within that tolerance of a side or of the bottom.
 */
bool localization_search_volume_admits_result(
    const localization_search_volume_t *volume,
    const localization_point3d_t *sensor_point,
    double top_tolerance_m,
    bool *at_boundary_out
);

/* The smallest sensor-frame box holding the volume, its top clipped to `top_z_m` (the search never goes above the highest sensor). False if empty. */
bool localization_search_volume_sensor_bounds(
    const localization_search_volume_t *volume,
    double top_z_m,
    localization_search_box_t *out
);

/*
 * The occupancy class of a sensor-frame point with the volume taken into account: FREE and OCCUPIED as measured; a point the artifact calls OUTSIDE is
 * UNKNOWN when the volume holds it. Without an artifact: UNKNOWN inside the volume, OUTSIDE beyond it.
 */
scan_occupancy_class_t localization_search_volume_classify(
    const scan_occupancy_t *occupancy,
    const localization_search_volume_t *volume,
    const localization_point3d_t *sensor_point
);

/* Splits a box horizontally into LOCALIZATION_SEARCH_TILE_COUNT spatially separate tiles of full depth. Returns the count written. */
size_t localization_search_volume_tiles(
    const localization_search_box_t *box,
    localization_search_box_t tiles[LOCALIZATION_SEARCH_TILE_COUNT]
);

/*
 * Whether `challenger` replaces `holder`: it explains more observations no worse, or the same ones significantly better (objective lower by more than
 * `significance`). Anything valid replaces an invalid holder; nothing replaces a holder with more observations.
 */
bool localization_search_candidate_replaces(
    const localization_search_candidate_t *challenger,
    const localization_search_candidate_t *holder,
    double significance
);

/* True when another valid candidate at least `separation_m` away explains the same observations within `significance` of the winner. */
bool localization_search_ambiguous(
    const localization_search_candidate_t *winner,
    const localization_search_candidate_t *others,
    size_t other_count,
    double significance,
    double separation_m
);

/*
 * Whether depth (vertical) and range (horizontal, from the sensors' centroid) can be told at `point` from arrival differences alone: moving the point
 * by max(1 m, a quarter of the distance) must change some difference by more than twice the timing uncertainty. A method-independent bound: a method may
 * report a wider region, never a narrower one than the physics allows.
 */
localization_determinability_t localization_search_depth_status(
    const localization_point3d_t *sensors,
    size_t sensor_count,
    const localization_point3d_t *point,
    double speed_mps,
    double timing_uncertainty_us,
    bool planar
);

localization_determinability_t localization_search_range_status(
    const localization_point3d_t *sensors,
    size_t sensor_count,
    const localization_point3d_t *point,
    double speed_mps,
    double timing_uncertainty_us
);

/* Within `tolerance_m` of a side or of the bottom of the box (the top is the sensors' own height, not a limit of the search). */
bool localization_search_at_boundary(
    const localization_search_box_t *box,
    const localization_point3d_t *point,
    double tolerance_m
);

/* Chi-square of arrival differences against a straight-ray model, the same formula for every candidate position. Infinity for unusable input. */
double localization_search_arrival_chi_square(
    const localization_observation_t *observations,
    size_t count,
    const localization_point3d_t *point,
    double speed_mps,
    double timing_uncertainty_us
);

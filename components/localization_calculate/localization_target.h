#pragma once

#include <math.h>
#include "localization_search_volume.h"

/* A conditional enclosure in the searched sensor frame, not a confidence
 * interval. Use the same four P arrivals, speed range and timing gate as
 * the picker. Unknown/insufficient evidence always returns false. */
#define TARGET_SENSOR_COUNT 4U
#define TARGET_MAX_DEPTH 27U
#define TARGET_CELL_LIMIT 4096U

/* Closed bounds in sensor-frame metres, XYZ order. */
typedef struct {
    double lo[3], hi[3];
    unsigned depth;
} target_cell_t;

/* Fixed scratch owned by the calculation workspace. */
typedef struct {
    target_cell_t cells[TARGET_MAX_DEPTH + 1U];
} localization_target_stack_t;

/* Bounds on the range from any point in the cell to any point in each
 * sensor box. Discard the cell only if a pair cannot fit at ANY allowed
 * velocity. Different pairs may retain different speeds: conservative. */
static inline bool target_cell_possible(
    const localization_observation_t *obs, const target_cell_t *cell,
    double axis_m, double v_min, double v_max, double tolerance_s)
{
    double near_m[TARGET_SENSOR_COUNT], far_m[TARGET_SENSOR_COUNT];
    for (size_t i = 0; i < TARGET_SENSOR_COUNT; ++i) {
        const localization_point3d_t p = obs[i].sensor_position;
        const double xyz[3] = {p.x_m, p.y_m, p.z_m};
        double near_sq = 0, far_sq = 0;
        for (unsigned k = 0; k < 3; ++k) {
            const double lo = cell->lo[k] - xyz[k] - axis_m;
            const double hi = cell->hi[k] - xyz[k] + axis_m;
            const double min_abs = lo > 0 ? lo : hi < 0 ? -hi : 0;
            near_sq += min_abs * min_abs;
            far_sq += fmax(lo * lo, hi * hi);
        }
        near_m[i] = sqrt(near_sq);
        far_m[i] = sqrt(far_sq);
        for (size_t j = 0; j < i; ++j) {
            const double dt = ((double)obs[i].arrival_time_us - (double)obs[j].arrival_time_us) * 1e-6;
            const double low = dt - tolerance_s, high = dt + tolerance_s;
            if (near_m[i] - far_m[j] > high * (high > 0 ? v_max : v_min) + 1e-8 ||
                far_m[i] - near_m[j] < low * (low < 0 ? v_max : v_min) - 1e-8) return false;
        }
    }
    return true;
}

/* Borrows count P arrivals (microseconds) and caller-owned scratch for one call.
 * Positions and axis bounds in metres, speeds in m/s, pair tolerance in seconds.
 * False includes unresolved cells when the subdivision budget is exhausted. */
static inline bool target_cube_contains(
    const localization_observation_t *obs, size_t count, localization_point3d_t estimate,
    localization_search_box_t bounds, double axis_m, double v_min, double v_max,
    double tolerance_s, localization_target_stack_t *stack)
{
    if (!obs || !stack || count != TARGET_SENSOR_COUNT || !(axis_m > 0) || !isfinite(axis_m) ||
        !(v_min > 0 && v_max >= v_min) || !isfinite(v_max) ||
        !(tolerance_s >= 0) || !isfinite(tolerance_s)) return false;
    const double half_m = 0.62996; /* rounded down from cbrt(2)/2 */
    const double c[3] = {estimate.x_m, estimate.y_m, estimate.z_m};
    const target_cell_t point = {{c[0],c[1],c[2]}, {c[0],c[1],c[2]}, 0};
    const localization_point3d_t a = bounds.min_corner, b = bounds.max_corner;
    stack->cells[0] = (target_cell_t){{a.x_m,a.y_m,a.z_m}, {b.x_m,b.y_m,b.z_m}, 0};
    for (unsigned k = 0; k < 3; ++k) {
        if (!(stack->cells[0].lo[k] <= c[k] - half_m && stack->cells[0].hi[k] >= c[k] + half_m)) return false;
    }
    for (size_t i = 0; i < count; ++i) {
        const localization_point3d_t p = obs[i].sensor_position;
        if (!isfinite(p.x_m) || !isfinite(p.y_m) || !isfinite(p.z_m)) return false;
    }
    /* Require a feasible centre at one common speed before excluding
     * alternatives. Fixed speed reduces the pair tests to intersections
     * of emission-time intervals on the real line. */
    const double speed = (v_min + v_max) * .5;
    if (!target_cell_possible(obs, &point, axis_m, speed, speed, tolerance_s)) return false;

    unsigned pending = 1, visited = 0;
    while (pending) {
        if (++visited > TARGET_CELL_LIMIT) return false;
        target_cell_t cell = stack->cells[--pending];
        bool inside = true;
        unsigned split = 0;
        for (unsigned k = 0; k < 3; ++k) {
            if (cell.lo[k] < c[k] - half_m || cell.hi[k] > c[k] + half_m) inside = false;
            if (cell.hi[k] - cell.lo[k] > cell.hi[split] - cell.lo[split]) split = k;
        }
        if (inside || !target_cell_possible(obs, &cell, axis_m, v_min, v_max, tolerance_s)) continue;
        if (cell.depth >= TARGET_MAX_DEPTH) return false;
        const double mid = .5 * (cell.lo[split] + cell.hi[split]);
        ++cell.depth;
        stack->cells[pending] = cell;
        stack->cells[pending++].hi[split] = mid;
        cell.lo[split] = mid;
        stack->cells[pending++] = cell;
    }
    return true;
}

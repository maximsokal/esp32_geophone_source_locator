#include "localization_search_volume.h"

#include <math.h>
#include <string.h>

static const double IDENTITY[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };

static double axis_of(const localization_point3d_t *point, int axis)
{
    return axis == 0 ? point->x_m : (axis == 1 ? point->y_m : point->z_m);
}

static bool finite_point(const localization_point3d_t *point)
{
    return point != NULL && isfinite(point->x_m) && isfinite(point->y_m) && isfinite(point->z_m);
}

static double distance_between(const localization_point3d_t *a, const localization_point3d_t *b)
{
    const double dx = a->x_m - b->x_m, dy = a->y_m - b->y_m, dz = a->z_m - b->z_m;
    return sqrt(dx * dx + dy * dy + dz * dz);
}

bool localization_search_volume_extent_valid(double horizontal_m, double below_m)
{
    return isfinite(horizontal_m) && isfinite(below_m) &&
        horizontal_m > 0.0 && horizontal_m <= LOCALIZATION_SEARCH_VOLUME_MAX_EXTENT_M &&
        below_m > 0.0 && below_m <= LOCALIZATION_SEARCH_VOLUME_MAX_EXTENT_M;
}

static void extend_box(localization_search_volume_t *out, const double low[3], const double high[3])
{
    for (int axis = 0; axis < 3; ++axis) {
        out->box_min[axis] = low[axis] - (axis == 2 ? out->below_m : out->horizontal_m);
        out->box_max[axis] = high[axis] + (axis == 2 ? 0.0 : out->horizontal_m);
    }
}

bool localization_search_volume_from_envelope(
    const scan_occupancy_t *occupancy,
    double horizontal_m,
    double below_m,
    localization_search_volume_t *out
)
{
    if (out == NULL) {
        return false;
    }
    memset(out, 0, sizeof(*out));
    if (occupancy == NULL || !occupancy->has_envelope || !localization_search_volume_extent_valid(horizontal_m, below_m)) {
        return false;
    }
    for (int i = 0; i < 16; ++i) {
        if (!isfinite(occupancy->registration.sensor_to_scan[i])) {
            return false;
        }
    }
    out->reference = LOCALIZATION_SEARCH_VOLUME_SCAN_ENVELOPE;
    out->horizontal_m = horizontal_m;
    out->below_m = below_m;
    memcpy(out->sensor_to_frame, occupancy->registration.sensor_to_scan, sizeof(out->sensor_to_frame));
    extend_box(out, occupancy->envelope_min, occupancy->envelope_max);
    return true;
}

bool localization_search_volume_from_sensors(
    const localization_point3d_t *positions,
    size_t count,
    double horizontal_m,
    double below_m,
    localization_search_volume_t *out
)
{
    if (out == NULL) {
        return false;
    }
    memset(out, 0, sizeof(*out));
    if (positions == NULL || count == 0U || !localization_search_volume_extent_valid(horizontal_m, below_m)) {
        return false;
    }
    double low[3] = { INFINITY, INFINITY, INFINITY };
    double high[3] = { -INFINITY, -INFINITY, -INFINITY };
    for (size_t i = 0U; i < count; ++i) {
        if (!finite_point(&positions[i])) {
            return false;
        }
        for (int axis = 0; axis < 3; ++axis) {
            low[axis] = fmin(low[axis], axis_of(&positions[i], axis));
            high[axis] = fmax(high[axis], axis_of(&positions[i], axis));
        }
    }
    out->reference = LOCALIZATION_SEARCH_VOLUME_SENSORS;
    out->horizontal_m = horizontal_m;
    out->below_m = below_m;
    memcpy(out->sensor_to_frame, IDENTITY, sizeof(out->sensor_to_frame));
    extend_box(out, low, high);
    return true;
}

static void to_frame(const double m[16], const double in[3], double out[3])
{
    for (int row = 0; row < 3; ++row) {
        out[row] = m[row * 4] * in[0] + m[row * 4 + 1] * in[1] + m[row * 4 + 2] * in[2] + m[row * 4 + 3];
    }
}

/* the inverse of a rigid transform: the transposed rotation applied to the shifted point */
static void from_frame(const double m[16], const double in[3], double out[3])
{
    const double shifted[3] = { in[0] - m[3], in[1] - m[7], in[2] - m[11] };
    for (int row = 0; row < 3; ++row) {
        out[row] = m[row] * shifted[0] + m[4 + row] * shifted[1] + m[8 + row] * shifted[2];
    }
}

bool localization_search_volume_contains(
    const localization_search_volume_t *volume,
    const localization_point3d_t *sensor_point
)
{
    if (volume == NULL || volume->reference == LOCALIZATION_SEARCH_VOLUME_NONE || !finite_point(sensor_point)) {
        return false;
    }
    const double sensor[3] = { sensor_point->x_m, sensor_point->y_m, sensor_point->z_m };
    double frame[3];
    to_frame(volume->sensor_to_frame, sensor, frame);
    for (int axis = 0; axis < 3; ++axis) {
        if (frame[axis] < volume->box_min[axis] - 1.0e-9 || frame[axis] > volume->box_max[axis] + 1.0e-9) {
            return false;
        }
    }
    return true;
}

bool localization_search_volume_admits_result(
    const localization_search_volume_t *volume,
    const localization_point3d_t *sensor_point,
    double top_tolerance_m,
    bool *at_boundary_out
)
{
    if (at_boundary_out != NULL) {
        *at_boundary_out = false;
    }
    if (volume == NULL || volume->reference == LOCALIZATION_SEARCH_VOLUME_NONE || !finite_point(sensor_point) || !(top_tolerance_m >= 0.0)) {
        return false;
    }
    const double sensor[3] = { sensor_point->x_m, sensor_point->y_m, sensor_point->z_m };
    double frame[3];
    to_frame(volume->sensor_to_frame, sensor, frame);
    bool at_boundary = false;
    for (int axis = 0; axis < 3; ++axis) {
        const double above = axis == 2 ? top_tolerance_m : 0.0;     /* the top is the surface the sensors lie on, not a limit of the search */
        if (frame[axis] < volume->box_min[axis] - 1.0e-9 || frame[axis] > volume->box_max[axis] + above + 1.0e-9) {
            return false;
        }
        at_boundary = at_boundary || frame[axis] <= volume->box_min[axis] + top_tolerance_m ||
            (axis != 2 && frame[axis] >= volume->box_max[axis] - top_tolerance_m);
    }
    if (at_boundary_out != NULL) {
        *at_boundary_out = at_boundary;
    }
    return true;
}

bool localization_search_volume_sensor_bounds(
    const localization_search_volume_t *volume,
    double top_z_m,
    localization_search_box_t *out
)
{
    if (volume == NULL || out == NULL || volume->reference == LOCALIZATION_SEARCH_VOLUME_NONE || !isfinite(top_z_m)) {
        return false;
    }
    double low[3] = { INFINITY, INFINITY, INFINITY };
    double high[3] = { -INFINITY, -INFINITY, -INFINITY };
    for (int corner = 0; corner < 8; ++corner) {
        const double in[3] = {
            (corner & 1) ? volume->box_max[0] : volume->box_min[0],
            (corner & 2) ? volume->box_max[1] : volume->box_min[1],
            (corner & 4) ? volume->box_max[2] : volume->box_min[2],
        };
        double sensor[3];
        from_frame(volume->sensor_to_frame, in, sensor);
        for (int axis = 0; axis < 3; ++axis) {
            low[axis] = fmin(low[axis], sensor[axis]);
            high[axis] = fmax(high[axis], sensor[axis]);
        }
    }
    high[2] = fmin(high[2], top_z_m);
    if (!(low[2] < high[2])) {
        return false;
    }
    out->min_corner = (localization_point3d_t) { low[0], low[1], low[2] };
    out->max_corner = (localization_point3d_t) { high[0], high[1], high[2] };
    return true;
}

scan_occupancy_class_t localization_search_volume_classify(
    const scan_occupancy_t *occupancy,
    const localization_search_volume_t *volume,
    const localization_point3d_t *sensor_point
)
{
    if (!finite_point(sensor_point)) {
        return SCAN_OCCUPANCY_UNKNOWN;
    }
    if (occupancy == NULL) {
        return localization_search_volume_contains(volume, sensor_point) ? SCAN_OCCUPANCY_UNKNOWN : SCAN_OCCUPANCY_OUTSIDE;
    }
    const double sensor[3] = { sensor_point->x_m, sensor_point->y_m, sensor_point->z_m };
    double scan[3];
    scan_occupancy_sensor_to_scan(occupancy, sensor, scan);
    const scan_occupancy_class_t measured = scan_occupancy_classify(occupancy, scan);
    if (measured == SCAN_OCCUPANCY_OUTSIDE && localization_search_volume_contains(volume, sensor_point)) {
        return SCAN_OCCUPANCY_UNKNOWN;
    }
    return measured;
}

size_t localization_search_volume_tiles(
    const localization_search_box_t *box,
    localization_search_box_t tiles[LOCALIZATION_SEARCH_TILE_COUNT]
)
{
    if (box == NULL || tiles == NULL || !finite_point(&box->min_corner) || !finite_point(&box->max_corner)) {
        return 0U;
    }
    const double width = (box->max_corner.x_m - box->min_corner.x_m) / (double)LOCALIZATION_SEARCH_TILES_PER_AXIS;
    const double depth = (box->max_corner.y_m - box->min_corner.y_m) / (double)LOCALIZATION_SEARCH_TILES_PER_AXIS;
    if (!(width >= 0.0) || !(depth >= 0.0)) {
        return 0U;
    }
    size_t written = 0U;
    for (unsigned ix = 0U; ix < LOCALIZATION_SEARCH_TILES_PER_AXIS; ++ix) {
        for (unsigned iy = 0U; iy < LOCALIZATION_SEARCH_TILES_PER_AXIS; ++iy) {
            localization_search_box_t *tile = &tiles[written++];
            tile->min_corner = (localization_point3d_t) {
                box->min_corner.x_m + width * (double)ix, box->min_corner.y_m + depth * (double)iy, box->min_corner.z_m,
            };
            tile->max_corner = (localization_point3d_t) {
                ix + 1U == LOCALIZATION_SEARCH_TILES_PER_AXIS ? box->max_corner.x_m : box->min_corner.x_m + width * (double)(ix + 1U),
                iy + 1U == LOCALIZATION_SEARCH_TILES_PER_AXIS ? box->max_corner.y_m : box->min_corner.y_m + depth * (double)(iy + 1U),
                box->max_corner.z_m,
            };
        }
    }
    return written;
}

bool localization_search_candidate_replaces(
    const localization_search_candidate_t *challenger,
    const localization_search_candidate_t *holder,
    double significance
)
{
    if (challenger == NULL || !challenger->valid || !isfinite(challenger->objective)) {
        return false;
    }
    if (holder == NULL || !holder->valid || !isfinite(holder->objective)) {
        return true;
    }
    if (challenger->observations != holder->observations) {
        return challenger->observations > holder->observations && challenger->objective <= holder->objective + significance;
    }
    return challenger->objective + significance < holder->objective;
}

bool localization_search_ambiguous(
    const localization_search_candidate_t *winner,
    const localization_search_candidate_t *others,
    size_t other_count,
    double significance,
    double separation_m
)
{
    if (winner == NULL || !winner->valid || others == NULL) {
        return false;
    }
    for (size_t i = 0U; i < other_count; ++i) {
        if (others[i].valid && others[i].observations >= winner->observations &&
            others[i].objective <= winner->objective + significance &&
            distance_between(&others[i].position, &winner->position) >= separation_m) {
            return true;
        }
    }
    return false;
}

/* The largest change of any arrival difference (against the first sensor), in seconds, between the source at `a` and at `b`. */
static double difference_change_s(
    const localization_point3d_t *sensors,
    size_t count,
    const localization_point3d_t *a,
    const localization_point3d_t *b,
    double speed_mps
)
{
    double largest = 0.0;
    const double reference_a = distance_between(a, &sensors[0]);
    const double reference_b = distance_between(b, &sensors[0]);
    for (size_t i = 1U; i < count; ++i) {
        const double change = fabs((distance_between(b, &sensors[i]) - reference_b) - (distance_between(a, &sensors[i]) - reference_a)) / speed_mps;
        largest = fmax(largest, change);
    }
    return largest;
}

static bool observable_inputs(
    const localization_point3d_t *sensors,
    size_t count,
    const localization_point3d_t *point,
    double speed_mps,
    double timing_uncertainty_us
)
{
    if (sensors == NULL || count < 2U || !finite_point(point) || !(speed_mps > 0.0) || !isfinite(speed_mps) ||
        !(timing_uncertainty_us > 0.0) || !isfinite(timing_uncertainty_us)) {
        return false;
    }
    for (size_t i = 0U; i < count; ++i) {
        if (!finite_point(&sensors[i])) {
            return false;
        }
    }
    return true;
}

localization_determinability_t localization_search_depth_status(
    const localization_point3d_t *sensors,
    size_t sensor_count,
    const localization_point3d_t *point,
    double speed_mps,
    double timing_uncertainty_us,
    bool planar
)
{
    if (planar) {
        return LOCALIZATION_DETERMINABILITY_NOT_COMPUTED_PLANAR;
    }
    if (!observable_inputs(sensors, sensor_count, point, speed_mps, timing_uncertainty_us)) {
        return LOCALIZATION_DETERMINABILITY_NOT_APPLICABLE;
    }
    double top = sensors[0].z_m;
    for (size_t i = 1U; i < sensor_count; ++i) {
        top = fmax(top, sensors[i].z_m);
    }
    const double delta = fmax(1.0, 0.25 * fabs(top - point->z_m));
    const localization_point3d_t deeper = { point->x_m, point->y_m, point->z_m - delta };
    return difference_change_s(sensors, sensor_count, point, &deeper, speed_mps) > 2.0 * timing_uncertainty_us * 1.0e-6
        ? LOCALIZATION_DETERMINABILITY_DETERMINED
        : LOCALIZATION_DETERMINABILITY_NOT_DETERMINABLE;
}

localization_determinability_t localization_search_range_status(
    const localization_point3d_t *sensors,
    size_t sensor_count,
    const localization_point3d_t *point,
    double speed_mps,
    double timing_uncertainty_us
)
{
    if (!observable_inputs(sensors, sensor_count, point, speed_mps, timing_uncertainty_us)) {
        return LOCALIZATION_DETERMINABILITY_NOT_APPLICABLE;
    }
    double cx = 0.0, cy = 0.0;
    for (size_t i = 0U; i < sensor_count; ++i) {
        cx += sensors[i].x_m / (double)sensor_count;
        cy += sensors[i].y_m / (double)sensor_count;
    }
    const double dx = point->x_m - cx, dy = point->y_m - cy;
    const double range = hypot(dx, dy);
    if (range < 1.0e-6) {
        return LOCALIZATION_DETERMINABILITY_DETERMINED;                  /* under the array: there is no range to tell */
    }
    const double delta = fmax(1.0, 0.25 * range);
    const localization_point3d_t farther = { point->x_m + dx / range * delta, point->y_m + dy / range * delta, point->z_m };
    return difference_change_s(sensors, sensor_count, point, &farther, speed_mps) > 2.0 * timing_uncertainty_us * 1.0e-6
        ? LOCALIZATION_DETERMINABILITY_DETERMINED
        : LOCALIZATION_DETERMINABILITY_NOT_DETERMINABLE;
}

bool localization_search_at_boundary(
    const localization_search_box_t *box,
    const localization_point3d_t *point,
    double tolerance_m
)
{
    if (box == NULL || !finite_point(point) || !(tolerance_m >= 0.0)) {
        return false;
    }
    return point->x_m <= box->min_corner.x_m + tolerance_m || point->x_m >= box->max_corner.x_m - tolerance_m ||
        point->y_m <= box->min_corner.y_m + tolerance_m || point->y_m >= box->max_corner.y_m - tolerance_m ||
        point->z_m <= box->min_corner.z_m + tolerance_m;
}

double localization_search_arrival_chi_square(
    const localization_observation_t *observations,
    size_t count,
    const localization_point3d_t *point,
    double speed_mps,
    double timing_uncertainty_us
)
{
    if (observations == NULL || count < 2U || !finite_point(point) || !(speed_mps > 0.0) || !(timing_uncertainty_us > 0.0)) {
        return INFINITY;
    }
    /* the unknown origin time is the mean residual: the answer does not depend on which sensor is listed first */
    double mean = 0.0;
    for (size_t i = 0U; i < count; ++i) {
        mean += ((double)observations[i].arrival_time_us - distance_between(point, &observations[i].sensor_position) / speed_mps * 1.0e6) / (double)count;
    }
    double chi_square = 0.0;
    for (size_t i = 0U; i < count; ++i) {
        const double residual = ((double)observations[i].arrival_time_us - distance_between(point, &observations[i].sensor_position) / speed_mps * 1.0e6) - mean;
        chi_square += (residual / timing_uncertainty_us) * (residual / timing_uncertainty_us);
    }
    return chi_square;
}

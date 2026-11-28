#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "localization_search_volume.h"

/*
 * The search volume beyond the visible surface (Issue #50), against the WebUI-encoded void scene tests/vectors/scan_occupancy_void_scene_v2.bin:
 * 3 m x 3 m in the sensor frame, open air above z = 0, a surface skin, a trench down to -0.9 m; the scan frame is rotated 90 degrees about Z and shifted.
 */

#define RUBBLE_SPEED_MPS 400.0

static uint8_t *read_vector(size_t *length)
{
    static const char *const candidates[] = {
        "tests/vectors/scan_occupancy_void_scene_v2.bin",
        "../../../tests/vectors/scan_occupancy_void_scene_v2.bin",
    };
    for (size_t i = 0U; i < sizeof(candidates) / sizeof(candidates[0]); ++i) {
        FILE *file = fopen(candidates[i], "rb");
        if (file == NULL) {
            continue;
        }
        fseek(file, 0, SEEK_END);
        const long size = ftell(file);
        fseek(file, 0, SEEK_SET);
        uint8_t *data = malloc((size_t)size);
        assert(data != NULL);
        assert(fread(data, 1U, (size_t)size, file) == (size_t)size);
        fclose(file);
        *length = (size_t)size;
        return data;
    }
    assert(!"vector tests/vectors/scan_occupancy_void_scene_v2.bin not found");
    return NULL;
}

static void load_scene(scan_occupancy_t *occupancy)
{
    size_t length = 0U;
    uint8_t *data = read_vector(&length);
    assert(scan_occupancy_parse(data, length, occupancy) == ESP_OK);
    free(data);
}

static scan_occupancy_class_t artifact_class(const scan_occupancy_t *occupancy, const localization_point3d_t *point)
{
    const double sensor[3] = { point->x_m, point->y_m, point->z_m };
    double scan[3];
    scan_occupancy_sensor_to_scan(occupancy, sensor, scan);
    return scan_occupancy_classify(occupancy, scan);
}

static void test_extents(void)
{
    assert(localization_search_volume_extent_valid(LOCALIZATION_SEARCH_VOLUME_HORIZONTAL_M, LOCALIZATION_SEARCH_VOLUME_BELOW_M));
    assert(localization_search_volume_extent_valid(LOCALIZATION_SEARCH_VOLUME_MAX_EXTENT_M, 1.0));
    assert(!localization_search_volume_extent_valid(0.0, 20.0));
    assert(!localization_search_volume_extent_valid(20.0, -1.0));
    assert(!localization_search_volume_extent_valid(LOCALIZATION_SEARCH_VOLUME_MAX_EXTENT_M + 1.0, 20.0));
    assert(!localization_search_volume_extent_valid(20.0, LOCALIZATION_SEARCH_VOLUME_MAX_EXTENT_M + 1.0));
    assert(!localization_search_volume_extent_valid(NAN, 20.0));
}

static void test_the_scan_envelope_is_extended_and_the_artifact_is_not_changed(void)
{
    scan_occupancy_t occupancy;
    load_scene(&occupancy);
    const size_t free_before = occupancy.free_count, occupied_before = occupancy.occupied_count;
    scan_occupancy_t header_before = occupancy;
    localization_search_volume_t volume;
    assert(localization_search_volume_from_envelope(&occupancy, 20.0, 20.0, &volume));
    assert(volume.reference == LOCALIZATION_SEARCH_VOLUME_SCAN_ENVELOPE);
    for (int axis = 0; axis < 3; ++axis) {
        assert(fabs(volume.box_min[axis] - (occupancy.envelope_min[axis] - 20.0)) < 1.0e-9);
        assert(fabs(volume.box_max[axis] - (occupancy.envelope_max[axis] + (axis == 2 ? 0.0 : 20.0))) < 1.0e-9);
    }

    /* sensor-frame points: the scene is rotated in the scan frame, so these only land right through the registration */
    const localization_point3d_t deep_19 = { 1.5, 1.5, -19.0 }, deep_25 = { 1.5, 1.5, -25.0 };
    const localization_point3d_t east_19 = { 22.0, 1.5, -2.0 }, east_22 = { 25.5, 1.5, -2.0 };
    const localization_point3d_t west_19 = { -19.0, 1.5, -2.0 }, south_19 = { 1.5, -19.0, -2.0 }, north_19 = { 1.5, 22.0, -2.0 };
    const localization_point3d_t sky = { 1.5, 1.5, 1.0 }, far_sky = { 15.0, 1.5, 1.0 };
    assert(localization_search_volume_contains(&volume, &deep_19));
    assert(!localization_search_volume_contains(&volume, &deep_25));
    assert(localization_search_volume_contains(&volume, &east_19));
    assert(!localization_search_volume_contains(&volume, &east_22));
    assert(localization_search_volume_contains(&volume, &west_19));
    assert(localization_search_volume_contains(&volume, &south_19));
    assert(localization_search_volume_contains(&volume, &north_19));
    assert(!localization_search_volume_contains(&volume, &sky));                  /* nothing is added upward */

    /* what the artifact calls OUTSIDE becomes UNKNOWN inside the volume and stays OUTSIDE beyond it */
    assert(artifact_class(&occupancy, &deep_19) == SCAN_OCCUPANCY_OUTSIDE);
    assert(localization_search_volume_classify(&occupancy, &volume, &deep_19) == SCAN_OCCUPANCY_UNKNOWN);
    assert(localization_search_volume_classify(&occupancy, &volume, &east_19) == SCAN_OCCUPANCY_UNKNOWN);
    assert(localization_search_volume_classify(&occupancy, &volume, &deep_25) == SCAN_OCCUPANCY_OUTSIDE);
    assert(localization_search_volume_classify(&occupancy, &volume, &sky) == SCAN_OCCUPANCY_OUTSIDE);
    assert(localization_search_volume_classify(&occupancy, &volume, &far_sky) == SCAN_OCCUPANCY_OUTSIDE);
    assert(localization_search_volume_classify(&occupancy, NULL, &deep_19) == SCAN_OCCUPANCY_OUTSIDE);

    /* measured space keeps its meaning */
    const localization_point3d_t trench = { 1.55, 1.55, -0.55 }, surface = { 0.55, 0.55, -0.05 };
    const localization_point3d_t air = { 0.55, 0.55, 0.15 }, interior = { 0.55, 0.55, -0.55 };
    assert(localization_search_volume_classify(&occupancy, &volume, &trench) == SCAN_OCCUPANCY_FREE);
    assert(localization_search_volume_classify(&occupancy, &volume, &air) == SCAN_OCCUPANCY_FREE);
    assert(localization_search_volume_classify(&occupancy, &volume, &surface) == SCAN_OCCUPANCY_OCCUPIED);
    assert(localization_search_volume_classify(&occupancy, &volume, &interior) == SCAN_OCCUPANCY_UNKNOWN);

    /* nothing was materialised: the artifact is exactly what it was */
    assert(occupancy.free_count == free_before && occupancy.occupied_count == occupied_before);
    assert(memcmp(&occupancy, &header_before, sizeof(occupancy)) == 0);

    /* the sensor-frame bounds hold the whole volume, never above the highest sensor */
    localization_search_box_t box;
    assert(localization_search_volume_sensor_bounds(&volume, -0.03, &box));
    assert(box.min_corner.x_m < -19.5 && box.min_corner.x_m > -21.5 && box.max_corner.x_m > 22.5 && box.max_corner.x_m < 24.5);
    assert(box.min_corner.y_m < -19.5 && box.min_corner.y_m > -21.5 && box.max_corner.y_m > 22.5 && box.max_corner.y_m < 24.5);
    assert(box.min_corner.z_m < -19.9 && box.min_corner.z_m > -23.0);
    assert(box.max_corner.z_m == -0.03);
    assert(!localization_search_volume_sensor_bounds(&volume, box.min_corner.z_m - 1.0, &box));

    scan_occupancy_t broken = occupancy;
    broken.has_envelope = false;
    assert(!localization_search_volume_from_envelope(&broken, 20.0, 20.0, &volume));
    assert(volume.reference == LOCALIZATION_SEARCH_VOLUME_NONE);
    broken = occupancy;
    broken.registration.sensor_to_scan[3] = INFINITY;
    assert(!localization_search_volume_from_envelope(&broken, 20.0, 20.0, &volume));
    assert(!localization_search_volume_from_envelope(&occupancy, 0.0, 20.0, &volume));
    assert(!localization_search_volume_contains(&volume, &trench));               /* an empty volume holds nothing */
    scan_occupancy_free(&occupancy);
}

static void test_a_tilted_registration_is_inverted_exactly(void)
{
    /* 30 degrees about Y plus a shift: every corner of the reference box must come back inside the sensor bounds, and a point just past it must not */
    scan_occupancy_t occupancy;
    memset(&occupancy, 0, sizeof(occupancy));
    occupancy.has_envelope = true;
    occupancy.envelope_min[0] = 0.0; occupancy.envelope_min[1] = 0.0; occupancy.envelope_min[2] = -1.0;
    occupancy.envelope_max[0] = 2.0; occupancy.envelope_max[1] = 3.0; occupancy.envelope_max[2] = 0.0;
    const double c = cos(0.5235987755982988), s = sin(0.5235987755982988);
    const double m[16] = { c, 0, s, 7.0, 0, 1, 0, -4.0, -s, 0, c, 1.5, 0, 0, 0, 1 };
    memcpy(occupancy.registration.sensor_to_scan, m, sizeof(m));
    localization_search_volume_t volume;
    assert(localization_search_volume_from_envelope(&occupancy, 5.0, 10.0, &volume));
    localization_search_box_t box;
    assert(localization_search_volume_sensor_bounds(&volume, 1000.0, &box));
    const double inside[3] = { 6.9, 7.9, -10.9 }, outside[3] = { 7.1, 7.9, -10.9 };    /* box_max x = 7, box_min z = -11 */
    for (int which = 0; which < 2; ++which) {
        const double *target = which == 0 ? inside : outside;
        const double shifted[3] = { target[0] - m[3], target[1] - m[7], target[2] - m[11] };
        const localization_point3d_t sensor = {
            m[0] * shifted[0] + m[4] * shifted[1] + m[8] * shifted[2],
            m[1] * shifted[0] + m[5] * shifted[1] + m[9] * shifted[2],
            m[2] * shifted[0] + m[6] * shifted[1] + m[10] * shifted[2],
        };
        double back[3];
        const double in[3] = { sensor.x_m, sensor.y_m, sensor.z_m };
        scan_occupancy_sensor_to_scan(&occupancy, in, back);
        assert(fabs(back[0] - target[0]) < 1.0e-9 && fabs(back[2] - target[2]) < 1.0e-9);
        assert(localization_search_volume_contains(&volume, &sensor) == (which == 0));
        if (which == 0) {
            assert(sensor.x_m >= box.min_corner.x_m - 1.0e-9 && sensor.x_m <= box.max_corner.x_m + 1.0e-9);
            assert(sensor.z_m >= box.min_corner.z_m - 1.0e-9 && sensor.z_m <= box.max_corner.z_m + 1.0e-9);
        }
    }
}

static void test_without_a_scan_the_sensor_box_is_extended(void)
{
    const localization_point3d_t sensors[4] = { { -1, -2, 0.0 }, { 3, -2, 0.2 }, { -1, 4, 0.1 }, { 3, 4, -0.3 } };
    localization_search_volume_t volume;
    assert(localization_search_volume_from_sensors(sensors, 4U, 20.0, 20.0, &volume));
    assert(volume.reference == LOCALIZATION_SEARCH_VOLUME_SENSORS);
    localization_search_box_t box;
    assert(localization_search_volume_sensor_bounds(&volume, 0.2, &box));
    assert(box.min_corner.x_m == -21.0 && box.max_corner.x_m == 23.0);
    assert(box.min_corner.y_m == -22.0 && box.max_corner.y_m == 24.0);
    assert(box.min_corner.z_m == -20.3 && box.max_corner.z_m == 0.2);
    const localization_point3d_t inside = { 22.9, 23.9, -20.2 }, beyond = { 23.1, 0.0, -1.0 };
    assert(localization_search_volume_classify(NULL, &volume, &inside) == SCAN_OCCUPANCY_UNKNOWN);
    assert(localization_search_volume_classify(NULL, &volume, &beyond) == SCAN_OCCUPANCY_OUTSIDE);
    assert(!localization_search_volume_from_sensors(sensors, 0U, 20.0, 20.0, &volume));
}

static void test_a_foreign_solver_result_is_checked_against_the_volume(void)
{
    const localization_point3d_t sensors[3] = { { 0, 0, 0.0 }, { 3, 0, -0.2 }, { 0, 3, 0.1 } };
    localization_search_volume_t volume;
    assert(localization_search_volume_from_sensors(sensors, 3U, 20.0, 20.0, &volume));
    bool edge = true;
    const localization_point3d_t inside = { 10.0, -5.0, -8.0 }, just_above = { 1.0, 1.0, 0.5 }, air = { 1.0, 1.0, 0.7 };
    const localization_point3d_t east = { 23.2, 1.0, -1.0 }, deep = { 1.0, 1.0, -20.3 }, near_side = { 22.8, 1.0, -1.0 }, near_bottom = { 1.0, 1.0, -19.9 };
    assert(localization_search_volume_admits_result(&volume, &inside, 0.5, &edge) && !edge);
    assert(localization_search_volume_admits_result(&volume, &just_above, 0.5, &edge) && !edge);   /* the surface is no boundary */
    assert(!localization_search_volume_admits_result(&volume, &air, 0.5, &edge) && !edge);
    assert(!localization_search_volume_admits_result(&volume, &east, 0.5, NULL));
    assert(!localization_search_volume_admits_result(&volume, &deep, 0.5, NULL));
    assert(localization_search_volume_admits_result(&volume, &near_side, 0.5, &edge) && edge);
    assert(localization_search_volume_admits_result(&volume, &near_bottom, 0.5, &edge) && edge);
    const localization_point3d_t broken = { NAN, 0.0, 0.0 };
    assert(!localization_search_volume_admits_result(&volume, &broken, 0.5, NULL));
    localization_search_volume_t none;
    memset(&none, 0, sizeof(none));
    assert(!localization_search_volume_admits_result(&none, &inside, 0.5, NULL));
}

static void test_tiles_cover_the_box_without_overlap(void)
{
    const localization_search_box_t box = { { -21.0, -22.0, -20.3 }, { 23.0, 24.0, 0.2 } };
    localization_search_box_t tiles[LOCALIZATION_SEARCH_TILE_COUNT];
    assert(localization_search_volume_tiles(&box, tiles) == LOCALIZATION_SEARCH_TILE_COUNT);
    double area = 0.0;
    for (size_t i = 0U; i < LOCALIZATION_SEARCH_TILE_COUNT; ++i) {
        assert(tiles[i].min_corner.z_m == box.min_corner.z_m && tiles[i].max_corner.z_m == box.max_corner.z_m);
        assert(tiles[i].min_corner.x_m >= box.min_corner.x_m && tiles[i].max_corner.x_m <= box.max_corner.x_m);
        assert(tiles[i].min_corner.y_m >= box.min_corner.y_m && tiles[i].max_corner.y_m <= box.max_corner.y_m);
        area += (tiles[i].max_corner.x_m - tiles[i].min_corner.x_m) * (tiles[i].max_corner.y_m - tiles[i].min_corner.y_m);
        for (size_t j = i + 1U; j < LOCALIZATION_SEARCH_TILE_COUNT; ++j) {
            const double overlap_x = fmin(tiles[i].max_corner.x_m, tiles[j].max_corner.x_m) - fmax(tiles[i].min_corner.x_m, tiles[j].min_corner.x_m);
            const double overlap_y = fmin(tiles[i].max_corner.y_m, tiles[j].max_corner.y_m) - fmax(tiles[i].min_corner.y_m, tiles[j].min_corner.y_m);
            assert(overlap_x < 1.0e-9 || overlap_y < 1.0e-9);
        }
    }
    assert(fabs(area - 44.0 * 46.0) < 1.0e-6);
    assert(localization_search_volume_tiles(NULL, tiles) == 0U);
}

static void test_a_far_solution_needs_a_significantly_better_fit(void)
{
    const localization_search_candidate_t near = { true, { 0, 0, -1 }, 10.0, 5U };
    localization_search_candidate_t far = { true, { 8, 0, -9 }, 7.0, 5U };
    assert(!localization_search_candidate_replaces(&far, &near, 3.84));          /* better, but within the noise */
    far.objective = 6.0;
    assert(localization_search_candidate_replaces(&far, &near, 3.84));
    far.observations = 4U;
    far.objective = 0.0;
    assert(!localization_search_candidate_replaces(&far, &near, 3.84));          /* a better fit of fewer observations is not comparable */
    far.observations = 6U;
    far.objective = 13.0;
    assert(localization_search_candidate_replaces(&far, &near, 3.84));           /* explains one more, no worse */
    far.objective = 14.0;
    assert(!localization_search_candidate_replaces(&far, &near, 3.84));
    const localization_search_candidate_t none = { false, { 0, 0, 0 }, 0.0, 9U };
    assert(localization_search_candidate_replaces(&near, &none, 3.84));
    assert(!localization_search_candidate_replaces(&none, &near, 3.84));
    localization_search_candidate_t unusable = far;
    unusable.objective = NAN;
    assert(!localization_search_candidate_replaces(&unusable, &near, 3.84));

    localization_search_candidate_t others[2] = { { true, { 0.4, 0, -1 }, 10.5, 5U }, { true, { 8, 0, -9 }, 15.0, 5U } };
    assert(!localization_search_ambiguous(&near, others, 2U, 3.84, 1.0));       /* the close one is the same solution; the far one fits worse */
    others[1].objective = 13.0;
    assert(localization_search_ambiguous(&near, others, 2U, 3.84, 1.0));
    others[1].observations = 4U;
    assert(!localization_search_ambiguous(&near, others, 2U, 3.84, 1.0));
    others[1].observations = 5U;
    others[1].valid = false;
    assert(!localization_search_ambiguous(&near, others, 2U, 3.84, 1.0));
}

static void ring(localization_point3d_t sensors[5], double radius_m)
{
    sensors[0] = (localization_point3d_t) { 0, 0, 0 };
    sensors[1] = (localization_point3d_t) { radius_m, 0, 0 };
    sensors[2] = (localization_point3d_t) { 0, radius_m, 0 };
    sensors[3] = (localization_point3d_t) { -radius_m, 0, 0 };
    sensors[4] = (localization_point3d_t) { 0, -radius_m, 0 };
}

static void test_depth_and_range_are_reported_only_when_the_array_can_tell_them(void)
{
    localization_point3d_t sensors[5];
    ring(sensors, 1.5);
    const double sigma_us = 250.0;
    const localization_point3d_t shallow = { 0, 0, -1.0 }, deep = { 0, 0, -19.0 };
    assert(localization_search_depth_status(sensors, 5U, &shallow, RUBBLE_SPEED_MPS, sigma_us, false) == LOCALIZATION_DETERMINABILITY_DETERMINED);
    assert(localization_search_depth_status(sensors, 5U, &deep, RUBBLE_SPEED_MPS, sigma_us, false) == LOCALIZATION_DETERMINABILITY_NOT_DETERMINABLE);
    assert(localization_search_depth_status(sensors, 5U, &shallow, RUBBLE_SPEED_MPS, sigma_us, true) == LOCALIZATION_DETERMINABILITY_NOT_COMPUTED_PLANAR);
    /* a coarser timing hides even the shallow depth */
    assert(localization_search_depth_status(sensors, 5U, &shallow, RUBBLE_SPEED_MPS, 2000.0, false) == LOCALIZATION_DETERMINABILITY_NOT_DETERMINABLE);
    assert(localization_search_depth_status(sensors, 1U, &shallow, RUBBLE_SPEED_MPS, sigma_us, false) == LOCALIZATION_DETERMINABILITY_NOT_APPLICABLE);
    assert(localization_search_depth_status(sensors, 5U, &shallow, 0.0, sigma_us, false) == LOCALIZATION_DETERMINABILITY_NOT_APPLICABLE);

    const localization_point3d_t close = { 2.0, 0.5, -1.0 }, distant = { 21.0, 5.0, -2.0 };
    assert(localization_search_range_status(sensors, 5U, &close, RUBBLE_SPEED_MPS, sigma_us) == LOCALIZATION_DETERMINABILITY_DETERMINED);
    assert(localization_search_range_status(sensors, 5U, &distant, RUBBLE_SPEED_MPS, sigma_us) == LOCALIZATION_DETERMINABILITY_NOT_DETERMINABLE);
}

static void test_boundary_flag_ignores_the_top(void)
{
    const localization_search_box_t box = { { -2, -2, -2 }, { 2, 2, 0 } };
    const localization_point3d_t middle = { 0, 0, -1 }, top = { 0, 0, 0 }, bottom = { 0, 0, -1.95 }, side = { 1.95, 0, -1 }, near_y = { 0, -1.95, -1 };
    assert(!localization_search_at_boundary(&box, &middle, 0.1));
    assert(!localization_search_at_boundary(&box, &top, 0.1));
    assert(localization_search_at_boundary(&box, &bottom, 0.1));
    assert(localization_search_at_boundary(&box, &side, 0.1));
    assert(localization_search_at_boundary(&box, &near_y, 0.1));
}

static void test_chi_square_is_one_objective_for_every_position(void)
{
    localization_point3d_t sensors[5];
    ring(sensors, 3.0);
    const localization_point3d_t source = { 1.0, -2.0, -4.0 }, other = { 6.0, 3.0, -9.0 };
    localization_observation_t forward[5], reversed[5];
    for (size_t i = 0U; i < 5U; ++i) {
        const double dx = source.x_m - sensors[i].x_m, dy = source.y_m - sensors[i].y_m, dz = source.z_m - sensors[i].z_m;
        forward[i].sensor_position = sensors[i];
        forward[i].arrival_time_us = (int64_t)llround(5000000.0 + sqrt(dx * dx + dy * dy + dz * dz) / RUBBLE_SPEED_MPS * 1.0e6);
        reversed[4U - i] = forward[i];
    }
    const double at_source = localization_search_arrival_chi_square(forward, 5U, &source, RUBBLE_SPEED_MPS, 250.0);
    const double elsewhere = localization_search_arrival_chi_square(forward, 5U, &other, RUBBLE_SPEED_MPS, 250.0);
    assert(at_source < 1.0e-3);
    assert(elsewhere > 100.0);
    assert(fabs(localization_search_arrival_chi_square(reversed, 5U, &other, RUBBLE_SPEED_MPS, 250.0) - elsewhere) < 1.0e-6 * elsewhere);
    assert(isinf(localization_search_arrival_chi_square(forward, 1U, &source, RUBBLE_SPEED_MPS, 250.0)));
    assert(isinf(localization_search_arrival_chi_square(forward, 5U, &source, RUBBLE_SPEED_MPS, 0.0)));
}

int main(void)
{
    test_extents();
    test_the_scan_envelope_is_extended_and_the_artifact_is_not_changed();
    test_a_tilted_registration_is_inverted_exactly();
    test_without_a_scan_the_sensor_box_is_extended();
    test_a_foreign_solver_result_is_checked_against_the_volume();
    test_tiles_cover_the_box_without_overlap();
    test_a_far_solution_needs_a_significantly_better_fit();
    test_depth_and_range_are_reported_only_when_the_array_can_tell_them();
    test_boundary_flag_ignores_the_top();
    test_chi_square_is_one_objective_for_every_position();
    puts("localization_search_volume: OK");
    return 0;
}

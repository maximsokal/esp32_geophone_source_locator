#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "localization_robust.h"
#include "localization_search_passes.h"
#include "localization_search_refine.h"

/*
 * The two search passes (Issue #50) over a rubble array: MAIN at the origin, four nodes about 3 m around it, not quite level. The near box is what
 * localization_calculate_search_bounds gives such an array (half its diagonal beyond it horizontally and downward, never above the highest sensor).
 */

#define SENSORS 5U
#define SPEED_MPS 400.0

static const localization_point3d_t s_sensors[SENSORS] = {
    { 0.0, 0.0, 0.0 }, { 3.0, 0.0, -0.2 }, { 0.0, 3.0, 0.1 }, { -3.0, 0.0, -0.4 }, { 0.0, -3.0, 0.0 },
};
static const localization_point3d_t NEAR_MIN = { -7.2, -7.2, -4.7 };
static const localization_point3d_t NEAR_MAX = { 7.2, 7.2, 0.1 };

static double distance(localization_point3d_t a, localization_point3d_t b)
{
    return sqrt((a.x_m - b.x_m) * (a.x_m - b.x_m) + (a.y_m - b.y_m) * (a.y_m - b.y_m) + (a.z_m - b.z_m) * (a.z_m - b.z_m));
}

/* `rate_hz` 0: arrivals to the microsecond; otherwise to the nearest sample. */
static void make_picks(localization_point3d_t source, double rate_hz, localization_traveltime_pick_t picks[SENSORS])
{
    for (size_t i = 0U; i < SENSORS; ++i) {
        double t = 1.0 + distance(source, s_sensors[i]) / SPEED_MPS;
        if (rate_hz > 0.0) {
            t = floor(t * rate_hz + 0.5) / rate_hz;
        }
        picks[i].observation.sensor_position = s_sensors[i];
        picks[i].observation.arrival_time_us = (int64_t)llround(t * 1.0e6);
        picks[i].weight = 1.0;
    }
}

static localization_search_box_t volume_box(void)
{
    localization_search_volume_t volume;
    assert(localization_search_volume_from_sensors(s_sensors, SENSORS, 20.0, 20.0, &volume));
    localization_search_box_t box;
    assert(localization_search_volume_sensor_bounds(&volume, 0.1, &box));
    return box;
}

typedef struct
{
    localization_traveltime_result_t near;
    localization_traveltime_result_t result;
    localization_search_candidates_t candidates;
    localization_search_outcome_t outcome;

} traveltime_run_t;

static localization_traveltime_config_t traveltime_config(double sigma_us)
{
    const localization_traveltime_config_t config = {
        .propagation_speed_mps = SPEED_MPS,
        .timing_uncertainty_us = sigma_us,
        .refine_divisor = 4U,
    };
    return config;
}

static void run_traveltime(const localization_traveltime_pick_t picks[SENSORS], double sigma_us, localization_candidate_filter_t filter,
                           traveltime_run_t *run)
{
    memset(run, 0, sizeof(*run));
    localization_traveltime_config_t config = traveltime_config(sigma_us);
    config.candidate_filter = filter;
    const localization_traveltime_search_bounds_t near = { NEAR_MIN, NEAR_MAX, 0.1 };
    assert(localization_traveltime_search(picks, SENSORS, &near, &config, &run->near) == ESP_OK);
    run->result = run->near;
    const localization_search_box_t box = volume_box();
    assert(localization_search_traveltime_far(picks, SENSORS, &near, &box, &config, &run->result, &run->candidates, NULL, &run->outcome) == ESP_OK);
    assert(run->outcome.far_pass_run);
    assert(run->result.surface == NULL);
    /* the far pass never goes above the highest sensor; a near answer may by the one step its refinement already takes */
    assert(run->result.best_position.z_m <= 0.1 + (run->outcome.from_far_pass ? 0.0 : run->near.coarse_step_m_used) + 1.0e-9);
}

static const localization_candidate_filter_t NO_FILTER = { 0 };

static void test_a_near_source_keeps_the_near_answer(void)
{
    const localization_point3d_t source = { 1.2, -0.8, -1.5 };
    for (int quantised = 0; quantised < 2; ++quantised) {
        localization_traveltime_pick_t picks[SENSORS];
        make_picks(source, quantised ? 500.0 : 0.0, picks);
        traveltime_run_t run;
        run_traveltime(picks, quantised ? 600.0 : 20.0, NO_FILTER, &run);
        assert(!run.outcome.from_far_pass);
        assert(memcmp(&run.result.best_position, &run.near.best_position, sizeof(run.near.best_position)) == 0);
        assert(run.result.coarse_step_m_used == run.near.coarse_step_m_used);
        if (!quantised) {
            assert(distance(run.result.best_position, source) < 0.05);
            assert(!run.outcome.ambiguous && !run.outcome.at_boundary);
        }
    }
}

static void test_a_source_beyond_the_near_box_is_found(void)
{
    const localization_point3d_t source = { 12.0, 2.0, -3.0 };
    localization_traveltime_pick_t picks[SENSORS];
    make_picks(source, 0.0, picks);
    traveltime_run_t run;
    run_traveltime(picks, 20.0, NO_FILTER, &run);
    assert(run.near.best_position.x_m <= NEAR_MAX.x_m + run.near.coarse_step_m_used + 1.0e-9);   /* the near box cannot hold it */
    assert(run.outcome.from_far_pass);
    printf("  east 12 m: near error %.2f m, with the volume %.3f m (ambiguous %d)\n",
           distance(run.near.best_position, source), distance(run.result.best_position, source), run.outcome.ambiguous);
    assert(distance(run.result.best_position, source) < 0.6);
    /* several spatially separate minima were kept, not only the winner */
    assert(run.candidates.count >= 4U);
    size_t separate = 0U;
    for (size_t i = 1U; i < run.candidates.count; ++i) {
        separate += distance(run.candidates.items[i].position, run.result.best_position) > 3.0 ? 1U : 0U;
    }
    assert(separate >= 2U);
}

/* The agreed criterion for depth: an accurate position, or an honest "these data cannot tell". */
static void test_depths_to_19_m_are_found_or_declared_undeterminable(void)
{
    static const double depths[] = { 1.0, 5.0, 10.0, 15.0, 19.0 };
    for (size_t d = 0U; d < sizeof(depths) / sizeof(depths[0]); ++d) {
        const localization_point3d_t source = { 1.0, 0.5, -depths[d] };
        for (int quantised = 0; quantised < 2; ++quantised) {
            const double sigma_us = quantised ? 600.0 : 5.0;
            localization_traveltime_pick_t picks[SENSORS];
            make_picks(source, quantised ? 500.0 : 0.0, picks);
            traveltime_run_t run;
            run_traveltime(picks, sigma_us, NO_FILTER, &run);
            const double error = distance(run.result.best_position, source);
            const localization_determinability_t depth = localization_search_depth_status(
                s_sensors, SENSORS, &run.result.best_position, SPEED_MPS, sigma_us, false
            );
            printf("  depth %4.1f m %s: error %6.2f m, from_far=%d ambiguous=%d boundary=%d depth_status=%d\n",
                   depths[d], quantised ? "500 Hz " : "exact  ", error, run.outcome.from_far_pass, run.outcome.ambiguous,
                   run.outcome.at_boundary, (int)depth);
            if (!quantised && depths[d] <= 10.0) {
                assert(error < 1.0);
                assert(depth == LOCALIZATION_DETERMINABILITY_DETERMINED);
            }
            if (error > fmax(1.0, 0.25 * depths[d])) {
                assert(run.outcome.ambiguous || run.outcome.at_boundary || depth == LOCALIZATION_DETERMINABILITY_NOT_DETERMINABLE);
            }
        }
    }
}

static void test_beyond_the_volume_the_answer_stays_inside_and_says_so(void)
{
    const localization_point3d_t source = { 30.0, 0.0, -2.0 };
    localization_traveltime_pick_t picks[SENSORS];
    make_picks(source, 0.0, picks);
    traveltime_run_t run;
    run_traveltime(picks, 20.0, NO_FILTER, &run);
    const localization_search_box_t box = volume_box();
    assert(run.result.best_position.x_m <= box.max_corner.x_m + 1.0e-9);
    assert(run.result.best_position.z_m >= box.min_corner.z_m - 1.0e-9);
    printf("  east 30 m (beyond the volume): position (%.2f, %.2f, %.2f) boundary=%d ambiguous=%d range_status=%d\n",
           run.result.best_position.x_m, run.result.best_position.y_m, run.result.best_position.z_m, run.outcome.at_boundary,
           run.outcome.ambiguous,
           (int)localization_search_range_status(s_sensors, SENSORS, &run.result.best_position, SPEED_MPS, 20.0));
    assert(run.outcome.at_boundary || run.outcome.ambiguous ||
           localization_search_range_status(s_sensors, SENSORS, &run.result.best_position, SPEED_MPS, 20.0) ==
               LOCALIZATION_DETERMINABILITY_NOT_DETERMINABLE);
}

/* Stands for measured FREE space: a ball the source must not be placed in. */
static bool outside_ball(const localization_point3d_t *candidate, void *context)
{
    return distance(*candidate, *(const localization_point3d_t *)context) > 2.0;
}

static void test_the_caller_filter_also_rules_the_far_pass(void)
{
    localization_point3d_t source = { 12.0, 2.0, -3.0 };
    localization_traveltime_pick_t picks[SENSORS];
    make_picks(source, 0.0, picks);
    traveltime_run_t run;
    const localization_candidate_filter_t filter = { .allowed = outside_ball, .context = &source };
    run_traveltime(picks, 20.0, filter, &run);
    assert(distance(run.result.best_position, source) > 2.0);
    for (size_t i = 0U; i < run.candidates.count; ++i) {
        assert(!run.candidates.items[i].valid || distance(run.candidates.items[i].position, source) > 2.0);
    }
}

static void test_a_planar_search_stays_flat(void)
{
    const localization_point3d_t source = { 11.0, -6.0, -0.08 };
    localization_traveltime_pick_t picks[SENSORS];
    make_picks(source, 0.0, picks);
    const localization_traveltime_search_bounds_t near = { { -7.2, -7.2, -0.08 }, { 7.2, 7.2, -0.08 }, 0.1 };
    const localization_traveltime_config_t config = traveltime_config(20.0);
    localization_traveltime_result_t result;
    memset(&result, 0, sizeof(result));
    assert(localization_traveltime_search(picks, SENSORS, &near, &config, &result) == ESP_OK);
    localization_search_box_t box = volume_box();
    box.min_corner.z_m = box.max_corner.z_m = -0.08;
    localization_search_candidates_t candidates;
    localization_search_outcome_t outcome;
    assert(localization_search_traveltime_far(picks, SENSORS, &near, &box, &config, &result, &candidates, NULL, &outcome) == ESP_OK);
    assert(outcome.from_far_pass);
    assert(result.best_position.z_m == -0.08);
    assert(distance(result.best_position, source) < 0.6);
    assert(!outcome.at_boundary);
}

/* --- semblance ------------------------------------------------------------- */

#define WAVE_RATE_HZ 20000.0
#define WAVE_SAMPLES 4000U

static void test_semblance_finds_a_far_source_and_keeps_a_near_one(void)
{
    static float samples[SENSORS][WAVE_SAMPLES];
    const localization_point3d_t sources[2] = { { 1.2, -0.8, -1.5 }, { 12.0, 2.0, -3.0 } };
    for (size_t s = 0U; s < 2U; ++s) {
        localization_semblance_channel_t channels[SENSORS];
        localization_traveltime_pick_t picks[SENSORS];
        localization_observation_t arrivals[SENSORS];
        make_picks(sources[s], 0.0, picks);
        for (size_t i = 0U; i < SENSORS; ++i) {
            arrivals[i] = picks[i].observation;
        }
        double earliest = INFINITY;
        for (size_t i = 0U; i < SENSORS; ++i) {
            const double arrival = 0.05 + distance(sources[s], s_sensors[i]) / SPEED_MPS;
            earliest = fmin(earliest, arrival);
            for (size_t n = 0U; n < WAVE_SAMPLES; ++n) {
                const double x = 3.141592653589793 * 120.0 * ((double)n / WAVE_RATE_HZ - arrival - 0.008);
                samples[i][n] = (float)((1.0 - 2.0 * x * x) * exp(-x * x));
            }
            channels[i] = (localization_semblance_channel_t) { samples[i], WAVE_SAMPLES, (uint32_t)WAVE_RATE_HZ, s_sensors[i] };
        }
        const localization_semblance_config_t config = {
            .propagation_speed_mps = SPEED_MPS,
            .reference_sample_index = (size_t)llround(earliest * WAVE_RATE_HZ),
            .window_half_span_samples = 300U,
            .refine_divisor = 4U,
        };
        const localization_semblance_search_bounds_t near = { NEAR_MIN, NEAR_MAX, 0.2 };
        localization_semblance_result_t near_result;
        assert(localization_semblance_search(channels, SENSORS, &near, &config, &near_result) == ESP_OK);
        localization_semblance_result_t result = near_result;
        localization_search_candidates_t candidates;
        localization_search_outcome_t outcome;
        const localization_search_box_t box = volume_box();
        assert(localization_search_semblance_far(channels, SENSORS, arrivals, SENSORS, 60.0, &near, &box, &config, &result, &candidates,
                                                 NULL, &outcome) == ESP_OK);
        /* picks that point somewhere else veto the far peak: the near answer stays and is marked ambiguous */
        if (s == 1U) {
            localization_traveltime_pick_t wrong_picks[SENSORS];
            make_picks(sources[0], 0.0, wrong_picks);
            localization_observation_t wrong[SENSORS];
            for (size_t i = 0U; i < SENSORS; ++i) {
                wrong[i] = wrong_picks[i].observation;
            }
            localization_semblance_result_t vetoed = near_result;
            localization_search_candidates_t vetoed_candidates;
            localization_search_outcome_t vetoed_outcome;
            assert(localization_search_semblance_far(channels, SENSORS, wrong, SENSORS, 60.0, &near, &box, &config, &vetoed,
                                                     &vetoed_candidates, NULL, &vetoed_outcome) == ESP_OK);
            assert(!vetoed_outcome.from_far_pass && vetoed_outcome.ambiguous);
            assert(memcmp(&vetoed.best_position, &near_result.best_position, sizeof(vetoed.best_position)) == 0);
        }
        printf("  semblance source %zu: near %.4f (error %.2f m), final %.4f (error %.2f m), from_far=%d ambiguous=%d\n",
               s, near_result.best_semblance, distance(near_result.best_position, sources[s]), result.best_semblance,
               distance(result.best_position, sources[s]), outcome.from_far_pass, outcome.ambiguous);
        assert(outcome.far_pass_run);
        assert(result.candidates_searched > near_result.candidates_searched);
        assert(result.best_semblance >= near_result.best_semblance);
        if (s == 0U) {
            assert(!outcome.from_far_pass);
            assert(memcmp(&result.best_position, &near_result.best_position, sizeof(result.best_position)) == 0);
        } else {
            assert(result.best_semblance > near_result.best_semblance);
            assert(outcome.from_far_pass);
            assert(distance(result.best_position, sources[s]) < distance(near_result.best_position, sources[s]));
            assert(distance(result.best_position, sources[s]) < 2.0 || outcome.ambiguous);
        }
    }
}

/* --- Bayesian posterior ----------------------------------------------------- */

static void run_bayes(localization_point3d_t source, double sigma_us, localization_bayes_result_t *near_result,
                      localization_bayes_result_t *result, localization_search_outcome_t *outcome)
{
    localization_traveltime_pick_t picks[SENSORS];
    make_picks(source, 0.0, picks);
    traveltime_run_t traveltime;
    run_traveltime(picks, sigma_us, NO_FILTER, &traveltime);
    localization_bayes_pick_t bayes_picks[SENSORS];
    for (size_t i = 0U; i < SENSORS; ++i) {
        bayes_picks[i] = (localization_bayes_pick_t) { s_sensors[i], picks[i].observation.arrival_time_us, 1.0 };
    }
    const localization_bayes_config_t config = {
        .velocity_mps = SPEED_MPS, .timing_uncertainty_us = sigma_us, .likelihood = LOCALIZATION_BAYES_STUDENT_T,
        .velocity_nodes = 1U, .max_cells = 8000U, .refine_divisor = 4U, .inflate_on_misfit = true,
    };
    const localization_extended_bounds_t near = { NEAR_MIN, NEAR_MAX, 0.1 };
    assert(localization_bayes_locate(bayes_picks, SENSORS, &near, &config, near_result) == ESP_OK);
    *result = *near_result;
    localization_bayes_result_t scratch;
    const localization_search_box_t box = volume_box();
    assert(localization_search_bayes_far(bayes_picks, SENSORS, &near, &box, &config, result, &scratch, NULL, outcome) == ESP_OK);
    assert(outcome->far_pass_run);
}

static void test_bayes_keeps_near_resolution_and_reaches_the_far_source(void)
{
    localization_bayes_result_t near_result, result;
    localization_search_outcome_t outcome;
    const localization_point3d_t close = { 1.2, -0.8, -1.5 };
    run_bayes(close, 60.0, &near_result, &result, &outcome);
    assert(!outcome.from_far_pass);
    assert(memcmp(&result.map_position, &near_result.map_position, sizeof(result.map_position)) == 0);
    assert(distance(result.map_position, close) < 0.05);

    const localization_point3d_t east = { 12.0, 2.0, -3.0 };
    run_bayes(east, 60.0, &near_result, &result, &outcome);
    printf("  bayes east 12 m: near error %.2f m, final %.2f m, from_far=%d ambiguous=%d probability=%.3f chi %.1f -> %.1f\n",
           distance(near_result.map_position, east), distance(result.map_position, east), outcome.from_far_pass, outcome.ambiguous,
           outcome.probability, near_result.chi_square, result.chi_square);
    assert(outcome.from_far_pass);
    assert(result.chi_square < near_result.chi_square);
    assert(distance(result.map_position, east) < 1.5);
}

/*
 * Four sensors, no redundancy, a source inside the array: almost all of the probability lies far away, in a range the data cannot bound, up to the
 * volume's edge. The mass says so (the result is ambiguous and its region grows to the edge); the position does not move to the edge.
 */
static void test_mass_reaching_the_volume_edge_marks_the_answer_without_moving_it(void)
{
    static const localization_point3d_t tetra[4] = { { 0, 0, 0 }, { 2, 0, 0 }, { 0, 2, 0 }, { 0, 0, 2 } };
    const localization_point3d_t source = { 0.25, 0.40, 0.30 };
    localization_bayes_pick_t picks[4];
    for (size_t i = 0U; i < 4U; ++i) {
        picks[i] = (localization_bayes_pick_t) { tetra[i], (int64_t)llround(floor((0.01 + distance(source, tetra[i]) / 340.0) * 50000.0 + 0.5) / 50000.0 * 1.0e6), 1.0 };
    }
    const localization_bayes_config_t config = {
        .velocity_mps = 340.0, .velocity_sigma_mps = 20.0, .timing_uncertainty_us = 60.0, .likelihood = LOCALIZATION_BAYES_STUDENT_T,
        .velocity_nodes = 5U, .max_cells = 8000U, .refine_divisor = 4U, .inflate_on_misfit = true,
    };
    const localization_extended_bounds_t near = { { -1.414, -1.414, -1.414 }, { 3.414, 3.414, 2.0 }, 0.1 };
    localization_search_volume_t volume;
    assert(localization_search_volume_from_sensors(tetra, 4U, 20.0, 20.0, &volume));
    localization_search_box_t box;
    assert(localization_search_volume_sensor_bounds(&volume, 2.0, &box));
    localization_bayes_result_t near_result, result, scratch;
    assert(localization_bayes_locate(picks, 4U, &near, &config, &near_result) == ESP_OK);
    result = near_result;
    localization_search_outcome_t outcome;
    assert(localization_search_bayes_far(picks, 4U, &near, &box, &config, &result, &scratch, NULL, &outcome) == ESP_OK);
    printf("  bayes tetra near source: error %.3f m, near region probability %.4f, ambiguous=%d, std_x %.2f -> %.2f\n",
           distance(result.map_position, source), outcome.probability, outcome.ambiguous, near_result.std_m.x_m, result.std_m.x_m);
    assert(outcome.far_pass_run && !outcome.from_far_pass && outcome.ambiguous);
    assert(outcome.probability < 0.1);
    assert(memcmp(&result.map_position, &near_result.map_position, sizeof(result.map_position)) == 0);
    assert(result.credible_min.x_m <= box.min_corner.x_m + 1.0);
}

static void test_bayes_ambiguity_widens_the_region(void)
{
    /* timing so coarse that the near and the far posteriors explain it equally: the region must hold both */
    const localization_point3d_t east = { 12.0, 2.0, -3.0 };
    localization_bayes_result_t near_result, result;
    localization_search_outcome_t outcome;
    run_bayes(east, 5000.0, &near_result, &result, &outcome);
    assert(outcome.ambiguous);
    assert(result.credible_min.x_m <= near_result.credible_min.x_m);
    assert(result.credible_max.x_m >= near_result.credible_max.x_m);
    assert(result.credible_max.x_m - result.credible_min.x_m > near_result.credible_max.x_m - near_result.credible_min.x_m);
    /* the spread is that of the whole posterior about the reported position, and the reported region could not hold the credible level */
    assert(outcome.probability < result.credible_level);
    assert(result.std_m.x_m > near_result.std_m.x_m);
}

/* --- the shell pass of the solvers that seed and then refine --------------- */

static void test_shell_regions_cover_the_volume_outside_the_near_bounds_once(void)
{
    const localization_search_box_t box = volume_box();
    localization_search_box_t regions[LOCALIZATION_SEARCH_SHELL_REGIONS];
    const size_t count = localization_search_shell_regions(&box, &NEAR_MIN, &NEAR_MAX, regions);
    assert(count == LOCALIZATION_SEARCH_SHELL_REGIONS);
    double total = 0.0;
    for (size_t i = 0U; i < count; ++i) {
        total += (regions[i].max_corner.x_m - regions[i].min_corner.x_m) * (regions[i].max_corner.y_m - regions[i].min_corner.y_m) *
            (regions[i].max_corner.z_m - regions[i].min_corner.z_m);
        for (size_t j = i + 1U; j < count; ++j) {
            const double ox = fmin(regions[i].max_corner.x_m, regions[j].max_corner.x_m) - fmax(regions[i].min_corner.x_m, regions[j].min_corner.x_m);
            const double oy = fmin(regions[i].max_corner.y_m, regions[j].max_corner.y_m) - fmax(regions[i].min_corner.y_m, regions[j].min_corner.y_m);
            const double oz = fmin(regions[i].max_corner.z_m, regions[j].max_corner.z_m) - fmax(regions[i].min_corner.z_m, regions[j].min_corner.z_m);
            assert(ox < 1.0e-9 || oy < 1.0e-9 || oz < 1.0e-9);
        }
    }
    const double whole = (box.max_corner.x_m - box.min_corner.x_m) * (box.max_corner.y_m - box.min_corner.y_m) * (box.max_corner.z_m - box.min_corner.z_m);
    const double near = (NEAR_MAX.x_m - NEAR_MIN.x_m) * (NEAR_MAX.y_m - NEAR_MIN.y_m) * (NEAR_MAX.z_m - NEAR_MIN.z_m);
    assert(fabs(total - (whole - near)) < 1.0e-6 * whole);
    /* flat: no region below */
    localization_search_box_t flat = box;
    flat.min_corner.z_m = flat.max_corner.z_m = -0.08;
    const localization_point3d_t flat_min = { NEAR_MIN.x_m, NEAR_MIN.y_m, -0.08 }, flat_max = { NEAR_MAX.x_m, NEAR_MAX.y_m, -0.08 };
    assert(localization_search_shell_regions(&flat, &flat_min, &flat_max, regions) == LOCALIZATION_SEARCH_SHELL_REGIONS - 1U);
}

typedef struct
{
    localization_observation_t observations[SENSORS];

} robust_context_t;

static localization_search_candidate_t robust_candidate(const localization_robust_result_t *r, double sigma_us)
{
    const double ratio = r->rms_residual_us / sigma_us;
    return (localization_search_candidate_t) {
        r->status == LOCALIZATION_ROBUST_SOLVED, r->position, (double)r->observations_used * ratio * ratio, r->observations_used,
    };
}

static localization_robust_config_t robust_config(void)
{
    localization_robust_config_t config = localization_robust_default_config();
    config.propagation_speed_mps = SPEED_MPS;
    config.timing_uncertainty_us = 60.0;
    config.max_lattice_points = 6000U;
    return config;
}

static esp_err_t robust_solve(const localization_extended_bounds_t *bounds, void *context, void *result, localization_search_candidate_t *candidate)
{
    const robust_context_t *c = (const robust_context_t *)context;
    const localization_robust_config_t config = robust_config();
    const esp_err_t err = localization_robust_solve(c->observations, SENSORS, bounds, &config, (localization_robust_result_t *)result);
    if (err == ESP_OK) {
        *candidate = robust_candidate((const localization_robust_result_t *)result, 60.0);
    }
    return err;
}

static void test_shell_pass_finds_a_far_source_and_keeps_a_near_one(void)
{
    const localization_point3d_t sources[2] = { { 1.2, -0.8, -1.5 }, { 12.0, 2.0, -3.0 } };
    for (size_t s = 0U; s < 2U; ++s) {
        localization_traveltime_pick_t picks[SENSORS];
        make_picks(sources[s], 0.0, picks);
        robust_context_t context;
        for (size_t i = 0U; i < SENSORS; ++i) {
            context.observations[i] = picks[i].observation;
        }
        const localization_extended_bounds_t near = { NEAR_MIN, NEAR_MAX, 0.1 };
        localization_robust_result_t result, scratch, best;
        const localization_robust_config_t config = robust_config();
        assert(localization_robust_solve(context.observations, SENSORS, &near, &config, &result) == ESP_OK);
        const localization_robust_result_t near_result = result;
        const localization_search_candidate_t near_candidate = robust_candidate(&result, 60.0);
        const localization_search_box_t box = volume_box();
        localization_search_candidates_t candidates;
        localization_search_outcome_t outcome;
        assert(localization_search_shell_far(&near, &box, robust_solve, &context, &near_candidate, &result, &scratch, &best, sizeof(result),
                                             &candidates, NULL, &outcome) == ESP_OK);
        printf("  shell robust source %zu: near error %.2f m, final %.2f m, from_far=%d ambiguous=%d candidates=%zu\n", s,
               distance(near_result.position, sources[s]), distance(result.position, sources[s]), outcome.from_far_pass, outcome.ambiguous,
               candidates.count);
        assert(outcome.far_pass_run && candidates.count >= 3U);
        if (s == 0U) {
            assert(!outcome.from_far_pass);
            assert(memcmp(&result.position, &near_result.position, sizeof(result.position)) == 0);
        } else {
            assert(outcome.from_far_pass);
            assert(distance(result.position, sources[s]) < 0.5);
        }
    }
}

/* --- the deadline ----------------------------------------------------------- */

/* A clock that moves one tick per reading: a unit (begin, work, end) takes one tick. */
static int64_t s_clock_us;
static int64_t s_tick_us;
static unsigned s_clock_reads;

static int64_t fake_clock(void)
{
    ++s_clock_reads;
    s_clock_us += s_tick_us;
    return s_clock_us;
}

static void test_a_far_pass_never_starts_what_cannot_end_before_the_deadline(void)
{
    const localization_point3d_t source = { 12.0, 2.0, -3.0 };
    localization_traveltime_pick_t picks[SENSORS];
    make_picks(source, 0.0, picks);
    const localization_traveltime_search_bounds_t near = { NEAR_MIN, NEAR_MAX, 0.1 };
    const localization_traveltime_config_t config = traveltime_config(20.0);
    localization_traveltime_result_t near_result;
    memset(&near_result, 0, sizeof(near_result));
    assert(localization_traveltime_search(picks, SENSORS, &near, &config, &near_result) == ESP_OK);
    const localization_search_box_t box = volume_box();

    /* room for five units: the pass is cut, the near answer stays, and the deadline is not passed by a unit */
    for (int64_t room = 0; room <= 10000; room += 5000) {
        s_clock_us = 0;
        s_tick_us = 1000;
        s_clock_reads = 0U;
        localization_search_deadline_t deadline;
        localization_search_deadline_init(&deadline, fake_clock, 1000 + room, 1000);
        localization_traveltime_result_t result = near_result;
        localization_search_candidates_t candidates;
        localization_search_outcome_t outcome;
        assert(localization_search_traveltime_far(picks, SENSORS, &near, &box, &config, &result, &candidates, &deadline, &outcome) == ESP_OK);
        assert(outcome.stopped_by_deadline && !outcome.far_pass_run && !outcome.from_far_pass && !outcome.ambiguous);
        assert(candidates.count == 0U);
        assert(memcmp(&result, &near_result, sizeof(result)) == 0);
        /* the last reading is the refusal itself: no unit ran past the deadline */
        assert(s_clock_us <= 1000 + room + s_tick_us);
        assert(s_clock_reads <= 2U * (unsigned)(room / 2000) + 3U);
    }

    /* with room for every unit it completes exactly as without a deadline */
    s_clock_us = 0;
    localization_search_deadline_t deadline;
    localization_search_deadline_init(&deadline, fake_clock, 1000000000, 1000);
    localization_traveltime_result_t limited = near_result, unlimited = near_result;
    localization_search_candidates_t candidates;
    localization_search_outcome_t outcome, free_outcome;
    assert(localization_search_traveltime_far(picks, SENSORS, &near, &box, &config, &limited, &candidates, &deadline, &outcome) == ESP_OK);
    assert(localization_search_traveltime_far(picks, SENSORS, &near, &box, &config, &unlimited, &candidates, NULL, &free_outcome) == ESP_OK);
    assert(!outcome.stopped_by_deadline && outcome.far_pass_run && outcome.from_far_pass);
    assert(memcmp(&limited.best_position, &unlimited.best_position, sizeof(limited.best_position)) == 0);

    /* an estimate that cannot fit starts nothing; the measured length replaces it; no deadline never stops */
    s_clock_us = 0;
    localization_search_deadline_init(&deadline, fake_clock, 5000, 60000);
    assert(!localization_search_unit_begin(&deadline));
    localization_search_deadline_init(&deadline, fake_clock, 1000000, 60000);
    assert(localization_search_unit_begin(&deadline));
    localization_search_unit_end(&deadline);
    assert(deadline.unit_us == 1000);
    localization_search_deadline_init(&deadline, fake_clock, 0, 60000);
    assert(localization_search_unit_begin(&deadline) && localization_search_unit_begin(NULL));
}

/* --- the integrated posterior mass ------------------------------------------- */

/*
 * An independent reference: the Gaussian posterior (one speed, one pick sigma, origin time integrated out) summed on a uniform fine lattice. Its constant
 * factors do not depend on the point, so they cancel in shares.
 */
static void brute_force_shares(const localization_bayes_pick_t *picks, size_t count, double speed, double sigma_us,
                               const localization_extended_bounds_t *domain, double cell, const localization_bayes_region_t *regions,
                               size_t region_count, double *shares)
{
    const double sigma = sigma_us * 1.0e-6;
    const size_t nx = (size_t)ceil((domain->max_corner.x_m - domain->min_corner.x_m) / cell);
    const size_t ny = (size_t)ceil((domain->max_corner.y_m - domain->min_corner.y_m) / cell);
    const size_t nz = (size_t)ceil((domain->max_corner.z_m - domain->min_corner.z_m) / cell);
    const double hx = (domain->max_corner.x_m - domain->min_corner.x_m) / (double)nx;
    const double hy = (domain->max_corner.y_m - domain->min_corner.y_m) / (double)ny;
    const double hz = (domain->max_corner.z_m - domain->min_corner.z_m) / (double)nz;
    double total = 0.0;
    double held[LOCALIZATION_BAYES_MASS_MAX_REGIONS] = { 0.0 };
    for (size_t iz = 0U; iz < nz; ++iz) {
        for (size_t iy = 0U; iy < ny; ++iy) {
            for (size_t ix = 0U; ix < nx; ++ix) {
                const localization_point3d_t p = { domain->min_corner.x_m + ((double)ix + 0.5) * hx,
                    domain->min_corner.y_m + ((double)iy + 0.5) * hy, domain->min_corner.z_m + ((double)iz + 0.5) * hz };
                double r[LOCALIZATION_EXTENDED_MAX_SENSORS];
                double mean = 0.0;
                for (size_t i = 0U; i < count; ++i) {
                    r[i] = (double)(picks[i].arrival_time_us - picks[0].arrival_time_us) * 1.0e-6 - distance(p, picks[i].sensor_position) / speed;
                    mean += r[i] / (double)count;
                }
                double chi = 0.0;
                for (size_t i = 0U; i < count; ++i) {
                    chi += (r[i] - mean) * (r[i] - mean) / (sigma * sigma);
                }
                const double mass = exp(-0.5 * chi);
                total += mass;
                for (size_t k = 0U; k < region_count; ++k) {
                    if (p.x_m >= regions[k].min_corner.x_m && p.x_m <= regions[k].max_corner.x_m && p.y_m >= regions[k].min_corner.y_m &&
                        p.y_m <= regions[k].max_corner.y_m && p.z_m >= regions[k].min_corner.z_m && p.z_m <= regions[k].max_corner.z_m) {
                        held[k] += mass;
                        break;
                    }
                }
            }
        }
    }
    for (size_t k = 0U; k < region_count; ++k) {
        shares[k] = held[k] / total;
    }
}

static localization_bayes_config_t gaussian_config(double speed, double sigma_us)
{
    return (localization_bayes_config_t) {
        .velocity_mps = speed, .timing_uncertainty_us = sigma_us, .likelihood = LOCALIZATION_BAYES_GAUSSIAN,
        .velocity_nodes = 1U, .max_cells = 8000U, .refine_divisor = 4U,
    };
}

static void check_mass(const char *name, const localization_point3d_t *sensors, size_t count, localization_point3d_t source, double speed,
                       double sigma_us, localization_extended_bounds_t domain, double brute_cell, const localization_bayes_region_t *regions,
                       size_t region_count, size_t evaluations, double tolerance)
{
    localization_bayes_pick_t picks[LOCALIZATION_EXTENDED_MAX_SENSORS];
    for (size_t i = 0U; i < count; ++i) {
        picks[i] = (localization_bayes_pick_t) { sensors[i], (int64_t)llround((1.0 + distance(source, sensors[i]) / speed) * 1.0e6), 1.0 };
    }
    double expected[LOCALIZATION_BAYES_MASS_MAX_REGIONS];
    brute_force_shares(picks, count, speed, sigma_us, &domain, brute_cell, regions, region_count, expected);
    const localization_bayes_config_t config = gaussian_config(speed, sigma_us);
    localization_bayes_mass_t mass;
    assert(localization_bayes_integrate_mass(picks, count, &domain, &config, 1.0, regions, region_count, 0.0, evaluations, &mass) == ESP_OK);
    assert(mass.evaluations <= evaluations);
    printf("  mass %-24s evals=%u finest=%.2f m:", name, (unsigned)mass.evaluations, mass.finest_cell_m);
    for (size_t k = 0U; k < region_count; ++k) {
        printf(" region %u %.3f (reference %.3f)", (unsigned)k, mass.region_share[k], expected[k]);
    }
    printf("\n");
    for (size_t k = 0U; k < region_count; ++k) {
        assert(fabs(mass.region_share[k] - expected[k]) < tolerance);
    }
}

/*
 * What the cell-size correction is for: a peak a few centimetres wide in a volume whose first cells are metres across. The whole mass must end up around
 * the source, from the first lattice on - without the correction a coarse cell sees nothing and the priority queue splits the wrong places.
 */
static void test_coarse_cells_carry_a_narrow_peak(void)
{
    const localization_point3d_t source = { 11.3, 6.7, -7.9 };
    localization_bayes_pick_t picks[SENSORS];
    for (size_t i = 0U; i < SENSORS; ++i) {
        picks[i] = (localization_bayes_pick_t) { s_sensors[i], (int64_t)llround((1.0 + distance(source, s_sensors[i]) / SPEED_MPS) * 1.0e6), 1.0 };
    }
    const localization_search_box_t box = volume_box();
    const localization_extended_bounds_t domain = { box.min_corner, box.max_corner, 0.1 };
    const localization_bayes_region_t around[1] = { { { 8.3, 3.7, -11.9 }, { 14.3, 9.7, -3.9 } } };
    const localization_bayes_config_t config = gaussian_config(SPEED_MPS, 60.0);
    /* the reference: cells down to the peak's own width. The rest of the mass lies along the weakly bounded range, beyond the box. */
    localization_bayes_mass_t reference;
    assert(localization_bayes_integrate_mass(picks, SENSORS, &domain, &config, 1.0, around, 1U, 0.0, 400000U, &reference) == ESP_OK);
    assert(reference.region_share[0] > 0.8);
    static const size_t budgets[] = { 600U, 1500U, LOCALIZATION_SEARCH_BAYES_MASS_EVALUATIONS };
    for (size_t b = 0U; b < sizeof(budgets) / sizeof(budgets[0]); ++b) {
        localization_bayes_mass_t mass;
        assert(localization_bayes_integrate_mass(picks, SENSORS, &domain, &config, 1.0, around, 1U, 0.0, budgets[b], &mass) == ESP_OK);
        printf("  mass narrow peak, evals<=%u: around the source %.4f (reference %.4f), finest %.2f m\n", (unsigned)budgets[b],
               mass.region_share[0], reference.region_share[0], mass.finest_cell_m);
        assert(fabs(mass.region_share[0] - reference.region_share[0]) < 0.08);
    }
}

static void test_the_integrated_mass_matches_a_fine_reference(void)
{
    /* five sensors: the posterior is one compact region */
    const localization_bayes_region_t near_region[1] = { { NEAR_MIN, NEAR_MAX } };
    const localization_extended_bounds_t ring_domain = { { -12.0, -12.0, -10.0 }, { 12.0, 12.0, 0.1 }, 0.1 };
    check_mass("ring, one region", s_sensors, SENSORS, (localization_point3d_t) { 6.8, 1.0, -2.5 }, SPEED_MPS, 600.0, ring_domain, 0.12,
               near_region, 1U, LOCALIZATION_SEARCH_BAYES_MASS_EVALUATIONS, 0.07);

    /* four sensors, no redundancy: several places along rays share the probability */
    static const localization_point3d_t tetra[4] = { { 0, 0, 0 }, { 2, 0, 0 }, { 0, 2, 0 }, { 0, 0, 2 } };
    const localization_bayes_region_t split[2] = {
        { { -1.4, -1.4, -1.4 }, { 3.4, 3.4, 2.0 } }, { { 4.0, -1.0, -4.0 }, { 8.0, 3.0, 0.0 } },
    };
    const localization_extended_bounds_t tetra_domain = { { -4.0, -4.0, -6.0 }, { 12.0, 8.0, 2.0 }, 0.1 };
    check_mass("tetra, broad", tetra, 4U, (localization_point3d_t) { 6.0, 1.0, -2.0 }, 340.0, 2000.0, tetra_domain, 0.1, split, 2U,
               LOCALIZATION_SEARCH_BAYES_MASS_EVALUATIONS, 0.07);
    check_mass("tetra, sharp", tetra, 4U, (localization_point3d_t) { 6.0, 1.0, -2.0 }, 340.0, 400.0, tetra_domain, 0.05, split, 2U,
               LOCALIZATION_SEARCH_BAYES_MASS_EVALUATIONS, 0.07);
    /* a tenth of the cells: they stay several times wider than the peak, and only the size correction keeps their masses right */
    check_mass("tetra, sharp, coarse", tetra, 4U, (localization_point3d_t) { 6.0, 1.0, -2.0 }, 340.0, 400.0, tetra_domain, 0.05, split, 2U,
               600U, 0.1);
}

/* --- the two-level grid searches round a void (Issue #50) ----------------- */

/* An empty wall of the whole depth between the sensors and a far source: the waves go round its ends, outside the straight box. */
static const localization_point3d_t s_behind_wall = { 8.5, -1.0, -4.0 };
/* wide and deep enough to tell the range of a source beyond the wall, which the flat 3 m ring cannot */
static const localization_point3d_t s_wide[SENSORS] = {
    { 3.0, 0.0, 0.0 }, { -4.0, 4.0, -0.5 }, { -4.0, -5.0, -3.0 }, { 2.0, 6.0, -2.5 }, { 2.0, -7.5, -0.5 },
};
static const localization_point3d_t s_wide_near_min = { -7.2, -8.5, -4.7 };
static const localization_point3d_t s_wide_near_max = { 6.0, 7.2, 0.1 };

/* the wall's faces: a moderate one, unless a test sets another */
static double s_wall_x0 = 4.5, s_wall_x1 = 5.5, s_wall_y0 = -3.0, s_wall_y1 = 1.5;

static void set_wall(double x0, double x1, double y0, double y1)
{
    s_wall_x0 = x0;
    s_wall_x1 = x1;
    s_wall_y0 = y0;
    s_wall_y1 = y1;
}

static bool in_wall(const localization_point3d_t *p)
{
    return p->x_m >= s_wall_x0 && p->x_m <= s_wall_x1 && p->y_m >= s_wall_y0 && p->y_m <= s_wall_y1;
}

/* The exact shortest path from a sensor short of the wall to a point beyond it: straight, or by two corners, unrolled over the depth. */
static double path_round_wall(localization_point3d_t sensor, localization_point3d_t source)
{
    const double dz = source.z_m - sensor.z_m;
    bool crosses = false;
    for (unsigned i = 0U; i <= 2000U && !crosses; ++i) {
        const double t = (double)i / 2000.0;
        const localization_point3d_t p = { sensor.x_m + t * (source.x_m - sensor.x_m), sensor.y_m + t * (source.y_m - sensor.y_m), 0.0 };
        crosses = in_wall(&p);
    }
    if (!crosses) {
        return distance(sensor, source);
    }
    double flat = INFINITY;
    for (unsigned end = 0U; end < 2U; ++end) {
        const double edge = end == 0U ? s_wall_y1 : s_wall_y0;
        flat = fmin(flat, hypot(s_wall_x0 - sensor.x_m, edge - sensor.y_m) + (s_wall_x1 - s_wall_x0) + hypot(source.x_m - s_wall_x1, source.y_m - edge));
    }
    return hypot(flat, dz);
}

static int64_t arrival_round_wall(size_t sensor)
{
    return (int64_t)llround((1.0 + path_round_wall(s_wide[sensor], s_behind_wall) / SPEED_MPS) * 1.0e6);
}

static localization_suea_cell_t wall_cell(const localization_point3d_t *point, void *context)
{
    (void)context;
    return in_wall(point) ? LOCALIZATION_SUEA_CELL_EMPTY : LOCALIZATION_SUEA_CELL_UNKNOWN;
}

static double wall_velocity(const localization_point3d_t *point, double cell_m, void *context)
{
    (void)cell_m;
    (void)context;
    return in_wall(point) ? 0.0 : SPEED_MPS;
}

static double wall_velocity_near(const localization_point3d_t *point, void *context)
{
    return wall_velocity(point, 0.0, context);
}

static localization_search_box_t wide_volume_box(void)
{
    localization_search_volume_t volume;
    assert(localization_search_volume_from_sensors(s_wide, SENSORS, 20.0, 20.0, &volume));
    localization_search_box_t box;
    assert(localization_search_volume_sensor_bounds(&volume, 0.1, &box));
    return box;
}

static void test_the_detour_domain_holds_every_path_up_to_the_length(void)
{
    const localization_point3d_t sensor = { 0.0, 0.0, 0.0 };
    const double reach = 12.0;
    const localization_search_box_t window = { { 10.0, 0.0, 0.0 }, { 10.0, 0.0, 0.0 } };
    const localization_search_box_t limit = { { -50.0, -50.0, -50.0 }, { 50.0, 50.0, 50.0 } };
    localization_search_box_t box;
    assert(localization_search_detour_domain(&sensor, &reach, 1U, &window, &limit, &box));
    /* the ellipsoid with foci 10 m apart and 12 m of path: 11 m along, sqrt(36 - 25) m across -- no more, no less */
    assert(fabs(box.min_corner.x_m + 1.0) < 1.0e-9 && fabs(box.max_corner.x_m - 11.0) < 1.0e-9);
    assert(fabs(box.max_corner.y_m - sqrt(11.0)) < 1.0e-9 && fabs(box.min_corner.z_m + sqrt(11.0)) < 1.0e-9);
    /* no path of that length leaves it */
    for (double x = -3.0; x <= 13.0; x += 0.25) {
        for (double y = -5.0; y <= 5.0; y += 0.25) {
            const localization_point3d_t p = { x, y, 0.0 };
            if (distance(p, sensor) + distance(p, window.min_corner) <= reach) {
                assert(x >= box.min_corner.x_m - 1.0e-9 && x <= box.max_corner.x_m + 1.0e-9 && fabs(y) <= box.max_corner.y_m + 1.0e-9);
            }
        }
    }
    const localization_search_box_t clip = { { 0.0, -1.0, 0.0 }, { 10.0, 1.0, 0.0 } };
    assert(localization_search_detour_domain(&sensor, &reach, 1U, &window, &clip, &box));
    assert(box.min_corner.x_m == 0.0 && box.max_corner.y_m == 1.0 && box.min_corner.z_m == 0.0 && box.max_corner.z_m == 0.0);
}

typedef struct
{
    localization_suea_pick_t picks[SENSORS];
    localization_suea_config_t config;
    localization_search_suea_problem_t problem;
    localization_search_suea_scratch_t scratch;
    localization_suea_result_t near;
    localization_suea_result_t result;
    localization_search_candidates_t candidates;
    localization_search_outcome_t outcome;
    double near_cell_m;

} suea_wall_run_t;

static suea_wall_run_t s_suea_wall;

static void prepare_suea_wall(suea_wall_run_t *run)
{
    memset(run, 0, sizeof(*run));
    for (size_t i = 0U; i < SENSORS; ++i) {
        run->picks[i] = (localization_suea_pick_t) { s_wide[i], arrival_round_wall(i), 1.0 };
    }
    run->config = (localization_suea_config_t) {
        .timing_uncertainty_us = 600.0, .prior_velocity_mps = SPEED_MPS, .prior_velocity_sigma_mps = 0.0, .refine_divisor = 4U,
    };
    run->problem = (localization_search_suea_problem_t) {
        .picks = run->picks, .pick_count = SENSORS, .config = &run->config, .classify = wall_cell, .step_m = 0.1,
    };
    localization_suea_grid_t grid;
    assert(localization_suea_grid_init(&grid, &s_wide_near_min, &s_wide_near_max, 0.1, 0U) == ESP_OK);
    localization_suea_grid_classify(&grid, wall_cell, NULL);
    assert(localization_suea_locate(&grid, run->picks, SENSORS, &run->config, &run->near) == ESP_OK);
    run->near_cell_m = grid.cell_m;
    localization_suea_grid_free(&grid);
    run->result = run->near;
}

static esp_err_t run_suea_wall(suea_wall_run_t *run, localization_search_deadline_t *deadline)
{
    const localization_search_box_t box = wide_volume_box();
    return localization_search_suea_far(&run->problem, &box, &s_wide_near_min, &s_wide_near_max, run->near_cell_m, &run->result, &run->scratch,
                                        &run->candidates, deadline, &run->outcome);
}

static void test_suea_refines_round_a_void_on_a_local_lattice(void)
{
    suea_wall_run_t *run = &s_suea_wall;
    prepare_suea_wall(run);
    /* the two levels on their own: with no near answer the far one stands, whatever it is */
    run->near.status = LOCALIZATION_SUEA_NO_REACHABLE_CANDIDATE;
    run->result = run->near;
    assert(run_suea_wall(run, NULL) == ESP_OK);
    const double error = distance(run->result.best_position, s_behind_wall);
    printf("  suea round a wall: volume cell %.2f m, surroundings cell %.2f m, refined cell %.2f m, error %.2f m\n",
           run->scratch.coarse[0].cell_m_used, run->scratch.coarse[1].cell_m_used, run->result.cell_m_used, error);
    assert(run->outcome.far_pass_run && run->outcome.from_far_pass && !run->outcome.stopped_by_deadline);
    assert(run->scratch.coarse[1].cell_m_used < 0.7 * run->scratch.coarse[0].cell_m_used);
    assert(run->result.cell_m_used < 0.6 * run->scratch.coarse[0].cell_m_used);
    assert(error < 0.6);
    /* the paths it was placed with go round the wall, as the true ones do: a lattice cut to the straight box could not hold them */
    unsigned detours = 0U;
    for (size_t i = 0U; i < SENSORS; ++i) {
        const double truth = path_round_wall(s_wide[i], s_behind_wall);
        detours += truth > distance(s_wide[i], s_behind_wall) + 0.2 ? 1U : 0U;
        assert(fabs(run->result.path_length_m[i] - truth) < 0.7);
    }
    assert(detours >= 2U);

    /* against the real near answer: five sensors barely tell this range, so the near one stays unless clearly worse -- and never silently */
    prepare_suea_wall(run);
    assert(run_suea_wall(run, NULL) == ESP_OK);
    printf("  suea round a wall: near answer %.2f m off, kept=%d ambiguous=%d\n", distance(run->near.best_position, s_behind_wall),
           !run->outcome.from_far_pass, run->outcome.ambiguous);
    if (!run->outcome.from_far_pass) {
        assert(memcmp(&run->result, &run->near, sizeof(run->result)) == 0);
        assert(distance(run->near.best_position, s_behind_wall) < 0.8 || run->outcome.ambiguous);
    }

    /*
     * A thicker, longer wall: the volume's coarse cells put their best place into a broad false valley at the far edge, where the data hardly tell
     * the range. The surroundings' finer lattice keeps the search out of it -- round such a wall the grid model places no better than metres.
     */
    set_wall(4.0, 6.0, -6.0, 4.0);
    prepare_suea_wall(run);
    run->config.timing_uncertainty_us = 200.0;
    run->near.status = LOCALIZATION_SUEA_NO_REACHABLE_CANDIDATE;
    run->result = run->near;
    assert(run_suea_wall(run, NULL) == ESP_OK);
    const double volume_alone = distance(run->scratch.finalist[0].best_position, s_behind_wall);
    const double both = distance(run->result.best_position, s_behind_wall);
    printf("  suea round a thick wall: the volume's seed alone %.2f m off, with the surroundings' seed %.2f m\n", volume_alone, both);
    set_wall(4.5, 5.5, -3.0, 1.5);
    assert(volume_alone > 8.0);
    assert(both < 5.0);
}

typedef struct
{
    localization_eikonal_pick_t picks[SENSORS];
    localization_eikonal_locate_config_t config;
    localization_search_eikonal_field_t field;
    localization_search_eikonal_cache_t cache;
    localization_search_eikonal_scratch_t scratch;
    localization_eikonal_result_t near;
    localization_eikonal_result_t result;
    localization_search_candidates_t candidates;
    localization_search_outcome_t outcome;
    double near_cell_m;

} eikonal_wall_run_t;

static eikonal_wall_run_t s_eikonal_wall;

static void test_eikonal_refines_on_a_local_lattice_and_keeps_its_lattices(void)
{
    eikonal_wall_run_t *run = &s_eikonal_wall;
    memset(run, 0, sizeof(*run));
    /* uniform ground: what the refinement adds is read without the lattice's error round a void's edges */
    for (size_t i = 0U; i < SENSORS; ++i) {
        run->picks[i] = (localization_eikonal_pick_t) {
            (int64_t)llround((1.0 + distance(s_wide[i], s_behind_wall) / SPEED_MPS) * 1.0e6), 1.0,
        };
    }
    run->config = (localization_eikonal_locate_config_t) { .timing_uncertainty_us = 600.0, .velocity_scale_sigma = 0.0, .refine_divisor = 4U };
    /* the two levels on their own: with no near answer the far one stands */
    run->near.status = LOCALIZATION_EIKONAL_NO_REACHABLE_CANDIDATE;
    run->result = run->near;
    run->near_cell_m = 0.4;
    const localization_search_box_t box = wide_volume_box();
    run->field = (localization_search_eikonal_field_t) {
        .sensors = s_wide, .sensor_count = SENSORS, .velocity_mps = SPEED_MPS,
        .domain = localization_search_eikonal_domain(&box, &s_wide_near_min, &s_wide_near_max), .step_m = 0.1, .max_nodes = 40000U,
    };
    assert(localization_search_eikonal_far(&run->field, &run->cache, run->picks, &run->config, &box, &s_wide_near_min, &s_wide_near_max,
                                           run->near_cell_m, &run->result, &run->scratch, &run->candidates, NULL, &run->outcome) == ESP_OK);
    const double error = distance(run->result.position, s_behind_wall);
    printf("  eikonal two levels: volume cell %.2f m, refined cell %.2f m, error %.2f m, lattices %u\n", run->scratch.coarse[0].cell_m,
           run->result.cell_m, error, run->cache.lattices_computed);
    assert(run->outcome.far_pass_run && run->outcome.from_far_pass);
    assert(run->result.cell_m < 0.6 * run->scratch.coarse[0].cell_m);
    assert(error < 0.8);

    /* what another method asks of the same field is not computed again ... */
    const unsigned computed = run->cache.lattices_computed;
    assert(localization_search_eikonal_coarse(&run->field, &run->cache) == ESP_OK);
    const localization_search_box_t kept = run->cache.local_box;
    assert(localization_search_eikonal_local(&run->field, &run->cache, &kept) == ESP_OK);
    assert(run->cache.lattices_computed == computed);
    /* ... but a small place elsewhere is not served by a lattice much wider than it */
    const localization_search_box_t small = { { 9.0, -2.0, -4.0 }, { 11.0, 0.0, -2.0 } };
    assert(localization_search_eikonal_local(&run->field, &run->cache, &small) == ESP_OK);
    assert(run->cache.lattices_computed == computed + 1U);
    localization_search_eikonal_cache_free(&run->cache);

    /* round the wall: the local domain for a place behind it holds the corners the shortest ways go by, which the straight box would cut */
    run->field.velocity = wall_velocity;
    assert(localization_search_eikonal_coarse(&run->field, &run->cache) == ESP_OK);
    const localization_search_box_t window = { { 8.0, -1.5, -4.5 }, { 9.0, -0.5, -3.5 } };
    localization_search_box_t domain;
    assert(localization_search_eikonal_window_domain(&run->field, &run->cache, &s_behind_wall, &window, &domain));
    unsigned detours = 0U;
    for (size_t i = 0U; i < SENSORS; ++i) {
        const double truth = path_round_wall(s_wide[i], s_behind_wall);
        if (truth <= distance(s_wide[i], s_behind_wall) + 0.2) {
            continue;
        }
        ++detours;
        for (unsigned end = 0U; end < 2U; ++end) {
            const double edge = end == 0U ? s_wall_y1 : s_wall_y0;
            const double flat = hypot(s_wall_x0 - s_wide[i].x_m, edge - s_wide[i].y_m) + (s_wall_x1 - s_wall_x0) +
                hypot(s_behind_wall.x_m - s_wall_x1, s_behind_wall.y_m - edge);
            if (fabs(hypot(flat, s_behind_wall.z_m - s_wide[i].z_m) - truth) < 1.0e-9) {
                assert(domain.min_corner.y_m <= edge && domain.max_corner.y_m >= edge);
                assert(domain.min_corner.x_m <= s_wall_x0 && domain.max_corner.x_m >= s_wall_x1);
            }
        }
    }
    assert(detours >= 2U);
    localization_search_eikonal_cache_free(&run->cache);
}

static void test_a_two_level_search_the_deadline_stops_keeps_the_near_answer(void)
{
    suea_wall_run_t *run = &s_suea_wall;
    prepare_suea_wall(run);
    localization_search_deadline_t deadline;
    /* time for the coarse lattice and not for the finer one */
    s_clock_us = 0;
    s_tick_us = 1000;
    localization_search_deadline_init(&deadline, fake_clock, 3500, 1000);
    assert(run_suea_wall(run, &deadline) == ESP_OK);
    assert(run->outcome.stopped_by_deadline && !run->outcome.far_pass_run && !run->outcome.from_far_pass && deadline.measured);
    assert(memcmp(&run->result, &run->near, sizeof(run->result)) == 0);
    /* and none even for that: nothing ran */
    prepare_suea_wall(run);
    s_clock_us = 0;
    localization_search_deadline_init(&deadline, fake_clock, 1500, 1000);
    assert(run_suea_wall(run, &deadline) == ESP_OK);
    assert(run->outcome.stopped_by_deadline && !deadline.measured);
    assert(memcmp(&run->result, &run->near, sizeof(run->result)) == 0);
}

/* --- the posterior mass over a travel-time model --------------------------- */

static bool straight_travel_time(size_t sensor, const localization_point3d_t *point, double *seconds, void *context)
{
    (void)context;
    *seconds = distance(*point, s_sensors[sensor]) / SPEED_MPS;
    return true;
}

static bool only_a_thin_slab(const localization_point3d_t *point, void *context)
{
    (void)context;
    return fabs(point->z_m + 7.0) <= 0.3;
}

static void test_the_mass_over_a_travel_time_model_matches_the_straight_rays(void)
{
    const localization_point3d_t source = { 9.0, 4.0, -7.0 };
    localization_bayes_pick_t picks[SENSORS];
    for (size_t i = 0U; i < SENSORS; ++i) {
        picks[i] = (localization_bayes_pick_t) { s_sensors[i], (int64_t)llround((1.0 + distance(source, s_sensors[i]) / SPEED_MPS) * 1.0e6), 1.0 };
    }
    const localization_extended_bounds_t domain = { { -12.0, -12.0, -20.0 }, { 12.0, 12.0, 0.0 }, 0.1 };
    const localization_bayes_region_t around[1] = { { { 7.0, 2.0, -9.0 }, { 11.0, 6.0, -5.0 } } };
    localization_bayes_config_t config = gaussian_config(SPEED_MPS, 300.0);
    localization_bayes_mass_t straight;
    assert(localization_bayes_integrate_mass(picks, SENSORS, &domain, &config, 1.0, around, 1U, 0.0, LOCALIZATION_SEARCH_BAYES_MASS_EVALUATIONS,
                                             &straight) == ESP_OK);
    config.travel_time_model.travel_time = straight_travel_time;
    localization_bayes_mass_t modelled;
    assert(localization_bayes_integrate_mass(picks, SENSORS, &domain, &config, 1.0, around, 1U, 0.0, LOCALIZATION_SEARCH_BAYES_MASS_EVALUATIONS,
                                             &modelled) == ESP_OK);
    printf("  mass over a model: around the source %.4f, straight rays %.4f\n", modelled.region_share[0], straight.region_share[0]);
    assert(straight.region_share[0] > 0.3 && fabs(modelled.region_share[0] - straight.region_share[0]) < 0.02);
    assert(distance(modelled.mean_position, straight.mean_position) < 0.15);

    /* a place no cell centre of the first lattice falls into is still counted by the parts of the cells that reach it */
    config.candidate_filter.allowed = only_a_thin_slab;
    localization_bayes_mass_t slab;
    assert(localization_bayes_integrate_mass(picks, SENSORS, &domain, &config, 1.0, around, 1U, 4.0, 0U, &slab) == ESP_OK);
    /* the first lattice places it no finer than half a cell; without the parts it would find nothing at all */
    assert(fabs(slab.mean_position.z_m + 7.0) <= 2.0);
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);                              /* the measured errors must survive a failed assertion */
    test_the_integrated_mass_matches_a_fine_reference();
    test_coarse_cells_carry_a_narrow_peak();
    test_a_near_source_keeps_the_near_answer();
    test_a_source_beyond_the_near_box_is_found();
    test_depths_to_19_m_are_found_or_declared_undeterminable();
    test_beyond_the_volume_the_answer_stays_inside_and_says_so();
    test_the_caller_filter_also_rules_the_far_pass();
    test_a_planar_search_stays_flat();
    test_semblance_finds_a_far_source_and_keeps_a_near_one();
    test_bayes_keeps_near_resolution_and_reaches_the_far_source();
    test_bayes_ambiguity_widens_the_region();
    test_mass_reaching_the_volume_edge_marks_the_answer_without_moving_it();
    test_a_far_pass_never_starts_what_cannot_end_before_the_deadline();
    test_shell_regions_cover_the_volume_outside_the_near_bounds_once();
    test_shell_pass_finds_a_far_source_and_keeps_a_near_one();
    test_the_detour_domain_holds_every_path_up_to_the_length();
    test_suea_refines_round_a_void_on_a_local_lattice();
    test_eikonal_refines_on_a_local_lattice_and_keeps_its_lattices();
    test_a_two_level_search_the_deadline_stops_keeps_the_near_answer();
    test_the_mass_over_a_travel_time_model_matches_the_straight_rays();
    puts("localization_search_passes: OK");
    return 0;
}

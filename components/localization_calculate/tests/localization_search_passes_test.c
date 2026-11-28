#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "localization_robust.h"
#include "localization_search_passes.h"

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
    assert(localization_search_traveltime_far(picks, SENSORS, &near, &box, &config, &run->result, &run->candidates, &run->outcome) == ESP_OK);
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
    assert(localization_search_traveltime_far(picks, SENSORS, &near, &box, &config, &result, &candidates, &outcome) == ESP_OK);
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
                                                 &outcome) == ESP_OK);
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
                                                     &vetoed_candidates, &vetoed_outcome) == ESP_OK);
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
    assert(localization_search_bayes_far(bayes_picks, SENSORS, &near, &box, &config, &traveltime.candidates, result, &scratch, outcome) == ESP_OK);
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
    printf("  bayes east 12 m: near error %.2f m, final %.2f m, from_far=%d ambiguous=%d chi %.1f -> %.1f\n",
           distance(near_result.map_position, east), distance(result.map_position, east), outcome.from_far_pass, outcome.ambiguous,
           near_result.chi_square, result.chi_square);
    assert(outcome.from_far_pass);
    assert(result.chi_square < near_result.chi_square);
    assert(distance(result.map_position, east) < 1.5);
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
    assert(result.std_m.x_m >= (result.credible_max.x_m - result.credible_min.x_m) / 3.4);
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
                                             &candidates, &outcome) == ESP_OK);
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

/* A near method may start as late as without a volume; the far passes stop after half of the budget. */
static void test_far_passes_do_not_take_the_near_methods_time(void)
{
    localization_search_time_t time;
    int64_t deadline = 61000000;                                   /* a 60 s budget from t = 1 s */
    localization_search_time_init(&time, 1000000, deadline);
    assert(time.allowance_us == 30000000);
    assert(localization_search_time_begin(&time, 5000000, deadline));
    localization_search_time_end(&time, 25000000, &deadline);      /* 20 s of far pass */
    assert(deadline == 81000000 && time.spent_us == 20000000);
    /* a near method at 25 s has the same 56 s left it had at 5 s, before the pass */
    assert(deadline - 25000000 == 61000000 - 5000000);
    assert(localization_search_time_begin(&time, 26000000, deadline));
    localization_search_time_end(&time, 41000000, &deadline);      /* 35 s in all: past the half */
    assert(deadline == 96000000);
    assert(!localization_search_time_begin(&time, 42000000, deadline));
    /* past the (moved) deadline nothing starts either */
    localization_search_time_init(&time, 1000000, 61000000);
    assert(!localization_search_time_begin(&time, 61000000, 61000000));
    /* no deadline: no limit, and none appears */
    int64_t none = 0;
    localization_search_time_init(&time, 1000000, none);
    assert(localization_search_time_begin(&time, 999000000, none));
    localization_search_time_end(&time, 1999000000, &none);
    assert(none == 0 && localization_search_time_begin(&time, 2000000000, none));
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);                              /* the measured errors must survive a failed assertion */
    test_a_near_source_keeps_the_near_answer();
    test_a_source_beyond_the_near_box_is_found();
    test_depths_to_19_m_are_found_or_declared_undeterminable();
    test_beyond_the_volume_the_answer_stays_inside_and_says_so();
    test_the_caller_filter_also_rules_the_far_pass();
    test_a_planar_search_stays_flat();
    test_semblance_finds_a_far_source_and_keeps_a_near_one();
    test_bayes_keeps_near_resolution_and_reaches_the_far_source();
    test_bayes_ambiguity_widens_the_region();
    test_far_passes_do_not_take_the_near_methods_time();
    test_shell_regions_cover_the_volume_outside_the_near_bounds_once();
    test_shell_pass_finds_a_far_source_and_keeps_a_near_one();
    puts("localization_search_passes: OK");
    return 0;
}

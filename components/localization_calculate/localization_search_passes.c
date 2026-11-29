#include "localization_search_passes.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

bool localization_search_admitted_in_box(const localization_point3d_t *candidate, void *context)
{
    const localization_search_box_filter_t *filter = (const localization_search_box_filter_t *)context;
    if (candidate->x_m < filter->box.min_corner.x_m - 1.0e-9 || candidate->x_m > filter->box.max_corner.x_m + 1.0e-9 ||
        candidate->y_m < filter->box.min_corner.y_m - 1.0e-9 || candidate->y_m > filter->box.max_corner.y_m + 1.0e-9 ||
        candidate->z_m < filter->box.min_corner.z_m - 1.0e-9 || candidate->z_m > filter->box.max_corner.z_m + 1.0e-9) {
        return false;
    }
    if (candidate->x_m >= filter->searched.min_corner.x_m && candidate->x_m <= filter->searched.max_corner.x_m &&
        candidate->y_m >= filter->searched.min_corner.y_m && candidate->y_m <= filter->searched.max_corner.y_m &&
        candidate->z_m >= filter->searched.min_corner.z_m - 1.0e-9 && candidate->z_m <= filter->searched.max_corner.z_m + 1.0e-9) {
        return false;
    }
    return localization_candidate_admitted(&filter->inner, candidate);
}

/* The box `half` around `centre`, within `limit`. */
static localization_search_box_t box_around(const localization_point3d_t *centre, double half, const localization_search_box_t *limit)
{
    localization_search_box_t box = {
        { fmax(centre->x_m - half, limit->min_corner.x_m), fmax(centre->y_m - half, limit->min_corner.y_m),
          fmax(centre->z_m - half, limit->min_corner.z_m) },
        { fmin(centre->x_m + half, limit->max_corner.x_m), fmin(centre->y_m + half, limit->max_corner.y_m),
          fmin(centre->z_m + half, limit->max_corner.z_m) },
    };
    return box;
}

localization_search_box_t localization_search_surroundings(
    const localization_search_box_t *volume_box,
    const localization_point3d_t *near_min,
    const localization_point3d_t *near_max
)
{
    const double grow_x = 0.5 * (near_max->x_m - near_min->x_m);
    const double grow_y = 0.5 * (near_max->y_m - near_min->y_m);
    const double grow_z = near_max->z_m - near_min->z_m;           /* downward only: the top is the sensors' own height */
    return (localization_search_box_t) {
        { fmax(near_min->x_m - grow_x, volume_box->min_corner.x_m), fmax(near_min->y_m - grow_y, volume_box->min_corner.y_m),
          fmax(near_min->z_m - grow_z, volume_box->min_corner.z_m) },
        { fmin(near_max->x_m + grow_x, volume_box->max_corner.x_m), fmin(near_max->y_m + grow_y, volume_box->max_corner.y_m),
          volume_box->max_corner.z_m },
    };
}

/* The tiles, then the surroundings of the near bounds. Returns the region count. */
static size_t search_regions(
    const localization_search_box_t *volume_box,
    const localization_point3d_t *near_min,
    const localization_point3d_t *near_max,
    localization_search_box_t regions[LOCALIZATION_SEARCH_REGION_COUNT]
)
{
    const size_t tiles = localization_search_volume_tiles(volume_box, regions);
    if (tiles == 0U) {
        return 0U;
    }
    regions[tiles] = localization_search_surroundings(volume_box, near_min, near_max);
    return tiles + 1U;
}

static localization_search_box_t box_union(const localization_search_box_t *a, const localization_point3d_t *min_b, const localization_point3d_t *max_b)
{
    localization_search_box_t box = {
        { fmin(a->min_corner.x_m, min_b->x_m), fmin(a->min_corner.y_m, min_b->y_m), fmin(a->min_corner.z_m, min_b->z_m) },
        { fmax(a->max_corner.x_m, max_b->x_m), fmax(a->max_corner.y_m, max_b->y_m), fmax(a->max_corner.z_m, max_b->z_m) },
    };
    return box;
}

static bool planar_box(const localization_search_box_t *box)
{
    return box->min_corner.z_m == box->max_corner.z_m;
}

/* Everything either pass searched; a flat search has no bottom to be stopped by. */
static localization_search_box_t searched_box(
    const localization_search_box_t *volume_box,
    const localization_point3d_t *near_min,
    const localization_point3d_t *near_max
)
{
    localization_search_box_t searched = box_union(volume_box, near_min, near_max);
    if (planar_box(volume_box)) {
        searched.min_corner.z_m = -INFINITY;
    }
    return searched;
}

static void judge_outcome(
    const localization_search_candidate_t *winner,
    double winner_step_m,
    const localization_search_candidates_t *candidates,
    const localization_search_box_t *volume_box,
    const localization_point3d_t *near_min,
    const localization_point3d_t *near_max,
    double significance,
    localization_search_outcome_t *outcome
)
{
    outcome->ambiguous = localization_search_ambiguous(winner, candidates->items, candidates->count, significance, LOCALIZATION_SEARCH_SEPARATION_M);
    const localization_search_box_t searched = searched_box(volume_box, near_min, near_max);
    outcome->at_boundary = winner->valid && localization_search_at_boundary(&searched, &winner->position, 0.5 * winner_step_m);
}

/* The indices of up to `limit` best valid far candidates (index >= 1), best first. */
static size_t best_far(const localization_search_candidates_t *candidates, size_t *order, size_t limit)
{
    size_t count = 0U;
    bool taken[LOCALIZATION_SEARCH_MAX_CANDIDATES] = { false };
    while (count < limit) {
        size_t best = 0U;
        for (size_t i = 1U; i < candidates->count; ++i) {
            if (!taken[i] && candidates->items[i].valid &&
                (best == 0U || candidates->items[i].objective < candidates->items[best].objective)) {
                best = i;
            }
        }
        if (best == 0U) {
            break;
        }
        taken[best] = true;
        order[count++] = best;
    }
    return count;
}

/* The two finer rounds: every tile's minimum, then the best of them once more. */
#define REFINE_ROUNDS 2U

static size_t round_minima(const localization_search_candidates_t *candidates, unsigned round, size_t order[LOCALIZATION_SEARCH_REGION_COUNT],
                           size_t *budget)
{
    const size_t count = best_far(candidates, order, round == 0U ? LOCALIZATION_SEARCH_REGION_COUNT : LOCALIZATION_SEARCH_REFINED_MINIMA);
    *budget = round == 0U
        ? LOCALIZATION_SEARCH_FAR_REFINE_CANDIDATES / LOCALIZATION_SEARCH_REGION_COUNT
        : LOCALIZATION_SEARCH_FAR_POLISH_CANDIDATES / LOCALIZATION_SEARCH_REFINED_MINIMA;
    return count;
}

/* --- the run's deadline ------------------------------------------------------ */

void localization_search_deadline_init(
    localization_search_deadline_t *deadline,
    localization_search_clock_fn now_us,
    int64_t deadline_us,
    int64_t first_unit_estimate_us
)
{
    memset(deadline, 0, sizeof(*deadline));
    deadline->now_us = now_us;
    deadline->deadline_us = deadline_us;
    deadline->unit_us = first_unit_estimate_us > 0 ? first_unit_estimate_us : 0;
}

static bool deadline_applies(const localization_search_deadline_t *deadline)
{
    return deadline != NULL && deadline->now_us != NULL && deadline->deadline_us > 0;
}

bool localization_search_unit_begin(localization_search_deadline_t *deadline)
{
    if (!deadline_applies(deadline)) {
        return true;
    }
    const int64_t now_us = deadline->now_us();
    if (now_us >= deadline->deadline_us || now_us + deadline->unit_us > deadline->deadline_us) {
        return false;
    }
    deadline->started_us = now_us;
    return true;
}

void localization_search_unit_end(localization_search_deadline_t *deadline)
{
    if (!deadline_applies(deadline)) {
        return;
    }
    const int64_t took_us = deadline->now_us() - deadline->started_us;
    /* the caller's estimate gives way to what the units really take: the longest so far */
    if (!deadline->measured || took_us > deadline->unit_us) {
        deadline->unit_us = took_us > 0 ? took_us : 0;
    }
    deadline->measured = true;
}

static esp_err_t stop_for_deadline(localization_search_candidates_t *candidates, localization_search_outcome_t *outcome)
{
    memset(candidates, 0, sizeof(*candidates));
    memset(outcome, 0, sizeof(*outcome));
    outcome->stopped_by_deadline = true;
    return ESP_OK;
}

/* --- traveltime ------------------------------------------------------------ */

static size_t used_observations(const localization_traveltime_pick_t *picks, size_t pick_count, localization_observation_t *out)
{
    size_t used = 0U;
    for (size_t i = 0U; i < pick_count && used < LOCALIZATION_TRAVELTIME_MAX_PICKS; ++i) {
        if (picks[i].weight > 0.0) {
            out[used++] = picks[i].observation;
        }
    }
    return used;
}

static localization_search_candidate_t traveltime_candidate(
    const localization_traveltime_result_t *result,
    const localization_observation_t *observations,
    size_t count,
    const localization_traveltime_config_t *config
)
{
    localization_search_candidate_t candidate = { 0 };
    if (result->status != LOCALIZATION_TRAVELTIME_SOLVED) {
        return candidate;
    }
    candidate.position = result->best_position;
    candidate.objective = localization_search_arrival_chi_square(
        observations, count, &result->best_position, config->propagation_speed_mps, config->timing_uncertainty_us
    );
    candidate.observations = result->picks_used_count;
    candidate.valid = isfinite(candidate.objective);
    return candidate;
}

esp_err_t localization_search_traveltime_far(
    const localization_traveltime_pick_t *picks,
    size_t pick_count,
    const localization_traveltime_search_bounds_t *near_bounds,
    const localization_search_box_t *volume_box,
    const localization_traveltime_config_t *config,
    localization_traveltime_result_t *result,
    localization_search_candidates_t *candidates,
    localization_search_deadline_t *deadline,
    localization_search_outcome_t *outcome
)
{
    if (picks == NULL || near_bounds == NULL || volume_box == NULL || config == NULL || result == NULL || candidates == NULL || outcome == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(candidates, 0, sizeof(*candidates));
    memset(outcome, 0, sizeof(*outcome));
    if (result->status == LOCALIZATION_TRAVELTIME_INSUFFICIENT_PICKS) {
        return ESP_OK;                                             /* no search of any size can run */
    }
    localization_observation_t observations[LOCALIZATION_TRAVELTIME_MAX_PICKS];
    const size_t used = used_observations(picks, pick_count, observations);
    candidates->items[0] = traveltime_candidate(result, observations, used, config);
    candidates->step_m[0] = near_bounds->step_m;
    candidates->count = 1U;

    localization_search_box_t tiles[LOCALIZATION_SEARCH_REGION_COUNT];
    const size_t tile_count = search_regions(volume_box, &near_bounds->min_corner, &near_bounds->max_corner, tiles);
    localization_traveltime_result_t far_results[LOCALIZATION_SEARCH_MAX_CANDIDATES];
    memset(far_results, 0, sizeof(far_results));
    localization_search_box_filter_t filter = { *volume_box, { near_bounds->min_corner, near_bounds->max_corner }, config->candidate_filter };
    localization_traveltime_config_t far_config = *config;
    far_config.retain_surface = false;
    far_config.candidate_filter.allowed = localization_search_admitted_in_box;
    far_config.candidate_filter.context = &filter;

    far_config.max_coarse_candidates = LOCALIZATION_SEARCH_FAR_COARSE_CANDIDATES / LOCALIZATION_SEARCH_REGION_COUNT;
    for (size_t i = 0U; i < tile_count; ++i) {
        const localization_traveltime_search_bounds_t bounds = { tiles[i].min_corner, tiles[i].max_corner, near_bounds->step_m };
        localization_traveltime_result_t *tile_result = &far_results[candidates->count];
        if (!localization_search_unit_begin(deadline)) {
            return stop_for_deadline(candidates, outcome);
        }
        const esp_err_t err = localization_traveltime_search(picks, pick_count, &bounds, &far_config, tile_result);
        localization_search_unit_end(deadline);
        if (err != ESP_OK) {
            return err;
        }
        candidates->items[candidates->count] = traveltime_candidate(tile_result, observations, used, config);
        candidates->step_m[candidates->count] = tile_result->coarse_step_m_used;
        if (candidates->items[candidates->count].valid) {
            ++candidates->count;
        }
    }

    for (unsigned round = 0U; round < REFINE_ROUNDS; ++round) {
        size_t order[LOCALIZATION_SEARCH_REGION_COUNT];
        const size_t refined = round_minima(candidates, round, order, &far_config.max_coarse_candidates);
        for (size_t k = 0U; k < refined; ++k) {
            const size_t index = order[k];
            const localization_search_box_t box = box_around(&candidates->items[index].position, 2.0 * candidates->step_m[index], volume_box);
            const localization_traveltime_search_bounds_t bounds = { box.min_corner, box.max_corner, near_bounds->step_m };
            localization_traveltime_result_t finer;
            memset(&finer, 0, sizeof(finer));
            if (!localization_search_unit_begin(deadline)) {
                return stop_for_deadline(candidates, outcome);
            }
            const esp_err_t err = localization_traveltime_search(picks, pick_count, &bounds, &far_config, &finer);
            localization_search_unit_end(deadline);
            if (err != ESP_OK) {
                return err;
            }
            const localization_search_candidate_t candidate = traveltime_candidate(&finer, observations, used, config);
            if (candidate.valid && candidate.objective < candidates->items[index].objective) {
                candidates->items[index] = candidate;
                candidates->step_m[index] = finer.coarse_step_m_used;
                far_results[index] = finer;
            }
        }
    }
    outcome->far_pass_run = true;

    size_t best = 0U;
    const bool have_far = best_far(candidates, &best, 1U) == 1U;
    size_t winner = 0U;
    if (have_far && localization_search_candidate_replaces(&candidates->items[best], &candidates->items[0], LOCALIZATION_SEARCH_SIGNIFICANT_CHI_SQUARE)) {
        winner = best;
        localization_traveltime_candidate_t *surface = result->surface;   /* the near surface stays the caller's to free */
        const size_t surface_count = result->surface_count;
        *result = far_results[best];
        result->surface = surface;
        result->surface_count = surface_count;
        outcome->from_far_pass = true;
    }
    judge_outcome(&candidates->items[winner], candidates->step_m[winner], candidates, volume_box,
                  &near_bounds->min_corner, &near_bounds->max_corner, LOCALIZATION_SEARCH_SIGNIFICANT_CHI_SQUARE, outcome);
    return ESP_OK;
}

/* --- semblance ------------------------------------------------------------- */

static localization_search_candidate_t semblance_candidate(const localization_semblance_result_t *result, size_t channel_count)
{
    localization_search_candidate_t candidate = { 0 };
    if (!result->found || !isfinite(result->best_semblance)) {
        return candidate;
    }
    candidate.valid = true;
    candidate.position = result->best_position;
    candidate.objective = -result->best_semblance;
    candidate.observations = channel_count;
    return candidate;
}

/* About the 95 % point of chi-square with `dof` degrees of freedom (3.84 at 1, 9.5 at 4). */
static double chi_square_limit(size_t dof)
{
    return fmax(LOCALIZATION_SEARCH_SIGNIFICANT_CHI_SQUARE, (double)dof + 2.0 * sqrt(2.0 * (double)dof));
}

/*
 * The arrival chi-square at `point` under the solver's own travel times: straight rays at its speed, or its travel-time model, whose sensor i is the
 * sensor of arrivals[i]. Infinity where the model does not reach.
 */
static double arrivals_chi_square(
    const localization_observation_t *arrivals,
    size_t count,
    const localization_point3d_t *point,
    const localization_semblance_config_t *config,
    double timing_uncertainty_us
)
{
    if (config->travel_time_model.travel_time == NULL) {
        return localization_search_arrival_chi_square(arrivals, count, point, config->propagation_speed_mps, timing_uncertainty_us);
    }
    if (count < 2U || count > LOCALIZATION_MAX_SENSORS || !(timing_uncertainty_us > 0.0)) {
        return INFINITY;
    }
    double residual[LOCALIZATION_MAX_SENSORS];
    double mean = 0.0;
    for (size_t i = 0U; i < count; ++i) {
        double travel_s = 0.0;
        if (!config->travel_time_model.travel_time(i, point, &travel_s, config->travel_time_model.context) || !isfinite(travel_s)) {
            return INFINITY;
        }
        residual[i] = (double)arrivals[i].arrival_time_us - travel_s * 1.0e6;
        mean += residual[i] / (double)count;
    }
    double chi_square = 0.0;
    for (size_t i = 0U; i < count; ++i) {
        chi_square += ((residual[i] - mean) / timing_uncertainty_us) * ((residual[i] - mean) / timing_uncertainty_us);
    }
    return chi_square;
}

/* The picked arrivals confirm `challenger`: it explains them as a position, and no worse than `holder` does. */
static bool arrivals_allow(
    const localization_observation_t *arrivals,
    size_t arrival_count,
    const localization_semblance_config_t *config,
    double timing_uncertainty_us,
    const localization_search_candidate_t *challenger,
    const localization_search_candidate_t *holder
)
{
    if (arrival_count < 2U) {
        return false;
    }
    const double far_chi = arrivals_chi_square(arrivals, arrival_count, &challenger->position, config, timing_uncertainty_us);
    /* arrivals less the three coordinates and the origin time */
    if (!(far_chi <= chi_square_limit(arrival_count > 5U ? arrival_count - 4U : 1U))) {
        return false;
    }
    if (!holder->valid) {
        return true;
    }
    const double near_chi = arrivals_chi_square(arrivals, arrival_count, &holder->position, config, timing_uncertainty_us);
    return far_chi <= near_chi + LOCALIZATION_SEARCH_SIGNIFICANT_CHI_SQUARE;
}

esp_err_t localization_search_semblance_far(
    const localization_semblance_channel_t *channels,
    size_t channel_count,
    const localization_observation_t *arrivals,
    size_t arrival_count,
    double timing_uncertainty_us,
    const localization_semblance_search_bounds_t *near_bounds,
    const localization_search_box_t *volume_box,
    const localization_semblance_config_t *config,
    localization_semblance_result_t *result,
    localization_search_candidates_t *candidates,
    localization_search_deadline_t *deadline,
    localization_search_outcome_t *outcome
)
{
    if (channels == NULL || (arrivals == NULL && arrival_count > 0U) || near_bounds == NULL || volume_box == NULL || config == NULL ||
        result == NULL || candidates == NULL || outcome == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(candidates, 0, sizeof(*candidates));
    memset(outcome, 0, sizeof(*outcome));
    candidates->items[0] = semblance_candidate(result, channel_count);
    candidates->step_m[0] = near_bounds->step_m;
    candidates->count = 1U;

    localization_search_box_t tiles[LOCALIZATION_SEARCH_REGION_COUNT];
    const size_t tile_count = search_regions(volume_box, &near_bounds->min_corner, &near_bounds->max_corner, tiles);
    localization_semblance_result_t far_results[LOCALIZATION_SEARCH_MAX_CANDIDATES];
    memset(far_results, 0, sizeof(far_results));
    localization_search_box_filter_t filter = { *volume_box, { near_bounds->min_corner, near_bounds->max_corner }, config->candidate_filter };
    localization_semblance_config_t far_config = *config;
    far_config.candidate_filter.allowed = localization_search_admitted_in_box;
    far_config.candidate_filter.context = &filter;

    size_t searched = result->candidates_searched;
    double worst = result->found ? result->worst_semblance : INFINITY;
    far_config.max_coarse_candidates = LOCALIZATION_SEARCH_FAR_COARSE_CANDIDATES / LOCALIZATION_SEARCH_REGION_COUNT;
    for (size_t i = 0U; i < tile_count; ++i) {
        const localization_semblance_search_bounds_t bounds = { tiles[i].min_corner, tiles[i].max_corner, near_bounds->step_m };
        localization_semblance_result_t *tile_result = &far_results[candidates->count];
        if (!localization_search_unit_begin(deadline)) {
            return stop_for_deadline(candidates, outcome);
        }
        const esp_err_t err = localization_semblance_search(channels, channel_count, &bounds, &far_config, tile_result);
        localization_search_unit_end(deadline);
        if (err != ESP_OK) {
            return err;
        }
        searched += tile_result->candidates_searched;
        if (tile_result->found) {
            worst = fmin(worst, tile_result->worst_semblance);
        }
        candidates->items[candidates->count] = semblance_candidate(tile_result, channel_count);
        candidates->step_m[candidates->count] = tile_result->coarse_step_m_used;
        if (candidates->items[candidates->count].valid) {
            ++candidates->count;
        }
    }

    for (unsigned round = 0U; round < REFINE_ROUNDS; ++round) {
        size_t order[LOCALIZATION_SEARCH_REGION_COUNT];
        const size_t refined = round_minima(candidates, round, order, &far_config.max_coarse_candidates);
        for (size_t k = 0U; k < refined; ++k) {
            const size_t index = order[k];
            const localization_search_box_t box = box_around(&candidates->items[index].position, 2.0 * candidates->step_m[index], volume_box);
            const localization_semblance_search_bounds_t bounds = { box.min_corner, box.max_corner, near_bounds->step_m };
            localization_semblance_result_t finer;
            memset(&finer, 0, sizeof(finer));
            if (!localization_search_unit_begin(deadline)) {
                return stop_for_deadline(candidates, outcome);
            }
            const esp_err_t err = localization_semblance_search(channels, channel_count, &bounds, &far_config, &finer);
            localization_search_unit_end(deadline);
            if (err != ESP_OK) {
                return err;
            }
            searched += finer.candidates_searched;
            const localization_search_candidate_t candidate = semblance_candidate(&finer, channel_count);
            if (candidate.valid && candidate.objective < candidates->items[index].objective) {
                candidates->items[index] = candidate;
                candidates->step_m[index] = finer.coarse_step_m_used;
                far_results[index] = finer;
            }
        }
    }
    outcome->far_pass_run = true;

    size_t best = 0U;
    const bool have_far = best_far(candidates, &best, 1U) == 1U;
    size_t winner = 0U;
    const localization_search_box_t searched_all = searched_box(volume_box, &near_bounds->min_corner, &near_bounds->max_corner);
    if (have_far &&
        localization_search_candidate_replaces(&candidates->items[best], &candidates->items[0], LOCALIZATION_SEARCH_SEMBLANCE_SIGNIFICANCE) &&
        !localization_search_at_boundary(&searched_all, &candidates->items[best].position, 0.5 * candidates->step_m[best]) &&
        arrivals_allow(arrivals, arrival_count, config, timing_uncertainty_us, &candidates->items[best], &candidates->items[0])) {
        winner = best;
        *result = far_results[best];
        outcome->from_far_pass = true;
    }
    result->candidates_searched = searched;
    if (isfinite(worst)) {
        result->worst_semblance = worst;
    }
    judge_outcome(&candidates->items[winner], candidates->step_m[winner], candidates, volume_box,
                  &near_bounds->min_corner, &near_bounds->max_corner, LOCALIZATION_SEARCH_SEMBLANCE_SIGNIFICANCE, outcome);
    return ESP_OK;
}

/* --- solvers that seed and then refine --------------------------------------- */

size_t localization_search_shell_regions(
    const localization_search_box_t *volume_box,
    const localization_point3d_t *near_min,
    const localization_point3d_t *near_max,
    localization_search_box_t regions[LOCALIZATION_SEARCH_SHELL_REGIONS]
)
{
    if (volume_box == NULL || near_min == NULL || near_max == NULL || regions == NULL) {
        return 0U;
    }
    const localization_point3d_t low = volume_box->min_corner, high = volume_box->max_corner;
    const double x0 = fmin(fmax(near_min->x_m, low.x_m), high.x_m), x1 = fmax(fmin(near_max->x_m, high.x_m), low.x_m);
    const double y0 = fmin(fmax(near_min->y_m, low.y_m), high.y_m), y1 = fmax(fmin(near_max->y_m, high.y_m), low.y_m);
    const double z0 = fmin(fmax(near_min->z_m, low.z_m), high.z_m);
    const localization_search_box_t shell[LOCALIZATION_SEARCH_SHELL_REGIONS] = {
        { low, { x0, high.y_m, high.z_m } },
        { { x1, low.y_m, low.z_m }, high },
        { { x0, low.y_m, low.z_m }, { x1, y0, high.z_m } },
        { { x0, y1, low.z_m }, { x1, high.y_m, high.z_m } },
        { { x0, y0, low.z_m }, { x1, y1, z0 } },
    };
    size_t count = 0U;
    for (size_t i = 0U; i < LOCALIZATION_SEARCH_SHELL_REGIONS; ++i) {
        const bool flat = planar_box(volume_box);
        if (shell[i].max_corner.x_m - shell[i].min_corner.x_m > 1.0e-6 && shell[i].max_corner.y_m - shell[i].min_corner.y_m > 1.0e-6 &&
            (flat ? i != LOCALIZATION_SEARCH_SHELL_REGIONS - 1U : shell[i].max_corner.z_m - shell[i].min_corner.z_m > 1.0e-6)) {
            regions[count++] = shell[i];
        }
    }
    return count;
}

esp_err_t localization_search_shell_far(
    const localization_extended_bounds_t *near_bounds,
    const localization_search_box_t *volume_box,
    localization_search_region_solver_t solve,
    void *context,
    const localization_search_candidate_t *near_candidate,
    void *result,
    void *scratch,
    void *best,
    size_t result_size,
    localization_search_candidates_t *candidates,
    localization_search_deadline_t *deadline,
    localization_search_outcome_t *outcome
)
{
    if (near_bounds == NULL || volume_box == NULL || solve == NULL || near_candidate == NULL || result == NULL || scratch == NULL ||
        best == NULL || result_size == 0U || candidates == NULL || outcome == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(candidates, 0, sizeof(*candidates));
    memset(outcome, 0, sizeof(*outcome));
    candidates->items[0] = *near_candidate;
    candidates->step_m[0] = near_bounds->step_m;
    candidates->count = 1U;

    localization_search_box_t regions[LOCALIZATION_SEARCH_SHELL_REGIONS];
    const size_t region_count = localization_search_shell_regions(volume_box, &near_bounds->min_corner, &near_bounds->max_corner, regions);
    size_t far_best = 0U;
    for (size_t i = 0U; i < region_count; ++i) {
        const localization_extended_bounds_t bounds = { regions[i].min_corner, regions[i].max_corner, near_bounds->step_m };
        localization_search_candidate_t candidate = { 0 };
        if (!localization_search_unit_begin(deadline)) {
            return stop_for_deadline(candidates, outcome);
        }
        const esp_err_t err = solve(&bounds, context, scratch, &candidate);
        localization_search_unit_end(deadline);
        if (err != ESP_OK) {
            return err;
        }
        if (!candidate.valid || !isfinite(candidate.objective)) {
            continue;
        }
        const size_t index = candidates->count++;
        candidates->items[index] = candidate;
        candidates->step_m[index] = near_bounds->step_m;
        /* more observations explained first, then the better fit */
        if (far_best == 0U || candidate.observations > candidates->items[far_best].observations ||
            (candidate.observations == candidates->items[far_best].observations && candidate.objective < candidates->items[far_best].objective)) {
            far_best = index;
            memcpy(best, scratch, result_size);
        }
    }
    outcome->far_pass_run = true;

    size_t winner = 0U;
    if (far_best != 0U && localization_search_candidate_replaces(
            &candidates->items[far_best], &candidates->items[0], LOCALIZATION_SEARCH_SIGNIFICANT_CHI_SQUARE)) {
        winner = far_best;
        memcpy(result, best, result_size);
        outcome->from_far_pass = true;
    }
    judge_outcome(&candidates->items[winner], candidates->step_m[winner], candidates, volume_box,
                  &near_bounds->min_corner, &near_bounds->max_corner, LOCALIZATION_SEARCH_SIGNIFICANT_CHI_SQUARE, outcome);
    return ESP_OK;
}

size_t localization_search_judge_set(
    localization_search_candidates_t *candidates,
    const localization_search_box_t *volume_box,
    const localization_point3d_t *near_min,
    const localization_point3d_t *near_max,
    localization_search_outcome_t *outcome
)
{
    if (candidates == NULL || candidates->count == 0U || candidates->count > LOCALIZATION_SEARCH_MAX_CANDIDATES || volume_box == NULL ||
        near_min == NULL || near_max == NULL || outcome == NULL) {
        return 0U;
    }
    memset(outcome, 0, sizeof(*outcome));
    size_t far_best = 0U;
    for (size_t i = 1U; i < candidates->count; ++i) {
        const localization_search_candidate_t *candidate = &candidates->items[i];
        if (candidate->valid && (far_best == 0U || candidate->observations > candidates->items[far_best].observations ||
                (candidate->observations == candidates->items[far_best].observations &&
                 candidate->objective < candidates->items[far_best].objective))) {
            far_best = i;
        }
    }
    outcome->far_pass_run = true;
    size_t winner = 0U;
    if (far_best != 0U && localization_search_candidate_replaces(
            &candidates->items[far_best], &candidates->items[0], LOCALIZATION_SEARCH_SIGNIFICANT_CHI_SQUARE)) {
        winner = far_best;
        outcome->from_far_pass = true;
    }
    judge_outcome(&candidates->items[winner], candidates->step_m[winner], candidates, volume_box, near_min, near_max,
                  LOCALIZATION_SEARCH_SIGNIFICANT_CHI_SQUARE, outcome);
    return winner;
}

bool localization_search_judge_pair(
    const localization_search_candidate_t *near_candidate,
    const localization_search_candidate_t *far_candidate,
    const localization_search_box_t *volume_box,
    const localization_point3d_t *near_min,
    const localization_point3d_t *near_max,
    double step_m,
    localization_search_candidates_t *candidates,
    localization_search_outcome_t *outcome
)
{
    if (near_candidate == NULL || far_candidate == NULL || volume_box == NULL || near_min == NULL || near_max == NULL ||
        candidates == NULL || outcome == NULL) {
        return false;
    }
    memset(candidates, 0, sizeof(*candidates));
    memset(outcome, 0, sizeof(*outcome));
    candidates->items[0] = *near_candidate;
    candidates->items[1] = *far_candidate;
    candidates->step_m[0] = candidates->step_m[1] = step_m;
    candidates->count = 2U;
    outcome->far_pass_run = true;
    const bool replaces = localization_search_candidate_replaces(far_candidate, near_candidate, LOCALIZATION_SEARCH_SIGNIFICANT_CHI_SQUARE);
    outcome->from_far_pass = replaces;
    judge_outcome(replaces ? far_candidate : near_candidate, step_m, candidates, volume_box, near_min, near_max,
                  LOCALIZATION_SEARCH_SIGNIFICANT_CHI_SQUARE, outcome);
    return replaces;
}

/* --- Bayesian posterior ----------------------------------------------------- */

/* The competing local posterior around `centre`, at least LOCALIZATION_SEARCH_BAYES_HALF_BOX_M and two of the mass cells each way. */
static localization_extended_bounds_t competing_bounds(
    const localization_point3d_t *centre,
    double cell_m,
    const localization_search_box_t *domain,
    double step_m
)
{
    const localization_search_box_t box = box_around(centre, fmax(LOCALIZATION_SEARCH_BAYES_HALF_BOX_M, 2.0 * cell_m), domain);
    return (localization_extended_bounds_t) { box.min_corner, box.max_corner, step_m };
}

/* The root mean square distance from `about` along one axis of a distribution with this mean and standard deviation. */
static double spread_about(double mean, double deviation, double about)
{
    return sqrt(deviation * deviation + (mean - about) * (mean - about));
}

/* The reported posterior does not hold the credible level alone: its region and spread grow to those of the whole posterior. */
static void widen_to_posterior(localization_bayes_result_t *into, const localization_bayes_mass_t *mass)
{
    const localization_search_box_t own = { into->credible_min, into->credible_max };
    const localization_search_box_t both = box_union(&own, &mass->credible_min, &mass->credible_max);
    into->credible_min = both.min_corner;
    into->credible_max = both.max_corner;
    into->credible_volume_m3 = fmax(into->credible_volume_m3, mass->credible_volume_m3);
    into->credible_area_m2 = fmax(into->credible_area_m2, mass->credible_area_m2);
    into->std_m.x_m = fmax(into->std_m.x_m, spread_about(mass->mean_position.x_m, mass->std_m.x_m, into->map_position.x_m));
    into->std_m.y_m = fmax(into->std_m.y_m, spread_about(mass->mean_position.y_m, mass->std_m.y_m, into->map_position.y_m));
    if (!into->planar) {
        into->std_m.z_m = fmax(into->std_m.z_m, spread_about(mass->mean_position.z_m, mass->std_m.z_m, into->map_position.z_m));
    }
}

esp_err_t localization_search_bayes_far(
    const localization_bayes_pick_t *picks,
    size_t pick_count,
    const localization_extended_bounds_t *near_bounds,
    const localization_search_box_t *volume_box,
    const localization_bayes_config_t *config,
    localization_bayes_result_t *result,
    localization_bayes_result_t *scratch,
    localization_search_deadline_t *deadline,
    localization_search_outcome_t *outcome
)
{
    return localization_search_bayes_far_local(picks, pick_count, near_bounds, volume_box, config, NULL, NULL, result, scratch, deadline, outcome);
}

esp_err_t localization_search_bayes_far_local(
    const localization_bayes_pick_t *picks,
    size_t pick_count,
    const localization_extended_bounds_t *near_bounds,
    const localization_search_box_t *volume_box,
    const localization_bayes_config_t *config,
    localization_search_bayes_local_fn local,
    void *local_context,
    localization_bayes_result_t *result,
    localization_bayes_result_t *scratch,
    localization_search_deadline_t *deadline,
    localization_search_outcome_t *outcome
)
{
    if (picks == NULL || near_bounds == NULL || volume_box == NULL || config == NULL || result == NULL || scratch == NULL || outcome == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(outcome, 0, sizeof(*outcome));
    if (result->status == LOCALIZATION_BAYES_INSUFFICIENT_PICKS) {
        return ESP_OK;
    }
    const bool near_solved = result->status == LOCALIZATION_BAYES_SOLVED;
    const double level = near_solved ? result->credible_level : (config->credible_level > 0.0 ? config->credible_level : 0.9);
    /* one domain for both passes: everything the near search or the volume covers, under one uniform prior */
    const localization_search_box_t domain = box_union(volume_box, &near_bounds->min_corner, &near_bounds->max_corner);
    const localization_extended_bounds_t domain_bounds = { domain.min_corner, domain.max_corner, near_bounds->step_m };
    localization_bayes_region_t regions[2] = { { near_bounds->min_corner, near_bounds->max_corner } };
    const double near_inflation = near_solved && result->sigma_inflation >= 1.0 ? result->sigma_inflation : 1.0;

    localization_bayes_mass_t mass;
    if (!localization_search_unit_begin(deadline)) {
        outcome->stopped_by_deadline = true;
        return ESP_OK;
    }
    esp_err_t err = localization_bayes_integrate_mass(
        picks, pick_count, &domain_bounds, config, near_inflation, regions, 1U, 0.0, LOCALIZATION_SEARCH_BAYES_MASS_EVALUATIONS, &mass
    );
    localization_search_unit_end(deadline);
    if (err != ESP_OK) {
        return err == ESP_ERR_NOT_FOUND ? ESP_OK : err;
    }

    bool far_solved = false;
    double inflation = near_inflation;
    size_t region_count = 1U;
    if (mass.has_densest_outside) {
        const localization_extended_bounds_t bounds =
            competing_bounds(&mass.densest_outside, mass.densest_outside_cell_m, &domain, near_bounds->step_m);
        if (!localization_search_unit_begin(deadline)) {
            outcome->stopped_by_deadline = true;
            return ESP_OK;
        }
        /* the competing place on a finer model of its own where there is one; the mass below stays on one model for the whole domain */
        const localization_search_box_t competing = { bounds.min_corner, bounds.max_corner };
        const localization_bayes_config_t *finer = local != NULL ? local(&competing, local_context) : NULL;
        err = localization_bayes_locate(picks, pick_count, &bounds, finer != NULL ? finer : config, scratch);
        localization_search_unit_end(deadline);
        if (err != ESP_OK) {
            return err;
        }
        far_solved = scratch->status == LOCALIZATION_BAYES_SOLVED;
        regions[1] = (localization_bayes_region_t) { bounds.min_corner, bounds.max_corner };
        region_count = 2U;
        if (far_solved && scratch->sigma_inflation >= 1.0) {
            /* the same sigmas everywhere: those the best-fitting place needs */
            inflation = near_solved ? fmin(near_inflation, scratch->sigma_inflation) : scratch->sigma_inflation;
        }
        if (!localization_search_unit_begin(deadline)) {
            outcome->stopped_by_deadline = true;
            return ESP_OK;
        }
        err = localization_bayes_integrate_mass(
            picks, pick_count, &domain_bounds, config, inflation, regions, region_count, 0.0, LOCALIZATION_SEARCH_BAYES_MASS_EVALUATIONS, &mass
        );
        localization_search_unit_end(deadline);
        if (err != ESP_OK) {
            return err == ESP_ERR_NOT_FOUND ? ESP_OK : err;
        }
    }

    localization_search_box_t searched = domain;
    if (planar_box(volume_box)) {
        searched.min_corner.z_m = -INFINITY;
    }
    /* the competing posterior ends inside the volume: its mass is the data's, not the volume's reach */
    const bool far_enclosed = far_solved &&
        !localization_search_at_boundary(&searched, &scratch->credible_min, scratch->cell_m) &&
        !localization_search_at_boundary(&searched, &scratch->credible_max, scratch->cell_m);
    const double near_share = mass.region_share[0];
    const double far_share = region_count > 1U ? mass.region_share[1] : 0.0;
    /* the near answer stays while the data leave it plausible; a far place replaces it only when they all but rule it out */
    const bool far_wins = far_solved && (!near_solved || (far_enclosed && far_share > near_share && near_share < 1.0 - level));
    if (far_wins) {
        const size_t cells = result->cells_evaluated + scratch->cells_evaluated;
        *result = *scratch;
        result->cells_evaluated = cells;
        outcome->from_far_pass = true;
    }
    outcome->far_pass_run = true;
    if (!near_solved && !far_wins) {
        return ESP_OK;
    }
    outcome->probability = far_wins ? far_share : near_share;
    outcome->ambiguous = outcome->probability < level;
    if (outcome->ambiguous) {
        widen_to_posterior(result, &mass);
    }
    outcome->at_boundary = localization_search_at_boundary(&searched, &result->map_position, 0.5 * result->cell_m);
    return ESP_OK;
}

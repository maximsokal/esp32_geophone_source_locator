#include "localization_search_refine.h"

#include <math.h>
#include <string.h>

static void box_axes(const localization_search_box_t *box, double low[3], double high[3])
{
    low[0] = box->min_corner.x_m;
    low[1] = box->min_corner.y_m;
    low[2] = box->min_corner.z_m;
    high[0] = box->max_corner.x_m;
    high[1] = box->max_corner.y_m;
    high[2] = box->max_corner.z_m;
}

static localization_search_box_t box_from(const double low[3], const double high[3])
{
    return (localization_search_box_t) { { low[0], low[1], low[2] }, { high[0], high[1], high[2] } };
}

static double distance_of(const localization_point3d_t *a, const localization_point3d_t *b)
{
    const double dx = a->x_m - b->x_m, dy = a->y_m - b->y_m, dz = a->z_m - b->z_m;
    return sqrt(dx * dx + dy * dy + dz * dz);
}

static localization_search_box_t box_together(const localization_search_box_t *a, const localization_point3d_t *min_b, const localization_point3d_t *max_b)
{
    return (localization_search_box_t) {
        { fmin(a->min_corner.x_m, min_b->x_m), fmin(a->min_corner.y_m, min_b->y_m), fmin(a->min_corner.z_m, min_b->z_m) },
        { fmax(a->max_corner.x_m, max_b->x_m), fmax(a->max_corner.y_m, max_b->y_m), fmax(a->max_corner.z_m, max_b->z_m) },
    };
}

/* `half` each way from `centre`, within `limit`. */
static localization_search_box_t window_around(const localization_point3d_t *centre, double half, const localization_search_box_t *limit)
{
    return (localization_search_box_t) {
        { fmax(centre->x_m - half, limit->min_corner.x_m), fmax(centre->y_m - half, limit->min_corner.y_m),
          fmax(centre->z_m - half, limit->min_corner.z_m) },
        { fmin(centre->x_m + half, limit->max_corner.x_m), fmin(centre->y_m + half, limit->max_corner.y_m),
          fmin(centre->z_m + half, limit->max_corner.z_m) },
    };
}

static bool box_covers(const localization_search_box_t *outer, const localization_search_box_t *inner)
{
    double outer_low[3], outer_high[3], inner_low[3], inner_high[3];
    box_axes(outer, outer_low, outer_high);
    box_axes(inner, inner_low, inner_high);
    for (int axis = 0; axis < 3; ++axis) {
        if (inner_low[axis] < outer_low[axis] - 1.0e-9 || inner_high[axis] > outer_high[axis] + 1.0e-9) {
            return false;
        }
    }
    return true;
}

/* Volume, or the area of a flat box. */
static double box_measure(const localization_search_box_t *box)
{
    double low[3], high[3];
    box_axes(box, low, high);
    double measure = 1.0;
    for (int axis = 0; axis < 3; ++axis) {
        if (high[axis] > low[axis]) {
            measure *= high[axis] - low[axis];
        }
    }
    return measure;
}

bool localization_search_detour_domain(
    const localization_point3d_t *sensors,
    const double *max_path_m,
    size_t count,
    const localization_search_box_t *window,
    const localization_search_box_t *limit,
    localization_search_box_t *out
)
{
    if (sensors == NULL || max_path_m == NULL || count == 0U || window == NULL || limit == NULL || out == NULL) {
        return false;
    }
    double low[3], high[3];
    box_axes(window, low, high);
    const localization_point3d_t centre = {
        0.5 * (window->min_corner.x_m + window->max_corner.x_m),
        0.5 * (window->min_corner.y_m + window->max_corner.y_m),
        0.5 * (window->min_corner.z_m + window->max_corner.z_m),
    };
    const double radius = distance_of(&centre, &window->max_corner);
    for (size_t i = 0U; i < count; ++i) {
        const double apart = distance_of(&sensors[i], &centre);
        if (!isfinite(apart) || !isfinite(max_path_m[i])) {
            return false;
        }
        /* a path to any point of the window and on to its centre is at most max_path + radius long */
        const double length = fmax(max_path_m[i] + radius, apart);
        const double major = 0.5 * length;
        const double minor_squared = fmax(0.0, major * major - 0.25 * apart * apart);
        const double sensor[3] = { sensors[i].x_m, sensors[i].y_m, sensors[i].z_m };
        const double middle[3] = { centre.x_m, centre.y_m, centre.z_m };
        for (int axis = 0; axis < 3; ++axis) {
            const double along = apart > 1.0e-9 ? (middle[axis] - sensor[axis]) / apart : 0.0;
            const double half = sqrt(major * major * along * along + minor_squared * (1.0 - along * along));
            const double between = 0.5 * (middle[axis] + sensor[axis]);
            low[axis] = fmin(low[axis], between - half);
            high[axis] = fmax(high[axis], between + half);
        }
    }
    double limit_low[3], limit_high[3];
    box_axes(limit, limit_low, limit_high);
    for (int axis = 0; axis < 3; ++axis) {
        low[axis] = fmax(low[axis], limit_low[axis]);
        high[axis] = fmin(high[axis], limit_high[axis]);
        if (low[axis] > high[axis]) {
            return false;
        }
    }
    *out = box_from(low, high);
    return true;
}

double localization_search_grid_sigma_us(double timing_uncertainty_us, double near_cell_m, double far_cell_m, double velocity_mps)
{
    const double cell = fmax(near_cell_m, far_cell_m);
    /* a cell centre stands for sources anywhere in the cell: a spread of cell / sqrt(6) along a path */
    const double lattice_us = cell > 0.0 && velocity_mps > 0.0 && isfinite(velocity_mps) ? cell / (velocity_mps * sqrt(6.0)) * 1.0e6 : 0.0;
    return hypot(timing_uncertainty_us, lattice_us);
}

static localization_search_candidate_t grid_candidate(bool solved, localization_point3d_t position, double rms_us, double sigma_us, size_t picks)
{
    const double chi_square = (double)picks * (rms_us / sigma_us) * (rms_us / sigma_us);
    return (localization_search_candidate_t) { solved && isfinite(chi_square), position, chi_square, picks };
}

static esp_err_t stopped(localization_search_candidates_t *candidates, localization_search_outcome_t *outcome)
{
    memset(candidates, 0, sizeof(*candidates));
    memset(outcome, 0, sizeof(*outcome));
    outcome->stopped_by_deadline = true;
    return ESP_OK;
}


/* ---- SUEA ------------------------------------------------------------ */

static esp_err_t suea_solve(
    const localization_search_suea_problem_t *problem,
    const localization_search_box_t *box,
    const localization_suea_config_t *config,
    localization_suea_grid_t *grid,
    localization_suea_result_t *result
)
{
    esp_err_t err = localization_suea_grid_init(grid, &box->min_corner, &box->max_corner, problem->step_m, 0U);
    if (err != ESP_OK) {
        return err;
    }
    if (problem->classify != NULL) {
        localization_suea_grid_classify(grid, problem->classify, problem->classify_context);
    }
    err = localization_suea_locate(grid, problem->picks, problem->pick_count, config, result);
    localization_suea_grid_free(grid);
    return err;
}

/*
 * One coarse place searched again on a finer lattice that holds every path to its window (see the header): `finalist` is the finer solution, or the
 * coarse one when none could be trusted. `*stopped_out` when the deadline came first.
 */
static esp_err_t suea_refine(
    const localization_search_suea_problem_t *problem,
    const localization_suea_result_t *coarse,
    const localization_search_box_t *volume_box,
    const localization_point3d_t *near_min,
    const localization_point3d_t *near_max,
    const localization_search_box_t *domain,
    localization_search_suea_scratch_t *scratch,
    localization_suea_result_t *finalist,
    localization_search_deadline_t *deadline,
    bool *stopped_out
)
{
    *finalist = *coarse;
    const double coarse_cell = coarse->cell_m_used;
    const localization_search_box_t window = window_around(&coarse->best_position, LOCALIZATION_SEARCH_WINDOW_CELLS * coarse_cell, volume_box);
    localization_search_box_filter_t window_filter = { window, { *near_min, *near_max }, problem->config->candidate_filter };
    localization_suea_config_t config = *problem->config;
    config.candidate_filter.allowed = localization_search_admitted_in_box;
    config.candidate_filter.context = &window_filter;

    localization_point3d_t sensors[LOCALIZATION_SUEA_MAX_SENSORS];
    double reach[LOCALIZATION_SUEA_MAX_SENSORS];
    size_t pick_of[LOCALIZATION_SUEA_MAX_SENSORS];
    size_t used = 0U;
    for (size_t i = 0U; i < problem->pick_count; ++i) {
        if ((coarse->pick_mask_used & (1U << i)) == 0U) {
            continue;
        }
        sensors[used] = problem->picks[i].sensor_position;
        reach[used] = fmax(coarse->path_length_m[i], distance_of(&sensors[used], &coarse->best_position)) *
            LOCALIZATION_SEARCH_DETOUR_SLACK + coarse_cell;
        pick_of[used++] = i;
    }
    for (unsigned round = 0U; round < LOCALIZATION_SEARCH_DETOUR_ROUNDS; ++round) {
        localization_search_box_t box;
        if (!localization_search_detour_domain(sensors, reach, used, &window, domain, &box)) {
            break;
        }
        if (!localization_search_unit_begin(deadline)) {
            *stopped_out = true;
            return ESP_OK;
        }
        const esp_err_t err = suea_solve(problem, &box, &config, &scratch->grid, &scratch->fine);
        localization_search_unit_end(deadline);
        if (err != ESP_OK) {
            return err;
        }
        const bool whole = box_covers(&box, domain);
        if (scratch->fine.status == LOCALIZATION_SUEA_SOLVED && scratch->fine.picks_used_count >= coarse->picks_used_count) {
            bool grew = false;
            for (size_t k = 0U; k < used; ++k) {
                const double length = scratch->fine.path_length_m[pick_of[k]];
                if (length > reach[k] + scratch->fine.cell_m_used) {
                    reach[k] = length * LOCALIZATION_SEARCH_DETOUR_SLACK + coarse_cell;
                    grew = true;
                }
            }
            if (!grew || whole) {
                *finalist = scratch->fine;
                break;
            }
        } else if (whole) {
            break;
        } else {
            for (size_t k = 0U; k < used; ++k) {
                reach[k] *= 1.5;                           /* a sensor was cut off: the way to it lies further out */
            }
        }
    }
    return ESP_OK;
}

esp_err_t localization_search_suea_far(
    const localization_search_suea_problem_t *problem,
    const localization_search_box_t *volume_box,
    const localization_point3d_t *near_min,
    const localization_point3d_t *near_max,
    double near_cell_m,
    localization_suea_result_t *result,
    localization_search_suea_scratch_t *scratch,
    localization_search_candidates_t *candidates,
    localization_search_deadline_t *deadline,
    localization_search_outcome_t *outcome
)
{
    if (problem == NULL || problem->picks == NULL || problem->config == NULL || problem->pick_count == 0U ||
        problem->pick_count > LOCALIZATION_SUEA_MAX_SENSORS || volume_box == NULL || near_min == NULL || near_max == NULL || result == NULL ||
        scratch == NULL || candidates == NULL || outcome == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(candidates, 0, sizeof(*candidates));
    memset(outcome, 0, sizeof(*outcome));
    if (result->status == LOCALIZATION_SUEA_INSUFFICIENT_PICKS) {
        return ESP_OK;
    }
    const localization_search_box_t domain = box_together(volume_box, near_min, near_max);
    const localization_search_box_t around = localization_search_surroundings(volume_box, near_min, near_max);
    const localization_search_box_t seed_lattice[LOCALIZATION_SEARCH_SEEDS] = { domain, box_together(&around, near_min, near_max) };
    const localization_search_box_t seed_box[LOCALIZATION_SEARCH_SEEDS] = { *volume_box, around };
    size_t finalists = 0U;
    for (size_t seed = 0U; seed < LOCALIZATION_SEARCH_SEEDS; ++seed) {
        localization_suea_result_t *coarse = &scratch->coarse[seed];
        localization_search_box_filter_t filter = { seed_box[seed], { *near_min, *near_max }, problem->config->candidate_filter };
        localization_suea_config_t config = *problem->config;
        config.candidate_filter.allowed = localization_search_admitted_in_box;
        config.candidate_filter.context = &filter;
        if (!localization_search_unit_begin(deadline)) {
            return stopped(candidates, outcome);
        }
        esp_err_t err = suea_solve(problem, &seed_lattice[seed], &config, &scratch->grid, coarse);
        localization_search_unit_end(deadline);
        if (err != ESP_OK) {
            return err;
        }
        if (coarse->status != LOCALIZATION_SUEA_SOLVED) {
            continue;
        }
        /* the same place as the other seed's: one refinement tells both */
        if (finalists > 0U && distance_of(&coarse->best_position, &scratch->coarse[0].best_position) <=
                                  LOCALIZATION_SEARCH_WINDOW_CELLS * coarse->cell_m_used) {
            continue;
        }
        bool no_time = false;
        err = suea_refine(problem, coarse, volume_box, near_min, near_max, &domain, scratch, &scratch->finalist[finalists], deadline,
                          &no_time);
        if (err != ESP_OK) {
            return err;
        }
        if (no_time) {
            return stopped(candidates, outcome);
        }
        ++finalists;
    }

    /* one sigma for all: the coarsest lattice among those compared */
    double coarsest = 0.0;
    for (size_t k = 0U; k < finalists; ++k) {
        coarsest = fmax(coarsest, scratch->finalist[k].cell_m_used);
    }
    const double velocity = result->status == LOCALIZATION_SUEA_SOLVED ? result->velocity_mps
        : (finalists > 0U ? scratch->finalist[0].velocity_mps : 0.0);
    const double sigma = localization_search_grid_sigma_us(problem->config->timing_uncertainty_us, near_cell_m, coarsest, velocity);
    candidates->items[0] = grid_candidate(
        result->status == LOCALIZATION_SUEA_SOLVED, result->best_position, result->best_residual_rms_us, sigma, result->picks_used_count);
    candidates->step_m[0] = near_cell_m;
    candidates->count = 1U;
    for (size_t k = 0U; k < finalists; ++k) {
        const localization_suea_result_t *far = &scratch->finalist[k];
        candidates->items[candidates->count] = grid_candidate(true, far->best_position, far->best_residual_rms_us, sigma, far->picks_used_count);
        candidates->step_m[candidates->count++] = far->cell_m_used;
    }
    const size_t winner = localization_search_judge_set(candidates, volume_box, near_min, near_max, outcome);
    if (winner > 0U) {
        *result = scratch->finalist[winner - 1U];
    }
    return ESP_OK;
}


/* ---- Eikonal --------------------------------------------------------- */

localization_search_box_t localization_search_eikonal_domain(
    const localization_search_box_t *volume_box,
    const localization_point3d_t *near_min,
    const localization_point3d_t *near_max
)
{
    return box_together(volume_box, near_min, near_max);
}

void localization_search_eikonal_cache_free(localization_search_eikonal_cache_t *cache)
{
    if (cache == NULL) {
        return;
    }
    if (cache->coarse_ready) {
        localization_eikonal_fields_free(&cache->coarse_fields);
        localization_eikonal_model_free(&cache->coarse_model);
    }
    if (cache->local_ready) {
        localization_eikonal_fields_free(&cache->local_fields);
        localization_eikonal_model_free(&cache->local_model);
    }
    memset(cache, 0, sizeof(*cache));
}

typedef struct
{
    const localization_search_eikonal_field_t *field;
    double cell_m;

} lattice_velocity_t;

static double lattice_velocity(const localization_point3d_t *point, void *context)
{
    const lattice_velocity_t *lattice = (const lattice_velocity_t *)context;
    return lattice->field->velocity(point, lattice->cell_m, lattice->field->velocity_context);
}

static esp_err_t build_lattice(
    const localization_search_eikonal_field_t *field,
    const localization_search_box_t *box,
    localization_eikonal_model_t *model,
    localization_eikonal_fields_t *fields
)
{
    esp_err_t err = localization_eikonal_model_init(model, &box->min_corner, &box->max_corner, field->step_m, field->max_nodes, field->velocity_mps);
    if (err != ESP_OK) {
        return err;
    }
    if (field->velocity != NULL) {
        lattice_velocity_t lattice = { field, model->cell_m };
        localization_eikonal_model_assign(model, lattice_velocity, &lattice);
    }
    err = localization_eikonal_fields_compute(model, field->sensors, field->sensor_count, fields);
    if (err != ESP_OK) {
        localization_eikonal_model_free(model);
    }
    return err;
}

esp_err_t localization_search_eikonal_coarse(const localization_search_eikonal_field_t *field, localization_search_eikonal_cache_t *cache)
{
    if (field == NULL || cache == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (cache->coarse_ready) {
        return ESP_OK;
    }
    const esp_err_t err = build_lattice(field, &field->domain, &cache->coarse_model, &cache->coarse_fields);
    if (err == ESP_OK) {
        cache->coarse_ready = true;
        ++cache->lattices_computed;
    }
    return err;
}

esp_err_t localization_search_eikonal_local(
    const localization_search_eikonal_field_t *field,
    localization_search_eikonal_cache_t *cache,
    const localization_search_box_t *box
)
{
    if (field == NULL || cache == NULL || box == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    /* a kept lattice much wider than the box would be much coarser than a new one */
    if (cache->local_ready && box_covers(&cache->local_box, box) && box_measure(&cache->local_box) <= 2.0 * box_measure(box)) {
        return ESP_OK;
    }
    if (cache->local_ready) {
        localization_eikonal_fields_free(&cache->local_fields);
        localization_eikonal_model_free(&cache->local_model);
        cache->local_ready = false;
    }
    const esp_err_t err = build_lattice(field, box, &cache->local_model, &cache->local_fields);
    if (err == ESP_OK) {
        cache->local_ready = true;
        cache->local_box = *box;
        ++cache->lattices_computed;
    }
    return err;
}

/* The path length from sensor i to `point` on a lattice of this field: all passable material has one velocity. INFINITY when unreached. */
static double lattice_path_m(
    const localization_search_eikonal_field_t *field,
    const localization_eikonal_model_t *model,
    const localization_eikonal_fields_t *fields,
    size_t i,
    const localization_point3d_t *point
)
{
    const double seconds = localization_eikonal_time_at(model, fields->fields[i], point);
    return isfinite(seconds) ? seconds * field->velocity_mps : INFINITY;
}

static double reach_for(double path_m, const localization_point3d_t *sensor, const localization_point3d_t *place, double coarse_cell_m)
{
    const double straight = distance_of(sensor, place);
    /* unreached on the coarse lattice: allow a long way round rather than none */
    const double length = isfinite(path_m) ? fmax(path_m, straight) : 1.5 * straight;
    return length * LOCALIZATION_SEARCH_DETOUR_SLACK + coarse_cell_m;
}

bool localization_search_eikonal_window_domain(
    const localization_search_eikonal_field_t *field,
    const localization_search_eikonal_cache_t *cache,
    const localization_point3d_t *place,
    const localization_search_box_t *window,
    localization_search_box_t *out
)
{
    if (field == NULL || cache == NULL || !cache->coarse_ready || place == NULL || field->sensor_count > LOCALIZATION_EXTENDED_MAX_SENSORS) {
        return false;
    }
    double reach[LOCALIZATION_EXTENDED_MAX_SENSORS];
    for (size_t i = 0U; i < field->sensor_count; ++i) {
        reach[i] = reach_for(lattice_path_m(field, &cache->coarse_model, &cache->coarse_fields, i, place), &field->sensors[i], place,
                             cache->coarse_model.cell_m);
    }
    return localization_search_detour_domain(field->sensors, reach, field->sensor_count, window, &field->domain, out);
}

/*
 * The eikonal counterpart of suea_refine. `reach` are the path lengths allowed to each sensor, from the lattice the seed was found on; the finer
 * lattices are the cache's local slot.
 */
static esp_err_t eikonal_refine(
    const localization_search_eikonal_field_t *field,
    localization_search_eikonal_cache_t *cache,
    const localization_eikonal_pick_t *picks,
    const localization_eikonal_locate_config_t *config,
    const localization_eikonal_result_t *coarse,
    double reach[LOCALIZATION_EXTENDED_MAX_SENSORS],
    const localization_search_box_t *volume_box,
    const localization_point3d_t *near_min,
    const localization_point3d_t *near_max,
    localization_search_eikonal_scratch_t *scratch,
    localization_eikonal_result_t *finalist,
    localization_search_deadline_t *deadline,
    bool *stopped_out
)
{
    *finalist = *coarse;
    const double coarse_cell = coarse->cell_m;
    const localization_search_box_t window = window_around(&coarse->position, LOCALIZATION_SEARCH_WINDOW_CELLS * coarse_cell, volume_box);
    localization_search_box_filter_t window_filter = { window, { *near_min, *near_max }, config->candidate_filter };
    localization_eikonal_locate_config_t fine_config = *config;
    fine_config.candidate_filter.allowed = localization_search_admitted_in_box;
    fine_config.candidate_filter.context = &window_filter;
    for (unsigned round = 0U; round < LOCALIZATION_SEARCH_DETOUR_ROUNDS; ++round) {
        localization_search_box_t box;
        if (!localization_search_detour_domain(field->sensors, reach, field->sensor_count, &window, &field->domain, &box)) {
            break;
        }
        if (!localization_search_unit_begin(deadline)) {
            *stopped_out = true;
            return ESP_OK;
        }
        esp_err_t err = localization_search_eikonal_local(field, cache, &box);
        if (err == ESP_OK) {
            err = localization_eikonal_locate(&cache->local_model, &cache->local_fields, picks, field->sensor_count, &fine_config,
                                              &scratch->fine);
        }
        localization_search_unit_end(deadline);
        if (err != ESP_OK) {
            return err;
        }
        const bool whole = box_covers(&cache->local_box, &field->domain);
        if (scratch->fine.status == LOCALIZATION_EIKONAL_SOLVED && scratch->fine.picks_used >= coarse->picks_used) {
            bool grew = false;
            for (size_t i = 0U; i < field->sensor_count; ++i) {
                if ((scratch->fine.pick_mask_used & (1U << i)) == 0U) {
                    continue;
                }
                const double length = lattice_path_m(field, &cache->local_model, &cache->local_fields, i, &scratch->fine.position);
                if (isfinite(length) && length > reach[i] + cache->local_model.cell_m) {
                    reach[i] = length * LOCALIZATION_SEARCH_DETOUR_SLACK + coarse_cell;
                    grew = true;
                }
            }
            if (!grew || whole) {
                *finalist = scratch->fine;
                break;
            }
        } else if (whole) {
            break;
        } else {
            for (size_t i = 0U; i < field->sensor_count; ++i) {
                reach[i] *= 1.5;
            }
        }
    }
    return ESP_OK;
}

esp_err_t localization_search_eikonal_far(
    const localization_search_eikonal_field_t *field,
    localization_search_eikonal_cache_t *cache,
    const localization_eikonal_pick_t *picks,
    const localization_eikonal_locate_config_t *config,
    const localization_search_box_t *volume_box,
    const localization_point3d_t *near_min,
    const localization_point3d_t *near_max,
    double near_cell_m,
    localization_eikonal_result_t *result,
    localization_search_eikonal_scratch_t *scratch,
    localization_search_candidates_t *candidates,
    localization_search_deadline_t *deadline,
    localization_search_outcome_t *outcome
)
{
    if (field == NULL || field->sensors == NULL || field->sensor_count == 0U || field->sensor_count > LOCALIZATION_EXTENDED_MAX_SENSORS ||
        cache == NULL || picks == NULL || config == NULL || volume_box == NULL || near_min == NULL || near_max == NULL || result == NULL ||
        scratch == NULL || candidates == NULL || outcome == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(candidates, 0, sizeof(*candidates));
    memset(outcome, 0, sizeof(*outcome));
    if (result->status == LOCALIZATION_EIKONAL_INSUFFICIENT_PICKS) {
        return ESP_OK;
    }
    const localization_search_box_t around = localization_search_surroundings(volume_box, near_min, near_max);
    const localization_search_box_t around_lattice = box_together(&around, near_min, near_max);
    const localization_search_box_t seed_box[LOCALIZATION_SEARCH_SEEDS] = { *volume_box, around };
    size_t finalists = 0U;
    for (size_t seed = 0U; seed < LOCALIZATION_SEARCH_SEEDS; ++seed) {
        localization_eikonal_result_t *coarse = &scratch->coarse[seed];
        localization_search_box_filter_t filter = { seed_box[seed], { *near_min, *near_max }, config->candidate_filter };
        localization_eikonal_locate_config_t seed_config = *config;
        seed_config.candidate_filter.allowed = localization_search_admitted_in_box;
        seed_config.candidate_filter.context = &filter;
        if (!localization_search_unit_begin(deadline)) {
            return stopped(candidates, outcome);
        }
        /* the whole volume's lattice is kept; the surroundings' one lives in the local slot, which the refinement then takes over */
        const localization_eikonal_model_t *model = &cache->coarse_model;
        const localization_eikonal_fields_t *fields = &cache->coarse_fields;
        esp_err_t err = localization_search_eikonal_coarse(field, cache);
        if (err == ESP_OK && seed == 1U) {
            err = localization_search_eikonal_local(field, cache, &around_lattice);
            model = &cache->local_model;
            fields = &cache->local_fields;
        }
        if (err == ESP_OK) {
            err = localization_eikonal_locate(model, fields, picks, field->sensor_count, &seed_config, coarse);
        }
        localization_search_unit_end(deadline);
        if (err != ESP_OK) {
            return err;
        }
        if (coarse->status != LOCALIZATION_EIKONAL_SOLVED) {
            continue;
        }
        if (finalists > 0U && distance_of(&coarse->position, &scratch->coarse[0].position) <= LOCALIZATION_SEARCH_WINDOW_CELLS * coarse->cell_m) {
            continue;
        }
        double reach[LOCALIZATION_EXTENDED_MAX_SENSORS];
        for (size_t i = 0U; i < field->sensor_count; ++i) {
            reach[i] = reach_for(lattice_path_m(field, model, fields, i, &coarse->position), &field->sensors[i], &coarse->position,
                                 coarse->cell_m);
        }
        bool no_time = false;
        err = eikonal_refine(field, cache, picks, config, coarse, reach, volume_box, near_min, near_max, scratch,
                             &scratch->finalist[finalists], deadline, &no_time);
        if (err != ESP_OK) {
            return err;
        }
        if (no_time) {
            return stopped(candidates, outcome);
        }
        ++finalists;
    }

    double coarsest = 0.0;
    for (size_t k = 0U; k < finalists; ++k) {
        coarsest = fmax(coarsest, scratch->finalist[k].cell_m);
    }
    const double sigma = localization_search_grid_sigma_us(config->timing_uncertainty_us, near_cell_m, coarsest, field->velocity_mps);
    candidates->items[0] = grid_candidate(
        result->status == LOCALIZATION_EIKONAL_SOLVED, result->position, result->rms_residual_us, sigma, result->picks_used);
    candidates->step_m[0] = near_cell_m;
    candidates->count = 1U;
    for (size_t k = 0U; k < finalists; ++k) {
        const localization_eikonal_result_t *far = &scratch->finalist[k];
        candidates->items[candidates->count] = grid_candidate(true, far->position, far->rms_residual_us, sigma, far->picks_used);
        candidates->step_m[candidates->count++] = far->cell_m;
    }
    const size_t winner = localization_search_judge_set(candidates, volume_box, near_min, near_max, outcome);
    if (winner > 0U) {
        *result = scratch->finalist[winner - 1U];
    }
    return ESP_OK;
}

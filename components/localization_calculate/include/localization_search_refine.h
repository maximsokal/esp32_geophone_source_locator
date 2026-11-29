#pragma once

#include <stdbool.h>
#include <stddef.h>

#include "esp_err.h"
#include "localization_eikonal.h"
#include "localization_search_passes.h"
#include "localization_suea.h"

/*
 * The far pass of the grid solvers (SUEA, eikonal), on two levels (Issue #50). One lattice over the near bounds and the whole volume has cells about a
 * metre wide, which places a source badly and loses thin voids; worse, it can step over the narrow valley the true place lies in and prefer a broad
 * one far out, where the data hardly tell the range. So there are two coarse lattices -- the whole volume, and the surroundings of the near bounds
 * (localization_search_surroundings) on cells about half as wide -- and the best place of each is searched again on a finer, local lattice around it.
 * The finer solutions are compared with one another and with the near one, all with the same sigma.
 *
 * Waves go round voids, so the local lattice is not the box between the sensors and the candidate: for each sensor it holds EVERY path to the
 * candidate window that is no longer than the path found on the coarse lattice (with slack) -- those lie inside an ellipsoid with the sensor and the
 * window as foci. When the fine lattice then finds a path longer than allowed for, a shorter way round could lie outside, so the lattice grows and is
 * solved again; if it never settles, the coarse result stands.
 *
 * A far solution replaces the near one only when it fits the same picks significantly better, both judged with the same sigma holding the coarser
 * lattice's error. Each lattice solve is a unit of the run's deadline; a pass the deadline stops leaves the near result as it was.
 */

/* The window searched again: this many coarse cells each way from the coarse best. */
#define LOCALIZATION_SEARCH_WINDOW_CELLS 2.0
/* A coarse path is the shorter one when the coarse cells miss part of a void: the fine lattice allows this much more. */
#define LOCALIZATION_SEARCH_DETOUR_SLACK 1.15
#define LOCALIZATION_SEARCH_DETOUR_ROUNDS 3U

/*
 * The box holding every path from sensors[i] to any point of `window` no longer than max_path_m[i], and the window itself, within `limit`. False for
 * unusable input or when nothing of it lies within `limit`.
 */
bool localization_search_detour_domain(
    const localization_point3d_t *sensors,
    const double *max_path_m,
    size_t count,
    const localization_search_box_t *window,
    const localization_search_box_t *limit,
    localization_search_box_t *out
);

/* The sigma two lattice solutions are compared with: the pick timing and the coarser lattice's discretization together. */
double localization_search_grid_sigma_us(double timing_uncertainty_us, double near_cell_m, double far_cell_m, double velocity_mps);


/* ---- SUEA ------------------------------------------------------------ */

typedef struct
{
    const localization_suea_pick_t *picks;
    size_t pick_count;
    /* The near pass's settings; their candidate filter applies to the far one too. */
    const localization_suea_config_t *config;
    localization_suea_classify_fn classify;             /* NULL: every cell passable */
    void *classify_context;
    double step_m;                                      /* the near lattice's requested cell */

} localization_search_suea_problem_t;

/* The coarse lattices: the whole volume, and the surroundings of the near bounds. */
#define LOCALIZATION_SEARCH_SEEDS 2U

typedef struct
{
    localization_suea_grid_t grid;                      /* allocated and freed inside */
    localization_suea_result_t coarse[LOCALIZATION_SEARCH_SEEDS];
    localization_suea_result_t fine;
    localization_suea_result_t finalist[LOCALIZATION_SEARCH_SEEDS];

} localization_search_suea_scratch_t;

/* `result` holds the near solution on entry and the far one when that replaces it. */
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
);


/* ---- Eikonal --------------------------------------------------------- */

/* The velocity at a node of a lattice with cells of `cell_m` (<= 0: impassable). */
typedef double (*localization_search_velocity_fn)(const localization_point3d_t *point, double cell_m, void *context);

/* One velocity field: what the sensors see of it does not depend on which method asks, so its lattices are shared. */
typedef struct
{
    const localization_point3d_t *sensors;              /* sensor i has field i */
    size_t sensor_count;
    double velocity_mps;                                /* of everything passable */
    localization_search_velocity_fn velocity;           /* NULL: velocity_mps everywhere */
    void *velocity_context;
    localization_search_box_t domain;                   /* near bounds and volume together */
    double step_m;
    size_t max_nodes;

} localization_search_eikonal_field_t;

typedef struct
{
    localization_eikonal_model_t coarse_model;
    localization_eikonal_fields_t coarse_fields;
    bool coarse_ready;
    localization_eikonal_model_t local_model;
    localization_eikonal_fields_t local_fields;
    bool local_ready;
    localization_search_box_t local_box;
    unsigned lattices_computed;                         /* a reused lattice does not count */

} localization_search_eikonal_cache_t;

/* The volume's lattices of near bounds and volume together, `near_min`..`near_max` being the near model's own box. */
localization_search_box_t localization_search_eikonal_domain(
    const localization_search_box_t *volume_box,
    const localization_point3d_t *near_min,
    const localization_point3d_t *near_max
);

void localization_search_eikonal_cache_free(localization_search_eikonal_cache_t *cache);

/* Computes the coarse lattice and its fields over the field's domain, unless the cache already has them. */
esp_err_t localization_search_eikonal_coarse(const localization_search_eikonal_field_t *field, localization_search_eikonal_cache_t *cache);

/* A finer lattice over `box`: the kept one when it covers the box and is not much wider than it, else a new one. */
esp_err_t localization_search_eikonal_local(
    const localization_search_eikonal_field_t *field,
    localization_search_eikonal_cache_t *cache,
    const localization_search_box_t *box
);

/* The detour domain for sources in `window`, with the path lengths read from the coarse fields at `place`. */
bool localization_search_eikonal_window_domain(
    const localization_search_eikonal_field_t *field,
    const localization_search_eikonal_cache_t *cache,
    const localization_point3d_t *place,
    const localization_search_box_t *window,
    localization_search_box_t *out
);

typedef struct
{
    localization_eikonal_result_t coarse[LOCALIZATION_SEARCH_SEEDS];
    localization_eikonal_result_t fine;
    localization_eikonal_result_t finalist[LOCALIZATION_SEARCH_SEEDS];

} localization_search_eikonal_scratch_t;

/* picks[i] belongs to field->sensors[i]. `result` as for SUEA; `near_cell_m` is the near model's. */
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
);

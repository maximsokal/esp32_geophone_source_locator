#pragma once

#include <stdbool.h>
#include <stddef.h>

#include "esp_err.h"
#include "localization_bayes.h"
#include "localization_search_volume.h"
#include "localization_semblance.h"
#include "localization_traveltime_inversion.h"

/*
 * The second, far pass over the search volume (Issue #50). The caller runs the near pass exactly as before and hands its result in; these functions
 * search the whole volume and replace the result only when something else in it explains the same observations significantly better.
 *
 * Lattice solvers (traveltime, semblance) search the volume as LOCALIZATION_SEARCH_TILE_COUNT separate tiles, so several spatially separate minima
 * come out of one solver without changing it. Every tile's minimum is searched again on a finer lattice - a coarse lattice can step over a narrow
 * valley and rank its tile last - and the LOCALIZATION_SEARCH_REFINED_MINIMA best of those once more. All of it shares one candidate budget, the size
 * of one near pass. No candidate above the volume's top is ever admitted, nor one inside the near bounds: the near pass has searched those on a finer
 * lattice, and their minimum would otherwise hide every other one of the tiles around them. One more tile is the surroundings of the near bounds (twice
 * their size), where the array tells positions apart best, so its minima are the narrowest and need a finer coarse lattice than the wide tiles give. The Bayesian posterior cannot resolve one lattice
 * over the whole volume with its cell budget (it would lose the near resolution), so its far pass evaluates local posteriors around the separate far
 * minima the traveltime pass found that compete with the best, sharing one cell budget. Near and far are compared by the traveltime pass's refined
 * chi-square - the same likelihood, at a comparable precision; a MAP on a posterior's own lattice is not comparable between lattices.
 */

#define LOCALIZATION_SEARCH_FAR_COARSE_CANDIDATES 150000U
#define LOCALIZATION_SEARCH_FAR_REFINE_CANDIDATES 40000U
#define LOCALIZATION_SEARCH_FAR_POLISH_CANDIDATES 10000U
/* Solutions closer than this are one solution. */
#define LOCALIZATION_SEARCH_SEPARATION_M 1.0
/* Semblance is a score in [0, 1], not a likelihood: a far peak must be this much more coherent to replace the near one. */
#define LOCALIZATION_SEARCH_SEMBLANCE_SIGNIFICANCE 0.02
/* Half width of a local far posterior around a far minimum, at least. */
#define LOCALIZATION_SEARCH_BAYES_HALF_BOX_M 2.0

/* The volume's tiles and the surroundings of the near bounds. */
#define LOCALIZATION_SEARCH_REGION_COUNT (LOCALIZATION_SEARCH_TILE_COUNT + 1U)
/* The near solution at [0], then one per region that had an admitted candidate. */
#define LOCALIZATION_SEARCH_MAX_CANDIDATES (LOCALIZATION_SEARCH_REGION_COUNT + 1U)

typedef struct
{
    localization_search_candidate_t items[LOCALIZATION_SEARCH_MAX_CANDIDATES];
    /* The coarse step each candidate was found with: how precisely it is placed. */
    double step_m[LOCALIZATION_SEARCH_MAX_CANDIDATES];
    size_t count;

} localization_search_candidates_t;

typedef struct
{
    bool far_pass_run;
    bool from_far_pass;
    bool ambiguous;
    /* At a side or the bottom of everything searched (near bounds and volume together). */
    bool at_boundary;

} localization_search_outcome_t;

/* `volume_box` is in the sensor frame, its top already at the highest sensor; a planar search passes it flat at the near search's height. */
esp_err_t localization_search_traveltime_far(
    const localization_traveltime_pick_t *picks,
    size_t pick_count,
    const localization_traveltime_search_bounds_t *near_bounds,
    const localization_search_box_t *volume_box,
    const localization_traveltime_config_t *config,
    localization_traveltime_result_t *result,
    localization_search_candidates_t *candidates,
    localization_search_outcome_t *outcome
);

/*
 * Semblance is a coherence score without a noise model: far from the array a window can line up by chance. So a far peak replaces the near answer only
 * when it is significantly more coherent AND explains the picked arrivals (`arrivals`, with their timing uncertainty) - within the 95 % chi-square of
 * their redundancy, and no worse than the near answer does - AND is a peak inside the volume: a maximum on its side or bottom is not resolved. A more
 * coherent peak that fails any of these leaves the near answer and marks it ambiguous; with fewer than two arrivals nothing can confirm a far peak.
 */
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
    localization_search_outcome_t *outcome
);

/*
 * The far passes' time. They must not take the near methods' time: what a far pass takes is added back to the run's deadline, so every near method is
 * allowed exactly what it was without a volume. All far passes together get at most half of the run's time budget (the whole run stays within one and a
 * half budgets, plus the one far pass already running when that is reached; each is bounded by its own candidate budget).
 */
typedef struct
{
    int64_t allowance_us;                                          /* 0: no deadline, no limit */
    int64_t spent_us;
    int64_t started_us;

} localization_search_time_t;

void localization_search_time_init(localization_search_time_t *time, int64_t run_start_us, int64_t deadline_us);

/* Whether a far pass may start now; `deadline_us` is the run's current one (0: none). */
bool localization_search_time_begin(localization_search_time_t *time, int64_t now_us, int64_t deadline_us);

/* Ends the pass begun last and moves the run's deadline later by what it took. */
void localization_search_time_end(localization_search_time_t *time, int64_t now_us, int64_t *deadline_us);

/* The volume outside the near bounds as separate boxes: west, east, south, north of them, and below their footprint. */
#define LOCALIZATION_SEARCH_SHELL_REGIONS 5U

size_t localization_search_shell_regions(
    const localization_search_box_t *volume_box,
    const localization_point3d_t *near_min,
    const localization_point3d_t *near_max,
    localization_search_box_t regions[LOCALIZATION_SEARCH_SHELL_REGIONS]
);

/* One solve of a refining solver inside `bounds`, into `result_out`; `candidate_out` is its comparable solution (invalid when unsolved). */
typedef esp_err_t (*localization_search_region_solver_t)(
    const localization_extended_bounds_t *bounds,
    void *context,
    void *result_out,
    localization_search_candidate_t *candidate_out
);

/*
 * The far pass of a solver that seeds a lattice and then refines (cross-correlation TDOA, robust, joint P and S): each shell region is solved on its
 * own, so each yields its own refined minimum. `near_candidate` describes the near `result`; the best far one replaces it when significantly better.
 * `scratch` and `best` are caller buffers of `result_size` bytes, like `result`.
 */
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
    localization_search_outcome_t *outcome
);

/*
 * For a far pass that is one solve of its own (a grid model over the near bounds and the volume): whether `far_candidate` replaces `near_candidate`,
 * with the same ambiguity and boundary verdicts. `step_m` is the far solve's resolution.
 */
bool localization_search_judge_pair(
    const localization_search_candidate_t *near_candidate,
    const localization_search_candidate_t *far_candidate,
    const localization_search_box_t *volume_box,
    const localization_point3d_t *near_min,
    const localization_point3d_t *near_max,
    double step_m,
    localization_search_candidates_t *candidates,
    localization_search_outcome_t *outcome
);

/*
 * `far_candidates` are the traveltime pass's. `scratch` holds one local result. When posteriors elsewhere explain the picks as well as the chosen one,
 * the credible region grows to hold them all and the reported spread with it: the data do not choose between them.
 */
esp_err_t localization_search_bayes_far(
    const localization_bayes_pick_t *picks,
    size_t pick_count,
    const localization_extended_bounds_t *near_bounds,
    const localization_search_box_t *volume_box,
    const localization_bayes_config_t *config,
    const localization_search_candidates_t *far_candidates,
    localization_bayes_result_t *result,
    localization_bayes_result_t *scratch,
    localization_search_outcome_t *outcome
);

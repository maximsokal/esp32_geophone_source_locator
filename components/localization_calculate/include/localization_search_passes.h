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
 * over the whole volume with its cell budget (it would lose the near resolution), so its positions come from the near posterior and a local one around the
 * densest place elsewhere, while an octree over the whole domain - one uniform prior, one normalization, every cell corrected for its size
 * (localization_bayes_integrate_mass) - says how much probability each of them holds.
 */

#define LOCALIZATION_SEARCH_FAR_COARSE_CANDIDATES 150000U
#define LOCALIZATION_SEARCH_FAR_REFINE_CANDIDATES 40000U
#define LOCALIZATION_SEARCH_FAR_POLISH_CANDIDATES 10000U
/* Solutions closer than this are one solution. */
#define LOCALIZATION_SEARCH_SEPARATION_M 1.0
/* Semblance is a score in [0, 1], not a likelihood: a far peak must be this much more coherent to replace the near one. */
#define LOCALIZATION_SEARCH_SEMBLANCE_SIGNIFICANCE 0.02
/* Half width of the local posterior around the densest competing place, at least. */
#define LOCALIZATION_SEARCH_BAYES_HALF_BOX_M 2.0
/* Cells one integration of the posterior mass evaluates (each: the velocity quadrature and an up to 8x8 covariance). */
#define LOCALIZATION_SEARCH_BAYES_MASS_EVALUATIONS 6000U

/* The volume's tiles and the surroundings of the near bounds. */
#define LOCALIZATION_SEARCH_REGION_COUNT (LOCALIZATION_SEARCH_TILE_COUNT + 1U)
/* The near solution at [0], then one per region that had an admitted candidate. */
#define LOCALIZATION_SEARCH_MAX_CANDIDATES (LOCALIZATION_SEARCH_REGION_COUNT + 1U)

/* A far candidate: inside `box` (a refinement may step outside the box it was given), outside `searched` (the near bounds), and allowed by `inner`. */
typedef struct
{
    localization_search_box_t box;
    localization_search_box_t searched;
    localization_candidate_filter_t inner;

} localization_search_box_filter_t;

/* A localization_candidate_filter_t function over a localization_search_box_filter_t. */
bool localization_search_admitted_in_box(const localization_point3d_t *candidate, void *context);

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
    /* The run's deadline stopped the pass before it was complete: the near result is unchanged and far_pass_run is false. */
    bool stopped_by_deadline;
    /* Bayesian only: the posterior probability of the reported region (0 when not computed). */
    double probability;

} localization_search_outcome_t;

/*
 * The far passes run after every near method and never move the run's deadline. Each pass is split into units (a region, a refinement, a grid
 * solve, one posterior or mass integration); a unit starts only when it can be expected to end before the deadline, judged by the longest unit of
 * the pass so far, or by the caller's estimate before the first. The deadline can therefore be overrun by at most what one unit takes beyond that
 * expectation.
 */
typedef int64_t (*localization_search_clock_fn)(void);

typedef struct
{
    localization_search_clock_fn now_us;
    int64_t deadline_us;                                           /* 0: none */
    int64_t unit_us;
    int64_t started_us;
    bool measured;

} localization_search_deadline_t;

void localization_search_deadline_init(
    localization_search_deadline_t *deadline,
    localization_search_clock_fn now_us,
    int64_t deadline_us,
    int64_t first_unit_estimate_us
);

/* NULL: no deadline. False when the next unit must not start. */
bool localization_search_unit_begin(localization_search_deadline_t *deadline);

void localization_search_unit_end(localization_search_deadline_t *deadline);


/* `volume_box` is in the sensor frame, its top already at the highest sensor; a planar search passes it flat at the near search's height. */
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
);

/*
 * Semblance is a coherence score without a noise model: far from the array a window can line up by chance. So a far peak replaces the near answer only
 * when it is significantly more coherent AND explains the picked arrivals (`arrivals`, with their timing uncertainty) - within the 95 % chi-square of
 * their redundancy, and no worse than the near answer does - AND is a peak inside the volume: a maximum on its side or bottom is not resolved. A more
 * coherent peak that fails any of these leaves the near answer and marks it ambiguous; with fewer than two arrivals nothing can confirm a far peak.
 * With a travel-time model in `config` the arrivals are judged by it (arrivals[i] belongs to its sensor i), at `timing_uncertainty_us` -- which then
 * has to hold the model's own error too.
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
    localization_search_deadline_t *deadline,
    localization_search_outcome_t *outcome
);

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
    localization_search_deadline_t *deadline,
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

/* The near bounds grown by half their size on each side (downward only in depth), within the volume: where the array tells positions apart best. */
localization_search_box_t localization_search_surroundings(
    const localization_search_box_t *volume_box,
    const localization_point3d_t *near_min,
    const localization_point3d_t *near_max
);

/*
 * The verdicts for candidates a caller has filled in -- the near one at [0], far ones after it with their own steps: the best far one (more
 * observations first, then the better fit) replaces the near one when significantly better. Returns the winner's index.
 */
size_t localization_search_judge_set(
    localization_search_candidates_t *candidates,
    const localization_search_box_t *volume_box,
    const localization_point3d_t *near_min,
    const localization_point3d_t *near_max,
    localization_search_outcome_t *outcome
);

/*
 * `result` holds the near posterior on entry. The probability of each place comes from the integrated mass over the near bounds and the volume together,
 * never from posteriors normalized on their own. The near answer stays unless its region holds less than 1 - credible level and the competing place
 * holds more AND the competing posterior lies inside the volume: one reaching a side or the bottom has a mass set by how far the volume happens to
 * reach (a range the data cannot bound fills whatever space there is), so it never moves a solved near answer. A reported region holding less than the credible level is ambiguous and grows to the region of the whole posterior, and its spread with
 * it. `scratch` holds the local posterior. Nothing is changed when `deadline` stops the pass before it is complete.
 */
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
);

/*
 * The finer model a competing place is solved on: the settings to use inside `competing` (valid until the next call), or NULL to keep the domain's.
 * Only the competing local posterior uses it; the mass over the whole domain is integrated on `config`'s model alone.
 */
typedef const localization_bayes_config_t *(*localization_search_bayes_local_fn)(const localization_search_box_t *competing, void *context);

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
);

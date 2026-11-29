#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "localization.h"
#include "localization_extended.h"

/*
 * Bayesian source location: the posterior probability of the source over
 * a lattice of candidate positions, instead of one point.
 *
 *   p(x | t) ~ prior(x) * integral p(t | x, t0, v) p(v) dt0 dv
 *
 * The origin time t0 has a flat prior and is integrated analytically
 * (Gaussian likelihood) or profiled (Student-t); the velocity v has a
 * Gaussian prior (the caller's model speed +- its uncertainty) integrated
 * by Gauss-Hermite quadrature. prior(x) is uniform over the admitted
 * candidates: the candidate filter (e.g. "not in scan-verified air") is
 * the prior's support. Travel times are straight rays, or any travel-time
 * model (e.g. eikonal fields around scan voids) at the reference velocity.
 *
 * The lattice is evaluated in levels, each zooming onto the previous
 * level's 99.9% region with a likelihood tempered to that level's
 * resolution, so a posterior far narrower than the search box (or a long
 * thin ridge) is resolved instead of being sampled by luck.
 *
 * Reported: the MAP position (refined on a finer local lattice), the
 * posterior mean and per-axis standard deviations (including the lattice's
 * own quantization), the posterior of the velocity, and the smallest
 * credible region holding `credible_level` of the probability -- its
 * volume (area for a planar search) and bounding box. A wide region is the
 * honest answer when the geometry cannot resolve a direction (depth under
 * a flat array, say).
 */

typedef enum
{
    LOCALIZATION_BAYES_GAUSSIAN = 0,
    /* Heavy tails: a single wrong pick lowers the likelihood only
     * logarithmically instead of quadratically. */
    LOCALIZATION_BAYES_STUDENT_T

} localization_bayes_likelihood_t;


typedef struct
{
    localization_point3d_t sensor_position;
    int64_t arrival_time_us;
    double weight;                  /* precision multiplier; 0 = not used */

} localization_bayes_pick_t;


typedef struct
{
    double velocity_mps;            /* prior mean; the reference velocity */
    double velocity_sigma_mps;      /* prior sigma; 0 = known exactly */
    double timing_uncertainty_us;

    localization_bayes_likelihood_t likelihood;
    double student_nu;              /* <= 0: 4 */
    double credible_level;          /* (0, 1); 0: 0.9 */
    size_t velocity_nodes;          /* odd, <= 9; 0: 7 */
    size_t max_cells;               /* 0: 40000 */
    uint32_t refine_divisor;        /* >= 2 */

    /*
     * The forward model's own error, added in quadrature to every pick's
     * sigma: model_error_relative x the candidate's travel time (e.g. the
     * eikonal lattice's ~1%) plus model_error_floor_us (e.g. how far a void
     * discretized at the lattice cell can move a path). 0 = the model is
     * exact. Without it a region can be honest about the picks but too
     * narrow for a coarse model.
     */
    double model_error_relative;
    double model_error_floor_us;

    /* When the MAP fit's chi^2 exceeds its mean + 3 sd, scale every sigma
     * by sqrt(chi^2 / dof) (the Birge ratio) and recompute: the data then
     * say the sigmas were too small, and the region widens accordingly. */
    bool inflate_on_misfit;

    localization_candidate_filter_t candidate_filter;
    localization_travel_time_model_t travel_time_model;

} localization_bayes_config_t;


typedef enum
{
    LOCALIZATION_BAYES_SOLVED = 0,
    LOCALIZATION_BAYES_INSUFFICIENT_PICKS,
    LOCALIZATION_BAYES_NO_ALLOWED_CANDIDATE,
    LOCALIZATION_BAYES_NO_REACHABLE_CANDIDATE

} localization_bayes_status_t;


typedef struct
{
    localization_bayes_status_t status;
    bool planar;

    localization_point3d_t map_position;
    localization_point3d_t mean_position;
    localization_point3d_t std_m;           /* per axis (z = 0 when planar) */

    double credible_level;
    double credible_volume_m3;              /* 3D */
    double credible_area_m2;                /* planar */
    localization_point3d_t credible_min;
    localization_point3d_t credible_max;
    size_t credible_cells;

    double map_cell_probability;            /* posterior mass of the MAP cell */
    double velocity_mean_mps;               /* posterior */
    double velocity_std_mps;
    int64_t emission_time_us;               /* at the MAP, posterior-mean velocity */
    double rms_residual_us;

    size_t picks_used;
    uint32_t pick_mask_used;
    size_t cells_evaluated;
    double cell_m;                          /* the finest level's lattice step */
    bool cell_budget_exhausted;
    /* The pick sigma the finest level could resolve: the configured one,
     * or larger (a wider, conservative region) when the cell budget ran
     * out before the lattice matched the posterior's width. */
    double timing_uncertainty_used_us;

    /* Posterior predictive check at the MAP: chi^2 with the configured
     * sigmas (pick + model), its degrees of freedom (picks - spatial
     * unknowns - t0), and the factor every sigma was scaled by (1 = none;
     * > 1 when inflate_on_misfit found the fit implausible). */
    double chi_square;
    int chi_square_dof;
    double sigma_inflation;

} localization_bayes_result_t;


#define LOCALIZATION_BAYES_MASS_MAX_REGIONS 4U

typedef struct
{
    localization_point3d_t min_corner;
    localization_point3d_t max_corner;

} localization_bayes_region_t;

/* The posterior over one domain: one uniform prior and one normalization for all of it. */
typedef struct
{
    /* The probability inside each region given; a cell belongs to the first region holding its centre. */
    double region_share[LOCALIZATION_BAYES_MASS_MAX_REGIONS];
    /* The densest cell whose centre is outside the first region (a competing place), when there is one. */
    bool has_densest_outside;
    localization_point3d_t densest_outside;
    double densest_outside_cell_m;
    /* The box of the densest cells holding the credible level of the probability, and their volume (area when planar). */
    localization_point3d_t credible_min;
    localization_point3d_t credible_max;
    double credible_volume_m3;
    double credible_area_m2;
    /* Of the whole posterior over the domain. */
    localization_point3d_t mean_position;
    localization_point3d_t std_m;
    size_t evaluations;
    double finest_cell_m;

} localization_bayes_mass_t;

/*
 * Integrates the posterior over `domain` on an octree (quadtree when planar), the cell holding the most mass split first (after NonLinLoc's
 * oct-tree). Every cell's density is corrected for its size: a source anywhere in the cell spreads the predicted arrivals, so coarse cells carry the
 * mass of peaks narrower than themselves instead of missing them. Likelihood family, velocity prior and pick sigmas are the configured ones, every sigma
 * scaled by `sigma_inflation` (>= 1) everywhere alike. `initial_cell_m` > 0 sets the starting lattice (with max_evaluations 0: that lattice only);
 * otherwise it is chosen within max_evaluations. Straight rays or the configured travel-time model (its gradient over a cell taken from its own times);
 * a cell whose centre is excluded or unreached counts the parts of it that are not. ESP_ERR_NOT_FOUND when nothing is admitted and reached.
 */
esp_err_t localization_bayes_integrate_mass(
    const localization_bayes_pick_t *picks,
    size_t pick_count,
    const localization_extended_bounds_t *domain,
    const localization_bayes_config_t *config,
    double sigma_inflation,
    const localization_bayes_region_t *regions,
    size_t region_count,
    double initial_cell_m,
    size_t max_evaluations,
    localization_bayes_mass_t *out
);


/*
 * pick_count in [1, LOCALIZATION_EXTENDED_MAX_SENSORS]. With a travel-time
 * model, pick i is that model's sensor i. ESP_ERR_INVALID_ARG for invalid
 * input, ESP_ERR_NO_MEM when the posterior lattice cannot be allocated,
 * ESP_OK otherwise (see result->status).
 */
esp_err_t localization_bayes_locate(
    const localization_bayes_pick_t *picks,
    size_t pick_count,
    const localization_extended_bounds_t *bounds,
    const localization_bayes_config_t *config,
    localization_bayes_result_t *result
);

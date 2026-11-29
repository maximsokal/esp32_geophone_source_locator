#include "localization_bayes.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "localization_ext_fit.h"


#define BAYES_DEFAULT_NU 4.0
#define BAYES_DEFAULT_LEVEL 0.9
#define BAYES_DEFAULT_NODES 7U
#define BAYES_MAX_NODES 9U
#define BAYES_DEFAULT_CELLS 40000U
#define BAYES_STUDENT_ROUNDS 4U
/* Fewer credible cells than this and the lattice is zoomed in. */
#define BAYES_RESOLVED_CELLS 64U
#define BAYES_SUPPORT_LEVEL 0.999
#define BAYES_MAX_LEVELS 5U


/* Gauss-Hermite abscissae and weights (physicists', weight exp(-x^2)),
 * non-negative half; the rule is symmetric. */
static const double GH_X[5][5] = {
    { 0.0 },
    { 0.0, 1.224744871391589 },
    { 0.0, 0.958572464613819, 2.020182870456086 },
    { 0.0, 0.816287882858965, 1.673551628767471, 2.651961356835233 },
    { 0.0, 0.723551018752838, 1.468553289216668, 2.266580584531843, 3.190993201781528 },
};
static const double GH_W[5][5] = {
    { 1.772453850905516 },
    { 1.181635900603677, 0.295408975150919 },
    { 0.945308720482942, 0.393619323152241, 0.019953242059046 },
    { 0.810264617556807, 0.425607252610128, 0.054515582819127, 0.000971781245100 },
    { 0.720235215606051, 0.432651559002556, 0.088474527394377, 0.004943624275537, 0.000039606977263 },
};


typedef struct
{
    const localization_bayes_pick_t *picks;
    size_t count;
    const localization_bayes_config_t *config;
    double arrival_s[LOCALIZATION_EXTENDED_MAX_SENSORS];
    double weight[LOCALIZATION_EXTENDED_MAX_SENSORS];
    double sigma_s;                 /* pick sigma (tempered per level) */
    double model_relative;          /* model error as a fraction of the travel time */
    double model_floor_s;           /* model error floor */
    double inflation;               /* >= 1: every sigma scaled after a misfit check */
    double nu;
    size_t node_count;
    double velocity[BAYES_MAX_NODES];
    double log_node_weight[BAYES_MAX_NODES];

} bayes_problem_t;


/* Reference-velocity travel times of every used pick; false when one is
 * unreachable. */
static bool reference_times(const bayes_problem_t *problem, const localization_point3d_t *point, double *times)
{
    const localization_bayes_config_t *config = problem->config;
    for (size_t i = 0U; i < problem->count; ++i) {
        if (!(problem->weight[i] > 0.0)) {
            times[i] = 0.0;
            continue;
        }
        if (config->travel_time_model.travel_time != NULL) {
            if (
                !config->travel_time_model.travel_time(i, point, &times[i], config->travel_time_model.context) ||
                !isfinite(times[i])
            ) {
                return false;
            }
        } else {
            times[i] = ext_distance(*point, problem->picks[i].sensor_position) / config->velocity_mps;
        }
    }
    return true;
}


/* One pick's total standard deviation at a candidate: its pick sigma
 * (weight = precision multiplier) combined with the forward model's own
 * error -- a fraction of the travel time plus a floor -- all scaled by the
 * misfit inflation. */
static double pick_sigma(const bayes_problem_t *problem, size_t i, double travel_s)
{
    const double pick = problem->sigma_s * problem->sigma_s / problem->weight[i];
    const double relative = problem->model_relative * travel_s;
    return problem->inflation *
        sqrt(pick + relative * relative + problem->model_floor_s * problem->model_floor_s);
}


/* Log-likelihood at one velocity (times scaled from the reference), with
 * the origin time integrated out (Gaussian) or profiled (Student-t).
 * Because the model error makes each sigma depend on the candidate's
 * travel times, the normalization terms (-sum log sigma_i, and the t0
 * integral's -1/2 log sum sigma_i^-2) are kept: dropping them would favour
 * candidates far from every sensor, whose larger sigmas shrink chi^2. */
static double log_likelihood(const bayes_problem_t *problem, const double *reference, double scale, double *t0_out)
{
    double r[LOCALIZATION_EXTENDED_MAX_SENSORS];
    double inv_var[LOCALIZATION_EXTENDED_MAX_SENSORS];
    double sum = 0.0;
    double weight_sum = 0.0;
    double log_sigma_sum = 0.0;
    for (size_t i = 0U; i < problem->count; ++i) {
        if (problem->weight[i] > 0.0) {
            const double travel = scale * reference[i];
            const double sigma = pick_sigma(problem, i, travel);
            r[i] = problem->arrival_s[i] - travel;
            inv_var[i] = 1.0 / (sigma * sigma);
            sum += inv_var[i] * r[i];
            weight_sum += inv_var[i];
            log_sigma_sum += log(sigma);
        }
    }
    double t0 = sum / weight_sum;
    if (problem->config->likelihood == LOCALIZATION_BAYES_STUDENT_T) {
        for (size_t round = 0U; round < BAYES_STUDENT_ROUNDS; ++round) {
            double num = 0.0;
            double den = 0.0;
            for (size_t i = 0U; i < problem->count; ++i) {
                if (problem->weight[i] > 0.0) {
                    const double u2 = (r[i] - t0) * (r[i] - t0) * inv_var[i];
                    const double w = inv_var[i] * (problem->nu + 1.0) / (problem->nu + u2);
                    num += w * r[i];
                    den += w;
                }
            }
            t0 = num / den;
        }
        double log_l = -log_sigma_sum;
        for (size_t i = 0U; i < problem->count; ++i) {
            if (problem->weight[i] > 0.0) {
                const double u2 = (r[i] - t0) * (r[i] - t0) * inv_var[i];
                log_l -= 0.5 * (problem->nu + 1.0) * log1p(u2 / problem->nu);
            }
        }
        *t0_out = t0;
        return log_l;
    }
    double chi = 0.0;
    for (size_t i = 0U; i < problem->count; ++i) {
        if (problem->weight[i] > 0.0) {
            chi += (r[i] - t0) * (r[i] - t0) * inv_var[i];
        }
    }
    *t0_out = t0;
    return -log_sigma_sum - 0.5 * log(weight_sum) - 0.5 * chi;
}


/* Log posterior (unnormalized) at a point, velocity marginalized; also the
 * posterior-weighted velocity moments at this point. -INFINITY outside
 * the prior's support or where a sensor is unreachable. */
static double log_posterior(
    const bayes_problem_t *problem,
    const localization_point3d_t *point,
    double *velocity_mean,
    double *velocity_second
)
{
    if (!localization_candidate_admitted(&problem->config->candidate_filter, point)) {
        return -INFINITY;
    }
    double reference[LOCALIZATION_EXTENDED_MAX_SENSORS];
    if (!reference_times(problem, point, reference)) {
        return -INFINITY;
    }
    double terms[BAYES_MAX_NODES];
    double peak = -INFINITY;
    for (size_t k = 0U; k < problem->node_count; ++k) {
        double t0 = 0.0;
        terms[k] = problem->log_node_weight[k] +
            log_likelihood(problem, reference, problem->config->velocity_mps / problem->velocity[k], &t0);
        peak = fmax(peak, terms[k]);
    }
    double total = 0.0;
    double first = 0.0;
    double second = 0.0;
    for (size_t k = 0U; k < problem->node_count; ++k) {
        const double w = exp(terms[k] - peak);
        total += w;
        first += w * problem->velocity[k];
        second += w * problem->velocity[k] * problem->velocity[k];
    }
    if (velocity_mean != NULL) {
        *velocity_mean = first / total;
        *velocity_second = second / total;
    }
    return peak + log(total);
}


static double hpd_threshold(const float *log_p, size_t cells, double peak, double total, double level)
{
    double low = -80.0;   /* relative log probability */
    double high = 0.0;
    for (int iteration = 0; iteration < 60; ++iteration) {
        const double middle = 0.5 * (low + high);
        double mass = 0.0;
        for (size_t index = 0U; index < cells; ++index) {
            const double relative = (double)log_p[index] - peak;
            if (isfinite(relative) && relative >= middle) {
                mass += exp(relative);
            }
        }
        if (mass / total >= level) {
            low = middle;
        } else {
            high = middle;
        }
    }
    return low;
}


static void extend_box(localization_point3d_t *min, localization_point3d_t *max, localization_point3d_t point, bool *first)
{
    if (*first) {
        *min = point;
        *max = point;
        *first = false;
        return;
    }
    min->x_m = fmin(min->x_m, point.x_m);
    min->y_m = fmin(min->y_m, point.y_m);
    min->z_m = fmin(min->z_m, point.z_m);
    max->x_m = fmax(max->x_m, point.x_m);
    max->y_m = fmax(max->y_m, point.y_m);
    max->z_m = fmax(max->z_m, point.z_m);
}


/* Posterior over one lattice: MAP cell, mean, standard deviations,
 * velocity posterior and the highest-posterior-density region. Sets
 * result->status to SOLVED, NO_ALLOWED_CANDIDATE or
 * NO_REACHABLE_CANDIDATE. */
static esp_err_t evaluate_lattice(
    const bayes_problem_t *problem,
    const ext_lattice_t *lattice,
    localization_bayes_result_t *result,
    size_t *map_index_out,
    localization_point3d_t *support_min,
    localization_point3d_t *support_max
)
{
    const localization_bayes_config_t *config = problem->config;
    result->cell_m = lattice->step_m;
    result->credible_cells = 0U;
    const size_t cells = ext_lattice_count(lattice);
    float *log_p = malloc(cells * sizeof(float));
    if (log_p == NULL) {
        return ESP_ERR_NO_MEM;
    }

    double peak = -INFINITY;
    size_t map_index = 0U;
    bool any_admitted = false;
    for (size_t index = 0U; index < cells; ++index) {
        const localization_point3d_t point = ext_lattice_point(lattice, index);
        if (localization_candidate_admitted(&config->candidate_filter, &point)) {
            any_admitted = true;
        }
        const double lp = log_posterior(problem, &point, NULL, NULL);
        log_p[index] = (float)lp;
        ++result->cells_evaluated;
        if (lp > peak) {
            peak = lp;
            map_index = index;
        }
    }
    if (!any_admitted || !isfinite(peak)) {
        free(log_p);
        result->status = any_admitted
            ? LOCALIZATION_BAYES_NO_REACHABLE_CANDIDATE
            : LOCALIZATION_BAYES_NO_ALLOWED_CANDIDATE;
        return ESP_OK;
    }
    *map_index_out = map_index;
    result->map_position = ext_lattice_point(lattice, map_index);

    /* Normalize; moments of position and velocity. */
    double total = 0.0;
    double mean[3] = { 0.0, 0.0, 0.0 };
    double v_first = 0.0;
    double v_second = 0.0;
    double v_mass = 0.0;
    for (size_t index = 0U; index < cells; ++index) {
        if (!isfinite(log_p[index])) {
            continue;
        }
        const double p = exp((double)log_p[index] - peak);
        const localization_point3d_t point = ext_lattice_point(lattice, index);
        total += p;
        mean[0] += p * point.x_m;
        mean[1] += p * point.y_m;
        mean[2] += p * point.z_m;
        if (p > 1.0e-6) {
            double vm = 0.0, vs = 0.0;
            (void)log_posterior(problem, &point, &vm, &vs);
            v_first += p * vm;
            v_second += p * vs;
            v_mass += p;
        }
    }
    for (size_t a = 0U; a < 3U; ++a) {
        mean[a] /= total;
    }
    double variance[3] = { 0.0, 0.0, 0.0 };
    for (size_t index = 0U; index < cells; ++index) {
        if (!isfinite(log_p[index])) {
            continue;
        }
        const double p = exp((double)log_p[index] - peak) / total;
        const localization_point3d_t point = ext_lattice_point(lattice, index);
        variance[0] += p * (point.x_m - mean[0]) * (point.x_m - mean[0]);
        variance[1] += p * (point.y_m - mean[1]) * (point.y_m - mean[1]);
        variance[2] += p * (point.z_m - mean[2]) * (point.z_m - mean[2]);
    }
    /* The lattice resolves nothing finer than a cell: add its uniform
     * quantization variance on every searched axis. */
    const double quantization = lattice->step_m * lattice->step_m / 12.0;
    result->mean_position.x_m = mean[0];
    result->mean_position.y_m = mean[1];
    result->mean_position.z_m = mean[2];
    result->std_m.x_m = sqrt(variance[0] + (lattice->nx > 1U ? quantization : 0.0));
    result->std_m.y_m = sqrt(variance[1] + (lattice->ny > 1U ? quantization : 0.0));
    result->std_m.z_m = sqrt(variance[2] + (lattice->nz > 1U ? quantization : 0.0));
    result->map_cell_probability = 1.0 / total;
    result->velocity_mean_mps = v_first / v_mass;
    const double v_var = v_second / v_mass - result->velocity_mean_mps * result->velocity_mean_mps;
    result->velocity_std_mps = v_var > 0.0 ? sqrt(v_var) : 0.0;

    /* Highest-posterior-density region: the probability threshold above
     * which `level` of the mass lies (by bisection on log p); the same at
     * BAYES_SUPPORT_LEVEL bounds where a finer lattice must look. */
    const double level = result->credible_level;
    const double threshold = hpd_threshold(log_p, cells, peak, total, level);
    const double support = hpd_threshold(log_p, cells, peak, total, BAYES_SUPPORT_LEVEL);
    bool first_cell = true;
    bool first_support = true;
    for (size_t index = 0U; index < cells; ++index) {
        const double relative = (double)log_p[index] - peak;
        if (!isfinite(relative) || relative < support) {
            continue;
        }
        const localization_point3d_t point = ext_lattice_point(lattice, index);
        extend_box(support_min, support_max, point, &first_support);
        if (relative < threshold) {
            continue;
        }
        extend_box(&result->credible_min, &result->credible_max, point, &first_cell);
        ++result->credible_cells;
    }
    const double cell_area = lattice->step_m * lattice->step_m;
    result->credible_area_m2 = 0.0;
    result->credible_volume_m3 = 0.0;
    if (result->planar) {
        result->credible_area_m2 = (double)result->credible_cells * cell_area;
    } else {
        result->credible_volume_m3 = (double)result->credible_cells * cell_area * lattice->step_m;
    }
    free(log_p);
    result->status = LOCALIZATION_BAYES_SOLVED;
    return ESP_OK;
}


/* chi^2 of the MAP fit (Gaussian, t0 profiled) with the untempered,
 * uninflated sigmas. */
static double map_chi_square(bayes_problem_t *problem, const localization_point3d_t *map, double scale)
{
    double reference[LOCALIZATION_EXTENDED_MAX_SENSORS];
    if (!reference_times(problem, map, reference)) {
        return INFINITY;
    }
    const double inflation = problem->inflation;
    problem->inflation = 1.0;
    double r[LOCALIZATION_EXTENDED_MAX_SENSORS];
    double inv_var[LOCALIZATION_EXTENDED_MAX_SENSORS];
    double sum = 0.0;
    double weight_sum = 0.0;
    for (size_t i = 0U; i < problem->count; ++i) {
        if (problem->weight[i] > 0.0) {
            const double travel = scale * reference[i];
            const double sigma = pick_sigma(problem, i, travel);
            r[i] = problem->arrival_s[i] - travel;
            inv_var[i] = 1.0 / (sigma * sigma);
            sum += inv_var[i] * r[i];
            weight_sum += inv_var[i];
        }
    }
    problem->inflation = inflation;
    const double t0 = sum / weight_sum;
    double chi = 0.0;
    for (size_t i = 0U; i < problem->count; ++i) {
        if (problem->weight[i] > 0.0) {
            chi += (r[i] - t0) * (r[i] - t0) * inv_var[i];
        }
    }
    return chi;
}


/* Multi-level posterior, MAP refinement and the MAP's origin time and
 * residuals, with problem's current sigmas (sigma_s untempered on entry). */
static esp_err_t solve_levels(
    bayes_problem_t *problem,
    const localization_extended_bounds_t *bounds,
    const localization_bayes_config_t *config,
    localization_bayes_result_t *result,
    int64_t earliest
)
{
    const localization_bayes_result_t base = *result;
    *result = base;
    /*
     * Multi-level evaluation. A pick-time posterior is often far narrower
     * than any affordable lattice (a 20 us pick at 300 m/s is 6 mm) and
     * can be a long thin ridge (depth under a flat array), which a coarse
     * lattice samples only by luck. Each level therefore uses a likelihood
     * tempered to its own resolution -- sigma no smaller than half a
     * cell's travel time -- so the ridge is seen, and the next level zooms
     * onto that level's BAYES_SUPPORT_LEVEL region at refine_divisor x
     * the resolution. The last level's sigma is reported; when the budget
     * stops the zoom before the true sigma is reached, the region is wider
     * (conservative), never narrower.
     */
    const size_t max_cells = config->max_cells > 0U ? config->max_cells : BAYES_DEFAULT_CELLS;
    localization_extended_bounds_t level_bounds = *bounds;
    ext_lattice_t lattice = { 0 };
    size_t map_index = 0U;
    size_t evaluated = 0U;
    bool have_level = false;
    bool reached_resolution_goal = false;
    const double sigma = problem->sigma_s;
    double slowest = 1.0 / config->velocity_mps;
    for (size_t k = 0U; k < problem->node_count; ++k) {
        slowest = fmax(slowest, 1.0 / problem->velocity[k]);
    }
    for (size_t level = 0U; level < BAYES_MAX_LEVELS; ++level) {
        ext_lattice_t candidate;
        if (!ext_lattice_init(&level_bounds, max_cells, &candidate)) {
            return level == 0U ? ESP_ERR_INVALID_ARG : ESP_OK;
        }
        if (have_level && !(candidate.step_m < lattice.step_m)) {
            break; /* the budget allows no finer lattice */
        }
        problem->sigma_s = fmax(sigma, 0.5 * candidate.step_m * slowest);
        localization_bayes_result_t level_result = *result;
        level_result.cells_evaluated = 0U;
        localization_point3d_t support_min = level_bounds.min_corner;
        localization_point3d_t support_max = level_bounds.max_corner;
        size_t level_map = 0U;
        const esp_err_t err = evaluate_lattice(problem, &candidate, &level_result, &level_map, &support_min, &support_max);
        if (err != ESP_OK) {
            return err;
        }
        evaluated += level_result.cells_evaluated;
        if (level_result.status != LOCALIZATION_BAYES_SOLVED) {
            if (!have_level) {
                result->status = level_result.status;
                result->cells_evaluated = evaluated;
                return ESP_OK;
            }
            break;
        }
        *result = level_result;
        result->timing_uncertainty_used_us = problem->sigma_s * 1.0e6;
        lattice = candidate;
        map_index = level_map;
        have_level = true;
        if (problem->sigma_s <= sigma && result->credible_cells >= BAYES_RESOLVED_CELLS) {
            reached_resolution_goal = true;
            break;
        }
        const double margin = candidate.step_m;
        level_bounds.min_corner = ext_clamp_to_bounds(bounds, (localization_point3d_t){
            support_min.x_m - margin, support_min.y_m - margin, support_min.z_m - margin,
        });
        level_bounds.max_corner = ext_clamp_to_bounds(bounds, (localization_point3d_t){
            support_max.x_m + margin, support_max.y_m + margin, support_max.z_m + margin,
        });
        level_bounds.step_m = candidate.step_m / (double)config->refine_divisor;
        if (result->planar) {
            level_bounds.min_corner.z_m = bounds->min_corner.z_m;
            level_bounds.max_corner.z_m = bounds->min_corner.z_m;
        }
    }
    result->cells_evaluated = evaluated;
    result->cell_budget_exhausted = have_level && !reached_resolution_goal;

    /* MAP refined on a finer local lattice (continuous log posterior). */
    localization_point3d_t best = ext_lattice_point(&lattice, map_index);
    double best_lp = log_posterior(problem, &best, NULL, NULL);
    {
        const localization_point3d_t centre = best;
        const double step = lattice.step_m / (double)config->refine_divisor;
        const long span = (long)config->refine_divisor;
        const long span_z = result->planar ? 0 : span;
        for (long dz = -span_z; dz <= span_z; ++dz) {
            for (long dy = -span; dy <= span; ++dy) {
                for (long dx = -span; dx <= span; ++dx) {
                    const localization_point3d_t point = ext_clamp_to_bounds(bounds, (localization_point3d_t){
                        centre.x_m + (double)dx * step,
                        centre.y_m + (double)dy * step,
                        centre.z_m + (double)dz * step,
                    });
                    const double lp = log_posterior(problem, &point, NULL, NULL);
                    ++result->cells_evaluated;
                    if (lp > best_lp) {
                        best_lp = lp;
                        best = point;
                    }
                }
            }
        }
    }
    result->map_position = best;

    /* Origin time and residuals at the MAP, posterior-mean velocity. */
    double reference[LOCALIZATION_EXTENDED_MAX_SENSORS];
    if (reference_times(problem, &best, reference)) {
        double t0 = 0.0;
        (void)log_likelihood(problem, reference, config->velocity_mps / result->velocity_mean_mps, &t0);
        double sum = 0.0;
        for (size_t i = 0U; i < problem->count; ++i) {
            if (problem->weight[i] > 0.0) {
                const double r = problem->arrival_s[i] - t0 - reference[i] * config->velocity_mps / result->velocity_mean_mps;
                sum += r * r;
            }
        }
        result->emission_time_us = earliest + (int64_t)llround(t0 * 1.0e6);
        result->rms_residual_us = sqrt(sum / (double)result->picks_used) * 1.0e6;
    }
    result->status = LOCALIZATION_BAYES_SOLVED;
    return ESP_OK;
}


/* --- integrated posterior mass over variable-size cells -------------------- */

/* One cell of the partition: its centre, edge lengths and posterior mass (log, unnormalized). */
typedef struct
{
    float centre[3];
    float size[3];
    double log_mass;

} mass_leaf_t;

/* At most this many cells before any is split. */
#define MASS_INITIAL_CELLS 512U
/* A travel-time model's gradient is taken over half a cell each way, over no less than this: its own lattice makes smaller differences noise. */
#define MASS_MODEL_GRADIENT_MIN_STEP_M 0.05

static double leaf_measure(const mass_leaf_t *leaf, bool planar)
{
    return (double)leaf->size[0] * (double)leaf->size[1] * (planar ? 1.0 : (double)leaf->size[2]);
}

/*
 * The reference travel time from pick `i`'s sensor to `point` and its gradient over a cell of this size: straight rays, or the travel-time model with
 * the gradient taken from its own times (where it has none on either side, the straight ray's). False where the model does not reach `point`.
 */
static bool cell_travel(
    const bayes_problem_t *problem,
    size_t i,
    const localization_point3d_t *point,
    const float size[3],
    bool planar,
    double *travel,
    double gradient[3]
)
{
    const localization_bayes_config_t *config = problem->config;
    const localization_point3d_t sensor = problem->picks[i].sensor_position;
    const double distance = ext_distance(*point, sensor);
    const double scale = distance > 1.0e-6 ? 1.0 / (distance * config->velocity_mps) : 0.0;
    gradient[0] = (point->x_m - sensor.x_m) * scale;
    gradient[1] = (point->y_m - sensor.y_m) * scale;
    gradient[2] = planar ? 0.0 : (point->z_m - sensor.z_m) * scale;
    if (config->travel_time_model.travel_time == NULL) {
        *travel = distance / config->velocity_mps;
        return true;
    }
    void *context = config->travel_time_model.context;
    if (!config->travel_time_model.travel_time(i, point, travel, context) || !isfinite(*travel)) {
        return false;
    }
    for (size_t axis = 0U; axis < (planar ? 2U : 3U); ++axis) {
        const double step = fmax(0.5 * (double)size[axis], MASS_MODEL_GRADIENT_MIN_STEP_M);
        localization_point3d_t after = *point;
        localization_point3d_t before = *point;
        double *after_axis = axis == 0U ? &after.x_m : (axis == 1U ? &after.y_m : &after.z_m);
        double *before_axis = axis == 0U ? &before.x_m : (axis == 1U ? &before.y_m : &before.z_m);
        *after_axis += step;
        *before_axis -= step;
        double later = 0.0;
        double earlier = 0.0;
        const bool has_after = config->travel_time_model.travel_time(i, &after, &later, context) && isfinite(later);
        const bool has_before = config->travel_time_model.travel_time(i, &before, &earlier, context) && isfinite(earlier);
        if (has_after && has_before) {
            gradient[axis] = (later - earlier) / (2.0 * step);
        } else if (has_after) {
            gradient[axis] = (later - *travel) / step;
        } else if (has_before) {
            gradient[axis] = (*travel - earlier) / step;
        }
    }
    /* a first arrival changes by at most one slowness per metre: nothing steeper is real */
    const double steepness = sqrt(gradient[0] * gradient[0] + gradient[1] * gradient[1] + gradient[2] * gradient[2]);
    if (steepness * config->velocity_mps > 1.0) {
        for (size_t axis = 0U; axis < 3U; ++axis) {
            gradient[axis] /= steepness * config->velocity_mps;
        }
    }
    return true;
}

/*
 * The log density of the data given a source spread over the cell around `point`, velocity marginalized and the origin time integrated out. A source
 * anywhere in the cell shifts the travel times by the gradients times its offset, so a spread of half a cell per axis (the one a lattice of that
 * spacing integrates accurately, and which leaves the total mass unchanged) joins the pick covariance: C = diag(sigma^2) + J diag(size^2 / 4) J^T.
 * That is the correction for the cell's size: a coarse cell holding a narrow peak carries the peak's mass instead of stepping over it. The densities
 * are normalized in data space, with every constant that does not depend on the cell left out, so masses of all cells share one scale.
 */
static double cell_log_density(const bayes_problem_t *problem, const localization_point3d_t *point, const float size[3], bool planar)
{
    const localization_bayes_config_t *config = problem->config;
    if (!localization_candidate_admitted(&config->candidate_filter, point)) {
        return -INFINITY;
    }
    size_t used[LOCALIZATION_EXTENDED_MAX_SENSORS];
    double travel[LOCALIZATION_EXTENDED_MAX_SENSORS];
    double gradient[LOCALIZATION_EXTENDED_MAX_SENSORS][3];
    size_t m = 0U;
    for (size_t i = 0U; i < problem->count; ++i) {
        if (!(problem->weight[i] > 0.0)) {
            continue;
        }
        if (!cell_travel(problem, i, point, size, planar, &travel[m], gradient[m])) {
            return -INFINITY;
        }
        used[m++] = i;
    }
    double spread[LOCALIZATION_EXTENDED_MAX_SENSORS][LOCALIZATION_EXTENDED_MAX_SENSORS];
    for (size_t a = 0U; a < m; ++a) {
        for (size_t b = 0U; b <= a; ++b) {
            double sum = 0.0;
            for (size_t axis = 0U; axis < 3U; ++axis) {
                sum += gradient[a][axis] * gradient[b][axis] * 0.25 * (double)size[axis] * (double)size[axis];
            }
            spread[a][b] = sum;
        }
    }

    double terms[BAYES_MAX_NODES];
    double peak = -INFINITY;
    for (size_t k = 0U; k < problem->node_count; ++k) {
        const double scale = config->velocity_mps / problem->velocity[k];
        double lower[LOCALIZATION_EXTENDED_MAX_SENSORS][LOCALIZATION_EXTENDED_MAX_SENSORS];
        double half_log_det = 0.0;
        bool positive = true;
        for (size_t a = 0U; positive && a < m; ++a) {
            for (size_t b = 0U; b <= a; ++b) {
                double value = scale * scale * spread[a][b];
                if (a == b) {
                    const double sigma = pick_sigma(problem, used[a], scale * travel[a]);
                    value += sigma * sigma;
                }
                for (size_t c = 0U; c < b; ++c) {
                    value -= lower[a][c] * lower[b][c];
                }
                if (a == b) {
                    positive = value > 0.0;
                    if (!positive) {
                        break;
                    }
                    lower[a][a] = sqrt(value);
                    half_log_det += log(lower[a][a]);
                } else {
                    lower[a][b] = value / lower[b][b];
                }
            }
        }
        if (!positive) {
            terms[k] = -INFINITY;
            continue;
        }
        /* whitened residuals and ones: r' C^-1 r, 1' C^-1 r and 1' C^-1 1 are their products */
        double white_r[LOCALIZATION_EXTENDED_MAX_SENSORS];
        double white_one[LOCALIZATION_EXTENDED_MAX_SENSORS];
        double rr = 0.0, one_r = 0.0, one_one = 0.0;
        for (size_t a = 0U; a < m; ++a) {
            double r = problem->arrival_s[used[a]] - scale * travel[a];
            double one = 1.0;
            for (size_t c = 0U; c < a; ++c) {
                r -= lower[a][c] * white_r[c];
                one -= lower[a][c] * white_one[c];
            }
            white_r[a] = r / lower[a][a];
            white_one[a] = one / lower[a][a];
            rr += white_r[a] * white_r[a];
            one_r += white_one[a] * white_r[a];
            one_one += white_one[a] * white_one[a];
        }
        const double q = fmax(0.0, rr - one_r * one_r / one_one);
        const double fit = config->likelihood == LOCALIZATION_BAYES_STUDENT_T
            ? -0.5 * (problem->nu + (double)(m - 1U)) * log1p(q / problem->nu)
            : -0.5 * q;
        terms[k] = problem->log_node_weight[k] - half_log_det - 0.5 * log(one_one) + fit;
        peak = fmax(peak, terms[k]);
    }
    if (!isfinite(peak)) {
        return -INFINITY;
    }
    double total = 0.0;
    for (size_t k = 0U; k < problem->node_count; ++k) {
        total += exp(terms[k] - peak);
    }
    return peak + log(total);
}

static void evaluate_leaf(const bayes_problem_t *problem, mass_leaf_t *leaf, bool planar)
{
    const localization_point3d_t centre = { leaf->centre[0], leaf->centre[1], leaf->centre[2] };
    double density = cell_log_density(problem, &centre, leaf->size, planar);
    if (!isfinite(density) && (problem->config->candidate_filter.allowed != NULL || problem->config->travel_time_model.travel_time != NULL)) {
        /* a cell whose centre is excluded or unreached may still hold admitted places: its parts speak for their shares of it */
        const unsigned parts = planar ? 4U : 8U;
        const float half[3] = { 0.5f * leaf->size[0], 0.5f * leaf->size[1], planar ? leaf->size[2] : 0.5f * leaf->size[2] };
        double values[8];
        double peak = -INFINITY;
        for (unsigned part = 0U; part < parts; ++part) {
            const localization_point3d_t inside = {
                leaf->centre[0] + ((part & 1U) != 0U ? 0.25 : -0.25) * leaf->size[0],
                leaf->centre[1] + ((part & 2U) != 0U ? 0.25 : -0.25) * leaf->size[1],
                leaf->centre[2] + (planar ? 0.0 : ((part & 4U) != 0U ? 0.25 : -0.25) * leaf->size[2]),
            };
            values[part] = cell_log_density(problem, &inside, half, planar);
            peak = fmax(peak, values[part]);
        }
        if (isfinite(peak)) {
            double sum = 0.0;
            for (unsigned part = 0U; part < parts; ++part) {
                sum += exp(values[part] - peak);
            }
            density = peak + log(sum / (double)parts);
        }
    }
    leaf->log_mass = isfinite(density) ? density + log(leaf_measure(leaf, planar)) : -INFINITY;
}

/* Max-heap of leaf indices by mass: the cell that may hold the most is split first. */
static void heap_push(uint32_t *heap, size_t *size, const mass_leaf_t *leaves, uint32_t index)
{
    size_t at = (*size)++;
    while (at > 0U) {
        const size_t parent = (at - 1U) / 2U;
        if (!(leaves[index].log_mass > leaves[heap[parent]].log_mass)) {
            break;
        }
        heap[at] = heap[parent];
        at = parent;
    }
    heap[at] = index;
}

static uint32_t heap_pop(uint32_t *heap, size_t *size, const mass_leaf_t *leaves)
{
    const uint32_t top = heap[0];
    const uint32_t last = heap[--(*size)];
    size_t at = 0U;
    for (;;) {
        size_t child = 2U * at + 1U;
        if (child >= *size) {
            break;
        }
        if (child + 1U < *size && leaves[heap[child + 1U]].log_mass > leaves[heap[child]].log_mass) {
            ++child;
        }
        if (!(leaves[heap[child]].log_mass > leaves[last].log_mass)) {
            break;
        }
        heap[at] = heap[child];
        at = child;
    }
    if (*size > 0U) {
        heap[at] = last;
    }
    return top;
}

static bool region_holds(const localization_bayes_region_t *region, const float centre[3])
{
    return centre[0] >= region->min_corner.x_m - 1.0e-5 && centre[0] <= region->max_corner.x_m + 1.0e-5 &&
        centre[1] >= region->min_corner.y_m - 1.0e-5 && centre[1] <= region->max_corner.y_m + 1.0e-5 &&
        centre[2] >= region->min_corner.z_m - 1.0e-5 && centre[2] <= region->max_corner.z_m + 1.0e-5;
}

static esp_err_t integrate_with(
    bayes_problem_t *problem,
    const localization_extended_bounds_t *domain,
    const localization_bayes_region_t *regions,
    size_t region_count,
    double initial_cell_m,
    size_t max_evaluations,
    double level,
    localization_bayes_mass_t *out
)
{
    const bool planar = localization_extended_bounds_planar(domain);
    const size_t axes = planar ? 2U : 3U;
    const double low[3] = { domain->min_corner.x_m, domain->min_corner.y_m, domain->min_corner.z_m };
    const double extent[3] = {
        domain->max_corner.x_m - low[0], domain->max_corner.y_m - low[1], domain->max_corner.z_m - low[2],
    };
    if (!(extent[0] > 0.0) || !(extent[1] > 0.0) || (!planar && !(extent[2] > 0.0))) {
        return ESP_ERR_INVALID_ARG;
    }

    double cell = initial_cell_m;
    if (!(cell > 0.0)) {
        const size_t target = max_evaluations / 4U < MASS_INITIAL_CELLS ? max_evaluations / 4U : MASS_INITIAL_CELLS;
        if (target == 0U) {
            return ESP_ERR_INVALID_ARG;
        }
        const double measure = extent[0] * extent[1] * (planar ? 1.0 : extent[2]);
        cell = planar ? sqrt(measure / (double)target) : cbrt(measure / (double)target);
    }
    size_t counts[3] = { 1U, 1U, 1U };
    for (size_t axis = 0U; axis < axes; ++axis) {
        const double along = ceil(extent[axis] / cell - 1.0e-9);
        counts[axis] = along < 1.0 ? 1U : (size_t)along;
    }
    const size_t initial = counts[0] * counts[1] * counts[2];
    const size_t children = planar ? 4U : 8U;
    const size_t capacity = (initial > max_evaluations ? initial : max_evaluations) + children;
    mass_leaf_t *leaves = malloc(capacity * sizeof(*leaves));
    uint32_t *heap = malloc(capacity * sizeof(*heap));
    if (leaves == NULL || heap == NULL) {
        free(leaves);
        free(heap);
        return ESP_ERR_NO_MEM;
    }

    size_t leaf_count = 0U;
    size_t heap_size = 0U;
    for (size_t index = 0U; index < initial; ++index) {
        const size_t at[3] = { index % counts[0], (index / counts[0]) % counts[1], index / (counts[0] * counts[1]) };
        mass_leaf_t *leaf = &leaves[leaf_count];
        for (size_t axis = 0U; axis < 3U; ++axis) {
            const double size = axis < axes ? extent[axis] / (double)counts[axis] : 0.0;
            leaf->size[axis] = (float)size;
            leaf->centre[axis] = (float)(low[axis] + ((double)at[axis] + 0.5) * size);
        }
        evaluate_leaf(problem, leaf, planar);
        heap_push(heap, &heap_size, leaves, (uint32_t)leaf_count);
        ++leaf_count;
    }
    size_t evaluations = initial;

    /* A cell no longer than the distance a wave travels within one pick sigma is as fine as the data can use. */
    const double resolved_m = problem->sigma_s * problem->inflation * problem->config->velocity_mps;
    while (heap_size > 0U && evaluations + children <= max_evaluations && leaf_count + children - 1U <= capacity) {
        const uint32_t index = heap_pop(heap, &heap_size, leaves);
        if (!isfinite(leaves[index].log_mass)) {
            break;                                                 /* the rest hold nothing */
        }
        const mass_leaf_t parent = leaves[index];
        if (fmaxf(parent.size[0], fmaxf(parent.size[1], parent.size[2])) <= resolved_m) {
            continue;                                              /* stays as it is */
        }
        for (size_t child = 0U; child < children; ++child) {
            const size_t slot = child == 0U ? index : leaf_count++;
            mass_leaf_t *leaf = &leaves[slot];
            *leaf = parent;
            for (size_t axis = 0U; axis < axes; ++axis) {
                leaf->size[axis] = 0.5f * parent.size[axis];
                leaf->centre[axis] = parent.centre[axis] + (((child >> axis) & 1U) != 0U ? 0.25f : -0.25f) * parent.size[axis];
            }
            evaluate_leaf(problem, leaf, planar);
            heap_push(heap, &heap_size, leaves, (uint32_t)slot);
        }
        evaluations += children;
    }
    free(heap);

    double peak = -INFINITY;
    for (size_t i = 0U; i < leaf_count; ++i) {
        peak = fmax(peak, leaves[i].log_mass);
    }
    out->evaluations = evaluations;
    if (!isfinite(peak)) {
        free(leaves);
        return ESP_ERR_NOT_FOUND;                                  /* nothing admitted anywhere */
    }
    double total = 0.0;
    double densest = -INFINITY;
    double densest_outside = -INFINITY;
    double first[3] = { 0.0, 0.0, 0.0 };
    double second[3] = { 0.0, 0.0, 0.0 };
    out->finest_cell_m = INFINITY;
    for (size_t i = 0U; i < leaf_count; ++i) {
        const mass_leaf_t *leaf = &leaves[i];
        out->finest_cell_m = fmin(out->finest_cell_m, (double)leaf->size[0]);
        if (!isfinite(leaf->log_mass)) {
            continue;
        }
        const double mass = exp(leaf->log_mass - peak);
        total += mass;
        for (size_t axis = 0U; axis < 3U; ++axis) {
            first[axis] += mass * leaf->centre[axis];
            second[axis] += mass * ((double)leaf->centre[axis] * leaf->centre[axis] + (double)leaf->size[axis] * leaf->size[axis] / 12.0);
        }
        bool in_first = false;
        for (size_t r = 0U; r < region_count; ++r) {
            if (region_holds(&regions[r], leaf->centre)) {
                out->region_share[r] += mass;
                in_first = r == 0U;
                break;
            }
        }
        const double density = leaf->log_mass - log(leaf_measure(leaf, planar));
        densest = fmax(densest, density);
        if (region_count > 0U && !in_first && density > densest_outside) {
            densest_outside = density;
            out->has_densest_outside = true;
            out->densest_outside = (localization_point3d_t) { leaf->centre[0], leaf->centre[1], leaf->centre[2] };
            out->densest_outside_cell_m = leaf->size[0];
        }
    }
    for (size_t r = 0U; r < region_count; ++r) {
        out->region_share[r] /= total;
    }
    double mean[3];
    double deviation[3];
    for (size_t axis = 0U; axis < 3U; ++axis) {
        mean[axis] = first[axis] / total;
        deviation[axis] = sqrt(fmax(0.0, second[axis] / total - mean[axis] * mean[axis]));
    }
    out->mean_position = (localization_point3d_t) { mean[0], mean[1], mean[2] };
    out->std_m = (localization_point3d_t) { deviation[0], deviation[1], planar ? 0.0 : deviation[2] };

    /* the densest cells holding `level` of the mass: the density threshold by bisection, relative to the densest cell */
    double below = -80.0;
    double above = 0.0;
    for (int iteration = 0; iteration < 50; ++iteration) {
        const double middle = 0.5 * (below + above);
        double held = 0.0;
        for (size_t i = 0U; i < leaf_count; ++i) {
            if (isfinite(leaves[i].log_mass) && leaves[i].log_mass - log(leaf_measure(&leaves[i], planar)) - densest >= middle) {
                held += exp(leaves[i].log_mass - peak);
            }
        }
        if (held / total >= level) {
            below = middle;
        } else {
            above = middle;
        }
    }
    bool first_cell = true;
    for (size_t i = 0U; i < leaf_count; ++i) {
        const mass_leaf_t *leaf = &leaves[i];
        if (!isfinite(leaf->log_mass) || leaf->log_mass - log(leaf_measure(leaf, planar)) - densest < below) {
            continue;
        }
        for (int corner = 0; corner < 2; ++corner) {
            const double sign = corner == 0 ? -0.5 : 0.5;
            extend_box(&out->credible_min, &out->credible_max, (localization_point3d_t) {
                leaf->centre[0] + sign * leaf->size[0], leaf->centre[1] + sign * leaf->size[1], leaf->centre[2] + sign * leaf->size[2],
            }, &first_cell);
        }
        if (planar) {
            out->credible_area_m2 += leaf_measure(leaf, planar);
        } else {
            out->credible_volume_m3 += leaf_measure(leaf, planar);
        }
    }
    free(leaves);
    return ESP_OK;
}

/* Checks the input and builds the picks, the velocity quadrature and the sigmas; `result` gets the picks used and the status. */
static esp_err_t prepare_problem(
    bayes_problem_t *problem,
    const localization_bayes_pick_t *picks,
    size_t pick_count,
    const localization_extended_bounds_t *bounds,
    const localization_bayes_config_t *config,
    localization_bayes_result_t *result,
    int64_t *earliest_out
)
{
    if (
        picks == NULL || bounds == NULL || config == NULL || result == NULL ||
        pick_count == 0U || pick_count > LOCALIZATION_EXTENDED_MAX_SENSORS ||
        !localization_extended_bounds_valid(bounds) ||
        !(config->velocity_mps > 0.0) || !isfinite(config->velocity_mps) ||
        !(config->velocity_sigma_mps >= 0.0) || !isfinite(config->velocity_sigma_mps) ||
        !(config->timing_uncertainty_us > 0.0) || !isfinite(config->timing_uncertainty_us) ||
        config->credible_level < 0.0 || config->credible_level >= 1.0 ||
        config->velocity_nodes > BAYES_MAX_NODES ||
        (config->velocity_nodes != 0U && (config->velocity_nodes % 2U) == 0U) ||
        config->refine_divisor < 2U ||
        !(config->model_error_relative >= 0.0) || !isfinite(config->model_error_relative) ||
        !(config->model_error_floor_us >= 0.0) || !isfinite(config->model_error_floor_us)
    ) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(result, 0, sizeof(*result));
    result->planar = localization_extended_bounds_planar(bounds);
    result->credible_level = config->credible_level > 0.0 ? config->credible_level : BAYES_DEFAULT_LEVEL;

    memset(problem, 0, sizeof(*problem));
    problem->picks = picks;
    problem->count = pick_count;
    problem->config = config;
    problem->sigma_s = config->timing_uncertainty_us * 1.0e-6;
    problem->nu = config->student_nu > 0.0 ? config->student_nu : BAYES_DEFAULT_NU;
    int64_t earliest = INT64_MAX;
    for (size_t i = 0U; i < pick_count; ++i) {
        if (!(picks[i].weight >= 0.0) || !isfinite(picks[i].weight)) {
            return ESP_ERR_INVALID_ARG;
        }
        if (picks[i].weight > 0.0) {
            earliest = picks[i].arrival_time_us < earliest ? picks[i].arrival_time_us : earliest;
            result->pick_mask_used |= 1U << i;
            ++result->picks_used;
        }
    }
    const size_t spatial = result->planar ? 2U : 3U;
    *earliest_out = earliest;
    if (result->picks_used < spatial + 1U) {
        result->status = LOCALIZATION_BAYES_INSUFFICIENT_PICKS;
        return ESP_OK;
    }
    for (size_t i = 0U; i < pick_count; ++i) {
        if (picks[i].weight > 0.0) {
            problem->weight[i] = picks[i].weight;
            problem->arrival_s[i] = (double)(picks[i].arrival_time_us - earliest) * 1.0e-6;
        }
    }

    /* Velocity quadrature: nodes of N(v, sigma), positive ones only. */
    const size_t requested = config->velocity_sigma_mps > 0.0
        ? (config->velocity_nodes > 0U ? config->velocity_nodes : BAYES_DEFAULT_NODES)
        : 1U;
    const size_t half = requested / 2U;
    for (long k = -(long)half; k <= (long)half; ++k) {
        const size_t a = (size_t)labs(k);
        const double x = (k < 0 ? -1.0 : 1.0) * GH_X[half][a];
        const double v = config->velocity_mps + sqrt(2.0) * config->velocity_sigma_mps * x;
        if (v > 0.0) {
            problem->velocity[problem->node_count] = v;
            problem->log_node_weight[problem->node_count] = log(GH_W[half][a] / sqrt(3.141592653589793));
            ++problem->node_count;
        }
    }

    problem->model_relative = config->model_error_relative;
    problem->model_floor_s = config->model_error_floor_us * 1.0e-6;
    problem->inflation = 1.0;
    return ESP_OK;
}

/* The problem (picks, quadrature) lives on the heap, off the 8 KiB HTTPS
 * task's stack. */
static esp_err_t locate_with(
    bayes_problem_t *problem,
    const localization_bayes_pick_t *picks,
    size_t pick_count,
    const localization_extended_bounds_t *bounds,
    const localization_bayes_config_t *config,
    localization_bayes_result_t *result
)
{
    int64_t earliest = INT64_MAX;
    esp_err_t err = prepare_problem(problem, picks, pick_count, bounds, config, result, &earliest);
    if (err != ESP_OK || result->status == LOCALIZATION_BAYES_INSUFFICIENT_PICKS) {
        return err;
    }
    const size_t spatial = result->planar ? 2U : 3U;
    err = solve_levels(problem, bounds, config, result, earliest);
    if (err != ESP_OK || result->status != LOCALIZATION_BAYES_SOLVED) {
        return err;
    }

    /* Posterior predictive check: chi^2 of the MAP fit with the untempered
     * sigmas. Beyond its mean + 3 sd the sigmas (pick + model) do not
     * explain the data, and a region built on them would be too narrow;
     * every sigma is then scaled by sqrt(chi^2 / dof) (the Birge ratio)
     * and the posterior recomputed -- the region only ever widens. */
    const int dof = (int)result->picks_used - (int)spatial - 1;
    problem->sigma_s = config->timing_uncertainty_us * 1.0e-6;
    result->chi_square = map_chi_square(problem, &result->map_position, config->velocity_mps / result->velocity_mean_mps);
    result->chi_square_dof = dof;
    result->sigma_inflation = 1.0;
    if (
        config->inflate_on_misfit && dof >= 1 && isfinite(result->chi_square) &&
        result->chi_square > (double)dof + 3.0 * sqrt(2.0 * (double)dof)
    ) {
        const double chi_square = result->chi_square;
        const size_t evaluated = result->cells_evaluated;
        problem->inflation = sqrt(chi_square / (double)dof);
        problem->sigma_s = config->timing_uncertainty_us * 1.0e-6;
        err = solve_levels(problem, bounds, config, result, earliest);
        if (err != ESP_OK) {
            return err;
        }
        result->chi_square = chi_square;
        result->chi_square_dof = dof;
        result->sigma_inflation = problem->inflation;
        result->cells_evaluated += evaluated;
    }
    return ESP_OK;
}

esp_err_t localization_bayes_locate(
    const localization_bayes_pick_t *picks,
    size_t pick_count,
    const localization_extended_bounds_t *bounds,
    const localization_bayes_config_t *config,
    localization_bayes_result_t *result
)
{
    bayes_problem_t *problem = malloc(sizeof(*problem));
    if (problem == NULL) {
        return ESP_ERR_NO_MEM;
    }
    const esp_err_t err = locate_with(problem, picks, pick_count, bounds, config, result);
    free(problem);
    return err;
}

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
)
{
    if (out == NULL || domain == NULL || config == NULL || (regions == NULL && region_count > 0U) ||
        region_count > LOCALIZATION_BAYES_MASS_MAX_REGIONS || !(sigma_inflation >= 1.0) || !isfinite(sigma_inflation) ||
        !isfinite(initial_cell_m) || initial_cell_m < 0.0 || (max_evaluations == 0U && !(initial_cell_m > 0.0))) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(out, 0, sizeof(*out));
    bayes_problem_t *problem = malloc(sizeof(*problem));
    if (problem == NULL) {
        return ESP_ERR_NO_MEM;
    }
    localization_bayes_result_t picked;
    int64_t earliest = INT64_MAX;
    esp_err_t err = prepare_problem(problem, picks, pick_count, domain, config, &picked, &earliest);
    if (err == ESP_OK && picked.status == LOCALIZATION_BAYES_INSUFFICIENT_PICKS) {
        err = ESP_ERR_INVALID_ARG;
    }
    if (err == ESP_OK) {
        problem->inflation = sigma_inflation;
        err = integrate_with(problem, domain, regions, region_count, initial_cell_m, max_evaluations, picked.credible_level, out);
    }
    free(problem);
    return err;
}

#include "localization_calculate.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "localization_bayes.h"
#include "localization_calculate_policy.h"
#include "localization_eikonal.h"
#include "localization_event_run_record.h"
#include "localization_psafuvs.h"
#include "localization_psp.h"
#include "localization_robust.h"
#include "localization_run_store.h"
#include "localization_search_passes.h"
#include "localization_search_refine.h"
#include "localization_suea.h"
#include "localization_tdcas.h"
#include "localization_xcorr_tdoa.h"
#include "seismic_dsp.h"
#include "scan_occupancy.h"
#include "scan_sha256.h"
#include "seismic_recorder.h"
#include "scan_artifact_path.h"
#include "../storage_manager/include/scan_phone_reference.h"
#include "storage_manager.h"
#ifdef ESP_PLATFORM
#include "power_control.h"
#include "storage_bulk_admission.h"
#endif


#ifndef CONFIG_LOCALIZATION_MAX_ANALYSIS_S
#define CONFIG_LOCALIZATION_MAX_ANALYSIS_S 10
#endif

#ifndef CONFIG_LOCALIZATION_ANALYSIS_PSRAM_BUDGET_KB
#define CONFIG_LOCALIZATION_ANALYSIS_PSRAM_BUDGET_KB 3072
#endif

/* A numerical search-strategy knob (coarse-to-refine grid narrowing), not a
 * physical measurement -- see localization_calculate_search_bounds()'s own
 * doc comment for the same distinction applied to the search box itself.
 * Both grid-search backends require refine_divisor >= 2. */
#define LOCALIZATION_CALCULATE_REFINE_DIVISOR 4U

#define LOCALIZATION_CALCULATE_METHOD_VERSION 1U
static const char *TAG = "LOCALIZATION_CALCULATE";

static int64_t monotonic_us(void);
#include "localization_burst.h"
#include "localization_target.h"

#define LOCALIZATION_CALCULATE_ALL_CHANNELS_MASK \
    ((1U << OBJECT_STORE_POD_COUNT) - 1U)

/* Mirror NRF_GEOMETRY_CONSISTENCY_TOLERANCE_MM without linking the
 * acquisition stack into the offline solver. */
#define LOCALIZATION_CS_MAX_RESIDUAL_MM 750
#define LOCALIZATION_CALCULATE_BASE_METHODS 12U
#define LOCALIZATION_CALCULATE_SCAN_METHODS 8U
#define LOCALIZATION_CALCULATE_FUSION_METHODS 1U

/* Twelve unconstrained methods (fused) plus up to eight scan-constrained
 * variants (persisted for comparison, never fused). */
#define LOCALIZATION_CALCULATE_MAX_RECORDS 20U

/* Budgets of the extended methods on the device (a numerical search
 * strategy, not physics): eikonal lattice nodes, Bayesian cells per level,
 * velocity quadrature nodes, and the seeding lattices. */
#define LOCALIZATION_CALCULATE_EIKONAL_MAX_NODES 40000U
#define LOCALIZATION_CALCULATE_BAYES_MAX_CELLS 8000U
#define LOCALIZATION_CALCULATE_BAYES_VELOCITY_NODES 5U
#define LOCALIZATION_CALCULATE_SEED_LATTICE_POINTS 6000U

/* Forward-model error of the eikonal travel times, fed to the Bayesian
 * posterior so its region covers the model as well as the picks: the
 * fast-marching scheme's own error (host tests: <= 1.43 % of the travel
 * time in a homogeneous medium, 5-cell exact source ball) and a floor for
 * a void edge discretized at the lattice or scan cell, which can move a
 * path at each of ~two corners by up to one cell: cell / (v sqrt 6). */
#define LOCALIZATION_CALCULATE_EIKONAL_RELATIVE_ERROR 0.015

/* Unknowns of the velocity-free fits: TDCAS (x, y, z, t0, v) over N P
 * picks; PSAFUVS (x, y, z, t0, vP, vS) over 2N P and S picks. */
#define LOCALIZATION_CALCULATE_TDCAS_UNKNOWNS 5U
#define LOCALIZATION_CALCULATE_PSAFUVS_UNKNOWNS 6U
#define LOCALIZATION_SCAN_IDENTITY_CHUNK_BYTES (4U * 1024U)


/* One result of a solver whose far pass solves the shell regions one at a time. */
typedef union
{
    localization_xcorr_tdoa_result_t xcorr;
    localization_robust_result_t robust;
    localization_psp_result_t psp;

} calculate_shell_result_t;

/*
 * The run's records and fusion state live on the heap, not the task stack.
 * localization_calculate_run() runs in the dedicated localization job
 * task; keeping per-method results here preserves stack for the solver chain.
 */
typedef struct
{
    localization_run_record_t records[LOCALIZATION_CALCULATE_MAX_RECORDS];
    localization_comparison_method_result_t comparison_methods[LOCALIZATION_COMPARISON_MAX_METHODS];
    localization_comparison_result_t comparison_result;

    /* Velocity-free methods' inputs and results. */
    localization_observation_t p_observations[OBJECT_STORE_POD_COUNT];
    localization_psafuvs_observation_t ps_observations[OBJECT_STORE_POD_COUNT];
    /* Observation index -> channel: the observation arrays skip channels
     * without the needed picks. */
    size_t p_channel[OBJECT_STORE_POD_COUNT];
    size_t ps_channel[OBJECT_STORE_POD_COUNT];
    localization_suea_pick_t suea_picks[OBJECT_STORE_POD_COUNT];
    localization_tdcas_result_t tdcas;
    localization_psafuvs_result_t psafuvs;
    localization_suea_result_t suea;
    localization_tdcas_result_t scan_tdcas;
    localization_psafuvs_result_t scan_psafuvs;
    localization_suea_result_t scan_suea;
    localization_suea_grid_t suea_grid;

    /* S picks by channel (for PSAFUVS and PSP). */
    bool s_valid[OBJECT_STORE_POD_COUNT];
    int64_t s_arrival_us[OBJECT_STORE_POD_COUNT];
    float s_snr[OBJECT_STORE_POD_COUNT];

    /* localization_extended. Participant index -> channel for the methods
     * that take every participating pod (xcorr, eikonal, Bayesian). */
    size_t participant_channel[OBJECT_STORE_POD_COUNT];
    localization_point3d_t eikonal_sensors[OBJECT_STORE_POD_COUNT];
    localization_xcorr_channel_t xcorr_channels[OBJECT_STORE_POD_COUNT];
    localization_xcorr_pair_t xcorr_pairs[LOCALIZATION_XCORR_MAX_PAIRS];
    localization_xcorr_tdoa_result_t xcorr;
    localization_robust_result_t robust;
    localization_psp_observation_t psp_observations[OBJECT_STORE_POD_COUNT];
    localization_psp_result_t psp;
    localization_bayes_pick_t bayes_picks[OBJECT_STORE_POD_COUNT];
    localization_bayes_result_t bayes;
    localization_bayes_result_t scan_bayes;

    /* Issue #50: a far pass's separate minima and the Bayesian one's local posterior. */
    localization_search_candidates_t far_candidates;
    localization_bayes_result_t far_bayes_scratch;
    /* The two-level grid searches over the near bounds and the volume (SUEA, eikonal). */
    localization_search_suea_scratch_t far_suea;
    localization_search_eikonal_scratch_t far_eikonal;
    localization_search_eikonal_cache_t far_eikonal_cache;      /* one velocity everywhere */
    localization_search_eikonal_cache_t scan_eikonal_cache;     /* round the scan's voids: shared by every method that uses them */
    localization_semblance_channel_t scan_eikonal_channels[OBJECT_STORE_POD_COUNT];
    localization_semblance_result_t scan_eikonal_semblance;
    localization_eikonal_travel_time_context_t scan_far_times;
    localization_eikonal_travel_time_context_t scan_local_times;
    localization_bayes_config_t scan_bayes_local_config;
    calculate_shell_result_t far_shell_scratch;
    calculate_shell_result_t far_shell_best;
    localization_eikonal_pick_t eikonal_picks[OBJECT_STORE_POD_COUNT];
    localization_eikonal_model_t eikonal_model;
    localization_eikonal_fields_t eikonal_fields;
    localization_eikonal_result_t eikonal;
    localization_eikonal_result_t scan_eikonal;
    localization_eikonal_travel_time_context_t eikonal_times;

    /* Kept here, not on the stack, for the same reason. */
    localization_pick_record_t pick_record;
    localization_run_record_t joint_record;
    localization_target_stack_t target_stack;

} localization_calculate_workspace_t;


/* Issue #50: the volume this run searches beyond the near bounds, in the sensor frame. */
typedef struct
{
    bool present;
    localization_search_volume_t volume;
    localization_search_box_t box;

} calculate_search_t;

static void calculate_search_init(
    calculate_search_t *search,
    const localization_calculate_config_t *config,
    const scan_occupancy_t *registered_scan,
    const localization_point3d_t *positions,
    size_t position_count,
    const localization_traveltime_search_bounds_t *near_bounds,
    bool planar
)
{
    memset(search, 0, sizeof(*search));
    if (!(config->search_horizontal_m > 0.0)) {
        return;
    }
    const bool built =
        (registered_scan != NULL && localization_search_volume_from_envelope(
             registered_scan, config->search_horizontal_m, config->search_below_m, &search->volume)) ||
        localization_search_volume_from_sensors(
            positions, position_count, config->search_horizontal_m, config->search_below_m, &search->volume);
    if (!built || !localization_search_volume_sensor_bounds(&search->volume, near_bounds->max_corner.z_m, &search->box)) {
        return;
    }
    if (planar) {
        search->box.min_corner.z_m = near_bounds->min_corner.z_m;
        search->box.max_corner.z_m = near_bounds->min_corner.z_m;
    }
    search->present = true;
}

static void calculate_record_search_pass(
    localization_run_record_t *record,
    const localization_search_outcome_t *outcome,
    localization_run_far_status_t status
)
{
    record->search.far_status = (uint8_t)status;
    record->search.far_pass_run = outcome->far_pass_run;
    record->search.from_far_pass = outcome->from_far_pass;
    record->search.ambiguous = record->solved && outcome->ambiguous;
    record->search.at_boundary = record->solved && outcome->at_boundary;
}

/* Require two independent horizontal baselines. Geometry is stored in mm,
 * so an exactly collinear array must not become a triangle by conversion to m. */
static bool calculate_spans_xy(const object_store_geometry_t *geometry, uint32_t mask)
{
    for (size_t i = 0; i < OBJECT_STORE_POD_COUNT; ++i) {
        if (!(mask & (1U << i))) continue;
        for (size_t j = i + 1; j < OBJECT_STORE_POD_COUNT; ++j) {
            if (!(mask & (1U << j))) continue;
            const double dx = (double)geometry->pods[j].x_mm - geometry->pods[i].x_mm;
            const double dy = (double)geometry->pods[j].y_mm - geometry->pods[i].y_mm;
            for (size_t k = j + 1; k < OBJECT_STORE_POD_COUNT; ++k) {
                if (!(mask & (1U << k))) continue;
                const double x = (double)geometry->pods[k].x_mm - geometry->pods[i].x_mm;
                const double y = (double)geometry->pods[k].y_mm - geometry->pods[i].y_mm;
                if (dx * y != dy * x) return true;
            }
        }
    }
    return false;
}

/* A high semblance can come from another pulse. Before fusion check that
 * the planar peak explains the picked delays at the speed used for the grid.
 * The two ranges can each move by half a cell diagonal. */
static bool planar_peak_matches_arrivals(
    const localization_point3d_t *point, const localization_observation_t *obs, size_t count,
    const localization_calculate_config_t *config, double step_m, uint32_t rate_hz)
{
    const double speed = config->propagation_speed_mps;
    const double timing_s = 3.0 * sqrt(2.0) * config->timing_uncertainty_us / 1e6 + 1.0 / rate_hz;
    const double max_speed = speed + config->propagation_speed_uncertainty_mps;
    double distance[OBJECT_STORE_POD_COUNT];
    for (size_t i = 0; i < count; ++i) {
        const localization_point3d_t sensor = obs[i].sensor_position;
        distance[i] = hypot(hypot(point->x_m - sensor.x_m, point->y_m - sensor.y_m), point->z_m - sensor.z_m);
        for (size_t j = 0; j < i; ++j) {
            const double delay_s = ((double)obs[i].arrival_time_us - (double)obs[j].arrival_time_us) / 1e6;
            const double tolerance_m = sqrt(2.0) * step_m + max_speed * timing_s +
                fabs(delay_s) * config->propagation_speed_uncertainty_mps;
            if (fabs(distance[i] - distance[j] - speed * delay_s) > tolerance_m) return false;
        }
    }
    return true;
}

/* The volume every record of the run belongs to, and whether arrival differences can tell the depth and range of a solved position. A run without a
 * volume (a session recorded before it) leaves its records as they always were. */

static void calculate_record_search_statuses(
    localization_run_record_t *record,
    const calculate_search_t *search,
    const localization_observation_t *observations,
    size_t observation_count,
    const localization_calculate_config_t *config,
    bool planar
)
{
    if (!search->present) {
        return;
    }
    record->search.expanded = true;
    record->search.volume_reference = (uint8_t)search->volume.reference;
    record->search.horizontal_m = (float)search->volume.horizontal_m;
    record->search.below_m = (float)search->volume.below_m;
    if (!record->solved) {
        return;
    }
    localization_point3d_t sensors[OBJECT_STORE_POD_COUNT];
    size_t sensor_count = 0U;
    for (size_t i = 0U; i < observation_count && sensor_count < OBJECT_STORE_POD_COUNT; ++i) {
        sensors[sensor_count++] = observations[i].sensor_position;
    }
    const double speed_mps = record->estimated_p_velocity_mps > 0.0 ? record->estimated_p_velocity_mps : config->propagation_speed_mps;
    record->search.depth_status = (uint8_t)localization_search_depth_status(
        sensors, sensor_count, &record->source_position, speed_mps, config->timing_uncertainty_us, planar
    );
    record->search.range_status = (uint8_t)localization_search_range_status(
        sensors, sensor_count, &record->source_position, speed_mps, config->timing_uncertainty_us
    );
}

/*
 * Issue #50: the far pass of the solvers that seed and then refine. Each one's solutions are compared by the chi-square of their own residuals at the
 * run's timing uncertainty; a difference of two arrival times carries twice the variance of one.
 */
static localization_search_candidate_t calculate_shell_candidate(
    bool solved,
    localization_point3d_t position,
    double chi_square,
    size_t observations
)
{
    return (localization_search_candidate_t) { solved && isfinite(chi_square), position, chi_square, observations };
}

static double calculate_chi_square(size_t count, double rms_us, double sigma_us)
{
    return (double)count * (rms_us / sigma_us) * (rms_us / sigma_us);
}

static localization_search_candidate_t calculate_robust_candidate(const localization_robust_result_t *r, double sigma_us)
{
    return calculate_shell_candidate(r->status == LOCALIZATION_ROBUST_SOLVED, r->position,
                                     calculate_chi_square(r->observations_used, r->rms_residual_us, sigma_us), r->observations_used);
}

static localization_search_candidate_t calculate_psp_candidate(const localization_psp_result_t *r, double sigma_us)
{
    return calculate_shell_candidate(
        r->status == LOCALIZATION_PSP_SOLVED, r->position,
        calculate_chi_square(r->p_used, r->rms_p_residual_us, sigma_us) +
            calculate_chi_square(r->s_used, r->rms_s_minus_p_residual_us, sigma_us * sqrt(2.0)),
        r->p_used + r->s_used
    );
}

static localization_search_candidate_t calculate_xcorr_candidate(const localization_xcorr_tdoa_result_t *r, double sigma_us)
{
    return calculate_shell_candidate(r->status == LOCALIZATION_XCORR_TDOA_SOLVED, r->position,
                                     calculate_chi_square(r->pairs_used, r->rms_pair_residual_us, sigma_us * sqrt(2.0)), r->pairs_used);
}

typedef struct
{
    const localization_observation_t *observations;
    size_t count;
    const localization_robust_config_t *config;

} calculate_robust_far_t;

static esp_err_t calculate_robust_far_solve(const localization_extended_bounds_t *bounds, void *context, void *result,
                                            localization_search_candidate_t *candidate)
{
    const calculate_robust_far_t *far = (const calculate_robust_far_t *)context;
    const esp_err_t err = localization_robust_solve(far->observations, far->count, bounds, far->config, (localization_robust_result_t *)result);
    if (err == ESP_OK) {
        *candidate = calculate_robust_candidate((const localization_robust_result_t *)result, far->config->timing_uncertainty_us);
    }
    return err;
}

typedef struct
{
    const localization_psp_observation_t *observations;
    size_t count;
    const localization_psp_config_t *config;

} calculate_psp_far_t;

static esp_err_t calculate_psp_far_solve(const localization_extended_bounds_t *bounds, void *context, void *result,
                                         localization_search_candidate_t *candidate)
{
    const calculate_psp_far_t *far = (const calculate_psp_far_t *)context;
    const esp_err_t err = localization_psp_solve(far->observations, far->count, bounds, far->config, (localization_psp_result_t *)result);
    if (err == ESP_OK) {
        *candidate = calculate_psp_candidate((const localization_psp_result_t *)result, far->config->timing_uncertainty_us);
    }
    return err;
}

typedef struct
{
    const localization_xcorr_channel_t *channels;
    size_t channel_count;
    const localization_xcorr_pair_t *pairs;
    size_t pair_count;
    const localization_xcorr_tdoa_config_t *config;

} calculate_xcorr_far_t;

static esp_err_t calculate_xcorr_far_solve(const localization_extended_bounds_t *bounds, void *context, void *result,
                                           localization_search_candidate_t *candidate)
{
    const calculate_xcorr_far_t *far = (const calculate_xcorr_far_t *)context;
    const esp_err_t err = localization_xcorr_tdoa_locate(far->channels, far->channel_count, far->pairs, far->pair_count, bounds, far->config,
                                                         (localization_xcorr_tdoa_result_t *)result);
    if (err == ESP_OK) {
        *candidate = calculate_xcorr_candidate((const localization_xcorr_tdoa_result_t *)result, far->config->timing_uncertainty_us);
    }
    return err;
}

/* Runs a shell far pass under `deadline`; a failure keeps the near result and reports no far pass. */
static void calculate_shell_far(
    const calculate_search_t *search,
    const localization_extended_bounds_t *near_bounds,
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
    const esp_err_t err = localization_search_shell_far(near_bounds, &search->box, solve, context, near_candidate, result, scratch, best,
                                                        result_size, candidates, deadline, outcome);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "LOC_SEARCH shell far pass failed: %s", esp_err_to_name(err));
        memset(outcome, 0, sizeof(*outcome));
    }
}

/* The scan filter with the volume: FREE stays excluded; what the artifact calls outside it is admitted as UNKNOWN where the volume holds it. */
typedef struct
{
    const scan_occupancy_t *occupancy;
    const localization_search_volume_t *volume;

} scan_volume_filter_t;

static bool scan_volume_candidate_allowed(const localization_point3d_t *candidate, void *context)
{
    const scan_volume_filter_t *filter = (const scan_volume_filter_t *)context;
    const scan_occupancy_class_t cls = localization_search_volume_classify(filter->occupancy, filter->volume, candidate);
    return cls == SCAN_OCCUPANCY_UNKNOWN || cls == SCAN_OCCUPANCY_OCCUPIED;
}

/* An observation-indexed mask (bit i: observations[i]) as a channel mask. */
static uint32_t observation_mask_to_channels(uint32_t observation_mask, const size_t *channel, size_t count)
{
    uint32_t channels = 0U;
    for (size_t i = 0U; i < count; ++i) {
        if ((observation_mask & (1U << i)) != 0U) {
            channels |= 1U << channel[i];
        }
    }
    return channels;
}


/*
 * MAX-147/162: loads the compact scan occupancy saved beside THIS session's
 * scan (never another session's or the object's latest). ESP_ERR_NOT_FOUND
 * when the session has no occupancy artifact.
 */
static esp_err_t load_session_occupancy(
    const char *object_id,
    const char *session_id,
    scan_occupancy_t *occupancy
)
{
    char path[192];
    const int written = snprintf(
        path, sizeof(path), "%s/%s/sessions/%s/occupancy-v1.bin",
        STORAGE_MANAGER_OBJECTS_PATH, object_id, session_id
    );
    if (written <= 0 || (size_t)written >= sizeof(path)) {
        return ESP_ERR_INVALID_SIZE;
    }

    esp_err_t err = storage_manager_operation_begin();
    if (err != ESP_OK) {
        return err;
    }
    /* The session's own file, else the shared scan its placement uses (one scan serves every recording). */
    if (scan_artifact_resolve(STORAGE_MANAGER_OBJECTS_PATH, object_id, session_id, "occupancy-v1.bin", path, sizeof(path)) != 0) {
        storage_manager_operation_end();
        return ESP_ERR_INVALID_SIZE;
    }
    uint8_t *data = NULL;
    size_t length = 0U;
    FILE *file = fopen(path, "rb");
    if (file == NULL) {
        err = ESP_ERR_NOT_FOUND;
    } else {
        long size = -1L;
        if (fseek(file, 0L, SEEK_END) == 0) {
            size = ftell(file);
        }
        if (size <= 0L || (unsigned long)size > SCAN_OCCUPANCY_MAX_BYTES || fseek(file, 0L, SEEK_SET) != 0) {
            err = ESP_ERR_INVALID_SIZE;
        } else {
            data = heap_caps_malloc((size_t)size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (data == NULL) {
                err = ESP_ERR_NO_MEM;
            } else if (fread(data, 1U, (size_t)size, file) != (size_t)size) {
                err = ESP_FAIL;
            } else {
                length = (size_t)size;
            }
        }
        fclose(file);
    }
    storage_manager_operation_end();

    if (err == ESP_OK) {
        err = scan_occupancy_parse(data, length, occupancy);
    }
    heap_caps_free(data);
    return err;
}


typedef struct
{
    FILE *file;
    uint8_t *buffer;
    size_t requested_bytes;
    size_t bytes_read;
} localization_scan_identity_read_t;


static uint32_t localization_scan_crc32_update(
    uint32_t crc,
    const uint8_t *bytes,
    size_t length
)
{
    for (size_t i = 0U; i < length; ++i) {
        crc ^= bytes[i];
        for (unsigned bit = 0U; bit < 8U; ++bit) {
            const uint32_t mask = (uint32_t)-(int32_t)(crc & 1U);
            crc = (crc >> 1U) ^ (0xEDB88320U & mask);
        }
    }
    return crc;
}


static esp_err_t localization_scan_identity_read_chunk(void *context)
{
    localization_scan_identity_read_t *read = (localization_scan_identity_read_t *)context;
    if (read == NULL || read->file == NULL || read->buffer == NULL || read->requested_bytes == 0U) {
        return ESP_ERR_INVALID_ARG;
    }
#ifdef ESP_PLATFORM
    if (power_control_is_shutdown_requested()) {
        return ESP_ERR_INVALID_STATE;
    }
#endif
    read->bytes_read = fread(read->buffer, 1U, read->requested_bytes, read->file);
    return read->bytes_read == read->requested_bytes && !ferror(read->file)
        ? ESP_OK
        : ESP_FAIL;
}


static esp_err_t localization_scan_identity_run_chunk(
    localization_scan_identity_read_t *read
)
{
#ifdef ESP_PLATFORM
    return storage_bulk_admission_run_chunk(localization_scan_identity_read_chunk, read);
#else
    return localization_scan_identity_read_chunk(read);
#endif
}


/*
 * The host harness supplies scan-v1.bin beside its occupancy fixture under
 * STORAGE_MANAGER_OBJECTS_PATH, the same I/O seam used by load_session_occupancy.
 * On device, each bounded read is admitted independently so active bulk work
 * can pause identity calculation and a pending shutdown stops at a chunk edge.
 */
static esp_err_t load_session_scan_frame_id(
    const char *object_id,
    const char *session_id,
    char frame_id[SCAN_OCCUPANCY_FRAME_ID_SIZE],
    unsigned char sha256_out[SCAN_SHA256_BYTES],
    bool recording_setup
)
{
    if (object_id == NULL || session_id == NULL || frame_id == NULL || sha256_out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    char path[192];
    const int written = snprintf(
        path, sizeof(path), "%s/%s/sessions/%s/scan-v1.bin",
        STORAGE_MANAGER_OBJECTS_PATH, object_id, session_id
    );
    if (written <= 0 || (size_t)written >= sizeof(path)) {
        return ESP_ERR_INVALID_SIZE;
    }

    esp_err_t err = storage_manager_operation_begin();
    if (err != ESP_OK) {
        return err;
    }
    /* The session's own file, else the shared scan its placement uses (one scan serves every recording). */
    if (scan_artifact_resolve(STORAGE_MANAGER_OBJECTS_PATH, object_id, session_id, "scan-v1.bin", path, sizeof(path)) != 0) {
        storage_manager_operation_end();
        return ESP_ERR_INVALID_SIZE;
    }

    FILE *file = fopen(path, "rb");
    uint8_t *buffer = NULL;
    if (file == NULL) {
        err = ESP_ERR_NOT_FOUND;
    } else {
        long file_size = -1L;
        if (fseek(file, 0L, SEEK_END) == 0) {
            file_size = ftell(file);
        }
        if (file_size <= 0L || fseek(file, 0L, SEEK_SET) != 0) {
            err = ESP_ERR_INVALID_SIZE;
        } else {
            buffer = heap_caps_malloc(
                LOCALIZATION_SCAN_IDENTITY_CHUNK_BYTES,
                MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT
            );
            if (buffer == NULL) {
                err = ESP_ERR_NO_MEM;
            } else {
                uint32_t crc = 0xFFFFFFFFU;
                scan_sha256_t sha;
                scan_sha256_init(&sha);
                unsigned char ref[SCAN_PHONE_REF_SIZE];
                size_t remaining = (size_t)file_size;
                while (remaining > 0U && err == ESP_OK) {
                    const size_t chunk_bytes = remaining < LOCALIZATION_SCAN_IDENTITY_CHUNK_BYTES
                        ? remaining
                        : LOCALIZATION_SCAN_IDENTITY_CHUNK_BYTES;
                    localization_scan_identity_read_t read = {
                        .file = file,
                        .buffer = buffer,
                        .requested_bytes = chunk_bytes,
                        .bytes_read = 0U,
                    };
                    err = recording_setup ? localization_scan_identity_read_chunk(&read)
                                          : localization_scan_identity_run_chunk(&read);
                    if (err == ESP_OK) {
                        scan_ref_capture_prefix(ref, (size_t)file_size - remaining, buffer, read.bytes_read);
                        crc = localization_scan_crc32_update(crc, buffer, read.bytes_read);
                        scan_sha256_update(&sha, buffer, read.bytes_read);
                        remaining -= read.bytes_read;
                    }
                }
                if (err == ESP_OK) scan_sha256_final(&sha, sha256_out);
                else scan_sha256_abort(&sha);
                if (err == ESP_OK && scan_ref_magic(ref, (size_t)file_size)) {
                    if (!scan_ref_valid(ref, (size_t)file_size)) err = ESP_ERR_INVALID_RESPONSE;
                    else {
                        crc = ~scan_ref_u32(ref + 12);
                        memcpy(sha256_out, ref + 16, SCAN_SHA256_BYTES);
                    }
                }
                if (err == ESP_OK) {
                    crc ^= 0xFFFFFFFFU;
                    const int frame_written = snprintf(
                        frame_id, SCAN_OCCUPANCY_FRAME_ID_SIZE,
                        "scan-crc32:%08x", (unsigned)crc
                    );
                    if (frame_written <= 0 ||
                        (size_t)frame_written >= SCAN_OCCUPANCY_FRAME_ID_SIZE) {
                        err = ESP_ERR_INVALID_SIZE;
                    }
                }
            }
        }
        if (fclose(file) != 0 && err == ESP_OK) {
            err = ESP_FAIL;
        }
    }

    heap_caps_free(buffer);
    storage_manager_operation_end();
    if (err != ESP_OK) {
        frame_id[0] = '\0';
    }
    return err;
}


static esp_err_t session_occupancy_probe(const char *object_id, const char *session_id)
{
    char path[192];
    const int written = snprintf(
        path, sizeof(path), "%s/%s/sessions/%s/occupancy-v1.bin",
        STORAGE_MANAGER_OBJECTS_PATH, object_id, session_id
    );
    if (written <= 0 || (size_t)written >= sizeof(path)) {
        return ESP_ERR_INVALID_SIZE;
    }
    const esp_err_t err = storage_manager_operation_begin();
    if (err != ESP_OK) {
        return err;
    }
    /* The session's own file, else the shared scan its placement uses (one scan serves every recording). */
    if (scan_artifact_resolve(STORAGE_MANAGER_OBJECTS_PATH, object_id, session_id, "occupancy-v1.bin", path, sizeof(path)) != 0) {
        storage_manager_operation_end();
        return ESP_ERR_INVALID_SIZE;
    }
    FILE *file = fopen(path, "rb");
    const bool found = file != NULL;
    if (found) {
        fclose(file);
    }
    storage_manager_operation_end();
    return found ? ESP_OK : ESP_ERR_NOT_FOUND;
}


static void localization_calculate_set_scan_provenance(
    localization_run_record_t *record,
    bool constraint_applied,
    const scan_occupancy_t *occupancy
)
{
    if (record == NULL) {
        return;
    }
    record->scan_provenance_present = true;
    record->scan_constraint_applied = false;
    record->scan_frame_id[0] = '\0';
    record->occupancy_created_at_ms = 0U;
    record->registration_geometry_computed_at_ms = 0U;
    if (!constraint_applied || occupancy == NULL) {
        return;
    }

    const size_t frame_id_length = strnlen(occupancy->frame_id, sizeof(occupancy->frame_id));
    if (frame_id_length == 0U || frame_id_length >= sizeof(record->scan_frame_id)) {
        return;
    }
    memcpy(record->scan_frame_id, occupancy->frame_id, frame_id_length + 1U);
    record->scan_constraint_applied = true;
    record->occupancy_created_at_ms = occupancy->created_at_ms;
    record->registration_geometry_computed_at_ms =
        occupancy->registration.geometry_computed_at_ms;
}


static bool record_has_rejection_class(const localization_run_record_t *record)
{
    return record != NULL &&
        (record->solved || record->rejection_reason[0] == '\0' ||
         record->failure_class != LOCALIZATION_FAILURE_CLASS_NONE);
}


static esp_err_t localization_calculate_write_picks_retry(
    const char *object_id,
    const char *session_id,
    const localization_pick_record_t *record
)
{
    esp_err_t err = localization_run_store_write_picks(object_id, session_id, record);
    if (err != ESP_OK) {
        err = localization_run_store_write_picks(object_id, session_id, record);
    }
    return err;
}


static esp_err_t localization_calculate_persist_trace_rejection(
    const char *object_id,
    const char *session_id,
    const localization_calculate_config_t *config,
    const object_store_geometry_t *geometry,
    uint32_t channel_mask,
    localization_dimensionality_t dimensionality,
    uint64_t computed_at_ms,
    size_t frame_count,
    int64_t session_epoch_timestamp_us,
    const char *reason,
    localization_calculate_summary_t *summary
)
{
    localization_run_record_t record = {0};
    record.schema_version = LOCALIZATION_RUN_SCHEMA_VERSION;
    record.scan_provenance_present = true;
    snprintf(record.object_id, sizeof(record.object_id), "%s", object_id);
    snprintf(record.session_id, sizeof(record.session_id), "%s", session_id);
    record.computed_at_ms = computed_at_ms;
    record.kind = LOCALIZATION_RUN_KIND_INDIVIDUAL_METHOD;
    snprintf(record.method_name, sizeof(record.method_name), "%s", "localization_analysis");
    record.method_version = LOCALIZATION_CALCULATE_METHOD_VERSION;
    record.channel_mask_rejected = channel_mask;
    record.dimensionality = dimensionality;
    record.geometry_computed_at_ms = localization_calculate_geometry_computed_at_ms(geometry);
    snprintf(record.propagation_model_name, sizeof(record.propagation_model_name), "%s",
             config->propagation_model_name);
    snprintf(record.material, sizeof(record.material), "%s", config->material);
    record.propagation_speed_mps = config->propagation_speed_mps;
    record.propagation_speed_uncertainty_mps = config->propagation_speed_uncertainty_mps;
    record.session_epoch_known = true;
    record.session_epoch_timestamp_us = session_epoch_timestamp_us;
    record.analysis_window_start_index = 0U;
    record.analysis_window_frames = frame_count;
    snprintf(record.rejection_reason, sizeof(record.rejection_reason), "%s", reason);
    record.failure_class = LOCALIZATION_FAILURE_CLASS_RECORD_AGAIN;

    summary->methods_total = 1U;
    summary->methods_completed = 1U;
    summary->methods_attempted = 1U;
    const esp_err_t err = localization_run_store_write(object_id, session_id, &record);
    if (err == ESP_OK) {
        summary->methods_persisted = 1U;
    }
    return err;
}


static const char *secondary_pick_reason(
    const geophone_channel_pick_t *pick,
    size_t primary_sample_index
)
{
    if (pick->status == GEOPHONE_PICK_ACCEPTED) {
        return "accepted";
    }
    if (pick->status == GEOPHONE_PICK_REJECTED_LOW_SNR) {
        return pick->arrival_sample_index <= primary_sample_index ? "not_after_p" : "low_snr";
    }
    return "no_trigger";
}


static void localization_calculate_store_s_pick(
    localization_pick_phase_t *phase,
    const geophone_channel_pick_t *pick,
    size_t primary_sample_index,
    uint32_t sample_rate_hz
)
{
    memset(phase, 0, sizeof(*phase));
    phase->present = true;
    phase->fields_present = LOCALIZATION_PICK_PHASE_FIELD_STATUS |
        LOCALIZATION_PICK_PHASE_FIELD_METHOD;
    phase->status = pick->status;
    phase->method = pick->method;
    snprintf(phase->reason, sizeof(phase->reason), "%s",
             secondary_pick_reason(pick, primary_sample_index));
    if (pick->status == GEOPHONE_PICK_REJECTED_NO_TRIGGER) {
        return;
    }
    phase->fields_present |= LOCALIZATION_PICK_PHASE_FIELD_SAMPLE_INDEX |
        LOCALIZATION_PICK_PHASE_FIELD_SUBSAMPLE_OFFSET |
        LOCALIZATION_PICK_PHASE_FIELD_ARRIVAL_TIME_US |
        LOCALIZATION_PICK_PHASE_FIELD_SNR |
        LOCALIZATION_PICK_PHASE_FIELD_UNCERTAINTY_US;
    phase->sample_index = pick->arrival_sample_index;
    phase->subsample_offset = pick->arrival_subsample_offset;
    phase->arrival_time_us = (double)localization_calculate_arrival_time_us(
        pick->arrival_sample_index, sample_rate_hz
    );
    phase->snr = pick->snr;
    phase->uncertainty_us = sample_rate_hz > 0U
        ? (double)pick->uncertainty_samples * 1.0e6 / (double)sample_rate_hz
        : 0.0;
}


static int64_t monotonic_us(void)
{
    return esp_timer_get_time();
}


static void free_channel_buffers(
    float *channel_samples[OBJECT_STORE_POD_COUNT]
)
{
    for (size_t i = 0U; i < OBJECT_STORE_POD_COUNT; ++i) {
        if (channel_samples[i] != NULL) {
            heap_caps_free(channel_samples[i]);
            channel_samples[i] = NULL;
        }
    }
}


static void localization_calculate_persist_memory_failure(
    const char *object_id,
    const char *session_id,
    const localization_calculate_config_t *config,
    const object_store_geometry_t *geometry,
    uint32_t channel_mask,
    localization_dimensionality_t dimensionality,
    uint64_t computed_at_ms,
    localization_calculate_summary_t *summary
)
{
    localization_run_record_t record = {0};
    record.schema_version = LOCALIZATION_RUN_SCHEMA_VERSION;
    record.scan_provenance_present = true;
    snprintf(record.object_id, sizeof(record.object_id), "%s", object_id);
    snprintf(record.session_id, sizeof(record.session_id), "%s", session_id);
    record.computed_at_ms = computed_at_ms;
    record.kind = LOCALIZATION_RUN_KIND_INDIVIDUAL_METHOD;
    snprintf(record.method_name, sizeof(record.method_name), "localization_analysis");
    record.method_version = LOCALIZATION_CALCULATE_METHOD_VERSION;
    record.channel_mask_rejected = channel_mask;
    record.dimensionality = dimensionality;
    record.geometry_computed_at_ms =
        localization_calculate_geometry_computed_at_ms(geometry);
    snprintf(
        record.propagation_model_name, sizeof(record.propagation_model_name),
        "%s", config->propagation_model_name
    );
    snprintf(record.material, sizeof(record.material), "%s", config->material);
    record.propagation_speed_mps = config->propagation_speed_mps;
    record.propagation_speed_uncertainty_mps =
        config->propagation_speed_uncertainty_mps;
    record.failure_class = LOCALIZATION_FAILURE_CLASS_INTERNAL;
    snprintf(
        record.rejection_reason, sizeof(record.rejection_reason),
        "insufficient_memory"
    );

    summary->methods_total = 1U;
    summary->methods_completed = 1U;
    summary->methods_attempted = 1U;
    if (localization_run_store_write(object_id, session_id, &record) == ESP_OK) {
        summary->methods_persisted = 1U;
    }
}


/*
 * Event search over a recording longer than one analysis window. The whole session is visited once, in chunks, through a
 * rolling window of the analysis size; every half window the pick stage is run on it (DC removal, one pick per channel,
 * the same cross-channel physical consistency gate as the analysis) and the window whose consistent picks are most
 * numerous (then strongest, then earliest) is the one analysed in full. Only the window and its per-channel copies are
 * in PSRAM, never the recording. A gap or a non-monotonic timestamp anywhere rejects the recording, as it does for the
 * first window.
 */
typedef struct
{
    const localization_calculate_config_t *config;
    const object_store_geometry_t *geometry;
    uint32_t sample_rate_hz;
    size_t window_frames;
    size_t hop_frames;
    seismic_frame_t *window;
    float *channel[OBJECT_STORE_POD_COUNT];
    size_t filled;
    size_t unscored;
    uint64_t window_first_index;
    uint64_t next_index;
    uint64_t total_frames;
    uint64_t expected_frames;     /* the recording's length, for the progress report */
    uint32_t reported_percent;
    int64_t epoch_us;
    int64_t last_timestamp_us;
    seismic_frame_t last_frame;   /* the last frame of the previous chunk: the left edge of a hole to repair */
    uint32_t repaired_samples;    /* frames interpolated into the window for short holes (they are not in the file) */
    uint64_t first_gap_frame;     /* frames scanned before the discontinuity that rejected the recording */
    bool first_gap_flag;          /* the block carried the recorder's gap flag */
    size_t first_gap_chunk_frames;
    uint64_t first_gap_prev_index;
    uint64_t first_gap_next_index;
    const char *problem;
    bool best_valid;
    uint64_t best_start;
    uint64_t best_first_pick;   /* absolute index of the earliest consistent pick of the best window */
    size_t best_count;
    double best_snr;
    size_t best_span;
    double axis_error_m;
    size_t burst_span;
    uint64_t burst_start;
    uint64_t next_short_start;
    esp_err_t err;
} localization_event_search_t;


static esp_err_t localization_event_score_span(
    localization_event_search_t *search, size_t offset, size_t n, bool recording_end)
{
    if (n == 0U) {
        return ESP_OK;
    }
    double arrival_s[OBJECT_STORE_POD_COUNT] = { 0 };
    localization_point3d_t positions[OBJECT_STORE_POD_COUNT];
    memset(positions, 0, sizeof(positions));
    uint32_t accepted_mask = 0U;
    double snr[OBJECT_STORE_POD_COUNT] = { 0 };
    size_t arrival_index[OBJECT_STORE_POD_COUNT] = { 0 };

    for (size_t ch = 0U; ch < OBJECT_STORE_POD_COUNT; ++ch) {
        if (!search->geometry->pods[ch].computed) {
            continue;
        }
        positions[ch] = localization_calculate_sensor_position(&search->geometry->pods[ch]);
        float *samples = search->channel[ch];
        for (size_t i = 0U; i < n; ++i) {
            samples[i] = search->window[offset + i].channel_uv[ch];
        }
        const seismic_dsp_config_t dsp_config = {
            .sample_rate_hz = search->sample_rate_hz,
            .requested_stages = SEISMIC_DSP_STAGE_DC_REMOVAL,
        };
        esp_err_t err = seismic_dsp_init(&dsp_config);
        seismic_dsp_result_t dsp_result;
        if (err == ESP_OK) {
            err = seismic_dsp_process_block(samples, n, false, &dsp_result);
        }
        if (err != ESP_OK) {
            return err;
        }
        geophone_channel_pick_t pick;
        memset(&pick, 0, sizeof(pick));
        pick.status = GEOPHONE_PICK_REJECTED_NO_TRIGGER;
        geophone_event_pick_channel_arrival_with_saturation(
            samples, n, search->sample_rate_hz, &search->config->pick_config, false, &pick
        );
        /* An arrival at the very end of the window has no samples after it for the SNR window and the refinement: such
         * a window holds a cut-off event, the next (overlapping) one holds it whole. The end of the recording has no
         * next window, so there it counts. */
        const size_t after_arrival = search->config->pick_config.snr_signal_window_samples +
            search->config->pick_config.refine_lookahead_samples;
        if (pick.status == GEOPHONE_PICK_ACCEPTED && (recording_end || pick.arrival_sample_index + after_arrival <= n)) {
            arrival_s[ch] = localization_calculate_pick_sample_position(&pick) / (double)search->sample_rate_hz;
            accepted_mask |= (1U << ch);
            snr[ch] = pick.snr;
            arrival_index[ch] = pick.arrival_sample_index;
        }
    }

    const double tolerance_s =
        3.0 * search->config->timing_uncertainty_us / 1.0e6 + 1.0 / (double)search->sample_rate_hz;
    const uint32_t consistent_mask = localization_bounded_pick_mask(
        arrival_s, positions, OBJECT_STORE_POD_COUNT, accepted_mask,
        localization_calculate_gate_min_speed_mps(search->config), 0.0, tolerance_s, search->axis_error_m
    );
    size_t consistent_count = 0U;
    size_t first_pick = SIZE_MAX;
    /*
     * The strength of a window's event is the SNR of the picks that belong to it: a glitch on another channel that the
     * consistency gate rejected used to add its SNR too, so of two events seen by the same number of channels the
     * weaker one won when a spike happened to sit in its window.
     */
    double snr_sum = 0.0;
    for (size_t ch = 0U; ch < OBJECT_STORE_POD_COUNT; ++ch) {
        if ((consistent_mask & (1U << ch)) != 0U) {
            ++consistent_count;
            snr_sum += snr[ch];
            if (arrival_index[ch] < first_pick) {
                first_pick = arrival_index[ch];
            }
        }
    }
    /* Fewer than three consistent channels is noise or one channel's glitch, never an event. A window must beat the
     * best so far strictly, so of two equal events the earlier one stays. */
    const bool full = n == search->filled;
    /* Retain a secondary window only if no normal span wins. The final
     * read repeats detection with the rail counts and channel health. */
    if (full && !search->best_valid && !search->burst_span && consistent_count < 3 &&
        search->expected_frames > search->window_frames && !search->repaired_samples) {
        localization_event_channel_input_t probe[OBJECT_STORE_POD_COUNT] = {0};
        for (size_t ch = 0; ch < OBJECT_STORE_POD_COUNT; ++ch) {
            probe[ch].sensor_position = positions[ch];
            probe[ch].pick.status = GEOPHONE_PICK_REJECTED_NO_TRIGGER;
        }
        (void)recover_burst(search->channel, n, search->sample_rate_hz, search->config, probe, 0, search->axis_error_m);
        for (size_t ch = 0; ch < OBJECT_STORE_POD_COUNT; ++ch) {
            if (probe[ch].pick.status == GEOPHONE_PICK_ACCEPTED) {
                search->burst_start = search->window_first_index;
                search->burst_span = n;
                break;
            }
        }
    }
    const bool previous_full = search->best_span == search->window_frames;
    if (consistent_count >= 3U && (
            !search->best_valid || (full && !previous_full) ||
            (full == previous_full && (consistent_count > search->best_count ||
             (consistent_count == search->best_count && snr_sum > search->best_snr))))) {
        search->best_valid = true;
        search->best_span = full ? search->window_frames : n;
        search->best_start = search->window_first_index + offset;
        search->best_first_pick = search->best_start + (uint64_t)first_pick;
        search->best_count = consistent_count;
        search->best_snr = snr_sum;
    }
    return ESP_OK;
}


static esp_err_t localization_event_search_score(localization_event_search_t *search, bool recording_end)
{
    search->unscored = 0U;
    esp_err_t err = localization_event_score_span(search, 0U, search->filled, recording_end);
    /* Keep a successful normal search. Otherwise isolate bursts: unrelated crossings
     * seconds apart make one long pick ambiguous. One second is the minimum analysis
     * window and its half-hop covers the standard 100 ms noise + 2 x 200 ms LTA lead-in.
     * Reuse the same buffers, SNR, ambiguity and physical consistency checks. */
    const size_t span = search->sample_rate_hz;
    if (err != ESP_OK || search->best_span == search->window_frames ||
        span < 2U || span > search->window_frames / 2U || span >= search->filled) {
        return err;
    }
    const uint64_t last = search->window_first_index + search->filled - span;
    while (search->next_short_start <= last) {
        const size_t offset = (size_t)(search->next_short_start - search->window_first_index);
        err = localization_event_score_span(search, offset, span, false);
        if (err != ESP_OK) return err;
        search->next_short_start += span / 2U;
    }
    return ESP_OK;
}

static esp_err_t localization_event_search_append(
    localization_event_search_t *search,
    const seismic_frame_t *frames,
    size_t count
)
{
    size_t offset = 0U;
    while (offset < count) {
        const size_t space = search->window_frames - search->filled;
        const size_t take = count - offset < space ? count - offset : space;
        memcpy(&search->window[search->filled], &frames[offset], take * sizeof(*frames));
        search->filled += take;
        search->unscored += take;
        offset += take;
        if (search->filled == search->window_frames) {
            const esp_err_t err = localization_event_search_score(search, false);
            if (err != ESP_OK) {
                search->err = err;
                return err;
            }
            memmove(
                search->window, &search->window[search->hop_frames],
                (search->window_frames - search->hop_frames) * sizeof(*search->window)
            );
            search->filled = search->window_frames - search->hop_frames;
            search->window_first_index += search->hop_frames;
        }
    }
    return ESP_OK;
}


static esp_err_t localization_event_search_chunk(
    const seismic_frame_t *frames,
    size_t count,
    uint64_t first_source_index,
    bool gap_before,
    void *context
)
{
    localization_event_search_t *search = context;
    if (search->problem != NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (search->total_frames == 0U) {
        search->epoch_us = frames[0].timestamp_us;
    }
    uint32_t hole_missing = 0U;
    const bool first_chunk = search->total_frames == 0U;
    const bool repairable = !first_chunk && gap_before &&
        localization_calculate_gap_is_repairable(
            search->next_index - 1U, first_source_index, search->repaired_samples, search->sample_rate_hz, &hole_missing
        );
    /* A flag on the first block, a flag without a short index jump, or an index jump without the flag all stay
     * rejected: only a hole of known, small length is repaired. */
    const bool rejected = first_chunk ? gap_before : (gap_before ? !repairable : first_source_index != search->next_index);
    if (rejected) {
        search->problem = LOCALIZATION_RUN_REJECTION_REASON_SESSION_GAP;
        search->first_gap_frame = search->total_frames;
        search->first_gap_prev_index = search->next_index;
        search->first_gap_next_index = first_source_index;
        search->first_gap_flag = gap_before;
        search->first_gap_chunk_frames = count;
        return ESP_ERR_INVALID_STATE;
    }
    for (size_t i = 0U; i < count; ++i) {
        const int64_t previous = i > 0U ? frames[i - 1U].timestamp_us : search->last_timestamp_us;
        if ((i > 0U || search->total_frames > 0U) && frames[i].timestamp_us <= previous) {
            search->problem = LOCALIZATION_RUN_REJECTION_REASON_TIMESTAMP_NON_MONOTONIC;
            return ESP_ERR_INVALID_STATE;
        }
    }

    if (repairable) {
        for (uint32_t k = 1U; k <= hole_missing; ++k) {
            seismic_frame_t synthetic;
            localization_calculate_interpolate_gap_frame(&search->last_frame, &frames[0], k, hole_missing, &synthetic);
            const esp_err_t append_err = localization_event_search_append(search, &synthetic, 1U);
            if (append_err != ESP_OK) {
                search->err = append_err;
                return append_err;
            }
        }
        search->repaired_samples += hole_missing;
    }
    {
        const esp_err_t append_err = localization_event_search_append(search, frames, count);
        if (append_err != ESP_OK) {
            return append_err;
        }
    }
    search->total_frames += count;
    search->next_index = first_source_index + count;
    search->last_timestamp_us = frames[count - 1U].timestamp_us;
    search->last_frame = frames[count - 1U];
    if (search->config != NULL && search->config->stage_progress != NULL && search->expected_frames > 0U) {
        const uint64_t scanned = search->total_frames < search->expected_frames ? search->total_frames : search->expected_frames;
        const uint32_t percent = (uint32_t)(scanned * 100ULL / search->expected_frames);
        if (percent > search->reported_percent) {
            search->reported_percent = percent;
            search->config->stage_progress(percent, search->config->stage_progress_context);
        }
    }
    return ESP_OK;
}


/* One builder per method: the near method writes its record with it, and a far pass that changed the result writes it again. */
static void calculate_traveltime_record(
    const localization_calculate_run_context_t *context,
    esp_err_t err,
    const localization_traveltime_result_t *result,
    uint32_t used_mask,
    uint32_t rejected_mask,
    const localization_calculate_config_t *config,
    bool planar,
    localization_run_record_t *record
)
{
    localization_calculate_traveltime_to_run_record(
        context, err == ESP_OK ? result : NULL, used_mask, rejected_mask,
        LOCALIZATION_CALCULATE_METHOD_VERSION, config->timing_uncertainty_us, record
    );
    localization_calculate_apply_redundancy(record, localization_calculate_degrees_of_freedom(result->picks_used_count, planar));
}

static void calculate_suea_record(
    const localization_calculate_run_context_t *context,
    esp_err_t grid_err,
    esp_err_t err,
    const localization_suea_result_t *result,
    size_t observation_count,
    uint32_t used_mask,
    uint32_t rejected_mask,
    const localization_calculate_config_t *config,
    bool planar,
    localization_calculate_summary_t *summary,
    localization_run_record_t *record
)
{
    localization_calculate_suea_to_run_record(
        context, err == ESP_OK ? result : NULL, used_mask, rejected_mask,
        LOCALIZATION_CALCULATE_METHOD_VERSION, config->timing_uncertainty_us, record, &summary->suea_velocity_status
    );
    if (grid_err != ESP_OK) {
        localization_calculate_set_rejection(record, "SUEA grid model could not be built", LOCALIZATION_FAILURE_CLASS_INTERNAL);
    } else if (observation_count > 0U && err != ESP_OK) {
        localization_calculate_set_rejection(record, "SUEA solver call failed", LOCALIZATION_FAILURE_CLASS_INTERNAL);
    }
    localization_calculate_apply_redundancy(record, localization_calculate_degrees_of_freedom(result->picks_used_count, planar));
}

static void calculate_robust_record(
    const localization_calculate_run_context_t *context,
    esp_err_t err,
    const localization_robust_result_t *result,
    const size_t *observation_channel,
    size_t observation_count,
    uint32_t used_mask,
    uint32_t rejected_mask,
    const localization_calculate_config_t *config,
    localization_run_record_t *record
)
{
    const uint32_t outliers = observation_mask_to_channels(
        err == ESP_OK ? result->outlier_mask : 0U, observation_channel, observation_count
    );
    localization_calculate_robust_to_run_record(
        context, err == ESP_OK ? result : NULL, used_mask & ~outliers, rejected_mask | outliers,
        LOCALIZATION_CALCULATE_METHOD_VERSION, config->timing_uncertainty_us, record
    );
    if (observation_count == 0U) {
        localization_calculate_set_rejection(record, "no accepted arrival pick for robust fit", LOCALIZATION_FAILURE_CLASS_RECORD_AGAIN);
    } else if (err != ESP_OK) {
        localization_calculate_set_rejection(record, "robust fit call failed", LOCALIZATION_FAILURE_CLASS_INTERNAL);
    }
    localization_calculate_apply_redundancy(record, err == ESP_OK ? result->degrees_of_freedom : -1);
}

static void calculate_psp_record(
    const localization_calculate_run_context_t *context,
    esp_err_t err,
    const localization_psp_result_t *result,
    const char *not_attempted_reason,
    size_t s_count,
    uint32_t used_mask,
    uint32_t rejected_mask,
    const localization_calculate_config_t *config,
    localization_run_record_t *record
)
{
    localization_calculate_psp_to_run_record(
        context, err == ESP_OK ? result : NULL, not_attempted_reason, LOCALIZATION_FAILURE_CLASS_RECORD_AGAIN,
        used_mask, rejected_mask, LOCALIZATION_CALCULATE_METHOD_VERSION, config->timing_uncertainty_us, record
    );
    if (s_count > 0U && err != ESP_OK) {
        localization_calculate_set_rejection(record, "joint P-TDOA and P-S fit call failed", LOCALIZATION_FAILURE_CLASS_INTERNAL);
    }
    if (err == ESP_OK) {
        localization_calculate_apply_redundancy(record, result->degrees_of_freedom);
    }
}

static void calculate_bayes_record(
    const localization_calculate_run_context_t *context,
    esp_err_t err,
    const localization_bayes_result_t *result,
    size_t observation_count,
    bool velocity_uncertain,
    uint32_t used_mask,
    uint32_t rejected_mask,
    const localization_calculate_config_t *config,
    bool planar,
    localization_run_record_t *record
)
{
    localization_calculate_bayes_to_run_record(
        context, err == ESP_OK ? result : NULL, "bayesian",
        "no accepted arrival pick", LOCALIZATION_FAILURE_CLASS_RECORD_AGAIN, velocity_uncertain,
        used_mask, rejected_mask, LOCALIZATION_CALCULATE_METHOD_VERSION, config->timing_uncertainty_us, record
    );
    if (observation_count > 0U && err != ESP_OK) {
        localization_calculate_set_rejection(record, "Bayesian location call failed", LOCALIZATION_FAILURE_CLASS_INTERNAL);
    }
    localization_calculate_apply_redundancy(record, localization_calculate_degrees_of_freedom(result->picks_used, planar));
}

static void calculate_eikonal_record(
    const localization_calculate_run_context_t *context,
    esp_err_t model_err,
    esp_err_t err,
    const localization_eikonal_result_t *result,
    size_t observation_count,
    bool velocity_uncertain,
    uint32_t used_mask,
    uint32_t rejected_mask,
    const localization_calculate_config_t *config,
    bool planar,
    localization_run_record_t *record
)
{
    localization_calculate_eikonal_to_run_record(
        context, err == ESP_OK ? result : NULL, "eikonal_fmm",
        observation_count > 0U ? "eikonal model could not be built" : "no accepted arrival pick",
        observation_count > 0U ? LOCALIZATION_FAILURE_CLASS_INTERNAL : LOCALIZATION_FAILURE_CLASS_RECORD_AGAIN,
        velocity_uncertain, used_mask, rejected_mask, LOCALIZATION_CALCULATE_METHOD_VERSION, config->timing_uncertainty_us, record
    );
    if (model_err == ESP_OK && observation_count > 0U && err != ESP_OK) {
        localization_calculate_set_rejection(record, "eikonal location call failed", LOCALIZATION_FAILURE_CLASS_INTERNAL);
    }
    localization_calculate_apply_redundancy(record, localization_calculate_degrees_of_freedom(result->picks_used, planar));
}

/* The methods with a far pass, in the order the far passes run: after every near method. */
typedef enum
{
    CALCULATE_FAR_TRAVELTIME = 0,
    CALCULATE_FAR_SEMBLANCE,
    CALCULATE_FAR_SUEA,
    CALCULATE_FAR_XCORR,
    CALCULATE_FAR_ROBUST,
    CALCULATE_FAR_PSP,
    CALCULATE_FAR_BAYES,
    CALCULATE_FAR_EIKONAL,
    CALCULATE_FAR_SCAN_TRAVELTIME,
    CALCULATE_FAR_SCAN_SEMBLANCE,
    CALCULATE_FAR_SCAN_SUEA,
    CALCULATE_FAR_SCAN_EIKONAL,
    CALCULATE_FAR_SCAN_SEMBLANCE_EIKONAL,
    CALCULATE_FAR_SCAN_BAYES,
    CALCULATE_FAR_COUNT

} calculate_far_kind_t;

typedef struct
{
    bool noted;                     /* the method is part of this run, with a record of its own */
    bool due;                       /* the near method ran and left a result a far pass may improve */
    size_t record_index;
    int64_t near_us;                /* what the near method took: the estimate for a far pass's first unit */

} calculate_far_job_t;

static void calculate_far_note(
    calculate_far_job_t *job,
    bool due,
    size_t record_index,
    int64_t near_started_us,
    int64_t now_us
)
{
    job->noted = true;
    job->due = due;
    job->record_index = record_index;
    job->near_us = now_us > near_started_us ? now_us - near_started_us : 0;
}

/* The voids' velocity field on a lattice of any cell: the sample radius follows the cell (see localization_calculate_scan_eikonal_velocity). */
static double calculate_scan_lattice_velocity(const localization_point3d_t *point, double cell_m, void *context)
{
    localization_calculate_scan_velocity_context_t lattice = *(const localization_calculate_scan_velocity_context_t *)context;
    lattice.sample_radius_m = 0.5 * cell_m;
    return localization_calculate_scan_eikonal_velocity(point, &lattice);
}

/* The coarse fields round the scan's voids, computed as a unit of the run's deadline unless a method before already did. */
static esp_err_t calculate_prepare_far_fields(
    const localization_search_eikonal_field_t *field,
    localization_search_eikonal_cache_t *cache,
    int64_t deadline_us,
    int64_t estimate_us,
    bool *stopped_out,
    bool *prepared_out
)
{
    *stopped_out = false;
    if (cache->coarse_ready) {
        return ESP_OK;
    }
    localization_search_deadline_t deadline;
    localization_search_deadline_init(&deadline, monotonic_us, deadline_us, estimate_us);
    if (!localization_search_unit_begin(&deadline)) {
        *stopped_out = true;
        return ESP_OK;
    }
    const esp_err_t err = localization_search_eikonal_coarse(field, cache);
    localization_search_unit_end(&deadline);
    *prepared_out = true;
    return err;
}

/* What the far Bayesian posterior needs for a finer model of the place it solves on its own. */
typedef struct
{
    const localization_search_eikonal_field_t *field;
    localization_search_eikonal_cache_t *cache;
    const localization_bayes_config_t *base;
    localization_bayes_config_t *config;
    localization_eikonal_travel_time_context_t *times;
    double voxel_m;

} calculate_bayes_local_t;

static const localization_bayes_config_t *calculate_bayes_local(const localization_search_box_t *competing, void *context)
{
    const calculate_bayes_local_t *local = (const calculate_bayes_local_t *)context;
    const localization_point3d_t centre = {
        0.5 * (competing->min_corner.x_m + competing->max_corner.x_m),
        0.5 * (competing->min_corner.y_m + competing->max_corner.y_m),
        0.5 * (competing->min_corner.z_m + competing->max_corner.z_m),
    };
    localization_search_box_t domain;
    if (!localization_search_eikonal_window_domain(local->field, local->cache, &centre, competing, &domain)) {
        return NULL;
    }
    const esp_err_t err = localization_search_eikonal_local(local->field, local->cache, &domain);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "LOC_SEARCH finer model of the competing place unavailable: %s", esp_err_to_name(err));
        return NULL;
    }
    local->times->model = &local->cache->local_model;
    local->times->fields = &local->cache->local_fields;
    *local->config = *local->base;
    local->config->travel_time_model.travel_time = localization_eikonal_travel_time;
    local->config->travel_time_model.context = local->times;
    local->config->model_error_floor_us = localization_calculate_discretization_error_us(
        fmax(local->cache->local_model.cell_m, local->voxel_m), local->base->velocity_mps
    );
    return local->config;
}

/* The record of SUEA round the scan's voids, from its near or its far solution. */
static void calculate_scan_suea_record(
    const localization_calculate_run_context_t *context,
    esp_err_t err,
    const localization_suea_result_t *result,
    const size_t *p_channel,
    size_t p_observation_count,
    uint32_t traveltime_used_mask,
    uint32_t all_channel_mask,
    const localization_calculate_config_t *config,
    bool planar,
    localization_velocity_status_t *velocity_status_out,
    localization_run_record_t *record
)
{
    const uint32_t used_mask = observation_mask_to_channels(
        err == ESP_OK ? result->pick_mask_used : 0U, p_channel, p_observation_count
    );
    localization_calculate_suea_to_run_record(
        context, err == ESP_OK ? result : NULL,
        used_mask != 0U ? used_mask : traveltime_used_mask,
        all_channel_mask & ~(used_mask != 0U ? used_mask : traveltime_used_mask),
        LOCALIZATION_CALCULATE_METHOD_VERSION, config->timing_uncertainty_us,
        record, velocity_status_out
    );
    localization_calculate_apply_redundancy(record, localization_calculate_degrees_of_freedom(result->picks_used_count, planar));
    snprintf(record->method_name, sizeof(record->method_name), "%s", "suea_scan_voids");
}

/* The same for eikonal location round the voids. */
static void calculate_scan_eikonal_record(
    const localization_calculate_run_context_t *context,
    esp_err_t err,
    const localization_eikonal_result_t *result,
    const char *failure_reason,
    localization_failure_class_t failure_class,
    bool velocity_uncertain,
    const size_t *participant_channel,
    size_t participants,
    uint32_t traveltime_used_mask,
    uint32_t traveltime_rejected_mask,
    const localization_calculate_config_t *config,
    bool planar,
    localization_run_record_t *record
)
{
    const uint32_t unreachable = observation_mask_to_channels(
        err == ESP_OK ? (result->pick_mask_unreachable | result->pick_mask_rejected) : 0U, participant_channel, participants
    );
    localization_calculate_eikonal_to_run_record(
        context, err == ESP_OK ? result : NULL, "eikonal_scan_voids",
        failure_reason, failure_class, velocity_uncertain,
        traveltime_used_mask & ~unreachable, traveltime_rejected_mask | unreachable,
        LOCALIZATION_CALCULATE_METHOD_VERSION, config->timing_uncertainty_us,
        record
    );
    localization_calculate_apply_redundancy(record, localization_calculate_degrees_of_freedom(result->picks_used, planar));
}

/* Whether this session's own scan may constrain the run, and why not when it may not. */
typedef struct
{
    esp_err_t occupancy_err;
    bool usable;
    const char *not_applied_reason;
    localization_failure_class_t not_applied_failure_class;

} session_scan_constraint_t;

static const char *scan_occupancy_failure_reason(esp_err_t err)
{
    return err == ESP_ERR_INVALID_VERSION
        ? "incompatible scan occupancy format (occupancy_version_mismatch): constraint not applied; regenerate occupancy"
        : "scan occupancy artifact unreadable or invalid: constraint not applied";
}


/* Loads the session's occupancy (the caller frees it when occupancy_err is ESP_OK) and, when usable, leaves its sensor -> scan transform ready. */
static session_scan_constraint_t resolve_session_scan_constraint(
    const char *object_id,
    const char *session_id,
    uint64_t geometry_computed_at_ms,
    seismic_recorder_localization_geometry_source_t geometry_source,
    scan_occupancy_t *occupancy,
    bool recording_setup
)
{
    const esp_err_t occupancy_err = load_session_occupancy(object_id, session_id, occupancy);
    char current_scan_frame_id[SCAN_OCCUPANCY_FRAME_ID_SIZE] = { 0 };
    unsigned char current_scan_sha256[SCAN_SHA256_BYTES] = { 0 };
    const esp_err_t scan_identity_err = occupancy_err == ESP_OK
        ? load_session_scan_frame_id(object_id, session_id, current_scan_frame_id, current_scan_sha256, recording_setup)
        : ESP_ERR_NOT_FOUND;
    /* The CRC32 id is only a corruption check: when the occupancy names the SHA-256 of its scan (issue #34), another scan with the same CRC32 does not match. */
    const bool scan_identity_matches = occupancy_err == ESP_OK &&
        scan_identity_err == ESP_OK && strcmp(occupancy->frame_id, current_scan_frame_id) == 0 &&
        (!occupancy->has_scan_sha256 || memcmp(occupancy->scan_sha256, current_scan_sha256, SCAN_SHA256_BYTES) == 0);
    const char *registration_reason = scan_identity_matches
        ? scan_occupancy_registration_reason(occupancy, geometry_computed_at_ms)
        : NULL;
    /*
     * The tag layout is expressed in the sensor frame (MAIN at the origin, Z up) like the Channel Sounding one, but its
     * orientation comes from the scan's vertical and azimuth, so it maps onto the scan by translation alone: MAIN's
     * position in the scan. Without a readable layout the stored (Channel Sounding) transform would be wrong for these
     * points, so the constraint is not applied.
     */
    seismic_recorder_tag_layout_t tag_layout;
    memset(&tag_layout, 0, sizeof(tag_layout));
    if (scan_identity_matches && registration_reason == NULL &&
        geometry_source == SEISMIC_RECORDER_LOCALIZATION_GEOMETRY_APRILTAG_LAYOUT &&
        !(seismic_recorder_read_session_tag_layout(object_id, session_id, &tag_layout) == ESP_OK && tag_layout.available)) {
        registration_reason = "tag_layout_unavailable";
    }
    /*
     * A sidecar made for another scan describes another camera frame (issues #26, #31, #34): the tag layout's main_scan_position and the registered
     * positions only mean something in the scan they were made for. An empty id is a legacy file without a binding and is used as before.
     */
    if (scan_identity_matches && registration_reason == NULL &&
        geometry_source == SEISMIC_RECORDER_LOCALIZATION_GEOMETRY_APRILTAG_LAYOUT &&
        tag_layout.scan_frame_id[0] != '\0' && strcmp(tag_layout.scan_frame_id, current_scan_frame_id) != 0) {
        registration_reason = "tag_layout_scan_mismatch";
    }
    if (scan_identity_matches && registration_reason == NULL &&
        geometry_source == SEISMIC_RECORDER_LOCALIZATION_GEOMETRY_APRILTAG_REGISTERED) {
        char registration_scan_id[SEISMIC_RECORDER_REGISTRATION_SCAN_ID_SIZE] = { 0 };
        if (seismic_recorder_read_session_registration_scan_id(object_id, session_id, registration_scan_id) == ESP_OK &&
            registration_scan_id[0] != '\0' && strcmp(registration_scan_id, current_scan_frame_id) != 0) {
            registration_reason = "registration_scan_mismatch";
        }
    }
    const bool usable = scan_identity_matches && registration_reason == NULL;
    if (usable && geometry_source == SEISMIC_RECORDER_LOCALIZATION_GEOMETRY_APRILTAG_LAYOUT) {
        double translation[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
        translation[3] = (double)tag_layout.main_scan_mm[0] / 1000.0;
        translation[7] = (double)tag_layout.main_scan_mm[1] / 1000.0;
        translation[11] = (double)tag_layout.main_scan_mm[2] / 1000.0;
        memcpy(occupancy->registration.sensor_to_scan, translation, sizeof(translation));
    }
    if (usable && geometry_source == SEISMIC_RECORDER_LOCALIZATION_GEOMETRY_APRILTAG_REGISTERED) {
        /*
         * The registered AprilTag centres are already positions in the scan's project frame (Z up): the sensor ->
         * scan transform maps the Channel Sounding layout there and must not be applied a second time to points
         * of this geometry, or every candidate is classified somewhere else in the scan.
         */
        static const double identity[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
        memcpy(occupancy->registration.sensor_to_scan, identity, sizeof(identity));
    }
    const char *not_applied_reason = occupancy_err != ESP_OK
        ? scan_occupancy_failure_reason(occupancy_err)
        : (scan_identity_err != ESP_OK
            ? "current scan identity unavailable (scan_identity_unavailable): constraint not applied"
            : (!scan_identity_matches
                ? "scan generation mismatch (scan_generation_mismatch): constraint not applied"
                : (registration_reason != NULL &&
                    strcmp(registration_reason, "reflected_transform") == 0
                    ? LOCALIZATION_RUN_REJECTION_REASON_REFLECTED_TRANSFORM
                    : (registration_reason != NULL && strcmp(registration_reason, "tag_layout_scan_mismatch") == 0
                        ? "tag layout was made for another scan (tag_layout_scan_mismatch): constraint not applied"
                        : (registration_reason != NULL && strcmp(registration_reason, "registration_scan_mismatch") == 0
                            ? "registration was made for another scan (registration_scan_mismatch): constraint not applied"
                            : "no valid sensor<->scan registration for this session geometry (MAX-145): constraint not applied")))));
    const localization_failure_class_t not_applied_failure_class =
        occupancy_err != ESP_OK || scan_identity_err != ESP_OK || !scan_identity_matches
            ? LOCALIZATION_FAILURE_CLASS_INTERNAL
            : LOCALIZATION_FAILURE_CLASS_MOVE_SENSORS;
    const session_scan_constraint_t constraint = { occupancy_err, usable, not_applied_reason, not_applied_failure_class };
    return constraint;
}


static esp_err_t calculate_session_search_volume(
    const char *object_id,
    const char *session_id,
    double horizontal_m,
    double below_m,
    localization_session_search_volume_t *out,
    bool recording_setup
)
{
    if (object_id == NULL || session_id == NULL || out == NULL || !localization_search_volume_extent_valid(horizontal_m, below_m)) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(out, 0, sizeof(*out));
    object_store_geometry_t geometry;
    memset(&geometry, 0, sizeof(geometry));
    seismic_recorder_localization_geometry_source_t geometry_source = SEISMIC_RECORDER_LOCALIZATION_GEOMETRY_CHANNEL_SOUNDING;
    esp_err_t err = seismic_recorder_read_session_localization_geometry(object_id, session_id, &geometry, &geometry_source, NULL);
    if (err != ESP_OK) {
        return err;
    }
    uint32_t channel_mask = 0U;
    const size_t participating = localization_calculate_participating_channels(&geometry, &channel_mask);
    const localization_dimensionality_t dimensionality = localization_dimensionality_classify(participating);
    if (dimensionality == LOCALIZATION_DIMENSIONALITY_INSUFFICIENT) {
        return ESP_ERR_INVALID_STATE;
    }
    localization_point3d_t positions[OBJECT_STORE_POD_COUNT];
    size_t position_count = 0U;
    for (size_t ch = 0U; ch < OBJECT_STORE_POD_COUNT; ++ch) {
        if (geometry.pods[ch].computed) {
            positions[position_count++] = localization_calculate_sensor_position(&geometry.pods[ch]);
        }
    }
    localization_semblance_search_bounds_t semblance_bounds;
    localization_traveltime_search_bounds_t near_bounds;
    localization_calculate_search_bounds(positions, position_count, dimensionality, 0.0, &semblance_bounds, &near_bounds);

    /* the occupancy and the search are large for a caller's stack */
    scan_occupancy_t *occupancy = calloc(1U, sizeof(*occupancy));
    calculate_search_t *search = calloc(1U, sizeof(*search));
    if (occupancy == NULL || search == NULL) {
        free(occupancy);
        free(search);
        return ESP_ERR_NO_MEM;
    }
    session_scan_constraint_t constraint = { ESP_ERR_NOT_FOUND, false, NULL, LOCALIZATION_FAILURE_CLASS_INTERNAL };
    if (session_occupancy_probe(object_id, session_id) != ESP_ERR_NOT_FOUND) {
        constraint = resolve_session_scan_constraint(
            object_id, session_id, localization_calculate_geometry_computed_at_ms(&geometry), geometry_source, occupancy, recording_setup);
    }
    out->occupancy_version_mismatch = constraint.occupancy_err == ESP_ERR_INVALID_VERSION;
    const bool planar = dimensionality == LOCALIZATION_DIMENSIONALITY_PLANAR_2D;
    const localization_calculate_config_t extents = { .search_horizontal_m = horizontal_m, .search_below_m = below_m };
    calculate_search_init(search, &extents, constraint.usable ? occupancy : NULL, positions, position_count, &near_bounds, planar);
    if (search->present) {
        const localization_search_volume_t *volume = &search->volume;
        out->reference = (uint8_t)volume->reference;
        out->horizontal_m = volume->horizontal_m;
        out->below_m = volume->below_m;
        out->planar = planar;
        memcpy(out->box_min, volume->box_min, sizeof(out->box_min));
        memcpy(out->box_max, volume->box_max, sizeof(out->box_max));
        memcpy(out->sensor_to_frame, volume->sensor_to_frame, sizeof(out->sensor_to_frame));
        /* the search never goes above the highest sensor; the frames differ by a rigid transform that keeps Z up */
        double top = -INFINITY;
        for (size_t i = 0U; i < position_count; ++i) {
            const localization_point3d_t sensor = positions[i];
            const double z = planar ? near_bounds.max_corner.z_m : sensor.z_m;
            top = fmax(top, volume->sensor_to_frame[8] * sensor.x_m + volume->sensor_to_frame[9] * sensor.y_m +
                            volume->sensor_to_frame[10] * z + volume->sensor_to_frame[11]);
        }
        out->box_max[2] = fmin(out->box_max[2], top);
        if (planar) {
            out->box_min[2] = out->box_max[2];
        } else {
            out->box_min[2] = fmin(out->box_min[2], out->box_max[2]);
        }
    }
    const bool present = search->present;
    if (constraint.occupancy_err == ESP_OK) {
        scan_occupancy_free(occupancy);
    }
    free(occupancy);
    free(search);
    return present ? ESP_OK : ESP_ERR_NOT_FOUND;
}


esp_err_t localization_calculate_session_search_volume(
    const char *object_id, const char *session_id, double horizontal_m, double below_m,
    localization_session_search_volume_t *out
)
{
    return calculate_session_search_volume(object_id, session_id, horizontal_m, below_m, out, false);
}


esp_err_t localization_calculate_prepare_recording_search_volume(
    const char *object_id, const char *session_id, seismic_recorder_search_volume_t *out
)
{
    return calculate_session_search_volume(object_id, session_id, SEISMIC_RECORDER_SEARCH_HORIZONTAL_M,
                                           SEISMIC_RECORDER_SEARCH_BELOW_M, out, true);
}


/* A flat top can distort one pair. Require a path of independently
 * similar 1 ms fronts to every station, using the burst detector's
 * polarity-independent test. No lag search or pick adjustment. */
static bool connected_fronts(float *const *samples, size_t n, size_t span,
    const localization_event_channel_input_t *channels, size_t target, size_t edge)
{
    const float *front[OBJECT_STORE_POD_COUNT];
    if (!span || span >= n) return false;
    for (size_t i = 0; i < OBJECT_STORE_POD_COUNT; ++i) {
        const size_t index = i == target ? edge : channels[i].pick.arrival_sample_index;
        if (!samples[i] || !index || index > n - span) return false;
        front[i] = samples[i] + index;
    }
    uint32_t reached = 1U << target;
    uint32_t visited = 0;
    while (visited != reached) {
        for (size_t i = 0; i < OBJECT_STORE_POD_COUNT; ++i) {
            const uint32_t bit = 1U << i;
            if (!(reached & bit) || (visited & bit)) continue;
            visited |= bit;
            for (size_t j = 0; j < OBJECT_STORE_POD_COUNT; ++j) {
                if (!(reached & (1U << j)) && burst_similar(front[i], front[j], span))
                    reached |= 1U << j;
            }
        }
    }
    return reached == LOCALIZATION_CALCULATE_ALL_CHANNELS_MASK;
}

/* Three independent picks may disambiguate a limited leading flank.
 * No timing-noise padding here: all six baselines must fit. Do not
 * guess between two possible packets or repair a missing station. */
static uint32_t associate_limited_front(float *const *samples, size_t n, uint32_t hz,
    const localization_calculate_config_t *config, localization_event_channel_input_t *channels,
    double axis_error_m)
{
    size_t target = OBJECT_STORE_POD_COUNT;
    localization_point3d_t positions[OBJECT_STORE_POD_COUNT];
    double times[OBJECT_STORE_POD_COUNT] = {0};
    for (size_t i = 0; i < OBJECT_STORE_POD_COUNT; ++i) {
        const geophone_channel_pick_t *pick = &channels[i].pick;
        positions[i] = channels[i].sensor_position;
        if (pick->status == GEOPHONE_PICK_ACCEPTED) {
            times[i] = localization_calculate_pick_sample_position(pick) / hz;
        } else if (target == OBJECT_STORE_POD_COUNT && pick->status == GEOPHONE_PICK_REJECTED_AMBIGUOUS) {
            target = i;
        } else return 0;
    }
    if (target == OBJECT_STORE_POD_COUNT || !samples[target]) return 0;
    const uint32_t all = LOCALIZATION_CALCULATE_ALL_CHANNELS_MASK;
    const double speed = localization_calculate_gate_min_speed_mps(config);
    const float *x = samples[target];
    const size_t original = channels[target].pick.arrival_sample_index;
    geophone_channel_pick_t selected = {0};
    size_t cursor = 0;
    bool found = false, alternative = false;
    for (size_t count = 0; cursor < n; ++count) {
        if (config->deadline_us > 0 && monotonic_us() >= config->deadline_us) return 0;
        geophone_event_candidate_t candidate;
        if (!geophone_event_pick_candidate_after(x, n, hz, &config->pick_config, cursor, &candidate)) break;
        if (count >= BURST_LIMIT || !candidate.complete || candidate.next_trigger_index <= cursor) return 0;
        cursor = candidate.next_trigger_index;
        geophone_channel_pick_t pick = candidate.pick;
        if (pick.status != GEOPHONE_PICK_ACCEPTED) continue;
        const bool primary = pick.arrival_sample_index == original;
        const bool limited = localization_refine_limited_front(x, n, hz, hz / BURST_SLOW_BINS_PER_SECOND,
                                                               config->pick_config.minimum_snr, &pick);
        if (pick.status != GEOPHONE_PICK_ACCEPTED) return 0;
        times[target] = localization_calculate_pick_sample_position(&pick) / hz;
        const bool fits = localization_bounded_pick_mask(times, positions, OBJECT_STORE_POD_COUNT,
            all, speed, 0.0, 1.0 / hz, axis_error_m) == all;
        if (!primary) {
            if (fits) return 0;
            alternative = true;
        } else {
            if (!limited || !fits || burst_is_spike(x, n, hz, original)) return 0;
            selected = pick;
            found = true;
        }
    }
    if (!found || !alternative || !connected_fronts(samples, n, hz / BURST_SLOW_BINS_PER_SECOND,
                                                    channels, target, selected.arrival_sample_index)) return 0;
    channels[target].pick = selected;
    ESP_LOGI(TAG, "LOC_ASSOCIATED ch=%u original=%u edge=%u", (unsigned)target,
             (unsigned)original, (unsigned)selected.arrival_sample_index);
    /* Keep the validated sample positions together through xcorr. */
    return all;
}

esp_err_t localization_calculate_run(
    const char *object_id,
    const char *session_id,
    const localization_calculate_config_t *config,
    uint64_t computed_at_ms,
    localization_calculate_summary_t *summary_out
)
{
    if (
        object_id == NULL ||
        session_id == NULL ||
        config == NULL ||
        summary_out == NULL
    ) {
        return ESP_ERR_INVALID_ARG;
    }

    memset(summary_out, 0, sizeof(*summary_out));
    summary_out->tdcas_velocity_status = LOCALIZATION_VELOCITY_STATUS_NOT_APPLICABLE;
    summary_out->psafuvs_velocity_status = LOCALIZATION_VELOCITY_STATUS_NOT_APPLICABLE;
    summary_out->suea_velocity_status = LOCALIZATION_VELOCITY_STATUS_NOT_APPLICABLE;
    summary_out->tdcas_scan_velocity_status = LOCALIZATION_VELOCITY_STATUS_NOT_APPLICABLE;
    summary_out->psafuvs_scan_velocity_status = LOCALIZATION_VELOCITY_STATUS_NOT_APPLICABLE;
    summary_out->suea_scan_velocity_status = LOCALIZATION_VELOCITY_STATUS_NOT_APPLICABLE;

    if (
        !isfinite(config->propagation_speed_mps) ||
        !isfinite(config->propagation_speed_uncertainty_mps) ||
        !isfinite(config->velocity_range.bounds.v_min_mps) ||
        !isfinite(config->velocity_range.bounds.v_max_mps) ||
        !isfinite(config->velocity_range.bounds.vp_vs_min) ||
        !isfinite(config->velocity_range.bounds.vp_vs_max) ||
        !(config->propagation_speed_mps > 0.0) ||
        !(config->propagation_speed_uncertainty_mps >= 0.0) ||
        (config->velocity_range.bounds.set &&
            localization_velocity_bounds_validate(&config->velocity_range.bounds) !=
                LOCALIZATION_VELOCITY_BOUNDS_VALID) ||
        !(config->timing_uncertainty_us > 0.0) ||
        config->semblance_window_half_span_samples == 0U ||
        strnlen(config->material, sizeof(config->material)) >= sizeof(config->material) ||
        !isfinite(config->max_horizontal_uncertainty_m) ||
        config->max_horizontal_uncertainty_m < 0.0 ||
        ((config->search_horizontal_m != 0.0 || config->search_below_m != 0.0) &&
            !localization_search_volume_extent_valid(config->search_horizontal_m, config->search_below_m))
    ) {
        return ESP_ERR_INVALID_ARG;
    }

    object_store_geometry_t geometry;
    memset(&geometry, 0, sizeof(geometry));
    /* The frozen layout, or for a REMOTE_ONLY session with valid registered positions the AprilTag centres. */
    seismic_recorder_localization_geometry_source_t geometry_source = SEISMIC_RECORDER_LOCALIZATION_GEOMETRY_CHANNEL_SOUNDING;
    esp_err_t err = seismic_recorder_read_session_localization_geometry(
        object_id, session_id, &geometry, &geometry_source, NULL);
    if (err != ESP_OK) {
        return err;
    }

    uint32_t all_channel_mask = 0U;
    const size_t participating_count =
        localization_calculate_participating_channels(&geometry, &all_channel_mask);
    summary_out->participating_channel_count = participating_count;

    localization_dimensionality_t dimensionality =
        localization_dimensionality_classify(participating_count);
    if (dimensionality == LOCALIZATION_DIMENSIONALITY_INSUFFICIENT) {
        return ESP_ERR_INVALID_STATE;
    }

    /* --- Read a bounded full-resolution prefix of this session ----------- */
    seismic_recorder_session_summary_t session_summary;
    err = seismic_recorder_get_session_summary(object_id, session_id, &session_summary);
    if (err != ESP_OK) {
        return err;
    }
    if (
        (!session_summary.readable && !session_summary.complete) ||
        session_summary.samples_written == 0U ||
        session_summary.sample_rate_hz == 0U
    ) {
        return ESP_ERR_INVALID_STATE;
    }

    localization_calculate_config_t session_config = *config;
    char rate_error[96];
    err = localization_calculate_rescale_sample_windows(
        &session_config,
        session_summary.sample_rate_hz,
        rate_error,
        sizeof(rate_error)
    );
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "session-rate window rescaling failed: %s", rate_error);
        return err;
    }
    config = &session_config;

    const size_t bytes_per_frame = sizeof(seismic_frame_t) +
        SEISMIC_CHANNEL_COUNT * sizeof(float) + sizeof(uint64_t) + sizeof(bool);
    const size_t largest_free_psram_block =
        heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM);
    bool analysis_limited_by_free_memory = false;
    /* Only a session with a scan occupancy artifact needs the large PSRAM reserve for parsing it. */
    const esp_err_t occupancy_probe_err = session_occupancy_probe(object_id, session_id);
    const size_t safety_reserve_bytes = localization_calculate_psram_safety_reserve_bytes(
        occupancy_probe_err != ESP_ERR_NOT_FOUND);
    const size_t max_window_frames = localization_calculate_analysis_window_frames(
        session_summary.sample_rate_hz,
        CONFIG_LOCALIZATION_MAX_ANALYSIS_S,
        (uint64_t)CONFIG_LOCALIZATION_ANALYSIS_PSRAM_BUDGET_KB * 1024ULL,
        largest_free_psram_block,
        safety_reserve_bytes,
        bytes_per_frame,
        &analysis_limited_by_free_memory
    );
    const size_t minimum_useful_frames = session_summary.sample_rate_hz;
    if (max_window_frames < minimum_useful_frames) {
        ESP_LOGE(
            TAG,
            "insufficient_memory: largest PSRAM block=%u bytes; need a %u-frame window",
            (unsigned)largest_free_psram_block,
            (unsigned)minimum_useful_frames
        );
        localization_calculate_persist_memory_failure(
            object_id, session_id, config, &geometry, all_channel_mask,
            dimensionality, computed_at_ms, summary_out
        );
        return ESP_ERR_NO_MEM;
    }
    size_t frame_capacity = session_summary.samples_written < (uint64_t)max_window_frames
        ? (size_t)session_summary.samples_written
        : max_window_frames;
    if (frame_capacity == 0U) {
        return ESP_ERR_INVALID_SIZE;
    }

    /* Frozen coordinate provenance, independent of whether occupancy masking is enabled. */
    const double axis_error_m = geometry_source == SEISMIC_RECORDER_LOCALIZATION_GEOMETRY_CHANNEL_SOUNDING ? 0.50 :
        (geometry_source == SEISMIC_RECORDER_LOCALIZATION_GEOMETRY_APRILTAG_REGISTERED ||
         geometry_source == SEISMIC_RECORDER_LOCALIZATION_GEOMETRY_APRILTAG_LAYOUT) ? 0.15 : 0.0;

    /* A recording longer than one window: find the event over the whole of it first (see the search above). The search
     * buffers are released before the analysis buffers exist, so the two never share the PSRAM budget. */
    uint64_t analysis_start_frame = 0U;
    bool search_epoch_known = false;
    int64_t search_epoch_us = 0;
    bool isolated_event = false;
    if (session_summary.samples_written > (uint64_t)frame_capacity ||
        frame_capacity / 2U >= minimum_useful_frames) {
        localization_event_search_t search;
        memset(&search, 0, sizeof(search));
        search.config = config;
        search.geometry = &geometry;
        search.axis_error_m = axis_error_m;
        search.sample_rate_hz = session_summary.sample_rate_hz;
        search.window_frames = frame_capacity;
        search.expected_frames = session_summary.samples_written;
        search.hop_frames = frame_capacity / 2U > 0U ? frame_capacity / 2U : 1U;
        search.window = heap_caps_malloc(sizeof(*search.window) * frame_capacity, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        const size_t chunk_capacity = frame_capacity < 1024U ? frame_capacity : 1024U;
        seismic_frame_t *chunk = heap_caps_malloc(sizeof(*chunk) * chunk_capacity, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        bool search_alloc_ok = search.window != NULL && chunk != NULL;
        for (size_t ch = 0U; search_alloc_ok && ch < OBJECT_STORE_POD_COUNT; ++ch) {
            if (!geometry.pods[ch].computed) {
                continue;
            }
            search.channel[ch] = heap_caps_malloc(sizeof(float) * frame_capacity, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            search_alloc_ok = search.channel[ch] != NULL;
        }
        if (!search_alloc_ok) {
            free_channel_buffers(search.channel);
            heap_caps_free(search.window);
            heap_caps_free(chunk);
            return ESP_ERR_NO_MEM;
        }
        err = seismic_recorder_scan_session(
            object_id, session_id, chunk, chunk_capacity, localization_event_search_chunk, &search
        );
        if (err == ESP_OK && search.problem == NULL && search.unscored > 0U) {
            err = localization_event_search_score(&search, true);
        }
        free_channel_buffers(search.channel);
        heap_caps_free(search.window);
        heap_caps_free(chunk);
        ESP_LOGI(TAG, "LOC_SEARCH window=%u scanned=%llu repaired_samples=%u hop=%u event_found=%d problem=%s err=%s",
                 (unsigned)frame_capacity, (unsigned long long)search.total_frames, (unsigned)search.repaired_samples,
                 (unsigned)search.hop_frames, (search.best_valid || search.burst_span) ? 1 : 0, search.problem != NULL ? search.problem : "none", esp_err_to_name(err));
        if (search.problem != NULL && strcmp(search.problem, LOCALIZATION_RUN_REJECTION_REASON_SESSION_GAP) == 0) {
            ESP_LOGW(TAG, "LOC_REJECT session_gap after %llu scanned frames: source_index expected=%llu got=%llu gap_flag=%d next_chunk_frames=%u",
                     (unsigned long long)search.first_gap_frame, (unsigned long long)search.first_gap_prev_index,
                     (unsigned long long)search.first_gap_next_index, search.first_gap_flag ? 1 : 0,
                     (unsigned)search.first_gap_chunk_frames);
        }
        if (search.problem != NULL) {
            return localization_calculate_persist_trace_rejection(
                object_id, session_id, config, &geometry, all_channel_mask,
                dimensionality, computed_at_ms, (size_t)search.total_frames, search.epoch_us,
                search.problem, summary_out
            );
        }
        if (err != ESP_OK) {
            return err;
        }
        search_epoch_known = search.total_frames > 0U;
        search_epoch_us = search.epoch_us;
        if (!search.best_valid && search.burst_span && !search.repaired_samples) {
            analysis_start_frame = search.burst_start;
            frame_capacity = search.burst_span;
            isolated_event = true;
        }
        if (search.best_valid) {
            /* Analyse from a lead-in before the first consistent arrival (the pick stage's own noise and LTA windows),
             * not from the search window's edge: an earlier, unrelated bump in the window must not become the trigger. */
            const uint64_t lead_in = (uint64_t)config->pick_config.noise_window_samples +
                2ULL * (uint64_t)config->pick_config.lta_window_samples;
            /* An event inside the first window keeps the long-standing analysis of the recording's start. */
            isolated_event = search.best_span < frame_capacity;
            /* Re-read exactly the winning short span. Extending it to the full
             * capacity would reintroduce the competing trigger. */
            frame_capacity = search.best_span;
            analysis_start_frame = isolated_event ? search.best_start : search.best_start == 0U ? 0U
                : search.best_first_pick > lead_in ? search.best_first_pick - lead_in : 0U;
            /* The search window counts the frames it interpolated for short holes; the file does not. Starting a few
             * frames early is harmless, starting late is not. */
            analysis_start_frame = analysis_start_frame > (uint64_t)search.repaired_samples
                ? analysis_start_frame - (uint64_t)search.repaired_samples : 0U;
        }
    }

    seismic_frame_t *frames = heap_caps_malloc(
        sizeof(*frames) * frame_capacity,
        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT
    );
    uint64_t *source_sample_indices = heap_caps_malloc(
        sizeof(*source_sample_indices) * frame_capacity,
        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT
    );
    bool *gap_before = heap_caps_malloc(
        sizeof(*gap_before) * frame_capacity,
        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT
    );
    if (frames == NULL || source_sample_indices == NULL || gap_before == NULL) {
        heap_caps_free(frames);
        heap_caps_free(source_sample_indices);
        heap_caps_free(gap_before);
        return ESP_ERR_NO_MEM;
    }

    size_t frame_count = 0U;
    seismic_recorder_raw_window_stats_t raw_window_stats;
    err = seismic_recorder_read_session_range_ex(
        object_id, session_id, analysis_start_frame, frame_capacity, frames,
        source_sample_indices, gap_before, &frame_count, NULL, &raw_window_stats
    );
    if (err != ESP_OK) {
        heap_caps_free(frames);
        heap_caps_free(source_sample_indices);
        heap_caps_free(gap_before);
        return err;
    }
    if (frame_count == 0U || session_summary.sample_rate_hz == 0U) {
        heap_caps_free(frames);
        heap_caps_free(source_sample_indices);
        heap_caps_free(gap_before);
        return ESP_ERR_INVALID_STATE;
    }
    uint32_t repaired_samples = 0U;
    frame_count = localization_calculate_repair_gaps(
        frames, source_sample_indices, gap_before, frame_count, frame_capacity, session_summary.sample_rate_hz,
        &repaired_samples
    );
    const int64_t session_epoch_timestamp_us = search_epoch_known ? search_epoch_us : frames[0].timestamp_us;
    ESP_LOGI(TAG, "LOC_WINDOW %s/%s rate=%uHz frames=%u of %llu start=%llu limited_by_memory=%d repaired_samples=%u", object_id, session_id,
             (unsigned)session_summary.sample_rate_hz, (unsigned)frame_count,
             (unsigned long long)session_summary.samples_written, (unsigned long long)analysis_start_frame,
             analysis_limited_by_free_memory ? 1 : 0, (unsigned)repaired_samples);
    const bool analysis_window_truncated =
        session_summary.samples_written > (uint64_t)frame_count;
    const bool analysis_window_memory_limited =
        !isolated_event && analysis_limited_by_free_memory &&
        session_summary.samples_written > (uint64_t)frame_count;

    /* --- Per-channel DC removal, energy, and arrival picking ------------- */

    float *channel_samples[OBJECT_STORE_POD_COUNT] = { 0 };
    localization_event_channel_input_t event_channels[OBJECT_STORE_POD_COUNT];
    memset(event_channels, 0, sizeof(event_channels));
    bool frame_metadata_validated = false;

    for (size_t ch = 0U; ch < OBJECT_STORE_POD_COUNT; ++ch) {
        event_channels[ch].sample_rate_hz = session_summary.sample_rate_hz;

        if (!geometry.pods[ch].computed) {
            /* No valid sensor position for this channel: it was never a
             * candidate to pick from at all, so it is excluded exactly like
             * any other channel with no usable trigger. */
            event_channels[ch].pick.status = GEOPHONE_PICK_REJECTED_NO_TRIGGER;
            continue;
        }

        /* Defensive default: GEOPHONE_PICK_ACCEPTED is enum value 0, so an
         * untouched pick must never be left at its zeroed state below --
         * that would silently read back as an accepted, zero-arrival-time
         * pick instead of "not yet computed". */
        event_channels[ch].pick.status = GEOPHONE_PICK_REJECTED_NO_TRIGGER;
        event_channels[ch].sensor_position =
            localization_calculate_sensor_position(&geometry.pods[ch]);

        float *samples = heap_caps_malloc(
            sizeof(float) * frame_count, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT
        );
        if (samples == NULL) {
            free_channel_buffers(channel_samples);
            heap_caps_free(frames);
            heap_caps_free(source_sample_indices);
            heap_caps_free(gap_before);
            return ESP_ERR_NO_MEM;
        }
        channel_samples[ch] = samples;

        for (size_t i = 0U; i < frame_count; ++i) {
            if (!frame_metadata_validated) {
                const char *trace_rejection_reason = NULL;
                if (i > 0U && frames[i].timestamp_us <= frames[i - 1U].timestamp_us) {
                    trace_rejection_reason = LOCALIZATION_RUN_REJECTION_REASON_TIMESTAMP_NON_MONOTONIC;
                } else if (
                    gap_before[i] ||
                    (i > 0U && (source_sample_indices[i - 1U] == UINT64_MAX ||
                        source_sample_indices[i] != source_sample_indices[i - 1U] + 1U))
                ) {
                    trace_rejection_reason = LOCALIZATION_RUN_REJECTION_REASON_SESSION_GAP;
                }
                if (trace_rejection_reason != NULL) {
                    ESP_LOGW(TAG,
                             "LOC_REJECT %s at frame %u of %u: timestamp_us prev=%lld cur=%lld, source_index prev=%llu cur=%llu, gap_before=%d",
                             trace_rejection_reason, (unsigned)i, (unsigned)frame_count,
                             (long long)(i > 0U ? frames[i - 1U].timestamp_us : 0), (long long)frames[i].timestamp_us,
                             (unsigned long long)(i > 0U ? source_sample_indices[i - 1U] : 0U),
                             (unsigned long long)source_sample_indices[i], gap_before[i] ? 1 : 0);
                    const int64_t epoch_timestamp_us = session_epoch_timestamp_us;
                    free_channel_buffers(channel_samples);
                    heap_caps_free(frames);
                    heap_caps_free(source_sample_indices);
                    heap_caps_free(gap_before);
                    return localization_calculate_persist_trace_rejection(
                        object_id, session_id, config, &geometry, all_channel_mask,
                        dimensionality, computed_at_ms, frame_count, epoch_timestamp_us,
                        trace_rejection_reason, summary_out
                    );
                }
                frame_metadata_validated = i + 1U == frame_count;
            }
            samples[i] = frames[i].channel_uv[ch];
        }

        const seismic_dsp_config_t dsp_config = {
            .sample_rate_hz = session_summary.sample_rate_hz,
            .requested_stages = SEISMIC_DSP_STAGE_DC_REMOVAL,
        };
        /* Both dsp calls only fail for a malformed config or NULL result,
         * neither possible with the fixed, parameter-free stages requested
         * here; still checked and failed closed rather than assumed, since
         * a failed DC removal must never be treated as a validated pick
         * candidate below. */
        err = seismic_dsp_init(&dsp_config);
        seismic_dsp_result_t dsp_result;
        if (err == ESP_OK) {
            err = seismic_dsp_process_block(samples, frame_count, false, &dsp_result);
        }
        if (err != ESP_OK) {
            free_channel_buffers(channel_samples);
            heap_caps_free(frames);
            return err;
        }

        const bool raw_saturated = geophone_event_i16_rail_count_is_saturated(
            raw_window_stats.rail_sample_counts[ch], raw_window_stats.samples_examined
        );
        geophone_event_pick_channel_arrival_with_saturation(
            samples, frame_count, session_summary.sample_rate_hz,
            &config->pick_config, raw_saturated, &event_channels[ch].pick
        );
    }

    /*
     * Two channels carrying one signal, or a sensor that does not answer, make a source impossible to find and look like
     * "no source": say so (board log 2026-11-15 20:26). Judged on the raw frames, which hold all four channels: the copy of
     * a sensor's signal may sit on a channel with no sensor (board card 2026-11-16), and only the channels with a sensor
     * can be called flat.
     */
    {
        uint8_t sensor_mask = 0U;
        for (size_t ch = 0U; ch < OBJECT_STORE_POD_COUNT && ch < LOCALIZATION_CHANNEL_HEALTH_CHANNELS; ++ch) {
            if (channel_samples[ch] != NULL) sensor_mask = (uint8_t)(sensor_mask | (1U << ch));
        }
        localization_channel_health_analyze_interleaved(
            &frames[0].channel_uv[0], sizeof(frames[0]) / sizeof(float), frame_count, sensor_mask,
            &summary_out->channel_health);
        if (summary_out->channel_health.flat_channel_mask != 0U || summary_out->channel_health.identical_pair_mask != 0U) {
            ESP_LOGW(TAG, "LOC_CHANNEL_HEALTH flat_mask=0x%02x identical_pair_mask=0x%02x (channels are numbered from 0)",
                     (unsigned)summary_out->channel_health.flat_channel_mask,
                     (unsigned)summary_out->channel_health.identical_pair_mask);
        }
    }

    /* The raw frame buffer has now been de-interleaved into per-channel
     * DC-removed windows; nothing below needs the interleaved copy. */
    heap_caps_free(frames);
    frames = NULL;
    heap_caps_free(source_sample_indices);
    source_sample_indices = NULL;
    heap_caps_free(gap_before);
    gap_before = NULL;

    uint32_t fixed_fronts = 0U;
    for (size_t ch = 0; ch < OBJECT_STORE_POD_COUNT; ++ch) {
        geophone_channel_pick_t *pick = &event_channels[ch].pick;
        if (pick->status == GEOPHONE_PICK_ACCEPTED && burst_is_spike(
                channel_samples[ch], frame_count, session_summary.sample_rate_hz, pick->arrival_sample_index)) {
            pick->status = GEOPHONE_PICK_REJECTED_NO_REFINEMENT;
            ESP_LOGI(TAG, "LOC_SPIKE ch=%u", (unsigned)ch);
        }
        const size_t original = pick->arrival_sample_index;
        if (!repaired_samples && localization_refine_limited_front(channel_samples[ch], frame_count,
            session_summary.sample_rate_hz, session_summary.sample_rate_hz / BURST_SLOW_BINS_PER_SECOND,
            config->pick_config.minimum_snr, pick)) {
            fixed_fronts |= 1U << ch;
            ESP_LOGI(TAG, "LOC_LIMITED ch=%u original=%u edge=%u", (unsigned)ch,
                     (unsigned)original, (unsigned)pick->arrival_sample_index);
        }
    }

    if (!repaired_samples && !summary_out->channel_health.identical_pair_mask &&
        !summary_out->channel_health.flat_channel_mask) {
        fixed_fronts |= associate_limited_front(channel_samples, frame_count, session_summary.sample_rate_hz,
                                                  config, event_channels, axis_error_m);
    }

    /* --- MAX-209: cross-channel physical consistency + xcorr refinement --- */

    const uint32_t sample_rate_hz = session_summary.sample_rate_hz;
    size_t max_lag_samples = 0U;
    double max_sensor_distance_m = 0.0;
    for (size_t a = 0U; a < OBJECT_STORE_POD_COUNT; ++a) {
        for (size_t b = a + 1U; geometry.pods[a].computed && b < OBJECT_STORE_POD_COUNT; ++b) {
            if (!geometry.pods[b].computed) {
                continue;
            }
            const double distance = localization_max_baseline_m(
                event_channels[a].sensor_position, event_channels[b].sensor_position, axis_error_m);
            if (distance > max_sensor_distance_m) {
                max_sensor_distance_m = distance;
            }
        }
    }

    {
        double arrival_s[OBJECT_STORE_POD_COUNT] = { 0 };
        localization_point3d_t gate_positions[OBJECT_STORE_POD_COUNT];
        uint32_t accepted_mask = 0U;
        for (size_t ch = 0U; ch < OBJECT_STORE_POD_COUNT; ++ch) {
            gate_positions[ch] = event_channels[ch].sensor_position;
            if (event_channels[ch].pick.status == GEOPHONE_PICK_ACCEPTED) {
                arrival_s[ch] =
                    localization_calculate_pick_sample_position(&event_channels[ch].pick) /
                    (double)sample_rate_hz;
                accepted_mask |= (1U << ch);
            }
        }
        /* 3 sigma of pick noise plus one sample of quantization. */
        const double tolerance_s =
            3.0 * config->timing_uncertainty_us / 1.0e6 + 1.0 / (double)sample_rate_hz;
        /* MAX-301 S3: the gate's slowest speed comes from the range (see policy.h). */
        const uint32_t consistent_mask = localization_bounded_pick_mask(
            arrival_s, gate_positions, OBJECT_STORE_POD_COUNT, accepted_mask,
            localization_calculate_gate_min_speed_mps(config), 0.0,
            tolerance_s, axis_error_m
        );
        for (size_t ch = 0U; ch < OBJECT_STORE_POD_COUNT; ++ch) {
            if ((accepted_mask & (1U << ch)) != 0U && (consistent_mask & (1U << ch)) == 0U) {
                event_channels[ch].pick.status = GEOPHONE_PICK_REJECTED_INCONSISTENT;
            }
        }

        /* Refine every other accepted pick's delay behind the earliest one
         * by cross-correlation (sub-sample); kept only when the waveforms
         * are similar and agree with the independent picks. */
        size_t reference_channel = OBJECT_STORE_POD_COUNT;
        for (size_t ch = 0U; ch < OBJECT_STORE_POD_COUNT; ++ch) {
            if (
                event_channels[ch].pick.status == GEOPHONE_PICK_ACCEPTED &&
                (reference_channel == OBJECT_STORE_POD_COUNT || arrival_s[ch] < arrival_s[reference_channel])
            ) {
                reference_channel = ch;
            }
        }
        const double v_min =
            config->propagation_speed_uncertainty_mps > 0.0 &&
            config->propagation_speed_mps > config->propagation_speed_uncertainty_mps
            ? config->propagation_speed_mps - config->propagation_speed_uncertainty_mps
            : config->propagation_speed_mps;
        max_lag_samples =
            (size_t)ceil(max_sensor_distance_m / v_min * (double)sample_rate_hz) + 2U;

        for (size_t ch = 0U; reference_channel < OBJECT_STORE_POD_COUNT && ch < OBJECT_STORE_POD_COUNT; ++ch) {
            if (ch == reference_channel || event_channels[ch].pick.status != GEOPHONE_PICK_ACCEPTED ||
                (fixed_fronts & ((1U << ch) | (1U << reference_channel)))) {
                continue;
            }
            const double reference_position =
                localization_calculate_pick_sample_position(&event_channels[reference_channel].pick);
            const double pick_delay =
                localization_calculate_pick_sample_position(&event_channels[ch].pick) - reference_position;
            double refined_delay = 0.0;
            if (
                localization_calculate_xcorr_relative_delay(
                    channel_samples[reference_channel], channel_samples[ch], frame_count,
                    event_channels[reference_channel].pick.arrival_sample_index,
                    pick_delay, config->pick_config.snr_signal_window_samples,
                    max_lag_samples, LOCALIZATION_CALCULATE_XCORR_MAX_ADJUST_SAMPLES,
                    &refined_delay
                ) &&
                reference_position + refined_delay >= 0.0
            ) {
                const double position = reference_position + refined_delay;
                const double index = ceil(position);
                event_channels[ch].pick.arrival_sample_index = (size_t)index;
                event_channels[ch].pick.arrival_subsample_offset = (float)(position - index);
                event_channels[ch].pick.arrival_time_s = (float)(position / (double)sample_rate_hz);
            }
        }
    }

    size_t burst_samples = 0;
    if (!repaired_samples && !summary_out->channel_health.identical_pair_mask) {
        burst_samples = recover_burst(channel_samples, frame_count, sample_rate_hz, config, event_channels,
                                      summary_out->channel_health.flat_channel_mask, axis_error_m);
    }
    /* Candidate grouping allows timing noise. A published fix must still
     * obey the triangle inequality after xcorr and burst recovery. Account
     * for sensor bounds, the slowest allowed speed and sample rounding. */
    bool geometry_conflict = false;
    double final_times[OBJECT_STORE_POD_COUNT] = {0};
    localization_point3d_t final_positions[OBJECT_STORE_POD_COUNT];
    uint32_t candidates = 0U;
    for (size_t ch = 0; ch < OBJECT_STORE_POD_COUNT; ++ch) {
        if (geometry_source == SEISMIC_RECORDER_LOCALIZATION_GEOMETRY_CHANNEL_SOUNDING &&
            geometry.pods[ch].computed && geometry.pods[ch].residual_mm > LOCALIZATION_CS_MAX_RESIDUAL_MM) {
            geometry_conflict = true;
        }
        final_positions[ch] = event_channels[ch].sensor_position;
        if (event_channels[ch].pick.status == GEOPHONE_PICK_ACCEPTED) {
            candidates |= 1U << ch;
            final_times[ch] = localization_calculate_pick_sample_position(&event_channels[ch].pick) / sample_rate_hz;
        }
    }
    const double slowest = localization_calculate_gate_min_speed_mps(config);
    uint32_t feasible = localization_bounded_pick_mask(final_times, final_positions, OBJECT_STORE_POD_COUNT,
        candidates, slowest, 0.0, 1.0 / sample_rate_hz, axis_error_m);
    if (feasible != candidates) {
        // With four channels, a unique triple can still support XY. Two
        // conflicting triples must not be resolved by channel numbering.
        for (size_t ch = 0; ch < OBJECT_STORE_POD_COUNT; ++ch) {
            const uint32_t other = candidates & ~(1U << ch);
            if ((feasible & (1U << ch)) && candidates == LOCALIZATION_CALCULATE_ALL_CHANNELS_MASK &&
                localization_bounded_pick_mask(final_times, final_positions, OBJECT_STORE_POD_COUNT,
                    other, slowest, 0.0, 1.0 / sample_rate_hz, axis_error_m) == other) {
                feasible &= other;
            }
        }
        for (size_t ch = 0; ch < OBJECT_STORE_POD_COUNT; ++ch) {
            if ((candidates & ~feasible) & (1U << ch))
                event_channels[ch].pick.status = GEOPHONE_PICK_REJECTED_INCONSISTENT;
        }
    }
    bool any_accepted = false;
    uint32_t accepted_pick_mask = 0U;
    size_t reference_sample_index = 0U;
    for (size_t ch = 0U; ch < OBJECT_STORE_POD_COUNT; ++ch) {
        if (event_channels[ch].pick.status == GEOPHONE_PICK_ACCEPTED) {
            accepted_pick_mask |= 1U << ch;
            if (!any_accepted || event_channels[ch].pick.arrival_sample_index < reference_sample_index) {
                reference_sample_index = event_channels[ch].pick.arrival_sample_index;
            }
            any_accepted = true;
        }
    }

    accepted_pick_mask &= all_channel_mask;
    // Only accepted arrivals constrain a time-difference solution. A fourth
    // surveyed but silent sensor must not contribute its height to the XY plane.
    localization_point3d_t participant_positions[OBJECT_STORE_POD_COUNT];
    size_t participant_position_count = 0U;
    for (size_t ch = 0; ch < OBJECT_STORE_POD_COUNT; ++ch) {
        if ((accepted_pick_mask & (1U << ch)) != 0U) {
            participant_positions[participant_position_count++] = event_channels[ch].sensor_position;
        }
    }
    if (participant_position_count >= LOCALIZATION_DIMENSIONALITY_MIN_PLANAR_2D &&
        !localization_positions_resolve_depth(participant_positions, participant_position_count)) {
        dimensionality = LOCALIZATION_DIMENSIONALITY_PLANAR_2D;
    }
    const bool too_few_picks = participant_position_count < LOCALIZATION_DIMENSIONALITY_MIN_PLANAR_2D;
    /* Keep comparisons local to the coherent packet. A longer configured
     * window would also correlate the coda and unrelated later crossings. */
    const bool burst = burst_samples > 0 && !too_few_picks;
    const size_t half_span = burst && burst_samples < config->semblance_window_half_span_samples
        ? burst_samples : config->semblance_window_half_span_samples;
    const size_t correlation_span = burst && burst_samples < config->pick_config.snr_signal_window_samples
        ? burst_samples : config->pick_config.snr_signal_window_samples;
    const bool spans_xy = calculate_spans_xy(&geometry, accepted_pick_mask);
    if (too_few_picks) {
        // Keep the diagnostic search bounds well-defined even with no picks.
        participant_position_count = 0U;
        for (size_t ch = 0; ch < OBJECT_STORE_POD_COUNT; ++ch) {
            if (geometry.pods[ch].computed) {
                participant_positions[participant_position_count++] = event_channels[ch].sensor_position;
            }
        }
    }

    /* One line per channel: why a channel took part or not is the first thing to read when no method solves. */
    {
        static const char *const status_names[] = {
            "accepted", "no_trigger", "no_refinement", "low_snr", "inconsistent", "saturated", "ambiguous",
        };
        size_t participating = 0U;
        size_t accepted = 0U;
        for (size_t ch = 0U; ch < OBJECT_STORE_POD_COUNT; ++ch) {
            const geophone_channel_pick_t *pick = &event_channels[ch].pick;
            const unsigned status = (unsigned)pick->status;
            (void)status;  /* only used by the log, which a host build compiles away */
            participating += geometry.pods[ch].computed ? 1U : 0U;
            accepted += (accepted_pick_mask & (1U << ch)) != 0U ? 1U : 0U;
            ESP_LOGI(TAG, "LOC_PICK ch=%u placed=%d status=%s reason=%s arrival_sample=%u snr=%.1f",
                     (unsigned)ch, geometry.pods[ch].computed ? 1 : 0,
                     status < sizeof(status_names) / sizeof(status_names[0]) ? status_names[status] : "?",
                     geophone_pick_reason_name(pick->reason), (unsigned)pick->arrival_sample_index, (double)pick->snr);
        }
        ESP_LOGI(TAG, "LOC_PICKS accepted=%u of %u placed, mask=0x%02X dimensionality=%d need>=%u",
                 (unsigned)accepted, (unsigned)participating, (unsigned)accepted_pick_mask, (int)dimensionality, dimensionality == LOCALIZATION_DIMENSIONALITY_PLANAR_2D ? 3U : 4U);
    }

    localization_calculate_workspace_t *workspace = heap_caps_calloc(
        1U, sizeof(*workspace), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT
    );
    if (workspace == NULL) {
        free_channel_buffers(channel_samples);
        return ESP_ERR_NO_MEM;
    }

    /*
     * MAX-148 (slice 3): persist the per-channel pick evidence this run
     * actually used, versioned by the same computed_at_ms as the method
     * records below -- so a WebUI can explain *why* a channel was rejected
     * (no trigger / no refinement / low SNR) rather than only seeing the
     * aggregate channel_mask_rejected each run record carries. Retry one
     * failed write and report any persistent error after method records and
     * joint fusion have been saved.
     */
    localization_pick_record_t *pick_record = &workspace->pick_record;
    snprintf(pick_record->object_id, sizeof(pick_record->object_id), "%s", object_id);
    snprintf(pick_record->session_id, sizeof(pick_record->session_id), "%s", session_id);
    pick_record->computed_at_ms = computed_at_ms;
    pick_record->session_epoch_known = true;
    pick_record->session_epoch_timestamp_us = session_epoch_timestamp_us;
    for (size_t ch = 0U; ch < OBJECT_STORE_POD_COUNT; ++ch) {
        pick_record->channels[ch].participating = geometry.pods[ch].computed;
        pick_record->channels[ch].pick = event_channels[ch].pick;
        if (event_channels[ch].pick.reason != GEOPHONE_PICK_REASON_NONE) {
            snprintf(pick_record->channels[ch].reason,
                     sizeof(pick_record->channels[ch].reason), "%s",
                     geophone_pick_reason_name(event_channels[ch].pick.reason));
        }
    }
    esp_err_t pick_write_err = ESP_OK;

    size_t accepted_participant_count = 0U;
    for (size_t ch = 0U; ch < OBJECT_STORE_POD_COUNT; ++ch) {
        if ((accepted_pick_mask & (1U << ch)) != 0U) {
            workspace->participant_channel[accepted_participant_count++] = ch;
        }
    }

    localization_semblance_search_bounds_t semblance_bounds;
    localization_traveltime_search_bounds_t traveltime_bounds;
    localization_calculate_search_bounds(
        participant_positions, participant_position_count, dimensionality,
        config->max_source_depth_m, &semblance_bounds, &traveltime_bounds
    );

    const uint64_t geometry_computed_at_ms =
        localization_calculate_geometry_computed_at_ms(&geometry);

    localization_calculate_run_context_t context = {
        .object_id = object_id,
        .session_id = session_id,
        .computed_at_ms = computed_at_ms,
        .session_epoch_known = true,
        .session_epoch_timestamp_us = session_epoch_timestamp_us,
        .geometry_computed_at_ms = geometry_computed_at_ms,
        .dimensionality = dimensionality,
        .propagation_model_name = config->propagation_model_name,
        .material = config->material,
        .propagation_speed_mps = config->propagation_speed_mps,
        .propagation_speed_uncertainty_mps = config->propagation_speed_uncertainty_mps,
        .velocity_range = &config->velocity_range,
    };

    /* Twelve unconstrained methods (fused below) plus up to eight
     * scan-constrained variants (MAX-147), which are persisted for
     * comparison but never fused -- the joint result stays the
     * unconstrained one. */
    localization_run_record_t *records = workspace->records;
    size_t record_count = 0U;

    /* Probe only for the scan branch before methods start; the full artifact
     * is still loaded at its existing point in the analysis sequence. */
    const bool scan_variants_planned = occupancy_probe_err != ESP_ERR_NOT_FOUND;

    /* Issue #50: with a search volume, the registered scan envelope is needed before the first method; the artifact is released again at once,
     * and loaded for the scan variants at its usual point. */
    scan_occupancy_t occupancy;
    session_scan_constraint_t scan_constraint = { ESP_ERR_NOT_FOUND, false, NULL, LOCALIZATION_FAILURE_CLASS_INTERNAL };
    bool scan_constraint_resolved = false;
    double resolved_sensor_to_scan[16] = { 0 };
    const bool volume_wanted = config->search_horizontal_m > 0.0;
    if (volume_wanted && scan_variants_planned) {
        scan_constraint = resolve_session_scan_constraint(
            object_id, session_id, geometry_computed_at_ms, geometry_source, &occupancy, false
        );
        scan_constraint_resolved = true;
    }
    const bool planar_search = dimensionality == LOCALIZATION_DIMENSIONALITY_PLANAR_2D;
    calculate_search_t search;
    calculate_search_init(
        &search, config, scan_constraint.usable ? &occupancy : NULL,
        participant_positions, participant_position_count, &traveltime_bounds, planar_search
    );
    if (scan_constraint_resolved && scan_constraint.occupancy_err == ESP_OK) {
        memcpy(resolved_sensor_to_scan, occupancy.registration.sensor_to_scan, sizeof(resolved_sensor_to_scan));
        scan_occupancy_free(&occupancy);
    }
    summary_out->methods_total = LOCALIZATION_CALCULATE_BASE_METHODS +
        (scan_variants_planned ? LOCALIZATION_CALCULATE_SCAN_METHODS : 0U) +
        LOCALIZATION_CALCULATE_FUSION_METHODS;

    /* Every method is timed; the skippable ones stop starting once the
     * caller's deadline has passed (their records then say so). */
    calculate_far_job_t far_jobs[CALCULATE_FAR_COUNT] = { 0 };
    localization_calculate_budget_t budget;
    localization_calculate_budget_init(
        &budget, monotonic_us, config->deadline_us, config->progress, config->progress_context, summary_out,
        config->max_horizontal_uncertainty_m > 0.0
            ? config->max_horizontal_uncertainty_m
            : LOCALIZATION_CALCULATE_DEFAULT_MAX_HORIZONTAL_UNCERTAINTY_M
    );
    bool method_allowed = true;

    /* --- TDOA (Gauss-Newton), via the existing MAX-135 bridge ------------ */

    (void)localization_calculate_budget_begin(&budget, "tdoa_gauss_newton", false);
    localization_config_t tdoa_config = localization_default_config();
    tdoa_config.propagation_speed_mps = config->propagation_speed_mps;

    localization_observation_t geometry_validation_observations[OBJECT_STORE_POD_COUNT];
    size_t geometry_validation_count = 0U;
    for (size_t ch = 0U; ch < OBJECT_STORE_POD_COUNT; ++ch) {
        if (geometry.pods[ch].computed) {
            geometry_validation_observations[geometry_validation_count++] = (localization_observation_t) {
                .sensor_position = event_channels[ch].sensor_position,
                .arrival_time_us = 0
            };
        }
    }
    localization_validation_reason_t geometry_validation_reason =
        LOCALIZATION_VALIDATION_REASON_NONE;
    if (geometry_validation_count >= 4U) {
        (void)localization_validate_ex(
            geometry_validation_observations, geometry_validation_count,
            &tdoa_config, NULL, &geometry_validation_reason
        );
    }

    localization_event_result_t event_result;
    const esp_err_t tdoa_err = localization_event_solve(
        event_channels, OBJECT_STORE_POD_COUNT, &tdoa_config, NULL, &event_result
    );
    summary_out->methods_attempted++;

    localization_event_result_to_run_record(
        &event_result, object_id, session_id, computed_at_ms, geometry_computed_at_ms,
        LOCALIZATION_CALCULATE_METHOD_VERSION, config->propagation_model_name, config->material,
        config->propagation_speed_mps, config->propagation_speed_uncertainty_mps,
        config->timing_uncertainty_us, &records[record_count]
    );
    if (geometry_validation_reason == LOCALIZATION_INVALID_DUPLICATE_SENSOR_POSITION) {
        event_result.validation_reason = geometry_validation_reason;
    }
    records[record_count].session_epoch_known = true;
    records[record_count].session_epoch_timestamp_us = session_epoch_timestamp_us;
    localization_calculate_set_tdoa_terminal_status(
        &event_result, tdoa_config.max_iterations, &records[record_count]
    );
    if (event_result.validation_reason == LOCALIZATION_INVALID_DUPLICATE_SENSOR_POSITION) {
        snprintf(records[record_count].rejection_reason,
                 sizeof(records[record_count].rejection_reason), "%s",
                 LOCALIZATION_RUN_REJECTION_REASON_DUPLICATE_SENSOR_POSITION);
        records[record_count].failure_class = LOCALIZATION_FAILURE_CLASS_MOVE_SENSORS;
    }
    if (tdoa_err != ESP_OK) {
        localization_calculate_set_rejection(
            &records[record_count], "TDOA event bridge call failed", LOCALIZATION_FAILURE_CLASS_INTERNAL
        );
    }
    /* MAX-212: the Gauss-Newton TDOA solve is always 3D. */
    localization_calculate_apply_redundancy(
        &records[record_count],
        localization_calculate_degrees_of_freedom(event_result.channels_used_count, false)
    );
    localization_calculate_budget_end(&budget, &records[record_count]);
    ++record_count;

    /* Absolute recorder timestamps stay separate: solver emission_time_us
     * and every pick arrival_time_us remain relative to sample zero. */
    /* --- Statistical traveltime inversion (MAX-136) ---------------------- */

    localization_traveltime_pick_t traveltime_picks[OBJECT_STORE_POD_COUNT];
    uint32_t traveltime_used_mask = 0U;
    uint32_t traveltime_rejected_mask = 0U;
    for (size_t ch = 0U; ch < OBJECT_STORE_POD_COUNT; ++ch) {
        const bool usable =
            geometry.pods[ch].computed &&
            event_channels[ch].pick.status == GEOPHONE_PICK_ACCEPTED;

        traveltime_picks[ch].observation.sensor_position = event_channels[ch].sensor_position;
        traveltime_picks[ch].observation.arrival_time_us = usable
            ? localization_calculate_arrival_time_us_at(
                  localization_calculate_pick_sample_position(&event_channels[ch].pick),
                  session_summary.sample_rate_hz
              )
            : 0;
        traveltime_picks[ch].weight = usable ? 1.0 : 0.0;

        if (usable) {
            traveltime_used_mask |= (1U << ch);
        } else {
            traveltime_rejected_mask |= (1U << ch);
        }
    }

    const localization_traveltime_config_t traveltime_config = {
        .propagation_speed_mps = config->propagation_speed_mps,
        .timing_uncertainty_us = config->timing_uncertainty_us,
        .refine_divisor = LOCALIZATION_CALCULATE_REFINE_DIVISOR,
        /* MAX-208: streaming search within the default candidate budget; the
         * per-candidate surface is not persisted, so it is never built. */
        .max_coarse_candidates = 0U,
        .retain_surface = false,
    };
    localization_traveltime_result_t traveltime_result;
    memset(&traveltime_result, 0, sizeof(traveltime_result));
    esp_err_t traveltime_err = ESP_ERR_INVALID_STATE;
    if (localization_calculate_budget_begin(&budget, "traveltime_inversion", true)) {
        traveltime_err = localization_traveltime_search(
            traveltime_picks, OBJECT_STORE_POD_COUNT, &traveltime_bounds,
            &traveltime_config, &traveltime_result
        );
        summary_out->methods_attempted++;
    }
    calculate_far_note(&far_jobs[CALCULATE_FAR_TRAVELTIME], traveltime_err == ESP_OK, record_count, budget.started_us, monotonic_us());
    calculate_traveltime_record(
        &context, traveltime_err, &traveltime_result, traveltime_used_mask, traveltime_rejected_mask, config,
        dimensionality == LOCALIZATION_DIMENSIONALITY_PLANAR_2D, &records[record_count]
    );
    localization_calculate_budget_end(&budget, &records[record_count]);
    ++record_count;
    free(traveltime_result.surface);

    /* --- Semblance / coherency (MAX-137) ---------------------------------
     * Only channels with an accepted P pick enter the waveform solver. */

    /* The picked arrivals, which a far semblance peak must not contradict. */
    localization_observation_t picked_arrivals[OBJECT_STORE_POD_COUNT];
    size_t picked_arrival_count = 0U;
    for (size_t ch = 0U; ch < OBJECT_STORE_POD_COUNT; ++ch) {
        if (traveltime_picks[ch].weight > 0.0) {
            picked_arrivals[picked_arrival_count++] = traveltime_picks[ch].observation;
        }
    }

    /* the waveform channels and settings both passes, constrained and not, use */
    localization_semblance_channel_t semblance_channels[OBJECT_STORE_POD_COUNT];
    size_t semblance_channel_count = 0U;
    for (size_t ch = 0U; ch < OBJECT_STORE_POD_COUNT; ++ch) {
        if ((accepted_pick_mask & (1U << ch)) != 0U) {
            semblance_channels[semblance_channel_count].samples = channel_samples[ch];
            semblance_channels[semblance_channel_count].sample_count = frame_count;
            semblance_channels[semblance_channel_count].sample_rate_hz = session_summary.sample_rate_hz;
            semblance_channels[semblance_channel_count].sensor_position = event_channels[ch].sensor_position;
            ++semblance_channel_count;
        }
    }
    const localization_semblance_config_t semblance_config = {
        .propagation_speed_mps = config->propagation_speed_mps,
        .reference_sample_index = reference_sample_index,
        .window_half_span_samples = half_span,
        .refine_divisor = LOCALIZATION_CALCULATE_REFINE_DIVISOR,
    };

    const bool semblance_attempted = any_accepted;
    localization_semblance_result_t semblance_result;
    memset(&semblance_result, 0, sizeof(semblance_result));
    esp_err_t semblance_err = ESP_ERR_INVALID_STATE;

    method_allowed = localization_calculate_budget_begin(&budget, "semblance", true);
    if (semblance_attempted && method_allowed) {
        semblance_err = localization_semblance_search(
            semblance_channels, semblance_channel_count, &semblance_bounds,
            &semblance_config, &semblance_result
        );
        summary_out->methods_attempted++;
    }

    calculate_far_note(&far_jobs[CALCULATE_FAR_SEMBLANCE], semblance_err == ESP_OK, record_count, budget.started_us, monotonic_us());
    localization_calculate_semblance_to_run_record(
        &context, (semblance_attempted && semblance_err == ESP_OK) ? &semblance_result : NULL,
        semblance_attempted
            ? "semblance search call failed"
            : "no accepted arrival pick to anchor the search window",
        semblance_attempted
            ? LOCALIZATION_FAILURE_CLASS_INTERNAL
            : LOCALIZATION_FAILURE_CLASS_RECORD_AGAIN,
        accepted_pick_mask, all_channel_mask & ~accepted_pick_mask,
        LOCALIZATION_CALCULATE_METHOD_VERSION, &records[record_count]
    );
    localization_calculate_budget_end(&budget, &records[record_count]);
    ++record_count;

    /* --- Energy baseline (MAX-138 part 1) --------------------------------- */

    /* MAX-212: energy over the EVENT window (earliest accepted pick +
     * signal window + the array's largest moveout), not the whole recording,
     * which is dominated by background noise. Without an accepted pick there
     * is no event window, so the baseline is not attempted. */
    (void)localization_calculate_budget_begin(&budget, "energy_baseline", false);
    size_t energy_start = 0U;
    size_t energy_end = 0U;
    const bool energy_window_known =
        any_accepted &&
        localization_calculate_event_window(
            reference_sample_index, frame_count,
            config->pick_config.snr_signal_window_samples,
            max_sensor_distance_m, config->propagation_speed_mps,
            session_summary.sample_rate_hz, &energy_start, &energy_end
        );

    localization_energy_baseline_channel_t energy_channels[OBJECT_STORE_POD_COUNT];
    size_t energy_channel_count = 0U;
    for (size_t ch = 0U; energy_window_known && ch < OBJECT_STORE_POD_COUNT; ++ch) {
        if ((accepted_pick_mask & (1U << ch)) != 0U && channel_samples[ch] != NULL) {
            double sum_squares = 0.0;
            for (size_t i = energy_start; i < energy_end; ++i) {
                sum_squares += (double)channel_samples[ch][i] * (double)channel_samples[ch][i];
            }
            energy_channels[energy_channel_count].sensor_position = event_channels[ch].sensor_position;
            energy_channels[energy_channel_count].energy =
                energy_end > energy_start ? sum_squares / (double)(energy_end - energy_start) : 0.0;
            energy_channels[energy_channel_count].weight = 1.0;
            ++energy_channel_count;
        }
    }

    localization_energy_baseline_result_t energy_result;
    memset(&energy_result, 0, sizeof(energy_result));
    esp_err_t energy_err = ESP_ERR_INVALID_STATE;
    /* A centroid of a lone trigger is just that receiver's position. Require
     * the same event support as the cross-channel search before reporting it. */
    if (energy_window_known && energy_channel_count >= 3U) {
        energy_err = localization_energy_baseline_estimate(
            energy_channels, energy_channel_count, &energy_result
        );
        summary_out->methods_attempted++;
    }

    localization_calculate_energy_baseline_to_run_record(
        &context, energy_err == ESP_OK ? &energy_result : NULL,
        accepted_pick_mask, all_channel_mask & ~accepted_pick_mask,
        LOCALIZATION_CALCULATE_METHOD_VERSION, &records[record_count]
    );
    if (!energy_window_known) {
        localization_calculate_set_rejection(
            &records[record_count], "no accepted arrival pick to define the event energy window",
            LOCALIZATION_FAILURE_CLASS_RECORD_AGAIN
        );
    } else if (energy_channel_count < 3U) {
        localization_calculate_set_rejection(
            &records[record_count], "fewer than 3 consistent arrival picks for the energy baseline",
            LOCALIZATION_FAILURE_CLASS_RECORD_AGAIN
        );
    } else if (energy_err != ESP_OK) {
        localization_calculate_set_rejection(
            &records[record_count], "energy baseline call failed", LOCALIZATION_FAILURE_CLASS_INTERNAL
        );
    }
    localization_calculate_budget_end(&budget, &records[record_count]);
    ++record_count;

    /* --- Velocity-free methods (TDCAS, PSAFUVS, SUEA) ----------------------
     * Same accepted P picks as TDOA / traveltime inversion, but the event's
     * own velocity is estimated instead of trusted. */

    localization_observation_t *p_observations = workspace->p_observations;
    size_t p_observation_count = 0U;
    for (size_t ch = 0U; ch < OBJECT_STORE_POD_COUNT; ++ch) {
        if ((traveltime_used_mask & (1U << ch)) != 0U) {
            workspace->p_channel[p_observation_count] = ch;
            p_observations[p_observation_count++] = traveltime_picks[ch].observation;
        }
    }

    /* TDCAS: needs 6 picks (5 on a planar array); with fewer the record
     * says so rather than inventing a position. */
    const localization_tdcas_config_t tdcas_config = {
        .velocity_bounds = &config->velocity_range.bounds,
        .timing_uncertainty_us = config->timing_uncertainty_us,
    };
    localization_tdcas_result_t *tdcas_result = &workspace->tdcas;
    esp_err_t tdcas_err = ESP_ERR_INVALID_ARG;
    if (localization_calculate_budget_begin(&budget, "tdcas", true) && p_observation_count > 0U) {
        tdcas_err = localization_tdcas_solve(p_observations, p_observation_count, &tdcas_config, tdcas_result);
        summary_out->methods_attempted++;
    }
    localization_calculate_tdcas_to_run_record(
        &context, tdcas_err == ESP_OK ? tdcas_result : NULL,
        traveltime_used_mask, traveltime_rejected_mask,
        LOCALIZATION_CALCULATE_METHOD_VERSION, config->timing_uncertainty_us,
        &records[record_count], &summary_out->tdcas_velocity_status
    );
    if (p_observation_count > 0U && tdcas_err != ESP_OK) {
        localization_calculate_set_rejection(
            &records[record_count], "TDCAS solver call failed", LOCALIZATION_FAILURE_CLASS_INTERNAL
        );
    }
    localization_calculate_apply_redundancy(
        &records[record_count],
        localization_calculate_velocity_free_degrees_of_freedom(
            p_observation_count, LOCALIZATION_CALCULATE_TDCAS_UNKNOWNS
        )
    );
    localization_calculate_budget_end(&budget, &records[record_count]);
    ++record_count;

    /* PSAFUVS: an S pick after every accepted P pick, when configured. */
    localization_psafuvs_observation_t *ps_observations = workspace->ps_observations;
    size_t ps_observation_count = 0U;
    uint32_t ps_used_mask = 0U;
    const char *psafuvs_not_attempted = "S-wave picking not configured: PSAFUVS needs P and S arrivals";
    method_allowed = localization_calculate_budget_begin(&budget, "psafuvs", true);
    for (size_t ch = 0U; method_allowed && config->s_pick_enabled && ch < OBJECT_STORE_POD_COUNT; ++ch) {
        if ((traveltime_used_mask & (1U << ch)) == 0U || channel_samples[ch] == NULL) {
            continue;
        }
        geophone_channel_pick_t s_pick;
        if (!geophone_event_pick_secondary_arrival(
                channel_samples[ch], frame_count, session_summary.sample_rate_hz,
                event_channels[ch].pick.arrival_sample_index, &config->s_pick_config, &s_pick
            )) {
            localization_calculate_store_s_pick(
                &pick_record->channels[ch].s_pick, &s_pick,
                event_channels[ch].pick.arrival_sample_index, session_summary.sample_rate_hz
            );
            continue;
        }
        localization_calculate_store_s_pick(
            &pick_record->channels[ch].s_pick, &s_pick,
            event_channels[ch].pick.arrival_sample_index, session_summary.sample_rate_hz
        );
        const int64_t s_arrival_us = localization_calculate_arrival_time_us(
            s_pick.arrival_sample_index, session_summary.sample_rate_hz
        );
        if (s_arrival_us <= traveltime_picks[ch].observation.arrival_time_us) {
            continue;
        }
        workspace->s_valid[ch] = true;
        workspace->s_arrival_us[ch] = s_arrival_us;
        workspace->s_snr[ch] = s_pick.snr;
        ps_observations[ps_observation_count].sensor_position = event_channels[ch].sensor_position;
        ps_observations[ps_observation_count].p_arrival_time_us = traveltime_picks[ch].observation.arrival_time_us;
        ps_observations[ps_observation_count].s_arrival_time_us = s_arrival_us;
        workspace->ps_channel[ps_observation_count] = ch;
        ps_used_mask |= 1U << ch;
        ++ps_observation_count;
    }
    if (config->s_pick_enabled) {
        psafuvs_not_attempted = "no channel has an accepted S pick after its P pick";
    }
    localization_psafuvs_config_t psafuvs_config = localization_psafuvs_default_config();
    psafuvs_config.velocity_bounds = &config->velocity_range.bounds;
    psafuvs_config.timing_uncertainty_us = config->timing_uncertainty_us;
    localization_psafuvs_result_t *psafuvs_result = &workspace->psafuvs;
    esp_err_t psafuvs_err = ESP_ERR_INVALID_STATE;
    if (ps_observation_count > 0U) {
        psafuvs_err = localization_psafuvs_solve(
            ps_observations, ps_observation_count, &psafuvs_config, psafuvs_result
        );
        summary_out->methods_attempted++;
    }
    localization_calculate_psafuvs_to_run_record(
        &context, psafuvs_err == ESP_OK ? psafuvs_result : NULL, psafuvs_not_attempted,
        LOCALIZATION_FAILURE_CLASS_RECORD_AGAIN,
        ps_used_mask, (~ps_used_mask) & LOCALIZATION_CALCULATE_ALL_CHANNELS_MASK,
        LOCALIZATION_CALCULATE_METHOD_VERSION, config->timing_uncertainty_us,
        &records[record_count], &summary_out->psafuvs_velocity_status
    );
    if (ps_observation_count > 0U && psafuvs_err != ESP_OK) {
        localization_calculate_set_rejection(
            &records[record_count], "PSAFUVS solver call failed", LOCALIZATION_FAILURE_CLASS_INTERNAL
        );
    }
    localization_calculate_apply_redundancy(
        &records[record_count],
        localization_calculate_velocity_free_degrees_of_freedom(
            2U * ps_observation_count, LOCALIZATION_CALCULATE_PSAFUVS_UNKNOWNS
        )
    );
    localization_calculate_budget_end(&budget, &records[record_count]);
    /* The picks were made inside the analysis window; the stored evidence names absolute recording indices. */
    for (size_t ch = 0U; analysis_start_frame > 0U && ch < OBJECT_STORE_POD_COUNT; ++ch) {
        geophone_channel_pick_t *stored = &pick_record->channels[ch].pick;
        if (stored->status == GEOPHONE_PICK_ACCEPTED || stored->status == GEOPHONE_PICK_REJECTED_INCONSISTENT) {
            stored->arrival_sample_index += (size_t)analysis_start_frame;
            stored->arrival_time_s = (float)(((double)stored->arrival_sample_index +
                (double)stored->arrival_subsample_offset) / (double)session_summary.sample_rate_hz);
        }
        localization_pick_phase_t *s_phase = &pick_record->channels[ch].s_pick;
        if (s_phase->present && (s_phase->fields_present & LOCALIZATION_PICK_PHASE_FIELD_SAMPLE_INDEX) != 0U) {
            s_phase->sample_index += (size_t)analysis_start_frame;
            s_phase->arrival_time_us = (double)localization_calculate_arrival_time_us(
                s_phase->sample_index, session_summary.sample_rate_hz
            );
        }
    }
    pick_write_err = localization_calculate_write_picks_retry(
        object_id, session_id, pick_record
    );
    ++record_count;

    /* SUEA without a scan: every cell passable (straight rays); the
     * caller's velocity enters only as a prior with its own uncertainty (a
     * 0 "unknown" uncertainty fixes it, as every other method uses it). */
    localization_point3d_t suea_min;
    localization_point3d_t suea_max;
    localization_calculate_suea_grid_bounds(&traveltime_bounds, &suea_min, &suea_max);
    localization_suea_grid_t *suea_grid = &workspace->suea_grid;
    const esp_err_t suea_grid_err = localization_suea_grid_init(
        suea_grid, &suea_min, &suea_max, traveltime_bounds.step_m, 0U
    );
    localization_suea_pick_t *suea_picks = workspace->suea_picks;
    for (size_t i = 0U; i < p_observation_count; ++i) {
        const size_t ch = workspace->p_channel[i];
        suea_picks[i].sensor_position = event_channels[ch].sensor_position;
        if (dimensionality == LOCALIZATION_DIMENSIONALITY_PLANAR_2D) {
            /* The planar search is one layer at the mean sensor height. */
            suea_picks[i].sensor_position.z_m = traveltime_bounds.min_corner.z_m;
        }
        suea_picks[i].arrival_time_us = traveltime_picks[ch].observation.arrival_time_us;
        suea_picks[i].weight = 1.0;
    }
    const localization_suea_config_t suea_config = {
        .timing_uncertainty_us = config->timing_uncertainty_us,
        .prior_velocity_mps = config->propagation_speed_mps,
        .prior_velocity_sigma_mps = config->propagation_speed_uncertainty_mps,
        .refine_divisor = LOCALIZATION_CALCULATE_REFINE_DIVISOR,
        .velocity_bounds = &config->velocity_range.bounds,
    };
    localization_suea_result_t *suea_result = &workspace->suea;
    esp_err_t suea_err = ESP_ERR_INVALID_STATE;
    if (localization_calculate_budget_begin(&budget, "suea", true)) {
        suea_err = suea_grid_err;
        if (suea_grid_err == ESP_OK) {
            suea_err = localization_suea_locate(
                suea_grid, suea_picks, p_observation_count, &suea_config, suea_result
            );
        }
        summary_out->methods_attempted++;
    }
    calculate_far_note(&far_jobs[CALCULATE_FAR_SUEA], suea_err == ESP_OK, record_count, budget.started_us, monotonic_us());
    calculate_suea_record(
        &context, suea_grid_err, suea_err, suea_result, p_observation_count, traveltime_used_mask, traveltime_rejected_mask, config,
        dimensionality == LOCALIZATION_DIMENSIONALITY_PLANAR_2D, summary_out, &records[record_count]
    );
    localization_calculate_budget_end(&budget, &records[record_count]);
    ++record_count;

    /* --- localization_extended ---------------------------------------------
     * Same P arrivals again, used five more ways: waveform pair delays,
     * a robust consensus, P + S-P jointly, eikonal travel times and a
     * posterior region. All share the pick evidence group. */

    const localization_extended_bounds_t extended_bounds =
        localization_calculate_extended_bounds(&traveltime_bounds);
    const bool planar = dimensionality == LOCALIZATION_DIMENSIONALITY_PLANAR_2D;
    const size_t participants = accepted_participant_count;

    /* Cross-correlation TDOA over every participating pod's waveform. */
    localization_xcorr_tdoa_result_t *xcorr_result = &workspace->xcorr;
    esp_err_t xcorr_err = ESP_ERR_INVALID_STATE;
    for (size_t i = 0U; i < participants; ++i) {
        const size_t ch = workspace->participant_channel[i];
        localization_xcorr_channel_t *channel = &workspace->xcorr_channels[i];
        channel->samples = channel_samples[ch];
        channel->sample_count = frame_count;
        channel->sample_rate_hz = sample_rate_hz;
        channel->sensor_position = event_channels[ch].sensor_position;
        channel->pick_valid = event_channels[ch].pick.status == GEOPHONE_PICK_ACCEPTED;
        channel->pick_sample = channel->pick_valid
            ? localization_calculate_pick_sample_position(&event_channels[ch].pick)
            : 0.0;
    }
    const localization_xcorr_tdoa_config_t xcorr_config = {
        .propagation_speed_mps = config->propagation_speed_mps,
        .timing_uncertainty_us = config->timing_uncertainty_us,
        .window_samples = correlation_span > 4U ? correlation_span : 4U,
        .max_lag_samples = max_lag_samples > 0U ? max_lag_samples : 1U,
        .min_correlation = LOCALIZATION_CALCULATE_XCORR_MIN_CORRELATION,
        .max_lattice_points = LOCALIZATION_CALCULATE_SEED_LATTICE_POINTS,
    };
    size_t pair_count = 0U;
    method_allowed = localization_calculate_budget_begin(&budget, "xcorr_tdoa", true);
    if (participants >= 2U && any_accepted && method_allowed) {
        xcorr_err = localization_xcorr_measure_pairs(
            workspace->xcorr_channels, participants, &xcorr_config,
            workspace->xcorr_pairs, &pair_count, NULL
        );
        if (xcorr_err == ESP_OK) {
            xcorr_err = localization_xcorr_tdoa_locate(
                workspace->xcorr_channels, participants, workspace->xcorr_pairs, pair_count,
                &extended_bounds, &xcorr_config, xcorr_result
            );
        }
        summary_out->methods_attempted++;
    }
    calculate_far_note(&far_jobs[CALCULATE_FAR_XCORR], xcorr_err == ESP_OK, record_count, budget.started_us, monotonic_us());
    const uint32_t xcorr_channels_used = observation_mask_to_channels(
        xcorr_err == ESP_OK ? xcorr_result->channel_mask_used : 0U, workspace->participant_channel, participants
    );
    localization_calculate_xcorr_tdoa_to_run_record(
        &context, xcorr_err == ESP_OK ? xcorr_result : NULL,
        xcorr_channels_used, all_channel_mask & ~xcorr_channels_used,
        LOCALIZATION_CALCULATE_METHOD_VERSION, config->timing_uncertainty_us,
        &records[record_count]
    );
    if (xcorr_err != ESP_OK) {
        if (!any_accepted) {
            localization_calculate_set_rejection(
                &records[record_count], "no accepted arrival pick to anchor the correlation windows",
                LOCALIZATION_FAILURE_CLASS_RECORD_AGAIN
            );
        } else if (participants < 2U) {
            localization_calculate_set_rejection(
                &records[record_count], "fewer than 2 participating sensors for cross-correlation TDOA",
                LOCALIZATION_FAILURE_CLASS_MOVE_SENSORS
            );
        } else {
            localization_calculate_set_rejection(
                &records[record_count], "cross-correlation TDOA input rejected",
                LOCALIZATION_FAILURE_CLASS_INTERNAL
            );
        }
    }
    localization_calculate_apply_redundancy(
        &records[record_count],
        localization_calculate_degrees_of_freedom(xcorr_result->channels_used, planar)
    );
    localization_calculate_budget_end(&budget, &records[record_count]);
    ++record_count;

    /* Robust M-estimator + minimal-subset consensus on the P picks. */
    const size_t robust_index = record_count;
    localization_robust_result_t *robust_result = &workspace->robust;
    esp_err_t robust_err = ESP_ERR_INVALID_STATE;
    localization_robust_config_t robust_config = localization_robust_default_config();
    robust_config.propagation_speed_mps = config->propagation_speed_mps;
    robust_config.timing_uncertainty_us = config->timing_uncertainty_us;
    robust_config.max_lattice_points = LOCALIZATION_CALCULATE_SEED_LATTICE_POINTS;
    if (localization_calculate_budget_begin(&budget, "robust_tdoa", true) && p_observation_count > 0U) {
        robust_err = localization_robust_solve(
            p_observations, p_observation_count, &extended_bounds, &robust_config, robust_result
        );
        summary_out->methods_attempted++;
    }
    calculate_far_note(&far_jobs[CALCULATE_FAR_ROBUST], robust_err == ESP_OK, record_count, budget.started_us, monotonic_us());
    calculate_robust_record(
        &context, robust_err, robust_result, workspace->p_channel, p_observation_count, traveltime_used_mask, traveltime_rejected_mask,
        config, &records[record_count]
    );
    localization_calculate_budget_end(&budget, &records[record_count]);
    ++record_count;

    /* PSP: P picks everywhere, S-P where an S pick exists, each S weighted
     * by how clean its onset is relative to the P onset. */
    localization_psp_result_t *psp_result = &workspace->psp;
    esp_err_t psp_err = ESP_ERR_INVALID_STATE;
    size_t psp_s_count = 0U;
    for (size_t i = 0U; i < p_observation_count; ++i) {
        const size_t ch = workspace->p_channel[i];
        localization_psp_observation_t *o = &workspace->psp_observations[i];
        o->sensor_position = p_observations[i].sensor_position;
        o->p_arrival_time_us = p_observations[i].arrival_time_us;
        o->s_valid = workspace->s_valid[ch];
        o->s_arrival_time_us = workspace->s_arrival_us[ch];
        o->s_minus_p_sigma_us = localization_calculate_s_minus_p_sigma_us(
            config->timing_uncertainty_us, event_channels[ch].pick.snr, workspace->s_snr[ch]
        );
        psp_s_count += o->s_valid ? 1U : 0U;
    }
    const localization_psp_config_t psp_config = {
        .timing_uncertainty_us = config->timing_uncertainty_us,
        .p_velocity_mps = config->propagation_speed_mps,
        .p_velocity_sigma_mps = config->propagation_speed_uncertainty_mps,
        .max_lattice_points = LOCALIZATION_CALCULATE_SEED_LATTICE_POINTS,
    };
    if (localization_calculate_budget_begin(&budget, "psp_joint", true) && psp_s_count > 0U) {
        psp_err = localization_psp_solve(
            workspace->psp_observations, p_observation_count, &extended_bounds, &psp_config, psp_result
        );
        summary_out->methods_attempted++;
    }
    calculate_far_note(&far_jobs[CALCULATE_FAR_PSP], psp_err == ESP_OK, record_count, budget.started_us, monotonic_us());
    calculate_psp_record(
        &context, psp_err, psp_result, psafuvs_not_attempted, psp_s_count, traveltime_used_mask, traveltime_rejected_mask,
        config, &records[record_count]
    );
    localization_calculate_budget_end(&budget, &records[record_count]);
    ++record_count;

    /* Participant-indexed inputs for eikonal and Bayesian contain only
     * accepted P picks. */
    for (size_t i = 0U; i < participants; ++i) {
        const size_t ch = workspace->participant_channel[i];
        workspace->eikonal_sensors[i] = event_channels[ch].sensor_position;
        if (planar) {
            workspace->eikonal_sensors[i].z_m = traveltime_bounds.min_corner.z_m;
        }
        workspace->eikonal_picks[i].arrival_time_us = traveltime_picks[ch].observation.arrival_time_us;
        workspace->eikonal_picks[i].weight = traveltime_picks[ch].weight;
        workspace->bayes_picks[i].sensor_position = event_channels[ch].sensor_position;
        workspace->bayes_picks[i].arrival_time_us = traveltime_picks[ch].observation.arrival_time_us;
        workspace->bayes_picks[i].weight = traveltime_picks[ch].weight;
    }

    /* Bayesian posterior, straight rays. Student-t: a wrong pick widens
     * the region instead of moving it. */
    const bool velocity_uncertain = config->propagation_speed_uncertainty_mps > 0.0;
    localization_bayes_config_t bayes_config = {
        .velocity_mps = config->propagation_speed_mps,
        .velocity_sigma_mps = config->propagation_speed_uncertainty_mps,
        .timing_uncertainty_us = config->timing_uncertainty_us,
        .likelihood = LOCALIZATION_BAYES_STUDENT_T,
        .velocity_nodes = LOCALIZATION_CALCULATE_BAYES_VELOCITY_NODES,
        .max_cells = LOCALIZATION_CALCULATE_BAYES_MAX_CELLS,
        .refine_divisor = LOCALIZATION_CALCULATE_REFINE_DIVISOR,
        /* Straight rays through rubble have no known model error: the
         * misfit check widens the region when the data say so. */
        .inflate_on_misfit = true,
    };
    localization_bayes_result_t *bayes_result = &workspace->bayes;
    esp_err_t bayes_err = ESP_ERR_INVALID_STATE;
    if (localization_calculate_budget_begin(&budget, "bayesian", true) && p_observation_count > 0U) {
        bayes_err = localization_bayes_locate(
            workspace->bayes_picks, participants, &extended_bounds, &bayes_config, bayes_result
        );
        summary_out->methods_attempted++;
    }
    calculate_far_note(&far_jobs[CALCULATE_FAR_BAYES], bayes_err == ESP_OK, record_count, budget.started_us, monotonic_us());
    calculate_bayes_record(
        &context, bayes_err, bayes_result, p_observation_count, velocity_uncertain, traveltime_used_mask, traveltime_rejected_mask,
        config, planar, &records[record_count]
    );
    localization_calculate_budget_end(&budget, &records[record_count]);
    ++record_count;

    /* Eikonal travel times in the (homogeneous, without a scan) model over
     * the SUEA box; the scan variant below makes its voids impassable. */
    localization_eikonal_model_t *eikonal_model = &workspace->eikonal_model;
    const esp_err_t eikonal_model_err = localization_eikonal_model_init(
        eikonal_model, &suea_min, &suea_max, traveltime_bounds.step_m,
        LOCALIZATION_CALCULATE_EIKONAL_MAX_NODES, config->propagation_speed_mps
    );
    const localization_eikonal_locate_config_t eikonal_config = {
        .timing_uncertainty_us = config->timing_uncertainty_us,
        .velocity_scale_sigma = config->propagation_speed_uncertainty_mps / config->propagation_speed_mps,
        .refine_divisor = LOCALIZATION_CALCULATE_REFINE_DIVISOR,
    };
    localization_eikonal_result_t *eikonal_result = &workspace->eikonal;
    /*
     * MAX-168 host-test finding: this must NOT default to eikonal_model_err.
     * LOCALIZATION_EIKONAL_SOLVED == 0, the same value workspace->eikonal
     * (heap_caps_calloc'd, never written when the if-block below does not
     * run -- e.g. zero accepted picks) is already zeroed to. Pre-seeding
     * eikonal_err with a successful model_init result let a never-run
     * location fall through as "solved" with a fabricated (0, 0, 0)
     * position whenever the model built fine but there were no picks to
     * locate from. Defaulting to an explicit failure here (like every
     * other method's own not-yet-attempted default) closes that gap; a
     * genuine model_init failure still reaches the record as NULL exactly
     * as before, via the `if` condition's own eikonal_model_err check.
     */
    esp_err_t eikonal_err = ESP_ERR_INVALID_STATE;
    method_allowed = localization_calculate_budget_begin(&budget, "eikonal_fmm", true);
    if (eikonal_model_err == ESP_OK && p_observation_count > 0U && method_allowed) {
        eikonal_err = localization_eikonal_fields_compute(
            eikonal_model, workspace->eikonal_sensors, participants, &workspace->eikonal_fields
        );
        if (eikonal_err == ESP_OK) {
            eikonal_err = localization_eikonal_locate(
                eikonal_model, &workspace->eikonal_fields, workspace->eikonal_picks, participants,
                &eikonal_config, eikonal_result
            );
            localization_eikonal_fields_free(&workspace->eikonal_fields);
        }
        summary_out->methods_attempted++;
    }
    calculate_far_note(&far_jobs[CALCULATE_FAR_EIKONAL], eikonal_err == ESP_OK, record_count, budget.started_us, monotonic_us());
    calculate_eikonal_record(
        &context, eikonal_model_err, eikonal_err, eikonal_result, p_observation_count, velocity_uncertain,
        traveltime_used_mask, traveltime_rejected_mask, config, planar, &records[record_count]
    );
    localization_calculate_budget_end(&budget, &records[record_count]);
    ++record_count;

    const size_t fused_record_count = record_count;
    /* Joint fusion consumes only this unconstrained prefix, so its v6 scan
     * provenance remains explicitly false/null/0. */

    /* --- MAX-147: scan-occupancy-constrained variants ---------------------
     * Only from the occupancy saved with THIS session's scan, and only with a
     * registration made against this exact frozen geometry; otherwise the
     * constraint is recorded as not applied (fail closed). The
     * unconstrained records above are always kept for comparison. */
    const size_t scan_record_start = record_count;
    bool scan_constraint_applied[LOCALIZATION_CALCULATE_SCAN_METHODS] = { false };
    /* The occupancy itself; its verdict may already be known from the search volume above. */
    if (scan_variants_planned) {
        if (!scan_constraint_resolved) {
            scan_constraint = resolve_session_scan_constraint(
                object_id, session_id, geometry_computed_at_ms, geometry_source, &occupancy, false
            );
        } else if (scan_constraint.occupancy_err == ESP_OK) {
            const esp_err_t reload_err = load_session_occupancy(object_id, session_id, &occupancy);
            if (reload_err != ESP_OK) {
                scan_constraint = (session_scan_constraint_t) {
                    reload_err, false, scan_occupancy_failure_reason(reload_err),
                    LOCALIZATION_FAILURE_CLASS_INTERNAL,
                };
            } else if (scan_constraint.usable) {
                memcpy(occupancy.registration.sensor_to_scan, resolved_sensor_to_scan, sizeof(resolved_sensor_to_scan));
            }
        }
    }
    const esp_err_t occupancy_err = scan_constraint.occupancy_err;
    scan_volume_filter_t volume_filter = { &occupancy, search.present ? &search.volume : NULL };
    localization_traveltime_config_t constrained_traveltime_config = traveltime_config;
    constrained_traveltime_config.candidate_filter.allowed = scan_volume_candidate_allowed;
    constrained_traveltime_config.candidate_filter.context = &volume_filter;
    localization_traveltime_result_t constrained_traveltime;
    memset(&constrained_traveltime, 0, sizeof(constrained_traveltime));
    localization_semblance_config_t constrained_semblance_config = semblance_config;
    constrained_semblance_config.candidate_filter.allowed = scan_volume_candidate_allowed;
    constrained_semblance_config.candidate_filter.context = &volume_filter;
    localization_semblance_result_t constrained_semblance;
    memset(&constrained_semblance, 0, sizeof(constrained_semblance));
    /* what the far passes of the variants round the scan's voids take over from their near ones */
    localization_calculate_scan_velocity_context_t scan_velocity = { 0 };
    localization_suea_config_t scan_suea_config = { 0 };
    localization_eikonal_locate_config_t scan_eikonal_config = { 0 };
    localization_semblance_config_t eikonal_semblance_config = { 0 };
    localization_bayes_config_t scan_bayes_config = { 0 };
    if (scan_variants_planned) {
        const bool usable = scan_constraint.usable;
        const char *not_applied_reason = scan_constraint.not_applied_reason;
        const localization_failure_class_t not_applied_failure_class = scan_constraint.not_applied_failure_class;
        /* Traveltime, constrained. */
        esp_err_t constrained_traveltime_err = ESP_ERR_INVALID_STATE;
        scan_constraint_applied[0] =
            localization_calculate_budget_begin(&budget, "traveltime_scan_constrained", true) && usable;
        if (scan_constraint_applied[0]) {
            constrained_traveltime_err = localization_traveltime_search(
                traveltime_picks, OBJECT_STORE_POD_COUNT, &traveltime_bounds,
                &constrained_traveltime_config, &constrained_traveltime
            );
            summary_out->methods_attempted++;
        }
        calculate_far_note(&far_jobs[CALCULATE_FAR_SCAN_TRAVELTIME], constrained_traveltime_err == ESP_OK, record_count,
                           budget.started_us, monotonic_us());
        localization_calculate_traveltime_to_run_record(
            &context, constrained_traveltime_err == ESP_OK ? &constrained_traveltime : NULL,
            traveltime_used_mask, traveltime_rejected_mask,
            LOCALIZATION_CALCULATE_METHOD_VERSION, config->timing_uncertainty_us,
            &records[record_count]
        );
        localization_calculate_apply_redundancy(
            &records[record_count],
            localization_calculate_degrees_of_freedom(
                constrained_traveltime.picks_used_count,
                dimensionality == LOCALIZATION_DIMENSIONALITY_PLANAR_2D
            )
        );
        snprintf(records[record_count].method_name, sizeof(records[record_count].method_name),
                 "%s", "traveltime_scan_constrained");
        if (!usable) {
            localization_calculate_set_rejection(
                &records[record_count], not_applied_reason, not_applied_failure_class
            );
        }
        free(constrained_traveltime.surface);
        constrained_traveltime.surface = NULL;
        localization_calculate_budget_end(&budget, &records[record_count]);
    ++record_count;

        /* Semblance, constrained. */
        esp_err_t constrained_semblance_err = ESP_ERR_INVALID_STATE;
        scan_constraint_applied[1] =
            localization_calculate_budget_begin(&budget, "semblance_scan_constrained", true) &&
            usable && semblance_attempted;
        if (scan_constraint_applied[1]) {
            constrained_semblance_err = localization_semblance_search(
                semblance_channels, semblance_channel_count, &semblance_bounds,
                &constrained_semblance_config, &constrained_semblance
            );
            summary_out->methods_attempted++;
        }
        calculate_far_note(&far_jobs[CALCULATE_FAR_SCAN_SEMBLANCE], constrained_semblance_err == ESP_OK, record_count,
                           budget.started_us, monotonic_us());
        localization_calculate_semblance_to_run_record(
            &context,
            (usable && semblance_attempted && constrained_semblance_err == ESP_OK) ? &constrained_semblance : NULL,
            !usable
                ? not_applied_reason
                : (semblance_attempted
                    ? (constrained_semblance_err == ESP_OK
                        ? "scan occupancy excluded every candidate or the search failed"
                        : "scan-constrained semblance search failed")
                    : "no accepted arrival pick to anchor the search window"),
            !usable
                ? not_applied_failure_class
                : (semblance_attempted
                    ? (constrained_semblance_err == ESP_OK
                        ? LOCALIZATION_FAILURE_CLASS_MOVE_SENSORS
                        : LOCALIZATION_FAILURE_CLASS_INTERNAL)
                    : LOCALIZATION_FAILURE_CLASS_RECORD_AGAIN),
            accepted_pick_mask, all_channel_mask & ~accepted_pick_mask,
            LOCALIZATION_CALCULATE_METHOD_VERSION, &records[record_count]
        );
        snprintf(records[record_count].method_name, sizeof(records[record_count].method_name),
                 "%s", "semblance_scan_constrained");
        if (usable && constrained_semblance_err == ESP_OK && !constrained_semblance.found) {
            records[record_count].failure_class = LOCALIZATION_FAILURE_CLASS_MOVE_SENSORS;
        }
        localization_calculate_budget_end(&budget, &records[record_count]);
    ++record_count;

        /* Straight-ray methods: candidates never in FREE air, and sensors /
         * combinations whose ray crosses scan-verified empty space dropped. */
        const localization_calculate_scan_ray_context_t ray_context = {
            .occupancy = &occupancy,
            .sensor_clearance_m =
                LOCALIZATION_CALCULATE_SCAN_RAY_CLEARANCE_VOXELS * occupancy.voxel_size_m,
        };

        /* TDCAS, constrained. */
        localization_tdcas_result_t *constrained_tdcas = &workspace->scan_tdcas;
        esp_err_t constrained_tdcas_err = ESP_ERR_INVALID_STATE;
        scan_constraint_applied[2] =
            localization_calculate_budget_begin(&budget, "tdcas_scan_constrained", true) &&
            usable && p_observation_count > 0U;
        if (scan_constraint_applied[2]) {
            const localization_tdcas_config_t constrained_config = {
                .candidate_filter = {
                    .allowed = scan_volume_candidate_allowed,
                    .context = &volume_filter,
                },
                .ray_filter = {
                    .clear = localization_calculate_scan_ray_clear,
                    .context = (void *)&ray_context,
                },
                .velocity_bounds = &config->velocity_range.bounds,
                .timing_uncertainty_us = config->timing_uncertainty_us,
            };
            constrained_tdcas_err = localization_tdcas_solve(
                p_observations, p_observation_count, &constrained_config, constrained_tdcas
            );
            summary_out->methods_attempted++;
        }
        const uint32_t tdcas_obstructed_channels = observation_mask_to_channels(
            constrained_tdcas->sensor_mask_obstructed, workspace->p_channel, p_observation_count
        );
        localization_calculate_tdcas_to_run_record(
            &context, constrained_tdcas_err == ESP_OK ? constrained_tdcas : NULL,
            traveltime_used_mask & ~tdcas_obstructed_channels,
            traveltime_rejected_mask | tdcas_obstructed_channels,
            LOCALIZATION_CALCULATE_METHOD_VERSION, config->timing_uncertainty_us,
            &records[record_count], &summary_out->tdcas_scan_velocity_status
        );
        localization_calculate_apply_redundancy(
            &records[record_count],
            localization_calculate_velocity_free_degrees_of_freedom(
                constrained_tdcas->sensors_used, LOCALIZATION_CALCULATE_TDCAS_UNKNOWNS
            )
        );
        snprintf(records[record_count].method_name, sizeof(records[record_count].method_name),
                 "%s", "tdcas_scan_constrained");
        if (!usable) {
            localization_calculate_set_rejection(
                &records[record_count], not_applied_reason, not_applied_failure_class
            );
        }
        localization_calculate_budget_end(&budget, &records[record_count]);
    ++record_count;

        /* PSAFUVS, constrained. */
        localization_psafuvs_result_t *constrained_psafuvs = &workspace->scan_psafuvs;
        esp_err_t constrained_psafuvs_err = ESP_ERR_INVALID_STATE;
        scan_constraint_applied[3] =
            localization_calculate_budget_begin(&budget, "psafuvs_scan_constrained", true) &&
            usable && ps_observation_count > 0U;
        if (scan_constraint_applied[3]) {
            localization_psafuvs_config_t constrained_config = localization_psafuvs_default_config();
            constrained_config.candidate_filter.allowed = scan_volume_candidate_allowed;
            constrained_config.candidate_filter.context = &volume_filter;
            constrained_config.ray_filter.clear = localization_calculate_scan_ray_clear;
            constrained_config.ray_filter.context = (void *)&ray_context;
            constrained_config.velocity_bounds = &config->velocity_range.bounds;
            constrained_config.timing_uncertainty_us = config->timing_uncertainty_us;
            constrained_psafuvs_err = localization_psafuvs_solve(
                ps_observations, ps_observation_count, &constrained_config, constrained_psafuvs
            );
            summary_out->methods_attempted++;
        }
        const uint32_t psafuvs_obstructed_channels = observation_mask_to_channels(
            constrained_psafuvs->sensor_mask_obstructed, workspace->ps_channel, ps_observation_count
        );
        localization_calculate_psafuvs_to_run_record(
            &context, constrained_psafuvs_err == ESP_OK ? constrained_psafuvs : NULL,
            usable ? psafuvs_not_attempted : not_applied_reason,
            usable ? LOCALIZATION_FAILURE_CLASS_RECORD_AGAIN : not_applied_failure_class,
            ps_used_mask & ~psafuvs_obstructed_channels,
            ((~ps_used_mask) & LOCALIZATION_CALCULATE_ALL_CHANNELS_MASK) | psafuvs_obstructed_channels,
            LOCALIZATION_CALCULATE_METHOD_VERSION, config->timing_uncertainty_us,
            &records[record_count], &summary_out->psafuvs_scan_velocity_status
        );
        localization_calculate_apply_redundancy(
            &records[record_count],
            localization_calculate_velocity_free_degrees_of_freedom(
                2U * constrained_psafuvs->sensors_used, LOCALIZATION_CALCULATE_PSAFUVS_UNKNOWNS
            )
        );
        snprintf(records[record_count].method_name, sizeof(records[record_count].method_name),
                 "%s", "psafuvs_scan_constrained");
        localization_calculate_budget_end(&budget, &records[record_count]);
    ++record_count;

        /* SUEA: rays travel around the scan's empty areas (FREE air is
         * EMPTY, observed surface SOLID, the unseen interior UNKNOWN). */
        localization_suea_result_t *scan_suea = &workspace->scan_suea;
        esp_err_t scan_suea_err = ESP_ERR_INVALID_STATE;
        scan_constraint_applied[4] =
            localization_calculate_budget_begin(&budget, "suea_scan_voids", true) &&
            usable && suea_grid_err == ESP_OK;
        if (scan_constraint_applied[4]) {
            localization_suea_grid_classify(suea_grid, localization_calculate_scan_suea_cell, &occupancy);
            scan_suea_config = suea_config;
            scan_suea_config.candidate_filter.allowed = scan_volume_candidate_allowed;
            scan_suea_config.candidate_filter.context = &volume_filter;
            scan_suea_err = localization_suea_locate(
                suea_grid, suea_picks, p_observation_count, &scan_suea_config, scan_suea
            );
            summary_out->methods_attempted++;
        }
        calculate_far_note(&far_jobs[CALCULATE_FAR_SCAN_SUEA], scan_constraint_applied[4] && scan_suea_err == ESP_OK, record_count,
                           budget.started_us, monotonic_us());
        calculate_scan_suea_record(
            &context, scan_suea_err, scan_suea, workspace->p_channel, p_observation_count, traveltime_used_mask, all_channel_mask,
            config, dimensionality == LOCALIZATION_DIMENSIONALITY_PLANAR_2D, &summary_out->suea_scan_velocity_status,
            &records[record_count]
        );
        if (!usable) {
            localization_calculate_set_rejection(
                &records[record_count], not_applied_reason, not_applied_failure_class
            );
        }
        localization_calculate_budget_end(&budget, &records[record_count]);
    ++record_count;

        /* Eikonal travel times around the scan's voids (FREE air is
         * impassable), used three ways: location, semblance focusing with
         * those times, and the Bayesian posterior. */
        scan_velocity = (localization_calculate_scan_velocity_context_t) {
            .occupancy = &occupancy,
            .velocity_mps = config->propagation_speed_mps,
            .sample_radius_m = eikonal_model_err == ESP_OK ? 0.5 * eikonal_model->cell_m : 0.0,
            .planar = planar,
        };
        bool scan_fields_ready = false;
        method_allowed = localization_calculate_budget_begin(&budget, "eikonal_scan_voids", true);
        if (usable && eikonal_model_err == ESP_OK && p_observation_count > 0U && method_allowed) {
            localization_eikonal_model_assign(
                eikonal_model, localization_calculate_scan_eikonal_velocity, (void *)&scan_velocity
            );
            scan_fields_ready = localization_eikonal_fields_compute(
                eikonal_model, workspace->eikonal_sensors, participants, &workspace->eikonal_fields
            ) == ESP_OK;
        }
        scan_constraint_applied[5] = scan_fields_ready;
        workspace->eikonal_times.model = eikonal_model;
        workspace->eikonal_times.fields = &workspace->eikonal_fields;
        const char *scan_fields_reason = !usable
            ? not_applied_reason
            : (p_observation_count == 0U
                ? "no accepted arrival pick"
                : "eikonal fields around the scan voids could not be computed");

        localization_eikonal_result_t *scan_eikonal = &workspace->scan_eikonal;
        esp_err_t scan_eikonal_err = ESP_ERR_INVALID_STATE;
        if (scan_fields_ready) {
            scan_eikonal_config = eikonal_config;
            scan_eikonal_config.candidate_filter.allowed = scan_volume_candidate_allowed;
            scan_eikonal_config.candidate_filter.context = &volume_filter;
            scan_eikonal_err = localization_eikonal_locate(
                eikonal_model, &workspace->eikonal_fields, workspace->eikonal_picks, participants,
                &scan_eikonal_config, scan_eikonal
            );
            summary_out->methods_attempted++;
        }
        calculate_far_note(&far_jobs[CALCULATE_FAR_SCAN_EIKONAL], scan_eikonal_err == ESP_OK, record_count, budget.started_us,
                           monotonic_us());
        calculate_scan_eikonal_record(
            &context, scan_eikonal_err, scan_eikonal, scan_fields_reason,
            !usable ? not_applied_failure_class
                : p_observation_count == 0U ? LOCALIZATION_FAILURE_CLASS_RECORD_AGAIN
                : LOCALIZATION_FAILURE_CLASS_INTERNAL,
            velocity_uncertain, workspace->participant_channel, participants, traveltime_used_mask, traveltime_rejected_mask,
            config, planar, &records[record_count]
        );
        localization_calculate_budget_end(&budget, &records[record_count]);
    ++record_count;

        /* Semblance focused with the eikonal times (channel index =
         * participant index = field index). */
        localization_semblance_result_t *eikonal_semblance = &workspace->scan_eikonal_semblance;
        memset(eikonal_semblance, 0, sizeof(*eikonal_semblance));
        esp_err_t eikonal_semblance_err = ESP_ERR_INVALID_STATE;
        scan_constraint_applied[6] =
            localization_calculate_budget_begin(&budget, "semblance_eikonal_voids", true) &&
            scan_fields_ready && semblance_attempted;
        if (scan_constraint_applied[6]) {
            localization_semblance_channel_t *eikonal_channels = workspace->scan_eikonal_channels;
            for (size_t i = 0U; i < participants; ++i) {
                const size_t ch = workspace->participant_channel[i];
                eikonal_channels[i].samples = channel_samples[ch];
                eikonal_channels[i].sample_count = frame_count;
                eikonal_channels[i].sample_rate_hz = session_summary.sample_rate_hz;
                eikonal_channels[i].sensor_position = event_channels[ch].sensor_position;
            }
            eikonal_semblance_config = (localization_semblance_config_t) {
                .propagation_speed_mps = config->propagation_speed_mps,
                .reference_sample_index = reference_sample_index,
                .window_half_span_samples = half_span,
                .refine_divisor = LOCALIZATION_CALCULATE_REFINE_DIVISOR,
            };
            eikonal_semblance_config.candidate_filter.allowed = scan_volume_candidate_allowed;
            eikonal_semblance_config.candidate_filter.context = &volume_filter;
            eikonal_semblance_config.travel_time_model.travel_time = localization_eikonal_travel_time;
            eikonal_semblance_config.travel_time_model.context = &workspace->eikonal_times;
            eikonal_semblance_err = localization_semblance_search(
                eikonal_channels, participants, &semblance_bounds,
                &eikonal_semblance_config, eikonal_semblance
            );
            summary_out->methods_attempted++;
        }
        calculate_far_note(&far_jobs[CALCULATE_FAR_SCAN_SEMBLANCE_EIKONAL], eikonal_semblance_err == ESP_OK, record_count,
                           budget.started_us, monotonic_us());
        localization_calculate_semblance_to_run_record(
            &context,
            (scan_fields_ready && semblance_attempted && eikonal_semblance_err == ESP_OK && eikonal_semblance->found)
                ? eikonal_semblance : NULL,
            !scan_fields_ready
                ? scan_fields_reason
                : (semblance_attempted
                    ? (eikonal_semblance_err == ESP_OK
                        ? "scan occupancy excluded every candidate around the voids"
                        : "eikonal-focused semblance call failed")
                    : "no accepted arrival pick to anchor the search window"),
            !scan_fields_ready
                ? (!usable ? not_applied_failure_class
                    : p_observation_count == 0U ? LOCALIZATION_FAILURE_CLASS_RECORD_AGAIN
                    : LOCALIZATION_FAILURE_CLASS_INTERNAL)
                : (semblance_attempted
                    ? (eikonal_semblance_err == ESP_OK
                        ? LOCALIZATION_FAILURE_CLASS_MOVE_SENSORS
                        : LOCALIZATION_FAILURE_CLASS_INTERNAL)
                    : LOCALIZATION_FAILURE_CLASS_RECORD_AGAIN),
            accepted_pick_mask, all_channel_mask & ~accepted_pick_mask,
            LOCALIZATION_CALCULATE_METHOD_VERSION, &records[record_count]
        );
        snprintf(records[record_count].method_name, sizeof(records[record_count].method_name),
                 "%s", "semblance_eikonal_voids");
        localization_calculate_budget_end(&budget, &records[record_count]);
    ++record_count;

        /* Bayesian posterior with the eikonal times and the scan's free
         * air as zero prior. */
        localization_bayes_result_t *scan_bayes = &workspace->scan_bayes;
        esp_err_t scan_bayes_err = ESP_ERR_INVALID_STATE;
        scan_constraint_applied[7] =
            localization_calculate_budget_begin(&budget, "bayesian_scan_voids", true) && scan_fields_ready;
        if (scan_constraint_applied[7]) {
            scan_bayes_config = bayes_config;
            scan_bayes_config.model_error_relative = LOCALIZATION_CALCULATE_EIKONAL_RELATIVE_ERROR;
            scan_bayes_config.model_error_floor_us = localization_calculate_discretization_error_us(
                fmax(eikonal_model->cell_m, occupancy.voxel_size_m), config->propagation_speed_mps
            );
            scan_bayes_config.candidate_filter.allowed = scan_volume_candidate_allowed;
            scan_bayes_config.candidate_filter.context = &volume_filter;
            scan_bayes_config.travel_time_model.travel_time = localization_eikonal_travel_time;
            scan_bayes_config.travel_time_model.context = &workspace->eikonal_times;
            scan_bayes_err = localization_bayes_locate(
                workspace->bayes_picks, participants, &extended_bounds, &scan_bayes_config, scan_bayes
            );
            summary_out->methods_attempted++;
        }
        calculate_far_note(&far_jobs[CALCULATE_FAR_SCAN_BAYES], scan_bayes_err == ESP_OK, record_count, budget.started_us,
                           monotonic_us());
        localization_calculate_bayes_to_run_record(
            &context, scan_bayes_err == ESP_OK ? scan_bayes : NULL, "bayesian_scan_voids",
            scan_fields_reason,
            !usable ? not_applied_failure_class
                : p_observation_count == 0U ? LOCALIZATION_FAILURE_CLASS_RECORD_AGAIN
                : LOCALIZATION_FAILURE_CLASS_INTERNAL,
            velocity_uncertain,
            traveltime_used_mask, traveltime_rejected_mask,
            LOCALIZATION_CALCULATE_METHOD_VERSION, config->timing_uncertainty_us,
            &records[record_count]
        );
        localization_calculate_apply_redundancy(
            &records[record_count], localization_calculate_degrees_of_freedom(scan_bayes->picks_used, planar)
        );
        localization_calculate_budget_end(&budget, &records[record_count]);
    ++record_count;
        localization_eikonal_fields_free(&workspace->eikonal_fields);

    }

    /*
     * Issue #50, the second pass: every near method has run, exactly as without a volume. The far passes now use what is left of the same
     * deadline (they never move it); one it stops leaves the near record as it is. A record is written again only when its result changed.
     */
    /* the lattices of the grid solvers' two-level far passes: one field for one velocity, one round the scan's voids */
    localization_search_eikonal_field_t far_field = {
        .sensors = workspace->eikonal_sensors,
        .sensor_count = participants,
        .velocity_mps = config->propagation_speed_mps,
        .step_m = traveltime_bounds.step_m,
        .max_nodes = LOCALIZATION_CALCULATE_EIKONAL_MAX_NODES,
    };
    if (search.present) {
        far_field.domain = localization_search_eikonal_domain(&search.box, &suea_min, &suea_max);
    }
    localization_search_eikonal_field_t scan_far_field = far_field;
    scan_far_field.velocity = calculate_scan_lattice_velocity;
    scan_far_field.velocity_context = &scan_velocity;
    const double near_eikonal_cell_m = eikonal_model_err == ESP_OK ? eikonal_model->cell_m : 0.0;
    const double near_suea_cell_m = suea_grid_err == ESP_OK ? suea_grid->cell_m : 0.0;

    for (size_t kind = 0U; search.present && kind < CALCULATE_FAR_COUNT; ++kind) {
        const calculate_far_job_t *job = &far_jobs[kind];
        if (!job->due) {
            if (job->noted && records[job->record_index].terminal_status == LOCALIZATION_RUN_TERMINAL_STATUS_TIME_BUDGET_SKIPPED) {
                records[job->record_index].search.far_status = LOCALIZATION_RUN_FAR_NOT_STARTED;
            }
            continue;
        }
        /* tiles are about a tenth of a near search; the other far passes cost about what their near method did */
        const bool tiled = kind == CALCULATE_FAR_TRAVELTIME || kind == CALCULATE_FAR_SEMBLANCE ||
            kind == CALCULATE_FAR_SCAN_TRAVELTIME || kind == CALCULATE_FAR_SCAN_SEMBLANCE ||
            kind == CALCULATE_FAR_SCAN_SEMBLANCE_EIKONAL;
        localization_search_deadline_t deadline;
        localization_search_deadline_init(
            &deadline, monotonic_us, config->deadline_us,
            tiled ? job->near_us / (int64_t)LOCALIZATION_SEARCH_REGION_COUNT : job->near_us
        );
        localization_run_record_t *record = &records[job->record_index];
        localization_search_outcome_t outcome = { 0 };
        esp_err_t far_err = ESP_OK;
        bool rebuilt = false;
        bool prepared_fields = false;
        switch ((calculate_far_kind_t)kind) {
        case CALCULATE_FAR_TRAVELTIME:
            far_err = localization_search_traveltime_far(
                traveltime_picks, OBJECT_STORE_POD_COUNT, &traveltime_bounds, &search.box, &traveltime_config,
                &traveltime_result, &workspace->far_candidates, &deadline, &outcome
            );
            if (outcome.from_far_pass) {
                calculate_traveltime_record(
                    &context, ESP_OK, &traveltime_result, traveltime_used_mask, traveltime_rejected_mask, config, planar, record
                );
                rebuilt = true;
            }
            break;
        case CALCULATE_FAR_SEMBLANCE:
            far_err = localization_search_semblance_far(
                semblance_channels, semblance_channel_count, picked_arrivals, picked_arrival_count, config->timing_uncertainty_us,
                &semblance_bounds, &search.box, &semblance_config, &semblance_result, &workspace->far_candidates, &deadline, &outcome
            );
            if (outcome.from_far_pass) {
                localization_calculate_semblance_to_run_record(
                    &context, &semblance_result, "", LOCALIZATION_FAILURE_CLASS_INTERNAL, accepted_pick_mask,
                    all_channel_mask & ~accepted_pick_mask, LOCALIZATION_CALCULATE_METHOD_VERSION, record
                );
                rebuilt = true;
            }
            break;
        case CALCULATE_FAR_SUEA: {
            const localization_search_suea_problem_t problem = {
                .picks = suea_picks, .pick_count = p_observation_count, .config = &suea_config, .step_m = traveltime_bounds.step_m,
            };
            far_err = localization_search_suea_far(
                &problem, &search.box, &suea_min, &suea_max, near_suea_cell_m, suea_result, &workspace->far_suea,
                &workspace->far_candidates, &deadline, &outcome
            );
            if (far_err == ESP_OK && outcome.from_far_pass) {
                calculate_suea_record(
                    &context, suea_grid_err, ESP_OK, suea_result, p_observation_count, traveltime_used_mask,
                    traveltime_rejected_mask, config, planar, summary_out, record
                );
                rebuilt = true;
            }
            break;
        }
        case CALCULATE_FAR_XCORR: {
            calculate_xcorr_far_t far = { workspace->xcorr_channels, participants, workspace->xcorr_pairs, pair_count, &xcorr_config };
            const localization_search_candidate_t near_candidate = calculate_xcorr_candidate(xcorr_result, config->timing_uncertainty_us);
            calculate_shell_far(&search, &extended_bounds, calculate_xcorr_far_solve, &far, &near_candidate, xcorr_result,
                                &workspace->far_shell_scratch.xcorr, &workspace->far_shell_best.xcorr, sizeof(*xcorr_result),
                                &workspace->far_candidates, &deadline, &outcome);
            if (outcome.from_far_pass) {
                const uint32_t used = observation_mask_to_channels(
                    xcorr_result->channel_mask_used, workspace->participant_channel, participants
                );
                localization_calculate_xcorr_tdoa_to_run_record(
                    &context, xcorr_result, used, all_channel_mask & ~used, LOCALIZATION_CALCULATE_METHOD_VERSION,
                    config->timing_uncertainty_us, record
                );
                localization_calculate_apply_redundancy(
                    record, localization_calculate_degrees_of_freedom(xcorr_result->channels_used, planar)
                );
                rebuilt = true;
            }
            break;
        }
        case CALCULATE_FAR_ROBUST: {
            calculate_robust_far_t far = { p_observations, p_observation_count, &robust_config };
            const localization_search_candidate_t near_candidate = calculate_robust_candidate(robust_result, config->timing_uncertainty_us);
            calculate_shell_far(&search, &extended_bounds, calculate_robust_far_solve, &far, &near_candidate, robust_result,
                                &workspace->far_shell_scratch.robust, &workspace->far_shell_best.robust, sizeof(*robust_result),
                                &workspace->far_candidates, &deadline, &outcome);
            if (outcome.from_far_pass) {
                calculate_robust_record(
                    &context, ESP_OK, robust_result, workspace->p_channel, p_observation_count, traveltime_used_mask,
                    traveltime_rejected_mask, config, record
                );
                rebuilt = true;
            }
            break;
        }
        case CALCULATE_FAR_PSP: {
            calculate_psp_far_t far = { workspace->psp_observations, p_observation_count, &psp_config };
            const localization_search_candidate_t near_candidate = calculate_psp_candidate(psp_result, config->timing_uncertainty_us);
            calculate_shell_far(&search, &extended_bounds, calculate_psp_far_solve, &far, &near_candidate, psp_result,
                                &workspace->far_shell_scratch.psp, &workspace->far_shell_best.psp, sizeof(*psp_result),
                                &workspace->far_candidates, &deadline, &outcome);
            if (outcome.from_far_pass) {
                calculate_psp_record(
                    &context, ESP_OK, psp_result, psafuvs_not_attempted, psp_s_count, traveltime_used_mask, traveltime_rejected_mask,
                    config, record
                );
                rebuilt = true;
            }
            break;
        }
        case CALCULATE_FAR_BAYES:
            far_err = localization_search_bayes_far(
                workspace->bayes_picks, participants, &extended_bounds, &search.box, &bayes_config, bayes_result,
                &workspace->far_bayes_scratch, &deadline, &outcome
            );
            /* an ambiguous posterior widens the region even when the position stays */
            if (outcome.from_far_pass || outcome.ambiguous) {
                calculate_bayes_record(
                    &context, ESP_OK, bayes_result, p_observation_count, velocity_uncertain, traveltime_used_mask,
                    traveltime_rejected_mask, config, planar, record
                );
                rebuilt = true;
            }
            if (outcome.far_pass_run) {
                ESP_LOGI(TAG, "LOC_SEARCH bayesian reported_region_probability=%.3f from_far=%d", outcome.probability,
                         outcome.from_far_pass ? 1 : 0);
            }
            break;
        case CALCULATE_FAR_EIKONAL: {
            far_err = localization_search_eikonal_far(
                &far_field, &workspace->far_eikonal_cache, workspace->eikonal_picks, &eikonal_config, &search.box, &suea_min,
                &suea_max, near_eikonal_cell_m, eikonal_result, &workspace->far_eikonal, &workspace->far_candidates, &deadline,
                &outcome
            );
            localization_search_eikonal_cache_free(&workspace->far_eikonal_cache);
            if (far_err == ESP_OK && outcome.from_far_pass) {
                calculate_eikonal_record(
                    &context, eikonal_model_err, ESP_OK, eikonal_result, p_observation_count, velocity_uncertain,
                    traveltime_used_mask, traveltime_rejected_mask, config, planar, record
                );
                rebuilt = true;
            }
            break;
        }
        case CALCULATE_FAR_SCAN_TRAVELTIME:
            far_err = localization_search_traveltime_far(
                traveltime_picks, OBJECT_STORE_POD_COUNT, &traveltime_bounds, &search.box, &constrained_traveltime_config,
                &constrained_traveltime, &workspace->far_candidates, &deadline, &outcome
            );
            if (outcome.from_far_pass) {
                calculate_traveltime_record(
                    &context, ESP_OK, &constrained_traveltime, traveltime_used_mask, traveltime_rejected_mask, config, planar, record
                );
                snprintf(record->method_name, sizeof(record->method_name), "%s", "traveltime_scan_constrained");
                rebuilt = true;
            }
            break;
        case CALCULATE_FAR_SCAN_SEMBLANCE:
            far_err = localization_search_semblance_far(
                semblance_channels, semblance_channel_count, picked_arrivals, picked_arrival_count, config->timing_uncertainty_us,
                &semblance_bounds, &search.box, &constrained_semblance_config, &constrained_semblance, &workspace->far_candidates,
                &deadline, &outcome
            );
            if (outcome.from_far_pass) {
                localization_calculate_semblance_to_run_record(
                    &context, &constrained_semblance, "", LOCALIZATION_FAILURE_CLASS_INTERNAL, accepted_pick_mask,
                    all_channel_mask & ~accepted_pick_mask, LOCALIZATION_CALCULATE_METHOD_VERSION, record
                );
                snprintf(record->method_name, sizeof(record->method_name), "%s", "semblance_scan_constrained");
                rebuilt = true;
            }
            break;
        case CALCULATE_FAR_SCAN_SUEA: {
            const localization_search_suea_problem_t problem = {
                .picks = suea_picks, .pick_count = p_observation_count, .config = &scan_suea_config,
                .classify = localization_calculate_scan_suea_cell, .classify_context = &occupancy, .step_m = traveltime_bounds.step_m,
            };
            far_err = localization_search_suea_far(
                &problem, &search.box, &suea_min, &suea_max, near_suea_cell_m, &workspace->scan_suea, &workspace->far_suea,
                &workspace->far_candidates, &deadline, &outcome
            );
            if (far_err == ESP_OK && outcome.from_far_pass) {
                calculate_scan_suea_record(
                    &context, ESP_OK, &workspace->scan_suea, workspace->p_channel, p_observation_count, traveltime_used_mask,
                    all_channel_mask, config, planar, &summary_out->suea_scan_velocity_status, record
                );
                rebuilt = true;
            }
            break;
        }
        case CALCULATE_FAR_SCAN_EIKONAL: {
            far_err = localization_search_eikonal_far(
                &scan_far_field, &workspace->scan_eikonal_cache, workspace->eikonal_picks, &scan_eikonal_config, &search.box,
                &suea_min, &suea_max, near_eikonal_cell_m, &workspace->scan_eikonal, &workspace->far_eikonal,
                &workspace->far_candidates, &deadline, &outcome
            );
            if (far_err == ESP_OK && outcome.from_far_pass) {
                calculate_scan_eikonal_record(
                    &context, ESP_OK, &workspace->scan_eikonal, "", LOCALIZATION_FAILURE_CLASS_INTERNAL, velocity_uncertain,
                    workspace->participant_channel, participants, traveltime_used_mask, traveltime_rejected_mask, config, planar,
                    record
                );
                rebuilt = true;
            }
            break;
        }
        case CALCULATE_FAR_SCAN_SEMBLANCE_EIKONAL: {
            bool no_time = false;
            far_err = calculate_prepare_far_fields(
                &scan_far_field, &workspace->scan_eikonal_cache, config->deadline_us, far_jobs[CALCULATE_FAR_SCAN_EIKONAL].near_us,
                &no_time, &prepared_fields
            );
            if (no_time) {
                outcome.stopped_by_deadline = true;
            }
            if (far_err != ESP_OK || no_time) {
                break;
            }
            workspace->scan_far_times.model = &workspace->scan_eikonal_cache.coarse_model;
            workspace->scan_far_times.fields = &workspace->scan_eikonal_cache.coarse_fields;
            localization_semblance_config_t far_config = eikonal_semblance_config;
            far_config.travel_time_model.context = &workspace->scan_far_times;
            far_err = localization_search_semblance_far(
                workspace->scan_eikonal_channels, participants, picked_arrivals, picked_arrival_count,
                localization_search_grid_sigma_us(config->timing_uncertainty_us, near_eikonal_cell_m,
                                                  workspace->scan_eikonal_cache.coarse_model.cell_m, config->propagation_speed_mps),
                &semblance_bounds, &search.box, &far_config, &workspace->scan_eikonal_semblance, &workspace->far_candidates,
                &deadline, &outcome
            );
            if (far_err == ESP_OK && outcome.from_far_pass) {
                localization_calculate_semblance_to_run_record(
                    &context, &workspace->scan_eikonal_semblance, "", LOCALIZATION_FAILURE_CLASS_INTERNAL, accepted_pick_mask,
                    all_channel_mask & ~accepted_pick_mask, LOCALIZATION_CALCULATE_METHOD_VERSION, record
                );
                snprintf(record->method_name, sizeof(record->method_name), "%s", "semblance_eikonal_voids");
                rebuilt = true;
            }
            break;
        }
        case CALCULATE_FAR_SCAN_BAYES: {
            bool no_time = false;
            far_err = calculate_prepare_far_fields(
                &scan_far_field, &workspace->scan_eikonal_cache, config->deadline_us, far_jobs[CALCULATE_FAR_SCAN_EIKONAL].near_us,
                &no_time, &prepared_fields
            );
            if (no_time) {
                outcome.stopped_by_deadline = true;
            }
            if (far_err != ESP_OK || no_time) {
                break;
            }
            /* the mass over the whole domain is integrated on one model, the coarse voids fields, with their own error */
            workspace->scan_far_times.model = &workspace->scan_eikonal_cache.coarse_model;
            workspace->scan_far_times.fields = &workspace->scan_eikonal_cache.coarse_fields;
            localization_bayes_config_t far_config = scan_bayes_config;
            far_config.travel_time_model.context = &workspace->scan_far_times;
            far_config.model_error_floor_us = localization_calculate_discretization_error_us(
                fmax(workspace->scan_eikonal_cache.coarse_model.cell_m, occupancy.voxel_size_m), config->propagation_speed_mps
            );
            calculate_bayes_local_t local = {
                &scan_far_field, &workspace->scan_eikonal_cache, &scan_bayes_config, &workspace->scan_bayes_local_config,
                &workspace->scan_local_times, occupancy.voxel_size_m,
            };
            far_err = localization_search_bayes_far_local(
                workspace->bayes_picks, participants, &extended_bounds, &search.box, &far_config, calculate_bayes_local, &local,
                &workspace->scan_bayes, &workspace->far_bayes_scratch, &deadline, &outcome
            );
            if (far_err == ESP_OK && (outcome.from_far_pass || outcome.ambiguous)) {
                localization_calculate_bayes_to_run_record(
                    &context, &workspace->scan_bayes, "bayesian_scan_voids", "", LOCALIZATION_FAILURE_CLASS_INTERNAL,
                    velocity_uncertain, traveltime_used_mask, traveltime_rejected_mask,
                    LOCALIZATION_CALCULATE_METHOD_VERSION, config->timing_uncertainty_us, record
                );
                localization_calculate_apply_redundancy(
                    record, localization_calculate_degrees_of_freedom(workspace->scan_bayes.picks_used, planar)
                );
                rebuilt = true;
            }
            break;
        }
        case CALCULATE_FAR_COUNT:
            break;
        }
        localization_run_far_status_t far_status = LOCALIZATION_RUN_FAR_NONE;
        if (far_err != ESP_OK) {
            ESP_LOGW(TAG, "LOC_SEARCH %s far pass failed: %s", record->method_name, esp_err_to_name(far_err));
            memset(&outcome, 0, sizeof(outcome));
            far_status = LOCALIZATION_RUN_FAR_FAILED;
        } else if (outcome.stopped_by_deadline) {
            far_status = deadline.measured || prepared_fields ? LOCALIZATION_RUN_FAR_INTERRUPTED : LOCALIZATION_RUN_FAR_NOT_STARTED;
        } else if (outcome.far_pass_run) {
            far_status = LOCALIZATION_RUN_FAR_COMPLETED;
        }
        if (outcome.stopped_by_deadline) {
            ESP_LOGW(TAG, "LOC_SEARCH %s far pass not completed: the time budget is used up", record->method_name);
        }
        if (rebuilt) {
            localization_calculate_apply_uncertainty_limit(record, budget.max_horizontal_uncertainty_m);
        }
        calculate_record_search_pass(record, &outcome, far_status);
    }
    if (workspace->scan_eikonal_cache.lattices_computed > 0U) {
        ESP_LOGI(TAG, "LOC_SEARCH scan voids lattices computed=%u", workspace->scan_eikonal_cache.lattices_computed);
    }
    localization_search_eikonal_cache_free(&workspace->scan_eikonal_cache);
    localization_search_eikonal_cache_free(&workspace->far_eikonal_cache);

    if (scan_variants_planned) {
        for (size_t i = 0U; i < LOCALIZATION_CALCULATE_SCAN_METHODS; ++i) {
            localization_calculate_set_scan_provenance(
                &records[scan_record_start + i], scan_constraint_applied[i],
                scan_constraint.usable ? &occupancy : NULL
            );
        }
        if (occupancy_err == ESP_OK) {
            scan_occupancy_free(&occupancy);
        }
    }
    if (suea_grid_err == ESP_OK) {
        localization_suea_grid_free(suea_grid);
    }
    if (eikonal_model_err == ESP_OK) {
        localization_eikonal_model_free(eikonal_model);
    }

    free_channel_buffers(channel_samples);

    const char *input_conflict = geometry_conflict ? "Channel Sounding layout residual exceeds 750 mm" :
        (too_few_picks && candidates != feasible ? "arrival delays exceed physical bounds for a common event" : NULL);
    const localization_failure_class_t conflict_class = geometry_conflict ?
        LOCALIZATION_FAILURE_CLASS_MOVE_SENSORS : LOCALIZATION_FAILURE_CLASS_RECORD_AGAIN;
    for (size_t i = 0U; i < record_count; ++i) {
        if (input_conflict && records[i].solved) {
            localization_calculate_set_rejection(&records[i], input_conflict, conflict_class);
            records[i].confidence_score = 0.0;
        }
        // A waveform maximum can exist even on a single baseline. It is not a point fix.
        if (records[i].solved && (too_few_picks || (planar && !spans_xy))) {
            localization_calculate_set_rejection(
                &records[i], too_few_picks ? "fewer than 3 consistent arrival picks for XY"
                                           : "accepted sensors are collinear in XY",
                too_few_picks ? LOCALIZATION_FAILURE_CLASS_RECORD_AGAIN : LOCALIZATION_FAILURE_CLASS_MOVE_SENSORS
            );
        }
        if (planar && records[i].solved && strcmp(records[i].method_name, "semblance") == 0 &&
            !planar_peak_matches_arrivals(&records[i].source_position, p_observations, p_observation_count,
                                          config, semblance_bounds.step_m, sample_rate_hz)) {
            localization_calculate_set_rejection(
                &records[i], "planar semblance peak contradicts arrival delays", LOCALIZATION_FAILURE_CLASS_RECORD_AGAIN
            );
        }
        calculate_record_search_statuses(
            &records[i], &search, p_observations, p_observation_count, config, planar
        );
        if (records[i].solved && search.present &&
            !localization_search_volume_contains(&search.volume, &records[i].source_position)) {
            localization_calculate_set_rejection(&records[i], "solution outside search volume",
                                                  LOCALIZATION_FAILURE_CLASS_MOVE_SENSORS);
        }
    }

    /* If the 3D estimates cannot resolve depth, re-fit the original arrival
     * times in XY. Do not project or average the failed 3D estimates. */
    localization_comparison_method_result_t *comparison_methods = workspace->comparison_methods;
    localization_comparison_result_t *comparison_result = &workspace->comparison_result;
    bool depth_unresolved = false;
    for (size_t i = 0; i < fused_record_count; ++i) {
        depth_unresolved |= records[i].search.depth_status == LOCALIZATION_DETERMINABILITY_NOT_DETERMINABLE;
        localization_calculate_run_record_to_comparison_method(&records[i], &comparison_methods[i]);
    }
    esp_err_t comparison_err = localization_comparison_fuse(comparison_methods, fused_record_count, comparison_result);
    if (comparison_err == ESP_OK && comparison_result->joint_found && !planar && search.present) {
        // Even the weighted mean must have observable depth.
        depth_unresolved = localization_search_depth_status(
            participant_positions, participant_position_count, &comparison_result->joint_position,
            config->propagation_speed_mps, config->timing_uncertainty_us, false
        ) == LOCALIZATION_DETERMINABILITY_NOT_DETERMINABLE;
    }
    const bool retry_xy = !planar && depth_unresolved && comparison_err == ESP_OK &&
        !comparison_result->joint_conflict && !input_conflict &&
        spans_xy && p_observation_count >= LOCALIZATION_DIMENSIONALITY_MIN_PLANAR_2D &&
        (config->deadline_us <= 0 || monotonic_us() < config->deadline_us);
    if (retry_xy) {
        context.dimensionality = LOCALIZATION_DIMENSIONALITY_PLANAR_2D;
        localization_extended_bounds_t xy = extended_bounds;
        double low = p_observations[0].sensor_position.z_m, high = low;
        for (size_t i = 1; i < p_observation_count; ++i) {
            low = fmin(low, p_observations[i].sensor_position.z_m);
            high = fmax(high, p_observations[i].sensor_position.z_m);
        }
        xy.min_corner.z_m = xy.max_corner.z_m = (low + high) * 0.5;
        localization_run_record_t *fit = &records[robust_index];
        const esp_err_t xy_err = localization_robust_solve(p_observations, p_observation_count, &xy, &robust_config, robust_result);
        calculate_robust_record(&context, xy_err, robust_result, workspace->p_channel, p_observation_count,
                                traveltime_used_mask, traveltime_rejected_mask, config, fit);
        calculate_record_search_statuses(fit, &search, p_observations, p_observation_count, config, true);
        if (fit->solved && (!localization_run_record_is_primary_candidate(fit) ||
            !localization_search_volume_contains(&search.volume, &fit->source_position) ||
            !planar_peak_matches_arrivals(&fit->source_position, p_observations, p_observation_count, config, 0.0, sample_rate_hz))) {
            fit->confidence_score = 0.0;
            localization_calculate_set_rejection(fit, "planar refit cannot resolve a consistent XY position",
                                                  LOCALIZATION_FAILURE_CLASS_MOVE_SENSORS);
        }
    }
    for (size_t i = 0U; i < record_count; ++i) {
        if (records[i].solved) {
            summary_out->methods_solved++;
        }
        if (analysis_window_truncated) {
            records[i].analysis_window_truncated = true;
            records[i].analysis_window_start_index = analysis_start_frame;
            records[i].analysis_window_frames = frame_count;
            if (analysis_window_memory_limited) {
                snprintf(
                    records[i].analysis_window_reason,
                    sizeof(records[i].analysis_window_reason), "memory"
                );
            }
        }
    }

    /* What every method concluded, one line each, before anything is persisted. */
    for (size_t i = 0U; i < record_count; ++i) {
        ESP_LOGI(TAG, "LOC_METHOD %-24s solved=%d terminal=%d class=%d confidence=%.2f%s%s", records[i].method_name,
                 records[i].solved ? 1 : 0, (int)records[i].terminal_status, (int)records[i].failure_class,
                 records[i].confidence_score, records[i].solved ? "" : " reason=",
                 records[i].solved ? "" : records[i].rejection_reason);
        if (records[i].search.expanded) {
            ESP_LOGI(TAG, "LOC_SEARCH %-24s far=%d status=%u from_far=%d ambiguous=%d boundary=%d depth=%u range=%u", records[i].method_name,
                     records[i].search.far_pass_run ? 1 : 0, (unsigned)records[i].search.far_status, records[i].search.from_far_pass ? 1 : 0, records[i].search.ambiguous ? 1 : 0,
                     records[i].search.at_boundary ? 1 : 0, (unsigned)records[i].search.depth_status, (unsigned)records[i].search.range_status);
        }
        if (records[i].solved) {
            ESP_LOGI(TAG, "LOC_SOLUTION %-22s pos_m=(%.3f,%.3f,%.3f) rms_us=%.0f iterations=%u converged=%d",
                     records[i].method_name, records[i].source_position.x_m, records[i].source_position.y_m,
                     records[i].source_position.z_m, records[i].rms_residual_us, (unsigned)records[i].iterations,
                     records[i].converged ? 1 : 0);
        }
    }

    /* --- Persist every individual method's own record, solved or not ----- */

    esp_err_t first_write_err = ESP_OK;
    for (size_t i = 0U; i < record_count; ++i) {
        if (!record_has_rejection_class(&records[i])) {
            first_write_err = ESP_ERR_INVALID_STATE;
            continue;
        }
        const esp_err_t write_err = localization_run_store_write(object_id, session_id, &records[i]);
        if (write_err == ESP_OK) {
            summary_out->methods_persisted++;
        } else if (first_write_err == ESP_OK) {
            first_write_err = write_err;
        }
    }

    /* --- Joint quality-weighted fusion (MAX-138 part 4) ------------------- */

    (void)localization_calculate_budget_begin(&budget, "joint_fusion", false);

    if (retry_xy) {
        // The planar estimate stands alone. No XYZ weights or outlier votes carry over.
        localization_calculate_run_record_to_comparison_method(&records[robust_index], comparison_methods);
        comparison_err = localization_comparison_fuse(comparison_methods, 1U, comparison_result);
    }

    localization_run_record_t *joint_record = &workspace->joint_record;
    localization_calculate_joint_to_run_record(
        &context, comparison_err == ESP_OK ? comparison_result : NULL,
        retry_xy ? records[robust_index].channel_mask_used : accepted_pick_mask,
        retry_xy ? records[robust_index].channel_mask_rejected : all_channel_mask & ~accepted_pick_mask,
        LOCALIZATION_CALCULATE_METHOD_VERSION, joint_record
    );
    const char *no_fix = input_conflict;
    if (!no_fix && !joint_record->solved && retry_xy)
        no_fix = "depth unresolved; independent XY refit did not yield a reliable position";
    if (!no_fix && !joint_record->solved && planar && records[robust_index].search.range_status ==
        LOCALIZATION_DETERMINABILITY_NOT_DETERMINABLE)
        no_fix = "planar range is not determined by the measured arrivals";
    if (no_fix)
        localization_calculate_set_rejection(joint_record, no_fix,
            input_conflict ? conflict_class : LOCALIZATION_FAILURE_CLASS_MOVE_SENSORS);
    if (analysis_window_truncated) {
        joint_record->analysis_window_truncated = true;
        joint_record->analysis_window_start_index = analysis_start_frame;
        joint_record->analysis_window_frames = frame_count;
        if (analysis_window_memory_limited) {
            snprintf(
                joint_record->analysis_window_reason,
                sizeof(joint_record->analysis_window_reason), "memory"
            );
        }
    }
    calculate_record_search_statuses(joint_record, &search, p_observations, p_observation_count, config, planar || retry_xy);
    if (joint_record->solved && (!localization_run_record_reliable(joint_record) ||
        (search.present && !localization_search_volume_contains(&search.volume, &joint_record->source_position)))) {
        no_fix = "joint position is not resolved inside the search volume";
        localization_calculate_set_rejection(joint_record, no_fix, LOCALIZATION_FAILURE_CLASS_MOVE_SENSORS);
    }
    if (joint_record->solved && budget.allowed && axis_error_m > 0.0) {
        localization_run_search_t *s = &joint_record->search;
        s->sensor_axis_mm = (uint16_t)(axis_error_m * 1000.0 + 0.5);
        s->within_2m3 = search.present && !planar && !retry_xy && !s->ambiguous && !s->at_boundary &&
            !joint_record->uncertainty_too_high && comparison_err == ESP_OK && !comparison_result->joint_conflict &&
            s->depth_status == LOCALIZATION_DETERMINABILITY_DETERMINED &&
            s->range_status == LOCALIZATION_DETERMINABILITY_DETERMINED &&
            config->velocity_range.bounds.set &&
            target_cube_contains(p_observations, p_observation_count, joint_record->source_position, search.box,
                axis_error_m, config->velocity_range.bounds.v_min_mps, config->velocity_range.bounds.v_max_mps,
                (3.0 * config->timing_uncertainty_us + 1.0) / 1e6 + 1.0 / sample_rate_hz, &workspace->target_stack);
    }
    if (joint_record->solved) {
        summary_out->methods_solved++;
    }

    localization_calculate_budget_end(&budget, joint_record);
    localization_calculate_recommendation(
        records, record_count, &workspace->pick_record, 1U, &summary_out->recommendation
    );
    if (no_fix) {
        localization_recommendation_t *rec = &summary_out->recommendation;
        rec->successful = false;
        rec->action = (!input_conflict || geometry_conflict) ? LOCALIZATION_RECOMMENDATION_MOVE_SENSORS :
                                         LOCALIZATION_RECOMMENDATION_RECORD_AGAIN;
        snprintf(rec->reason_summary, sizeof(rec->reason_summary), "%s", no_fix);
    } else if (comparison_err == ESP_OK && comparison_result->joint_conflict) {
        localization_calculate_mark_joint_conflict(&summary_out->recommendation);
    }

    if (!record_has_rejection_class(joint_record)) {
        first_write_err = ESP_ERR_INVALID_STATE;
        heap_caps_free(workspace);
        return first_write_err;
    }

    const esp_err_t joint_write_err = localization_run_store_write(object_id, session_id, joint_record);
    if (joint_write_err == ESP_OK) {
        summary_out->methods_persisted++;
    } else if (first_write_err == ESP_OK) {
        first_write_err = joint_write_err;
    }

    if (first_write_err == ESP_OK && pick_write_err != ESP_OK) {
        first_write_err = pick_write_err;
    }

    heap_caps_free(workspace);
    return first_write_err;
}

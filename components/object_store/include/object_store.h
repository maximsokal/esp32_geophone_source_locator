#pragma once
#include "object_store_layout.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "object_format.h"

#define OBJECT_STORE_ID_SIZE OBJECT_FORMAT_ID_SIZE
#define OBJECT_STORE_NAME_SIZE OBJECT_FORMAT_NAME_SIZE
#define OBJECT_STORE_MAX_OBJECTS OBJECT_FORMAT_MAX_OBJECTS
#define OBJECT_STORE_POD_COUNT 4
#define OBJECT_STORE_LOCATION_SOURCE_SIZE 24
#define OBJECT_STORE_DEFAULT_CABLE_LENGTH_M 5.0f
#define OBJECT_STORE_MAX_LEASES 4U
#define OBJECT_STORE_CALC_SETTINGS_JSON_SIZE 2048U

typedef object_summary_t object_store_summary_t;

typedef struct
{
    bool valid;
    double latitude;
    double longitude;
    float accuracy_m;
    bool altitude_valid;
    double altitude_m;
    float altitude_accuracy_m;
    uint64_t captured_at_ms;
    char source[OBJECT_STORE_LOCATION_SOURCE_SIZE];
} object_store_location_t;

/*
 * Per-pod relative geometry (MAX-118): X/Y from the Channel Sounding
 * distance mesh, Z from the BME280 altitude subtraction (MAX-114). MAIN is
 * always the implicit origin and is not itself a pod. `computed` is false
 * for a pod that has no path of valid CS pairs back to MAIN -- do not
 * treat x_mm/y_mm/z_mm as meaningful unless computed is true. `leveled`
 * mirrors that pod's nRF orientation_state == ACCEPTED at the moment the
 * geometry was computed, not a live value.
 */
typedef struct
{
    bool computed;
    bool leveled;
    int32_t x_mm;
    int32_t y_mm;
    int32_t z_mm;
    /* MAX-205: largest |solved - measured| CS distance over this pod's
     * valid pairs in the solve that produced x/y/z (0 when unknown, e.g. a
     * profile written before this field existed). */
    int32_t residual_mm;
    /* MAX-144: 1-sigma horizontal position uncertainty from the full-mesh
     * refinement, in mm (0 = not computed; INT32_MAX = not determined by
     * the mesh). */
    int32_t uncertainty_mm;
    uint64_t computed_at_ms;
} object_store_pod_geometry_t;

/*
 * `anchored` is always false until a later GPS/AprilTag step (not yet
 * implemented) provides an absolute reference -- distance-only Channel
 * Sounding cannot fix compass heading, so the layout has the right
 * relative shape but an arbitrary rotation/mirror until then.
 */
typedef struct
{
    bool anchored;
    object_store_pod_geometry_t pods[OBJECT_STORE_POD_COUNT];
} object_store_geometry_t;

struct cJSON;

/*
 * Reads root["geometry"] into *geometry (which the caller zero-initialises).
 * A pod becomes `computed` only when its x/y/z are finite integers inside
 * int32; optional fields that are out of range fall back to 0. Shared by the
 * persisted object profile and the frozen recording-session metadata so both
 * apply one numeric contract.
 */
void object_store_geometry_from_json(
    const struct cJSON *root,
    object_store_geometry_t *geometry
);

/*
 * MAX-148: the raw Channel Sounding pair evidence that produced `geometry`
 * above, for a WebUI placement-confidence view -- distinct from the solved
 * X/Y/Z, which is all `object_store_pod_geometry_t` keeps. node_a/node_b are
 * the physical node indices (0 = MAIN, 1..4 = REMOTE pods 1..4) this pair
 * measured between. `valid` mirrors the CS scheduler's own VALID state (not
 * PENDING/MISSING/RETRY_EXHAUSTED); a pair the scheduler never resolved is
 * simply absent from the array rather than present with fabricated values.
 * confidence is 0..1000 (the CS provider's own scale, passed through
 * unmodified -- never rescaled/reinterpreted here).
 */
#define OBJECT_STORE_MAX_CS_PAIRS 10U
#define OBJECT_STORE_CS_PAIR_STATE_SIZE 24U
#define OBJECT_STORE_CS_PAIR_FAILURE_SIZE 16U

typedef struct
{
    uint8_t node_a;
    uint8_t node_b;
    bool valid;
    int32_t distance_mm;
    uint16_t confidence;
    uint16_t attempts;
    uint8_t valid_samples;
    /* MAX-206: robust sample spread (1.4826 x MAD) in mm and samples
     * discarded as outliers; 0 when unknown (older records). */
    int32_t spread_mm;
    uint8_t rejected_samples;
    /* MAX-166 session provenance. Empty in object.json written before the
     * session JSON writer added these fields. */
    char state[OBJECT_STORE_CS_PAIR_STATE_SIZE];
    char last_failure[OBJECT_STORE_CS_PAIR_FAILURE_SIZE];
    uint16_t provider_quality_flags;
    uint16_t scheduler_quality_flags;
    int32_t automatic_distance_mm;
} object_store_cs_pair_t;

typedef struct
{
    size_t pair_count;
    object_store_cs_pair_t pairs[OBJECT_STORE_MAX_CS_PAIRS];
} object_store_cs_pairs_t;

typedef struct
{
    object_store_summary_t summary;
    object_store_location_t location;
    float cable_lengths_m[OBJECT_STORE_POD_COUNT];
    object_store_geometry_t geometry;
    object_store_cs_pairs_t cs_pairs;
    object_store_cs_pairs_t ranging_pairs;
} object_store_profile_t;

typedef struct
{
    uint32_t sessions;
    uint32_t artifacts;
    uint32_t localization_runs;
    uint64_t bytes;
} object_store_delete_scope_t;

/*
 * Opaque process-lifetime anti-delete ownership token. A zero token means the
 * caller holds no lease. Multiple independent owners may lease the same object
 * concurrently; leases never serialize ordinary I/O or non-destructive object
 * mutations.
 */
typedef struct
{
    uint64_t token_id;
} object_store_lease_t;

/*
 * Global application-data destructive reservation. While owned, no new object
 * lifetime lease can be acquired. Acquisition succeeds only when no lease is
 * active, closing the ERASE-vs-recorder/scan race in both directions without
 * holding storage/TFT arbitration for the erase lifetime.
 */
typedef struct
{
    uint64_t token_id;
} object_store_destructive_reservation_t;

esp_err_t object_store_init(void);
/* Reload the mounted filesystem's active marker and profile cache. Existing
 * process-lifetime leases retain their original object IDs and tokens. */
esp_err_t object_store_reload(void);
esp_err_t object_store_create(object_store_summary_t *created_object);
esp_err_t object_store_create_named(const char *initial_name, object_store_summary_t *created_object);
esp_err_t object_store_list(object_store_summary_t *objects, size_t max_objects, size_t *object_count);
esp_err_t object_store_list_profiles(object_store_profile_t *objects, size_t max_objects, size_t *object_count);
esp_err_t object_store_list_profiles_with_defaults(
    object_store_profile_t *objects,
    size_t max_objects,
    size_t *object_count,
    float default_cable_lengths_m[OBJECT_STORE_POD_COUNT]
);

/*
 * Cooperative status/UI snapshot. Unlike the authoritative cold index build,
 * this releases the shared TFT/SD storage guard between object metadata files
 * so low-priority Web cache work cannot freeze the local LVGL UI for seconds.
 */
esp_err_t object_store_list_profiles_responsive(
    object_store_profile_t *objects,
    size_t max_objects,
    size_t *object_count,
    float default_cable_lengths_m[OBJECT_STORE_POD_COUNT]
);

esp_err_t object_store_get_active(object_store_summary_t *object);
esp_err_t object_store_get_profile(const char *object_id, object_store_profile_t *profile);
esp_err_t object_store_get_profile_cached(const char *object_id, object_store_profile_t *profile);
esp_err_t object_store_set_active(const char *object_id);
esp_err_t object_store_delete(const char *object_id);
esp_err_t object_store_get_delete_scope(const char *object_id, object_store_delete_scope_t *scope);
esp_err_t object_store_rename(const char *object_id, const char *name);
esp_err_t object_store_set_location(const char *object_id, const object_store_location_t *location);
esp_err_t object_store_set_cable_length(const char *object_id, size_t pod_index, float length_m);
esp_err_t object_store_get_cable_defaults(float lengths_m[OBJECT_STORE_POD_COUNT]);
esp_err_t object_store_set_cable_default(size_t pod_index, float length_m);

/*
 * Replace this object's stored geometry wholesale (written once when the
 * recording-gate solve completes, not incrementally). Passing NULL clears
 * it back to all-pods-not-computed.
 */
esp_err_t object_store_set_geometry(const char *object_id, const object_store_geometry_t *geometry);

/*
 * Replace this object's stored CS pair evidence wholesale (written once
 * alongside object_store_set_geometry(), from the same completed CS cycle
 * that produced the geometry solve). Passing NULL clears it back to empty.
 */
esp_err_t object_store_set_cs_pairs(const char *object_id, const object_store_cs_pairs_t *cs_pairs);
esp_err_t object_store_set_ranging_pairs(const char *object_id, const object_store_cs_pairs_t *cs_pairs);

/* Per-object calculation input profile and shared scan artifact presence. */
esp_err_t object_store_set_calc_settings_json(const char *object_id, const char *json);
esp_err_t object_store_get_calc_settings_json(const char *object_id, char **json_out);
esp_err_t object_store_get_calc_settings_json_cached(const char *object_id, char **json_out);
esp_err_t object_store_scan_present(
    const char *object_id,
    const char *session_id,
    bool *present_out
);

/*
 * Shared anti-delete lease. Acquisition validates committed object existence
 * atomically with respect to object DELETE. Release is RAM-only and does not
 * touch FATFS/storage arbitration. The same object may have several leases.
 */
esp_err_t object_store_lease_acquire(
    const char *object_id,
    object_store_lease_t *lease
);
esp_err_t object_store_lease_release(
    object_store_lease_t *lease
);
esp_err_t object_store_object_is_leased(
    const char *object_id,
    bool *leased
);
esp_err_t object_store_any_leases_active(
    bool *active
);

esp_err_t object_store_destructive_reservation_acquire(
    object_store_destructive_reservation_t *reservation
);
esp_err_t object_store_destructive_reservation_release(
    object_store_destructive_reservation_t *reservation
);

/* RAM-only invalidation after out-of-band recovery changes. This does not
 * touch persisted/runtime ACTIVE authority and performs no filesystem work. */
esp_err_t object_store_invalidate_profile_cache(void);

esp_err_t object_store_reset(void);

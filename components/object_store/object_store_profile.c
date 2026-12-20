#include "object_store.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "cJSON.h"
#include "cjson_alloc_guard.h"
#ifdef ESP_PLATFORM
#include "esp_attr.h"
#endif
#include "esp_log.h"
#include "esp_timer.h"
#include "object_format.h"
#include "object_store_internal.h"
#include "storage_manager.h"

/* object.json retains both 10-pair surveys, four pod positions, cable
 * settings and location together. Use the same bound on read and write. */
#define OBJECT_STORE_JSON_BUFFER_SIZE 8192U
#define OBJECT_STORE_SETTINGS_BUFFER_SIZE 1024U
#define OBJECT_STORE_SETTINGS_PATH STORAGE_MANAGER_ROOT_PATH "/settings.json"
#define OBJECT_STORE_MIN_CABLE_LENGTH_M 0.1f
#define OBJECT_STORE_MAX_CABLE_LENGTH_M 100.0f
#define OBJECT_STORE_INDEX_RECONCILE_INTERVAL_US 60000000LL

static const char *TAG = "OBJECT_STORE_INDEX";

/*
 * The SD card is authoritative, but serving /api/status must not re-open every
 * object.json. This mutex-protected task cache is 55.25 KiB on N16R8.
 * It is never an ISR or DMA buffer. Keep internal RAM for networking.
 */
#ifdef ESP_PLATFORM
EXT_RAM_BSS_ATTR
#endif
static object_store_profile_t s_profile_index[OBJECT_STORE_MAX_OBJECTS];
static uint64_t s_profile_index_generation[OBJECT_STORE_MAX_OBJECTS];
static size_t s_profile_index_count = 0;
static bool s_profile_index_valid = false;
static int64_t s_profile_index_reconcile_us = 0;

/* settings.json is tiny and changes only through object_store_set_cable_default. */
static float s_settings_cache[OBJECT_STORE_POD_COUNT];
static bool s_settings_cache_valid = false;

static int object_store_profile_index_find_locked(const char *object_id);

static bool object_store_profile_cache_entry_current_locked(size_t index)
{
    return index < s_profile_index_count &&
        object_store_cache_generation_matches(
            s_profile_index[index].summary.id,
            s_profile_index_generation[index]
        );
}

static bool object_store_profile_index_all_current_locked(void)
{
    for (size_t i = 0U; i < s_profile_index_count; ++i) {
        if (!object_store_profile_cache_entry_current_locked(i)) return false;
    }
    return true;
}

static bool object_store_profile_cache_copy_locked(
    const char *object_id,
    object_store_profile_t *profile
)
{
    const int found = object_store_profile_index_find_locked(object_id);
    if (found < 0 ||
        !object_store_profile_cache_entry_current_locked((size_t)found)) {
        return false;
    }

    *profile = s_profile_index[(size_t)found];
    profile->summary.active = strcmp(object_store_internal_active_id(), object_id) == 0;
    return true;
}

static void object_store_profile_index_record_generation_locked(size_t index)
{
    if (index >= s_profile_index_count) return;
    uint64_t generation = 0U;
    if (object_store_cache_generation_get(
            s_profile_index[index].summary.id,
            &generation)) {
        s_profile_index_generation[index] = generation;
    } else {
        s_profile_index_generation[index] = 0U;
    }
}

static void object_store_profile_index_invalidate_membership_locked(void)
{
    s_profile_index_count = 0;
    s_profile_index_valid = false;
    s_profile_index_reconcile_us = 0;
    memset(s_profile_index, 0, sizeof(s_profile_index));
    memset(s_profile_index_generation, 0, sizeof(s_profile_index_generation));
}

static void object_store_default_cables(float lengths[OBJECT_STORE_POD_COUNT])
{
    for (size_t i = 0; i < OBJECT_STORE_POD_COUNT; ++i) {
        lengths[i] = OBJECT_STORE_DEFAULT_CABLE_LENGTH_M;
    }
}

static bool object_store_cable_valid(float length_m)
{
    return isfinite(length_m) &&
        length_m >= OBJECT_STORE_MIN_CABLE_LENGTH_M &&
        length_m <= OBJECT_STORE_MAX_CABLE_LENGTH_M;
}

esp_err_t object_store_internal_validate_name(const char *name)
{
    if (name == NULL) return ESP_ERR_INVALID_ARG;

    const size_t length = strlen(name);
    if (length == 0 || length >= OBJECT_STORE_NAME_SIZE) {
        return ESP_ERR_INVALID_SIZE;
    }

    for (size_t i = 0; i < length; ++i) {
        if ((unsigned char)name[i] < 0x20) {
            return ESP_ERR_INVALID_ARG;
        }
    }

    return ESP_OK;
}

static int object_store_profile_index_find_locked(const char *object_id)
{
    for (size_t i = 0; i < s_profile_index_count; ++i) {
        if (strcmp(s_profile_index[i].summary.id, object_id) == 0) {
            return (int)i;
        }
    }
    return -1;
}

static void object_store_profile_index_sort_locked(void)
{
    for (size_t i = 0; i < s_profile_index_count; ++i) {
        for (size_t j = i + 1; j < s_profile_index_count; ++j) {
            if (strcmp(s_profile_index[i].summary.id, s_profile_index[j].summary.id) <= 0) {
                continue;
            }
            object_store_profile_t temp = s_profile_index[i];
            s_profile_index[i] = s_profile_index[j];
            s_profile_index[j] = temp;
            uint64_t generation = s_profile_index_generation[i];
            s_profile_index_generation[i] = s_profile_index_generation[j];
            s_profile_index_generation[j] = generation;
        }
    }
}

static void object_store_profile_index_apply_active_locked(void)
{
    const char *active_id = object_store_internal_active_id();
    for (size_t i = 0; i < s_profile_index_count; ++i) {
        s_profile_index[i].summary.active =
            active_id[0] != '\0' && strcmp(s_profile_index[i].summary.id, active_id) == 0;
    }
}

void object_store_profile_cache_reset(void)
{
    object_store_profile_index_invalidate_membership_locked();
    s_settings_cache_valid = false;
    memset(s_settings_cache, 0, sizeof(s_settings_cache));
    object_store_cache_reset();
}

/* cJSON_Parse() returns NULL for malformed text and for an allocation failure
 * alike. Callers decide whether a record is "corrupt" (and may be skipped or
 * replaced) from this result, so out-of-memory must not look like corruption. */
static cJSON *object_store_parse_json(const char *text, esp_err_t *error_out)
{
    cjson_alloc_guard_install();
    const uint32_t alloc_failures_before = cjson_alloc_guard_failures();
    cJSON *root = cJSON_Parse(text);
    if (root == NULL) {
        *error_out = cjson_alloc_guard_failures() != alloc_failures_before
            ? ESP_ERR_NO_MEM
            : ESP_ERR_INVALID_RESPONSE;
    }
    return root;
}

static esp_err_t object_store_load_metadata_locked(const char *object_id, cJSON **root_out)
{
    if (!object_format_id_is_valid(object_id) || root_out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    *root_out = NULL;
    char path[OBJECT_STORE_FS_PATH_SIZE];
    esp_err_t err = object_store_fs_metadata_path(object_id, path, sizeof(path));
    if (err != ESP_OK) {
        return err;
    }

    char *buffer = malloc(OBJECT_STORE_JSON_BUFFER_SIZE);
    if (buffer == NULL) {
        return ESP_ERR_NO_MEM;
    }

    err = storage_manager_read_text(path, buffer, OBJECT_STORE_JSON_BUFFER_SIZE);
    if (err != ESP_OK) {
        free(buffer);
        return err;
    }

    esp_err_t parse_err = ESP_ERR_INVALID_RESPONSE;
    cJSON *root = object_store_parse_json(buffer, &parse_err);
    free(buffer);
    if (root == NULL) {
        return parse_err;
    }
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        return ESP_ERR_INVALID_RESPONSE;
    }

    const cJSON *schema_version = cJSON_GetObjectItemCaseSensitive(
        root,
        "schema_version"
    );
    const cJSON *embedded_id = cJSON_GetObjectItemCaseSensitive(
        root,
        "id"
    );

    if (
        !cJSON_IsNumber(schema_version) ||
        !cJSON_IsString(embedded_id) ||
        embedded_id->valuestring == NULL ||
        !object_format_metadata_identity_is_valid(
            schema_version->valueint,
            embedded_id->valuestring,
            object_id
        )
    ) {
        cJSON_Delete(root);
        return ESP_ERR_INVALID_RESPONSE;
    }

    *root_out = root;
    return ESP_OK;
}

static bool object_store_profile_error_is_omittable(esp_err_t err)
{
    return err == ESP_ERR_NOT_FOUND || err == ESP_ERR_INVALID_RESPONSE;
}

static esp_err_t object_store_write_metadata_locked(const char *object_id, cJSON *root)
{
    char *json = cJSON_PrintUnformatted(root);
    if (json == NULL) {
        return ESP_ERR_NO_MEM;
    }

    char path[OBJECT_STORE_FS_PATH_SIZE];
    esp_err_t err = object_store_fs_metadata_path(object_id, path, sizeof(path));
    if (err == ESP_OK && strlen(json) >= OBJECT_STORE_JSON_BUFFER_SIZE) err = ESP_ERR_INVALID_SIZE;
    if (err == ESP_OK) {
        err = storage_manager_atomic_write_text(path, json);
    }
    cJSON_free(json);
    return err;
}

esp_err_t object_store_settings_load_locked(float lengths_m[OBJECT_STORE_POD_COUNT])
{
    if (lengths_m == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    if (s_settings_cache_valid) {
        memcpy(lengths_m, s_settings_cache, sizeof(s_settings_cache));
        return ESP_OK;
    }

    float loaded[OBJECT_STORE_POD_COUNT];
    object_store_default_cables(loaded);

    /*
     * A missing settings.json means defaults, not an error. Cache that fact so
     * we do not spend ~100 ms on the same negative FAT stat for every profile
     * read and mutation.
     */
    bool settings_present = false;
    esp_err_t err = storage_manager_path_status(
        OBJECT_STORE_SETTINGS_PATH,
        &settings_present
    );
    if (err != ESP_OK) {
        /* "Cannot tell" is not "absent": caching defaults here would let the
         * next cable edit overwrite the real settings.json with them. */
        return err;
    }
    if (!settings_present) {
        memcpy(s_settings_cache, loaded, sizeof(s_settings_cache));
        s_settings_cache_valid = true;
        memcpy(lengths_m, loaded, sizeof(loaded));
        return ESP_OK;
    }

    char *buffer = malloc(OBJECT_STORE_SETTINGS_BUFFER_SIZE);
    if (buffer == NULL) {
        return ESP_ERR_NO_MEM;
    }

    err = storage_manager_read_text(
        OBJECT_STORE_SETTINGS_PATH,
        buffer,
        OBJECT_STORE_SETTINGS_BUFFER_SIZE
    );
    if (err != ESP_OK) {
        free(buffer);
        return err;
    }

    esp_err_t parse_err = ESP_ERR_INVALID_RESPONSE;
    cJSON *root = object_store_parse_json(buffer, &parse_err);
    free(buffer);
    if (root == NULL) {
        return parse_err;
    }

    cJSON *array = cJSON_GetObjectItemCaseSensitive(root, "cable_lengths_m");
    if (cJSON_IsArray(array)) {
        for (size_t i = 0; i < OBJECT_STORE_POD_COUNT; ++i) {
            cJSON *item = cJSON_GetArrayItem(array, (int)i);
            if (cJSON_IsNumber(item) && object_store_cable_valid((float)item->valuedouble)) {
                loaded[i] = (float)item->valuedouble;
            }
        }
    }

    cJSON_Delete(root);
    memcpy(s_settings_cache, loaded, sizeof(s_settings_cache));
    s_settings_cache_valid = true;
    memcpy(lengths_m, loaded, sizeof(loaded));
    return ESP_OK;
}

static esp_err_t object_store_settings_load_uncached(float lengths_m[OBJECT_STORE_POD_COUNT])
{
    if (lengths_m == NULL) return ESP_ERR_INVALID_ARG;

    object_store_default_cables(lengths_m);
    bool settings_present = false;
    esp_err_t err = storage_manager_path_status(
        OBJECT_STORE_SETTINGS_PATH,
        &settings_present
    );
    if (err != ESP_OK) return err;
    if (!settings_present) {
        return ESP_OK;
    }

    char *buffer = malloc(OBJECT_STORE_SETTINGS_BUFFER_SIZE);
    if (buffer == NULL) return ESP_ERR_NO_MEM;

    err = storage_manager_read_text(
        OBJECT_STORE_SETTINGS_PATH,
        buffer,
        OBJECT_STORE_SETTINGS_BUFFER_SIZE
    );
    if (err != ESP_OK) {
        free(buffer);
        return err;
    }

    esp_err_t parse_err = ESP_ERR_INVALID_RESPONSE;
    cJSON *root = object_store_parse_json(buffer, &parse_err);
    free(buffer);
    if (root == NULL) return parse_err;

    cJSON *array = cJSON_GetObjectItemCaseSensitive(root, "cable_lengths_m");
    if (cJSON_IsArray(array)) {
        for (size_t i = 0U; i < OBJECT_STORE_POD_COUNT; ++i) {
            cJSON *item = cJSON_GetArrayItem(array, (int)i);
            if (cJSON_IsNumber(item) && object_store_cable_valid((float)item->valuedouble)) {
                lengths_m[i] = (float)item->valuedouble;
            }
        }
    }
    cJSON_Delete(root);
    return ESP_OK;
}

/* A profile cold read may block on the SD. Snapshot cached defaults under the
 * object-store mutex, then load them without that cache lock if necessary. */
static esp_err_t object_store_settings_snapshot_for_profile_read(
    float lengths_m[OBJECT_STORE_POD_COUNT]
)
{
    esp_err_t err = object_store_internal_begin_state_operation();
    if (err != ESP_OK) return err;
    if (s_settings_cache_valid) {
        memcpy(lengths_m, s_settings_cache, sizeof(s_settings_cache));
        object_store_internal_end_state_operation();
        return ESP_OK;
    }
    object_store_internal_end_state_operation();

    err = object_store_settings_load_uncached(lengths_m);
    if (err != ESP_OK) return err;

    if (object_store_internal_begin_state_operation() == ESP_OK) {
        if (!s_settings_cache_valid) {
            memcpy(s_settings_cache, lengths_m, sizeof(s_settings_cache));
            s_settings_cache_valid = true;
        } else {
            memcpy(lengths_m, s_settings_cache, sizeof(s_settings_cache));
        }
        object_store_internal_end_state_operation();
    }
    return ESP_OK;
}

static esp_err_t object_store_settings_write_locked(const float lengths_m[OBJECT_STORE_POD_COUNT])
{
    cJSON *root = cJSON_CreateObject();
    cJSON *array = root == NULL ? NULL : cJSON_AddArrayToObject(root, "cable_lengths_m");
    if (root == NULL || array == NULL) {
        cJSON_Delete(root);
        return ESP_ERR_NO_MEM;
    }

    for (size_t i = 0; i < OBJECT_STORE_POD_COUNT; ++i) {
        cJSON *item = cJSON_CreateNumber(lengths_m[i]);
        if (item == NULL) {
            cJSON_Delete(root);
            return ESP_ERR_NO_MEM;
        }
        cJSON_AddItemToArray(array, item);
    }

    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (json == NULL) {
        return ESP_ERR_NO_MEM;
    }

    esp_err_t err = storage_manager_atomic_write_text(OBJECT_STORE_SETTINGS_PATH, json);
    cJSON_free(json);
    if (err == ESP_OK) {
        memcpy(s_settings_cache, lengths_m, sizeof(s_settings_cache));
        s_settings_cache_valid = true;
    }
    return err;
}

static void object_store_copy_name(cJSON *root, const char *object_id, char *name, size_t name_size)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(root, "name");
    const char *source = cJSON_IsString(item) && item->valuestring != NULL && item->valuestring[0] != '\0'
        ? item->valuestring
        : object_id;
    snprintf(name, name_size, "%s", source);
}

esp_err_t object_store_json_read_name_locked(const char *object_id, char *name, size_t name_size)
{
    if (name == NULL || name_size == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    cJSON *root = NULL;
    esp_err_t err = object_store_load_metadata_locked(object_id, &root);
    if (err != ESP_OK) {
        return err;
    }

    object_store_copy_name(root, object_id, name, name_size);
    cJSON_Delete(root);
    return ESP_OK;
}

static void object_store_read_location(cJSON *root, object_store_location_t *location)
{
    memset(location, 0, sizeof(*location));
    snprintf(location->source, sizeof(location->source), "NONE");

    cJSON *object = cJSON_GetObjectItemCaseSensitive(root, "location");
    if (!cJSON_IsObject(object)) {
        return;
    }

    cJSON *valid = cJSON_GetObjectItemCaseSensitive(object, "valid");
    cJSON *latitude = cJSON_GetObjectItemCaseSensitive(object, "latitude");
    cJSON *longitude = cJSON_GetObjectItemCaseSensitive(object, "longitude");
    cJSON *accuracy = cJSON_GetObjectItemCaseSensitive(object, "accuracy_m");

    location->valid = cJSON_IsTrue(valid) && cJSON_IsNumber(latitude) && cJSON_IsNumber(longitude);
    if (cJSON_IsNumber(latitude)) location->latitude = latitude->valuedouble;
    if (cJSON_IsNumber(longitude)) location->longitude = longitude->valuedouble;
    if (cJSON_IsNumber(accuracy)) location->accuracy_m = (float)accuracy->valuedouble;

    cJSON *altitude_valid = cJSON_GetObjectItemCaseSensitive(object, "altitude_valid");
    cJSON *altitude = cJSON_GetObjectItemCaseSensitive(object, "altitude_m");
    cJSON *altitude_accuracy = cJSON_GetObjectItemCaseSensitive(object, "altitude_accuracy_m");
    location->altitude_valid = cJSON_IsTrue(altitude_valid) && cJSON_IsNumber(altitude);
    if (cJSON_IsNumber(altitude)) location->altitude_m = altitude->valuedouble;
    if (cJSON_IsNumber(altitude_accuracy)) location->altitude_accuracy_m = (float)altitude_accuracy->valuedouble;

    cJSON *captured = cJSON_GetObjectItemCaseSensitive(object, "captured_at_ms");
    if (cJSON_IsNumber(captured) && captured->valuedouble >= 0) {
        location->captured_at_ms = (uint64_t)captured->valuedouble;
    }

    cJSON *source = cJSON_GetObjectItemCaseSensitive(object, "source");
    if (cJSON_IsString(source) && source->valuestring != NULL) {
        snprintf(location->source, sizeof(location->source), "%s", source->valuestring);
    }
}

static void object_store_read_cables(
    cJSON *root,
    const float defaults[OBJECT_STORE_POD_COUNT],
    float lengths[OBJECT_STORE_POD_COUNT]
)
{
    memcpy(lengths, defaults, sizeof(float) * OBJECT_STORE_POD_COUNT);

    cJSON *pods = cJSON_GetObjectItemCaseSensitive(root, "pods");
    if (!cJSON_IsArray(pods)) {
        return;
    }

    for (size_t i = 0; i < OBJECT_STORE_POD_COUNT; ++i) {
        cJSON *pod = cJSON_GetArrayItem(pods, (int)i);
        cJSON *length = cJSON_IsObject(pod)
            ? cJSON_GetObjectItemCaseSensitive(pod, "cable_length_m")
            : NULL;
        if (cJSON_IsNumber(length) && object_store_cable_valid((float)length->valuedouble)) {
            lengths[i] = (float)length->valuedouble;
        }
    }
}

static void object_store_read_cs_pairs(
    cJSON *root,
    const char *key,
    object_store_cs_pairs_t *cs_pairs
)
{
    /* cs_pairs defaults to zero/empty via the caller's memset; absent or
     * malformed JSON leaves it exactly there -- objects written before
     * MAX-148 have no "cs_pairs" key at all. */
    cJSON *node = cJSON_GetObjectItemCaseSensitive(root, key);
    if (!cJSON_IsObject(node)) {
        return;
    }

    cJSON *pairs = cJSON_GetObjectItemCaseSensitive(node, "pairs");
    if (!cJSON_IsArray(pairs)) {
        return;
    }

    size_t count = 0U;
    const int array_size = cJSON_GetArraySize(pairs);
    for (int i = 0; i < array_size && count < OBJECT_STORE_MAX_CS_PAIRS; ++i) {
        cJSON *pair = cJSON_GetArrayItem(pairs, i);
        if (!cJSON_IsObject(pair)) {
            continue;
        }
        cJSON *node_a = cJSON_GetObjectItemCaseSensitive(pair, "node_a");
        cJSON *node_b = cJSON_GetObjectItemCaseSensitive(pair, "node_b");
        cJSON *valid = cJSON_GetObjectItemCaseSensitive(pair, "valid");
        cJSON *distance_mm = cJSON_GetObjectItemCaseSensitive(pair, "distance_mm");
        cJSON *confidence = cJSON_GetObjectItemCaseSensitive(pair, "confidence");
        cJSON *attempts = cJSON_GetObjectItemCaseSensitive(pair, "attempts");
        cJSON *valid_samples = cJSON_GetObjectItemCaseSensitive(pair, "valid_samples");
        if (
            !cJSON_IsNumber(node_a) || !cJSON_IsNumber(node_b) ||
            !cJSON_IsNumber(distance_mm) || !cJSON_IsNumber(confidence) ||
            !cJSON_IsNumber(attempts) || !cJSON_IsNumber(valid_samples)
        ) {
            continue;
        }
        object_store_cs_pair_t *out = &cs_pairs->pairs[count];
        out->node_a = (uint8_t)node_a->valuedouble;
        out->node_b = (uint8_t)node_b->valuedouble;
        out->valid = cJSON_IsTrue(valid);
        out->distance_mm = (int32_t)distance_mm->valuedouble;
        out->confidence = (uint16_t)confidence->valuedouble;
        out->attempts = (uint16_t)attempts->valuedouble;
        out->valid_samples = (uint8_t)valid_samples->valuedouble;
        cJSON *state = cJSON_GetObjectItemCaseSensitive(pair, "state");
        if (cJSON_IsString(state) && state->valuestring != NULL)
            (void)snprintf(out->state, sizeof(out->state), "%s", state->valuestring);
        cJSON *manual_flags = cJSON_GetObjectItemCaseSensitive(pair, "scheduler_quality_flags");
        if (cJSON_IsNumber(manual_flags) && manual_flags->valuedouble >= 0.0 && manual_flags->valuedouble <= UINT16_MAX)
            out->scheduler_quality_flags = (uint16_t)manual_flags->valuedouble;
        cJSON *automatic = cJSON_GetObjectItemCaseSensitive(pair, "automatic_distance_mm");
        if (cJSON_IsNumber(automatic) && automatic->valuedouble >= INT32_MIN && automatic->valuedouble <= INT32_MAX)
            out->automatic_distance_mm = (int32_t)automatic->valuedouble;
        /* Optional (MAX-206): absent in records written before the fields. */
        cJSON *spread_mm = cJSON_GetObjectItemCaseSensitive(pair, "spread_mm");
        cJSON *rejected_samples = cJSON_GetObjectItemCaseSensitive(pair, "rejected_samples");
        out->spread_mm =
            cJSON_IsNumber(spread_mm) && spread_mm->valuedouble >= 0.0 &&
            spread_mm->valuedouble <= (double)INT32_MAX
            ? (int32_t)spread_mm->valuedouble
            : 0;
        out->rejected_samples =
            cJSON_IsNumber(rejected_samples) && rejected_samples->valuedouble >= 0.0 &&
            rejected_samples->valuedouble <= 255.0
            ? (uint8_t)rejected_samples->valuedouble
            : 0U;
        ++count;
    }
    cs_pairs->pair_count = count;
}


static void object_store_profile_from_root_locked(
    const char *object_id,
    bool active,
    const float defaults[OBJECT_STORE_POD_COUNT],
    cJSON *root,
    object_store_profile_t *profile
)
{
    memset(profile, 0, sizeof(*profile));
    snprintf(profile->summary.id, sizeof(profile->summary.id), "%s", object_id);
    object_store_copy_name(root, object_id, profile->summary.name, sizeof(profile->summary.name));
    profile->summary.active = active;
    object_store_read_location(root, &profile->location);
    object_store_read_cables(root, defaults, profile->cable_lengths_m);
    object_store_geometry_from_json(root, &profile->geometry);
    object_store_read_cs_pairs(root, "cs_pairs", &profile->cs_pairs);
    object_store_read_cs_pairs(root, "ranging_pairs", &profile->ranging_pairs);
}

static esp_err_t object_store_json_read_profile_with_defaults_locked(
    const char *object_id,
    bool active,
    const float defaults[OBJECT_STORE_POD_COUNT],
    object_store_profile_t *profile
)
{
    if (profile == NULL || defaults == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    cJSON *root = NULL;
    esp_err_t err = object_store_load_metadata_locked(object_id, &root);
    if (err != ESP_OK) {
        return err;
    }

    object_store_profile_from_root_locked(object_id, active, defaults, root, profile);
    cJSON_Delete(root);
    return ESP_OK;
}

esp_err_t object_store_json_read_profile_locked(
    const char *object_id,
    bool active,
    object_store_profile_t *profile
)
{
    float defaults[OBJECT_STORE_POD_COUNT];
    if (object_store_settings_load_locked(defaults) != ESP_OK) {
        object_store_default_cables(defaults);
    }

    return object_store_json_read_profile_with_defaults_locked(object_id, active, defaults, profile);
}

static esp_err_t object_store_profile_index_build_locked(void)
{
    const int64_t started_us = esp_timer_get_time();
    /*
     * This census is non-realtime storage work.  Keeping 32 summaries on the
     * caller's stack made index rebuild/reconcile consume roughly 2.7 KiB
     * before their FATFS/cJSON callees.  Heap ownership is local to this
     * operation and is released on every return path.
     */
    object_store_summary_t *summaries = calloc(
        OBJECT_STORE_MAX_OBJECTS,
        sizeof(*summaries)
    );
    if (summaries == NULL) {
        return ESP_ERR_NO_MEM;
    }

    size_t count = 0;

    esp_err_t err = object_store_fs_list(
        summaries,
        OBJECT_STORE_MAX_OBJECTS,
        &count,
        object_store_internal_active_id()
    );
    if (err != ESP_OK) {
        free(summaries);
        return err;
    }

    float defaults[OBJECT_STORE_POD_COUNT];
    if (object_store_settings_load_locked(defaults) != ESP_OK) {
        object_store_default_cables(defaults);
    }

    s_profile_index_count = 0;
    for (size_t i = 0; i < count; ++i) {
        object_store_profile_t profile;
        err = object_store_json_read_profile_with_defaults_locked(
            summaries[i].id,
            summaries[i].active,
            defaults,
            &profile
        );
        if (object_store_profile_error_is_omittable(err)) {
            ESP_LOGW(
                TAG,
                "Skipping invalid/disappeared object during index build: %s err=%s",
                summaries[i].id,
                esp_err_to_name(err)
            );
            continue;
        }
        if (err != ESP_OK) {
            s_profile_index_count = 0;
            s_profile_index_valid = false;
            ESP_LOGW(TAG, "Index build failed at %s: %s", summaries[i].id, esp_err_to_name(err));
            free(summaries);
            return err;
        }
        s_profile_index[s_profile_index_count] = profile;
        ++s_profile_index_count;
        object_store_profile_index_record_generation_locked(s_profile_index_count - 1U);
    }

    s_profile_index_valid = true;
    s_profile_index_reconcile_us = esp_timer_get_time();
    ESP_LOGI(
        TAG,
        "Index built: objects=%u elapsed=%lld ms",
        (unsigned)s_profile_index_count,
        (s_profile_index_reconcile_us - started_us) / 1000LL
    );
    free(summaries);
    return ESP_OK;
}

static bool object_store_summary_contains_id(
    const object_store_summary_t *summaries,
    size_t count,
    const char *object_id
)
{
    for (size_t i = 0; i < count; ++i) {
        if (strcmp(summaries[i].id, object_id) == 0) return true;
    }
    return false;
}

static esp_err_t object_store_profile_index_reconcile_locked(void)
{
    const int64_t started_us = esp_timer_get_time();
    /* The directory census is bounded but too large for a service call stack. */
    object_store_summary_t *summaries = calloc(
        OBJECT_STORE_MAX_OBJECTS,
        sizeof(*summaries)
    );
    if (summaries == NULL) {
        return ESP_ERR_NO_MEM;
    }

    size_t count = 0;
    esp_err_t err = object_store_fs_list(
        summaries,
        OBJECT_STORE_MAX_OBJECTS,
        &count,
        object_store_internal_active_id()
    );
    if (err != ESP_OK) {
        free(summaries);
        return err;
    }

    size_t removed = 0;
    for (size_t i = 0; i < s_profile_index_count;) {
        if (object_store_summary_contains_id(summaries, count, s_profile_index[i].summary.id)) {
            i++;
            continue;
        }
        if (i + 1 < s_profile_index_count) {
            memmove(
                &s_profile_index[i],
                &s_profile_index[i + 1],
                (s_profile_index_count - i - 1) * sizeof(s_profile_index[0])
            );
            memmove(
                &s_profile_index_generation[i],
                &s_profile_index_generation[i + 1],
                (s_profile_index_count - i - 1) * sizeof(s_profile_index_generation[0])
            );
        }
        s_profile_index_count--;
        removed++;
    }

    float defaults[OBJECT_STORE_POD_COUNT];
    if (object_store_settings_load_locked(defaults) != ESP_OK) {
        object_store_default_cables(defaults);
    }

    size_t added = 0;
    for (size_t i = 0; i < count; ++i) {
        int found = object_store_profile_index_find_locked(summaries[i].id);
        if (found >= 0 && object_store_profile_cache_entry_current_locked((size_t)found)) {
            s_profile_index[(size_t)found].summary.active = summaries[i].active;
            continue;
        }
        if (s_profile_index_count >= OBJECT_STORE_MAX_OBJECTS) break;

        object_store_profile_t profile;
        err = object_store_json_read_profile_with_defaults_locked(
            summaries[i].id,
            summaries[i].active,
            defaults,
            &profile
        );
        if (object_store_profile_error_is_omittable(err)) {
            ESP_LOGW(
                TAG,
                "Skipping invalid/disappeared object during reconcile: %s err=%s",
                summaries[i].id,
                esp_err_to_name(err)
            );
            continue;
        }
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Reconcile failed for new %s: %s", summaries[i].id, esp_err_to_name(err));
            free(summaries);
            return err;
        }
        if (found >= 0) {
            s_profile_index[(size_t)found] = profile;
            object_store_profile_index_record_generation_locked((size_t)found);
        } else {
            s_profile_index[s_profile_index_count] = profile;
            object_store_profile_index_record_generation_locked(s_profile_index_count);
            ++s_profile_index_count;
        }
        added++;
    }

    object_store_profile_index_apply_active_locked();
    object_store_profile_index_sort_locked();
    s_profile_index_reconcile_us = esp_timer_get_time();

    ESP_LOGI(
        TAG,
        "Index reconcile: census=%u cached=%u added=%u removed=%u elapsed=%lld ms",
        (unsigned)count,
        (unsigned)s_profile_index_count,
        (unsigned)added,
        (unsigned)removed,
        (s_profile_index_reconcile_us - started_us) / 1000LL
    );
    free(summaries);
    return ESP_OK;
}

static void object_store_profile_index_copy_locked(
    object_store_profile_t *objects,
    size_t max_objects,
    size_t *object_count,
    float default_cable_lengths_m[OBJECT_STORE_POD_COUNT]
)
{
    const size_t count = s_profile_index_count < max_objects ? s_profile_index_count : max_objects;
    object_store_profile_index_apply_active_locked();
    memcpy(objects, s_profile_index, count * sizeof(objects[0]));
    *object_count = count;

    if (s_settings_cache_valid) {
        memcpy(default_cable_lengths_m, s_settings_cache, sizeof(s_settings_cache));
    }
    else {
        object_store_default_cables(default_cable_lengths_m);
    }
}

static void object_store_profile_cache_store_locked(
    const object_store_profile_t *profile,
    uint64_t generation
)
{
    const int found = object_store_profile_index_find_locked(profile->summary.id);
    if (found >= 0) {
        s_profile_index[(size_t)found] = *profile;
        s_profile_index_generation[(size_t)found] = generation;
        return;
    }
    if (s_profile_index_count >= OBJECT_STORE_MAX_OBJECTS) return;

    const size_t index = s_profile_index_count++;
    s_profile_index[index] = *profile;
    s_profile_index_generation[index] = generation;
    object_store_profile_index_sort_locked();
}

static esp_err_t object_store_profile_cache_require_storage(void)
{
    if (storage_manager_is_ready()) return ESP_OK;

    if (object_store_internal_begin_state_operation() == ESP_OK) {
        object_store_profile_cache_reset();
        object_store_internal_end_state_operation();
    }
    return ESP_ERR_INVALID_STATE;
}

esp_err_t object_store_get_profile_cached(const char *object_id, object_store_profile_t *profile)
{
    if (!object_format_id_is_valid(object_id) || profile == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    esp_err_t err = object_store_profile_cache_require_storage();
    if (err != ESP_OK) return err;

    /* A cached profile read checks only RAM and the storage-ready flag. */
    err = object_store_internal_begin_state_operation();
    if (err != ESP_OK) return err;
    if (object_store_profile_cache_copy_locked(object_id, profile)) {
        object_store_internal_end_state_operation();
        return ESP_OK;
    }
    object_store_internal_end_state_operation();

    err = object_store_internal_begin_file_operation();
    if (err != ESP_OK) return err;

    if (object_store_profile_cache_copy_locked(object_id, profile)) {
        object_store_internal_end_file_operation();
        return ESP_OK;
    }

    uint64_t generation = 0U;
    const bool cache_generation_available =
        object_store_cache_generation_get(object_id, &generation);
    const bool active = strcmp(object_store_internal_active_id(), object_id) == 0;
    object_store_internal_end_state_operation();

    if (!object_store_fs_object_exists(object_id)) {
        err = ESP_ERR_NOT_FOUND;
    } else {
        float defaults[OBJECT_STORE_POD_COUNT];
        if (object_store_settings_snapshot_for_profile_read(defaults) != ESP_OK) {
            object_store_default_cables(defaults);
        }
        err = object_store_json_read_profile_with_defaults_locked(
            object_id,
            active,
            defaults,
            profile
        );
    }

    if (object_store_internal_begin_state_operation() == ESP_OK) {
        if (err == ESP_OK && cache_generation_available &&
            object_store_cache_generation_matches(object_id, generation)) {
            object_store_profile_cache_store_locked(profile, generation);
        }
        object_store_internal_end_file_operation();
    } else {
        storage_manager_operation_end();
        if (err == ESP_OK) err = ESP_ERR_INVALID_STATE;
    }
    return err;
}

esp_err_t object_store_get_profile(const char *object_id, object_store_profile_t *profile)
{
    return object_store_get_profile_cached(object_id, profile);
}

esp_err_t object_store_list_profiles_with_defaults(
    object_store_profile_t *objects,
    size_t max_objects,
    size_t *object_count,
    float default_cable_lengths_m[OBJECT_STORE_POD_COUNT]
)
{
    if (
        objects == NULL || object_count == NULL ||
        default_cable_lengths_m == NULL || max_objects == 0
    ) {
        return ESP_ERR_INVALID_ARG;
    }

    *object_count = 0;
    esp_err_t err = object_store_profile_cache_require_storage();
    if (err != ESP_OK) return err;
    const int64_t now_us = esp_timer_get_time();

    /* Pure RAM snapshot while the periodic directory census is still fresh. */
    err = object_store_internal_begin_state_operation();
    if (err != ESP_OK) return err;
    if (
        s_profile_index_valid &&
        object_store_profile_index_all_current_locked() &&
        now_us - s_profile_index_reconcile_us >= 0 &&
        now_us - s_profile_index_reconcile_us < OBJECT_STORE_INDEX_RECONCILE_INTERVAL_US
    ) {
        object_store_profile_index_copy_locked(
            objects,
            max_objects,
            object_count,
            default_cable_lengths_m
        );
        object_store_internal_end_state_operation();
        return ESP_OK;
    }
    object_store_internal_end_state_operation();

    /* Cold build, or a cheap topology-only reconciliation once per minute. */
    err = object_store_internal_begin_file_operation();
    if (err != ESP_OK) return err;

    const int64_t locked_now_us = esp_timer_get_time();
    if (!s_profile_index_valid) {
        err = object_store_profile_index_build_locked();
    }
    else if (
        !object_store_profile_index_all_current_locked() ||
        locked_now_us - s_profile_index_reconcile_us >= OBJECT_STORE_INDEX_RECONCILE_INTERVAL_US ||
        locked_now_us < s_profile_index_reconcile_us
    ) {
        err = object_store_profile_index_reconcile_locked();
    }

    if (err == ESP_OK) {
        object_store_profile_index_copy_locked(
            objects,
            max_objects,
            object_count,
            default_cable_lengths_m
        );
    }

    object_store_internal_end_file_operation();
    return err;
}

esp_err_t object_store_list_profiles(
    object_store_profile_t *objects,
    size_t max_objects,
    size_t *object_count
)
{
    float defaults[OBJECT_STORE_POD_COUNT];
    return object_store_list_profiles_with_defaults(objects, max_objects, object_count, defaults);
}

void object_store_profile_cache_note_create_locked(
    const char *object_id,
    const char *name
)
{
    (void)name;
    if (!object_format_id_is_valid(object_id)) return;
    (void)object_store_cache_generation_bump(object_id, NULL);
    object_store_profile_index_invalidate_membership_locked();
}

void object_store_profile_cache_note_delete_locked(const char *object_id)
{
    if (!object_format_id_is_valid(object_id)) return;
    (void)object_store_cache_generation_bump(object_id, NULL);
    object_store_profile_index_invalidate_membership_locked();
}

void object_store_profile_cache_note_active_locked(const char *object_id)
{
    (void)object_id;
    object_store_cache_generation_bump_all();
    object_store_profile_index_invalidate_membership_locked();
}

void object_store_profile_cache_note_rename_locked(const char *object_id, const char *name)
{
    (void)name;
    if (!object_format_id_is_valid(object_id)) return;
    (void)object_store_cache_generation_bump(object_id, NULL);
    object_store_profile_index_invalidate_membership_locked();
}

void object_store_profile_cache_note_location_locked(
    const char *object_id,
    const object_store_location_t *location
)
{
    (void)location;
    if (!object_format_id_is_valid(object_id)) return;
    (void)object_store_cache_generation_bump(object_id, NULL);
    object_store_profile_index_invalidate_membership_locked();
}

void object_store_profile_cache_note_cable_locked(const char *object_id, size_t pod_index, float length_m)
{
    (void)pod_index;
    (void)length_m;
    if (!object_format_id_is_valid(object_id)) return;
    (void)object_store_cache_generation_bump(object_id, NULL);
    object_store_profile_index_invalidate_membership_locked();
}

void object_store_profile_cache_note_default_locked(size_t pod_index, float length_m)
{
    if (pod_index >= OBJECT_STORE_POD_COUNT) return;
    object_store_cache_generation_bump_all();
    object_store_profile_index_invalidate_membership_locked();
    if (!s_settings_cache_valid) object_store_default_cables(s_settings_cache);
    s_settings_cache[pod_index] = length_m;
    s_settings_cache_valid = true;
}

void object_store_profile_cache_note_calc_settings_saved_locked(
    const char *object_id,
    uint64_t generation
)
{
    const int found = object_store_profile_index_find_locked(object_id);
    if (found >= 0) s_profile_index_generation[(size_t)found] = generation;
}

static esp_err_t object_store_mutation_begin(const char *object_id, cJSON **root_out)
{
    if (!object_format_id_is_valid(object_id)) return ESP_ERR_INVALID_ARG;

    esp_err_t err = object_store_internal_begin_file_operation();
    if (err != ESP_OK) return err;

    if (!object_store_fs_object_exists(object_id)) {
        object_store_internal_end_file_operation();
        return ESP_ERR_NOT_FOUND;
    }

    err = object_store_load_metadata_locked(object_id, root_out);
    if (err != ESP_OK) object_store_internal_end_file_operation();
    return err;
}

static esp_err_t object_store_mutation_finish(const char *object_id, cJSON *root)
{
    esp_err_t err = object_store_write_metadata_locked(object_id, root);
    if (err == ESP_OK) {
        (void)object_store_cache_generation_bump(object_id, NULL);
        object_store_profile_index_invalidate_membership_locked();
    }
    cJSON_Delete(root);
    object_store_internal_end_file_operation();
    return err;
}

esp_err_t object_store_rename(const char *object_id, const char *name)
{
    esp_err_t err = object_store_internal_validate_name(name);
    if (err != ESP_OK) return err;

    cJSON *root = NULL;
    err = object_store_mutation_begin(object_id, &root);
    if (err != ESP_OK) return err;

    cJSON_DeleteItemFromObjectCaseSensitive(root, "name");
    if (cJSON_AddStringToObject(root, "name", name) == NULL) {
        cJSON_Delete(root);
        object_store_internal_end_file_operation();
        return ESP_ERR_NO_MEM;
    }
    return object_store_mutation_finish(object_id, root);
}

esp_err_t object_store_set_location(
    const char *object_id,
    const object_store_location_t *location
)
{
    if (location == NULL ||
        !location->valid ||
        !isfinite(location->latitude) ||
        !isfinite(location->longitude) ||
        location->latitude < -90.0 || location->latitude > 90.0 ||
        location->longitude < -180.0 || location->longitude > 180.0 ||
        !isfinite(location->accuracy_m) || location->accuracy_m < 0.0f) {
        return ESP_ERR_INVALID_ARG;
    }

    cJSON *root = NULL;
    esp_err_t err = object_store_mutation_begin(object_id, &root);
    if (err != ESP_OK) return err;

    cJSON_DeleteItemFromObjectCaseSensitive(root, "location");
    cJSON *value = cJSON_AddObjectToObject(root, "location");
    bool ok = value != NULL &&
        cJSON_AddBoolToObject(value, "valid", true) != NULL &&
        cJSON_AddNumberToObject(value, "latitude", location->latitude) != NULL &&
        cJSON_AddNumberToObject(value, "longitude", location->longitude) != NULL &&
        cJSON_AddNumberToObject(value, "accuracy_m", location->accuracy_m) != NULL &&
        cJSON_AddBoolToObject(value, "altitude_valid", location->altitude_valid) != NULL &&
        cJSON_AddNumberToObject(value, "altitude_m", location->altitude_valid ? location->altitude_m : 0.0) != NULL &&
        cJSON_AddNumberToObject(value, "altitude_accuracy_m", location->altitude_valid ? location->altitude_accuracy_m : 0.0) != NULL &&
        cJSON_AddNumberToObject(value, "captured_at_ms", (double)location->captured_at_ms) != NULL &&
        cJSON_AddStringToObject(value, "source", location->source[0] ? location->source : "PHONE_GPS") != NULL;

    if (!ok) {
        cJSON_Delete(root);
        object_store_internal_end_file_operation();
        return ESP_ERR_NO_MEM;
    }
    return object_store_mutation_finish(object_id, root);
}

static cJSON *object_store_ensure_pods(cJSON *root, const float defaults[OBJECT_STORE_POD_COUNT])
{
    cJSON *pods = cJSON_GetObjectItemCaseSensitive(root, "pods");
    if (cJSON_IsArray(pods) && cJSON_GetArraySize(pods) >= OBJECT_STORE_POD_COUNT) {
        return pods;
    }

    cJSON_DeleteItemFromObjectCaseSensitive(root, "pods");
    pods = cJSON_AddArrayToObject(root, "pods");
    if (pods == NULL) return NULL;

    for (size_t i = 0; i < OBJECT_STORE_POD_COUNT; ++i) {
        cJSON *pod = cJSON_CreateObject();
        if (pod == NULL ||
            cJSON_AddNumberToObject(pod, "id", i + 1) == NULL ||
            cJSON_AddNumberToObject(pod, "cable_length_m", defaults[i]) == NULL) {
            cJSON_Delete(pod);
            return NULL;
        }
        cJSON_AddItemToArray(pods, pod);
    }
    return pods;
}

esp_err_t object_store_set_cable_length(
    const char *object_id,
    size_t pod_index,
    float length_m
)
{
    if (pod_index >= OBJECT_STORE_POD_COUNT || !object_store_cable_valid(length_m)) {
        return ESP_ERR_INVALID_ARG;
    }

    cJSON *root = NULL;
    esp_err_t err = object_store_mutation_begin(object_id, &root);
    if (err != ESP_OK) return err;

    float defaults[OBJECT_STORE_POD_COUNT];
    if (object_store_settings_load_locked(defaults) != ESP_OK) {
        object_store_default_cables(defaults);
    }

    cJSON *pods = object_store_ensure_pods(root, defaults);
    cJSON *pod = pods == NULL ? NULL : cJSON_GetArrayItem(pods, (int)pod_index);
    if (!cJSON_IsObject(pod)) {
        cJSON_Delete(root);
        object_store_internal_end_file_operation();
        return ESP_ERR_NO_MEM;
    }

    cJSON_DeleteItemFromObjectCaseSensitive(pod, "cable_length_m");
    if (cJSON_AddNumberToObject(pod, "cable_length_m", length_m) == NULL) {
        cJSON_Delete(root);
        object_store_internal_end_file_operation();
        return ESP_ERR_NO_MEM;
    }
    return object_store_mutation_finish(object_id, root);
}

static esp_err_t layout_decode_item(const cJSON *item, object_store_layout_t *out)
{
    memset(out, 0, sizeof(*out));
    if (!item) return ESP_OK;
    const cJSON *rev = cJSON_GetObjectItemCaseSensitive(item, "revision");
    const cJSON *frame = cJSON_GetObjectItemCaseSensitive(item, "scan_frame");
    const cJSON *source = cJSON_GetObjectItemCaseSensitive(item, "source");
    const cJSON *values = cJSON_GetObjectItemCaseSensitive(item, "xyz_mm");
    const cJSON *ids = cJSON_GetObjectItemCaseSensitive(item, "members");
    if (!cJSON_IsNumber(rev) || !isfinite(rev->valuedouble) || rev->valuedouble < 1 ||
        rev->valuedouble > UINT32_MAX || floor(rev->valuedouble) != rev->valuedouble ||
        !cJSON_IsString(frame) || strlen(frame->valuestring) >= sizeof(out->frame) ||
        !cJSON_IsString(source) || !cJSON_IsArray(values) || cJSON_GetArraySize(values) != 12 ||
        !cJSON_IsArray(ids) || cJSON_GetArraySize(ids) != (int)sizeof(out->identity))
        return ESP_ERR_INVALID_STATE;
    out->tags = frame->valuestring[0] != 0;
    if (strcmp(source->valuestring, out->tags ? "APRILTAG_LAYOUT" : "MANUAL_CAL")) return ESP_ERR_INVALID_STATE;
    strcpy(out->frame, frame->valuestring);
    for (int i = 0; i < 12; ++i) {
        const cJSON *v = cJSON_GetArrayItem(values, i);
        if (!cJSON_IsNumber(v) || !isfinite(v->valuedouble) || fabs(v->valuedouble) > 100000 ||
            floor(v->valuedouble) != v->valuedouble) return ESP_ERR_INVALID_STATE;
        out->xyz[i/3][i%3] = (int32_t)v->valuedouble;
    }
    for (int i = 0; i < (int)sizeof(out->identity); ++i) {
        const cJSON *v = cJSON_GetArrayItem(ids, i);
        if (!cJSON_IsNumber(v) || !isfinite(v->valuedouble) || v->valuedouble < 0 ||
            v->valuedouble > 255 || floor(v->valuedouble) != v->valuedouble) return ESP_ERR_INVALID_STATE;
        out->identity[i/10][i%10] = (uint8_t)v->valuedouble;
    }
    out->revision = (uint32_t)rev->valuedouble;
    return ESP_OK;
}

static esp_err_t layout_decode(const cJSON *root, object_store_layout_t *out)
{
    return layout_decode_item(cJSON_GetObjectItemCaseSensitive(root, "placement_v1"), out);
}

static esp_err_t layout_path(const char *id, uint32_t revision, char *path, size_t size)
{
    int n = snprintf(path, size, STORAGE_MANAGER_OBJECTS_PATH "/%s/placement-%lu.json",
                     id, (unsigned long)revision);
    return n > 0 && (size_t)n < size ? ESP_OK : ESP_ERR_INVALID_SIZE;
}

/* Pre-history profiles only have their latest revision. Do not invent earlier entries. */
static uint32_t layout_first_revision(const cJSON *item, uint32_t revision)
{
    const cJSON *first = cJSON_GetObjectItemCaseSensitive(item, "first_revision");
    if (!first) return revision;
    if (!cJSON_IsNumber(first) || !(first->valuedouble >= 1 && first->valuedouble <= revision) ||
        floor(first->valuedouble) != first->valuedouble) return 0;
    return (uint32_t)first->valuedouble;
}

static uint64_t layout_saved_at(const cJSON *item)
{
    const cJSON *stamp = cJSON_GetObjectItemCaseSensitive(item, "saved_at_ms");
    return cJSON_IsNumber(stamp) && stamp->valuedouble >= 1577836800000.0 &&
        stamp->valuedouble < 4102444800000.0 && floor(stamp->valuedouble) == stamp->valuedouble
        ? (uint64_t)stamp->valuedouble : 0;
}

static esp_err_t layout_archive(const char *id, uint32_t revision, cJSON *item)
{
    char path[OBJECT_STORE_FS_PATH_SIZE];
    esp_err_t err = layout_path(id, revision, path, sizeof(path));
    if (err != ESP_OK) return err;
    if (!cJSON_AddStringToObject(item, "object_id", id)) return ESP_ERR_NO_MEM;
    char *text = cJSON_PrintUnformatted(item);
    if (!text) return ESP_ERR_NO_MEM;
    err = strlen(text) < 1024 ? storage_manager_atomic_write_text(path, text) : ESP_ERR_INVALID_SIZE;
    cJSON_free(text);
    return err;
}

static esp_err_t layout_read_archived(const char *id, uint32_t revision, object_store_layout_entry_t *entry)
{
    char path[OBJECT_STORE_FS_PATH_SIZE];
    esp_err_t err = layout_path(id, revision, path, sizeof(path));
    if (err != ESP_OK) return err;
    char *text = malloc(1024);
    if (!text) return ESP_ERR_NO_MEM;
    err = storage_manager_read_text(path, text, 1024);
    cJSON *item = err == ESP_OK ? object_store_parse_json(text, &err) : NULL;
    free(text);
    if (!item) return err;
    const cJSON *owner = cJSON_GetObjectItemCaseSensitive(item, "object_id");
    err = layout_decode_item(item, &entry->placement);
    if (!cJSON_IsString(owner) || strcmp(owner->valuestring, id) || entry->placement.revision != revision)
        err = ESP_ERR_INVALID_RESPONSE;
    entry->saved_at_ms = layout_saved_at(item);
    cJSON_Delete(item);
    return err;
}

esp_err_t object_store_layout_history(const char *id, uint32_t start, object_store_layout_page_t *page)
{
    if (!page) return ESP_ERR_INVALID_ARG;
    memset(page, 0, sizeof(*page));
    cJSON *root = NULL;
    esp_err_t err = object_store_mutation_begin(id, &root);
    if (err != ESP_OK) return err;
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(root, "placement_v1");
    object_store_layout_entry_t *current = &page->entries[0];
    err = layout_decode_item(item, &current->placement);
    const uint32_t latest = current->placement.revision;
    const uint32_t first = layout_first_revision(item, latest);
    if (latest && !first) err = ESP_ERR_INVALID_RESPONSE;
    if (start && (start > latest || start < first)) err = ESP_ERR_INVALID_ARG;
    if (!start) start = latest;
    current->saved_at_ms = layout_saved_at(item);
    cJSON_Delete(root);
    while (err == ESP_OK && start && start >= first && page->count < OBJECT_STORE_LAYOUT_PAGE_SIZE) {
        if (start != latest) err = layout_read_archived(id, start, &page->entries[page->count]);
        if (err != ESP_OK) break;
        ++page->count;
        --start;
    }
    object_store_internal_end_file_operation();
    if (err != ESP_OK) {
        memset(page, 0, sizeof(*page));
        return err;
    }
    page->latest_revision = latest;
    page->next_revision = start >= first ? start : 0;
    return ESP_OK;
}

esp_err_t object_store_layout_read(const char *id, object_store_layout_t *out)
{
    if (!out) return ESP_ERR_INVALID_ARG;
    cJSON *root = NULL;
    esp_err_t err = object_store_mutation_begin(id, &root);
    if (err != ESP_OK) return err;
    err = layout_decode(root, out);
    cJSON_Delete(root);
    object_store_internal_end_file_operation();
    return err;
}

static bool layout_append(cJSON *array, int32_t value)
{
    cJSON *n = cJSON_CreateNumber(value);
    if (!n) return false;
    if (cJSON_AddItemToArray(array, n)) return true;
    cJSON_Delete(n);
    return false;
}

esp_err_t object_store_layout_save(const char *id, object_store_layout_t *layout)
{
    if (!layout || layout->revision == UINT32_MAX ||
        !memchr(layout->frame, 0, sizeof(layout->frame)) ||
        layout->tags != (layout->frame[0] != 0)) return ESP_ERR_INVALID_ARG;
    for (int i = 0; i < 12; ++i)
        if (layout->xyz[i/3][i%3] < -100000 || layout->xyz[i/3][i%3] > 100000) return ESP_ERR_INVALID_ARG;
    cJSON *root = NULL;
    esp_err_t err = object_store_mutation_begin(id, &root);
    if (err != ESP_OK) return err;
    object_store_layout_t old;
    err = layout_decode(root, &old);
    if (err != ESP_OK || old.revision != layout->revision) {
        cJSON_Delete(root);
        object_store_internal_end_file_operation();
        return ESP_ERR_INVALID_STATE;
    }

    /* Only the committed object.json advances the visible history frontier.
     * A failed commit leaves at most an invisible copy of the current placement. */
    cJSON *previous = cJSON_GetObjectItemCaseSensitive(root, "placement_v1");
    uint32_t first = old.revision ? layout_first_revision(previous, old.revision) : 1;
    if (!first) err = ESP_ERR_INVALID_RESPONSE;
    else if (old.revision) err = layout_archive(id, old.revision, previous);
    if (err != ESP_OK) {
        cJSON_Delete(root);
        object_store_internal_end_file_operation();
        return err;
    }
    cJSON_DeleteItemFromObjectCaseSensitive(root, "placement_v1");
    cJSON *item = cJSON_AddObjectToObject(root, "placement_v1");
    cJSON *values = item ? cJSON_AddArrayToObject(item, "xyz_mm") : NULL;
    cJSON *ids = item ? cJSON_AddArrayToObject(item, "members") : NULL;
    bool ok = values && ids && cJSON_AddNumberToObject(item, "revision", old.revision + 1U) &&
        cJSON_AddNumberToObject(item, "first_revision", first) &&
        cJSON_AddStringToObject(item, "scan_frame", layout->frame) &&
        cJSON_AddStringToObject(item, "source", layout->tags ? "APRILTAG_LAYOUT" : "MANUAL_CAL");
    const time_t now = time(NULL);
    if (ok && now >= 1577836800LL && now < 4102444800LL)
        ok = cJSON_AddNumberToObject(item, "saved_at_ms", (double)now * 1000.0) != NULL;
    for (int i = 0; ok && i < 12; ++i) ok = layout_append(values, layout->xyz[i/3][i%3]);
    for (int i = 0; ok && i < (int)sizeof(layout->identity); ++i)
        ok = layout_append(ids, layout->identity[i/10][i%10]);
    if (!ok) {
        cJSON_Delete(root);
        object_store_internal_end_file_operation();
        return ESP_ERR_NO_MEM;
    }
    err = object_store_mutation_finish(id, root);
    if (err == ESP_OK) ++layout->revision;
    return err;
}

esp_err_t object_store_set_geometry(
    const char *object_id,
    const object_store_geometry_t *geometry
)
{
    static const object_store_geometry_t cleared = {0};
    if (geometry == NULL) {
        geometry = &cleared;
    }

    cJSON *root = NULL;
    esp_err_t err = object_store_mutation_begin(object_id, &root);
    if (err != ESP_OK) return err;

    cJSON_DeleteItemFromObjectCaseSensitive(root, "geometry");
    cJSON *node = cJSON_AddObjectToObject(root, "geometry");
    cJSON *pods = node == NULL ? NULL : cJSON_AddArrayToObject(node, "pods");
    bool ok = node != NULL && pods != NULL &&
        cJSON_AddBoolToObject(node, "anchored", geometry->anchored) != NULL;

    for (size_t i = 0; ok && i < OBJECT_STORE_POD_COUNT; ++i) {
        const object_store_pod_geometry_t *pod_geometry = &geometry->pods[i];
        cJSON *pod = cJSON_CreateObject();
        ok = pod != NULL &&
            cJSON_AddNumberToObject(pod, "id", (double)(i + 1)) != NULL &&
            cJSON_AddBoolToObject(pod, "computed", pod_geometry->computed) != NULL &&
            cJSON_AddBoolToObject(pod, "leveled", pod_geometry->leveled) != NULL &&
            cJSON_AddNumberToObject(pod, "x_mm", (double)pod_geometry->x_mm) != NULL &&
            cJSON_AddNumberToObject(pod, "y_mm", (double)pod_geometry->y_mm) != NULL &&
            cJSON_AddNumberToObject(pod, "z_mm", (double)pod_geometry->z_mm) != NULL &&
            cJSON_AddNumberToObject(pod, "residual_mm", (double)pod_geometry->residual_mm) != NULL &&
            cJSON_AddNumberToObject(pod, "uncertainty_mm", (double)pod_geometry->uncertainty_mm) != NULL &&
            cJSON_AddNumberToObject(pod, "computed_at_ms", (double)pod_geometry->computed_at_ms) != NULL;
        if (ok) {
            cJSON_AddItemToArray(pods, pod);
        } else {
            cJSON_Delete(pod);
        }
    }

    if (!ok) {
        cJSON_Delete(root);
        object_store_internal_end_file_operation();
        return ESP_ERR_NO_MEM;
    }
    return object_store_mutation_finish(object_id, root);
}

static esp_err_t object_store_set_pairs(
    const char *object_id,
    const object_store_cs_pairs_t *cs_pairs,
    const char *key
)
{
    static const object_store_cs_pairs_t cleared = {0};
    if (cs_pairs == NULL) {
        cs_pairs = &cleared;
    }

    cJSON *root = NULL;
    esp_err_t err = object_store_mutation_begin(object_id, &root);
    if (err != ESP_OK) return err;

    cJSON_DeleteItemFromObjectCaseSensitive(root, key);
    cJSON *node = cJSON_AddObjectToObject(root, key);
    cJSON *pairs = node == NULL ? NULL : cJSON_AddArrayToObject(node, "pairs");
    bool ok = node != NULL && pairs != NULL;

    const size_t pair_count = cs_pairs->pair_count < OBJECT_STORE_MAX_CS_PAIRS
        ? cs_pairs->pair_count
        : OBJECT_STORE_MAX_CS_PAIRS;
    for (size_t i = 0; ok && i < pair_count; ++i) {
        const object_store_cs_pair_t *pair_result = &cs_pairs->pairs[i];
        cJSON *pair = cJSON_CreateObject();
        ok = pair != NULL &&
            cJSON_AddNumberToObject(pair, "node_a", pair_result->node_a) != NULL &&
            cJSON_AddNumberToObject(pair, "node_b", pair_result->node_b) != NULL &&
            cJSON_AddBoolToObject(pair, "valid", pair_result->valid) != NULL &&
            cJSON_AddStringToObject(pair, "state", pair_result->state) != NULL &&
            cJSON_AddNumberToObject(pair, "scheduler_quality_flags", pair_result->scheduler_quality_flags) != NULL &&
            cJSON_AddNumberToObject(pair, "automatic_distance_mm", pair_result->automatic_distance_mm) != NULL &&
            cJSON_AddNumberToObject(pair, "distance_mm", (double)pair_result->distance_mm) != NULL &&
            cJSON_AddNumberToObject(pair, "confidence", pair_result->confidence) != NULL &&
            cJSON_AddNumberToObject(pair, "attempts", pair_result->attempts) != NULL &&
            cJSON_AddNumberToObject(pair, "valid_samples", pair_result->valid_samples) != NULL &&
            cJSON_AddNumberToObject(pair, "spread_mm", (double)pair_result->spread_mm) != NULL &&
            cJSON_AddNumberToObject(pair, "rejected_samples", pair_result->rejected_samples) != NULL;
        if (ok) {
            cJSON_AddItemToArray(pairs, pair);
        } else {
            cJSON_Delete(pair);
        }
    }

    if (!ok) {
        cJSON_Delete(root);
        object_store_internal_end_file_operation();
        return ESP_ERR_NO_MEM;
    }
    return object_store_mutation_finish(object_id, root);
}

esp_err_t object_store_set_cs_pairs(const char *object_id, const object_store_cs_pairs_t *cs_pairs)
{
    return object_store_set_pairs(object_id, cs_pairs, "cs_pairs");
}

esp_err_t object_store_set_ranging_pairs(const char *object_id, const object_store_cs_pairs_t *cs_pairs)
{
    return object_store_set_pairs(object_id, cs_pairs, "ranging_pairs");
}

esp_err_t object_store_get_cable_defaults(float lengths_m[OBJECT_STORE_POD_COUNT])
{
    if (lengths_m == NULL) return ESP_ERR_INVALID_ARG;

    esp_err_t err = object_store_profile_cache_require_storage();
    if (err != ESP_OK) return err;
    err = object_store_internal_begin_state_operation();
    if (err != ESP_OK) return err;
    if (s_settings_cache_valid) {
        memcpy(lengths_m, s_settings_cache, sizeof(s_settings_cache));
        object_store_internal_end_state_operation();
        return ESP_OK;
    }
    object_store_internal_end_state_operation();

    err = object_store_internal_begin_file_operation();
    if (err != ESP_OK) return err;
    err = object_store_settings_load_locked(lengths_m);
    object_store_internal_end_file_operation();
    return err;
}

esp_err_t object_store_set_cable_default(size_t pod_index, float length_m)
{
    if (pod_index >= OBJECT_STORE_POD_COUNT || !object_store_cable_valid(length_m)) {
        return ESP_ERR_INVALID_ARG;
    }

    esp_err_t err = object_store_internal_begin_file_operation();
    if (err != ESP_OK) return err;

    float lengths[OBJECT_STORE_POD_COUNT];
    err = object_store_settings_load_locked(lengths);
    if (err == ESP_OK) {
        lengths[pod_index] = length_m;
        err = object_store_settings_write_locked(lengths);
        if (err == ESP_OK) object_store_profile_cache_note_default_locked(pod_index, length_m);
    }

    object_store_internal_end_file_operation();
    return err;
}

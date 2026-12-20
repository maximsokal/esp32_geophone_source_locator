#include <assert.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "object_store_internal.h"
#include "storage_manager.h"

static char persisted_json[8192];
static int64_t fake_time_us;
static bool s_storage_ready = true;

bool storage_manager_is_ready(void)
{
    return s_storage_ready;
}

void storage_manager_operation_end(void)
{
}

bool storage_manager_path_exists(const char *path)
{
    return path != NULL && strstr(path, "/object.json") != NULL;
}

esp_err_t storage_manager_path_status(const char *path, bool *exists)
{
    if (path == NULL || exists == NULL) return ESP_ERR_INVALID_ARG;
    *exists = storage_manager_path_exists(path);
    return ESP_OK;
}

esp_err_t storage_manager_read_text(const char *path, char *buffer, size_t buffer_size)
{
    if (path == NULL || buffer == NULL || buffer_size == 0U) return ESP_ERR_INVALID_ARG;
    if (!storage_manager_path_exists(path)) return ESP_ERR_NOT_FOUND;
    if (strlen(persisted_json) + 1U > buffer_size) return ESP_ERR_INVALID_SIZE;
    memcpy(buffer, persisted_json, strlen(persisted_json) + 1U);
    return ESP_OK;
}

esp_err_t storage_manager_atomic_write_text(const char *path, const char *text)
{
    if (path == NULL || text == NULL) return ESP_ERR_INVALID_ARG;
    if (!storage_manager_path_exists(path)) return ESP_ERR_NOT_FOUND;
    if (strlen(text) + 1U > sizeof(persisted_json)) return ESP_ERR_INVALID_SIZE;
    memcpy(persisted_json, text, strlen(text) + 1U);
    return ESP_OK;
}

int64_t esp_timer_get_time(void)
{
    fake_time_us += 1000;
    return fake_time_us;
}

esp_err_t object_store_internal_begin_file_operation(void)
{
    return ESP_OK;
}

void object_store_internal_end_file_operation(void)
{
}

esp_err_t object_store_internal_begin_state_operation(void)
{
    return ESP_OK;
}

void object_store_internal_end_state_operation(void)
{
}

const char *object_store_internal_active_id(void)
{
    return "";
}

esp_err_t object_store_fs_metadata_path(const char *object_id, char *path, size_t path_size)
{
    if (!object_format_id_is_valid(object_id) || path == NULL || path_size == 0U) {
        return ESP_ERR_INVALID_ARG;
    }
    const int written = snprintf(
        path,
        path_size,
        STORAGE_MANAGER_OBJECTS_PATH "/%s/object.json",
        object_id
    );
    return written < 0 || (size_t)written >= path_size ? ESP_ERR_INVALID_SIZE : ESP_OK;
}

bool object_store_fs_object_exists(const char *object_id)
{
    return object_format_id_is_valid(object_id);
}

esp_err_t object_store_fs_list(
    object_store_summary_t *objects,
    size_t max_objects,
    size_t *object_count,
    const char *active_object_id
)
{
    (void)objects;
    (void)max_objects;
    (void)object_count;
    (void)active_object_id;
    return ESP_ERR_NOT_FOUND;
}

bool object_store_profile_cache_create_requires_membership_refresh(
    bool cache_valid,
    size_t cache_count,
    bool object_present
)
{
    (void)cache_valid;
    (void)cache_count;
    (void)object_present;
    return false;
}

bool object_store_profile_cache_active_requires_membership_refresh(
    bool cache_valid,
    bool target_present,
    const char *object_id
)
{
    (void)cache_valid;
    (void)target_present;
    (void)object_id;
    return false;
}

bool object_store_profile_cache_delete_requires_membership_refresh(
    bool cache_valid,
    size_t cache_count,
    bool object_present
)
{
    (void)cache_valid;
    (void)cache_count;
    (void)object_present;
    return false;
}

#include "../object_store_profile.c"

static void set_metadata(const char *json)
{
    object_store_profile_cache_reset();
    s_storage_ready = true;
    assert(strlen(json) + 1U < sizeof(persisted_json));
    memcpy(persisted_json, json, strlen(json) + 1U);
}

static void assert_cs_pairs_equal(
    const object_store_cs_pairs_t *expected,
    const object_store_cs_pairs_t *actual
)
{
    assert(expected->pair_count == actual->pair_count);
    for (size_t i = 0; i < expected->pair_count; ++i) {
        assert(expected->pairs[i].node_a == actual->pairs[i].node_a);
        assert(expected->pairs[i].node_b == actual->pairs[i].node_b);
        assert(expected->pairs[i].valid == actual->pairs[i].valid);
        assert(strcmp(expected->pairs[i].state, actual->pairs[i].state) == 0);
        assert(expected->pairs[i].distance_mm == actual->pairs[i].distance_mm);
        assert(expected->pairs[i].confidence == actual->pairs[i].confidence);
        assert(expected->pairs[i].attempts == actual->pairs[i].attempts);
        assert(expected->pairs[i].valid_samples == actual->pairs[i].valid_samples);
    }
}

static void test_cs_pairs_write_close_reopen_round_trip(void)
{
    set_metadata("{\"schema_version\":1,\"id\":\"OBJ_0001\",\"name\":\"FIELD\"}");

    object_store_profile_t before;
    assert(object_store_get_profile("OBJ_0001", &before) == ESP_OK);
    assert(before.cs_pairs.pair_count == 0U);

    object_store_cs_pairs_t expected = {0};
    expected.pair_count = 2U;
    expected.pairs[0] = (object_store_cs_pair_t){.node_a = 0, .node_b = 1, .valid = true, .distance_mm = 3200, .confidence = 950U, .attempts = 1U, .valid_samples = 12U};
    expected.pairs[1] = (object_store_cs_pair_t){.node_a = 0, .node_b = 2, .valid = false, .distance_mm = 0, .confidence = 0U, .attempts = 5U, .valid_samples = 0U};

    (void)snprintf(expected.pairs[0].state, sizeof(expected.pairs[0].state), "valid");
    (void)snprintf(expected.pairs[1].state, sizeof(expected.pairs[1].state), "cable_exceeded");
    expected.pairs[1].distance_mm = 6001;
    assert(object_store_set_cs_pairs("OBJ_0001", &expected) == ESP_OK);
    assert(strstr(persisted_json, "\"cs_pairs\"") != NULL);

    object_store_profile_t reopened;
    assert(object_store_get_profile("OBJ_0001", &reopened) == ESP_OK);
    assert_cs_pairs_equal(&expected, &reopened.cs_pairs);

    /* Setting geometry afterward must not clobber the already-persisted
     * cs_pairs (both are independent top-level object.json keys). */
    object_store_geometry_t geometry = {0};
    geometry.pods[0] = (object_store_pod_geometry_t){.computed = true, .leveled = true, .x_mm = 1, .y_mm = 2, .z_mm = 3, .computed_at_ms = 99U};
    assert(object_store_set_geometry("OBJ_0001", &geometry) == ESP_OK);

    object_store_profile_t after_geometry;
    assert(object_store_get_profile("OBJ_0001", &after_geometry) == ESP_OK);
    assert_cs_pairs_equal(&expected, &after_geometry.cs_pairs);
    assert(after_geometry.geometry.pods[0].computed);

    object_store_cs_pairs_t pending = expected;
    pending.pairs[0].distance_mm = 1234;
    pending.pairs[0].scheduler_quality_flags = 1U << 6;
    pending.pairs[0].automatic_distance_mm = 3200;
    assert(object_store_set_ranging_pairs("OBJ_0001", &pending) == ESP_OK);
    object_store_profile_t after_ranging;
    assert(object_store_get_profile("OBJ_0001", &after_ranging) == ESP_OK);
    assert_cs_pairs_equal(&expected, &after_ranging.cs_pairs);
    assert_cs_pairs_equal(&pending, &after_ranging.ranging_pairs);
    assert(after_ranging.ranging_pairs.pairs[0].scheduler_quality_flags == 1U << 6);
    assert(after_ranging.ranging_pairs.pairs[0].automatic_distance_mm == 3200);
    assert(after_ranging.geometry.pods[0].computed);
    object_store_profile_cache_reset();
    object_store_profile_t reloaded;
    assert(object_store_get_profile("OBJ_0001", &reloaded) == ESP_OK);
    assert_cs_pairs_equal(&pending, &reloaded.ranging_pairs);
    assert(reloaded.ranging_pairs.pairs[0].scheduler_quality_flags == (1U << 6));
    assert(reloaded.ranging_pairs.pairs[0].automatic_distance_mm == 3200);
    assert(!reloaded.ranging_pairs.pairs[1].valid);
    assert(strcmp(reloaded.ranging_pairs.pairs[1].state, "cable_exceeded") == 0);
    assert(reloaded.ranging_pairs.pairs[1].distance_mm == 6001);
}

static void test_full_ranging_and_recording_evidence_coexist(void)
{
    set_metadata("{\"schema_version\":1,\"id\":\"OBJ_0001\",\"name\":\"FIELD\"}");
    const object_store_location_t location = {
        .valid = true, .latitude = 51.5, .longitude = -0.12, .accuracy_m = 5.0f,
        .altitude_valid = true, .altitude_m = 100.5, .altitude_accuracy_m = 3.0f,
        .captured_at_ms = 1700000000000ULL, .source = "PHONE_GPS",
    };
    assert(object_store_set_location("OBJ_0001", &location) == ESP_OK);
    object_store_geometry_t geometry = {0};
    for (size_t i = 0; i < OBJECT_STORE_POD_COUNT; ++i) {
        assert(object_store_set_cable_length("OBJ_0001", i, 5.0f) == ESP_OK);
        geometry.pods[i] = (object_store_pod_geometry_t){
            .computed = true, .leveled = true, .x_mm = 1000 + (int32_t)i * 500,
            .y_mm = -2200, .z_mm = -120, .computed_at_ms = 670000U,
        };
    }
    assert(object_store_set_geometry("OBJ_0001", &geometry) == ESP_OK);
    object_store_cs_pairs_t survey = {0};
    for (uint8_t a = 0; a < OBJECT_STORE_POD_COUNT; ++a) {
        for (uint8_t b = a + 1U; b <= OBJECT_STORE_POD_COUNT; ++b) {
            survey.pairs[survey.pair_count++] = (object_store_cs_pair_t){
                .node_a = a, .node_b = b, .valid = true, .state = "valid",
                .distance_mm = 3100 + 100 * a + b, .confidence = 400U, .attempts = 20U,
                .valid_samples = 18U, .spread_mm = 125, .rejected_samples = 2U,
            };
        }
    }
    assert(survey.pair_count == 10U);
    assert(object_store_set_ranging_pairs("OBJ_0001", &survey) == ESP_OK);
    object_store_cs_pairs_t recording = survey;
    recording.pairs[1].valid = false;
    recording.pairs[1].distance_mm = 5186;
    snprintf(recording.pairs[1].state, sizeof(recording.pairs[1].state), "directions_disagree");
    const esp_err_t saved = object_store_set_cs_pairs("OBJ_0001", &recording);
    printf("Full mesh profile bytes=%zu save=%d\n", strlen(persisted_json), (int)saved);
    fflush(stdout);
    assert(saved == ESP_OK);
    object_store_profile_cache_reset();
    object_store_profile_t reopened;
    assert(object_store_get_profile("OBJ_0001", &reopened) == ESP_OK);
    assert_cs_pairs_equal(&survey, &reopened.ranging_pairs);
    assert_cs_pairs_equal(&recording, &reopened.cs_pairs);
    assert(reopened.geometry.pods[3].x_mm == 2500);
    assert(reopened.location.valid && reopened.location.captured_at_ms == location.captured_at_ms);
    assert(reopened.cable_lengths_m[3] == 5.0f);
}

static void test_cs_pairs_clear_with_null(void)
{
    set_metadata("{\"schema_version\":1,\"id\":\"OBJ_0001\",\"name\":\"FIELD\"}");

    object_store_cs_pairs_t populated = {0};
    populated.pair_count = 1U;
    populated.pairs[0] = (object_store_cs_pair_t){.node_a = 0, .node_b = 3, .valid = true, .distance_mm = 1000, .confidence = 800U, .attempts = 1U, .valid_samples = 20U};
    assert(object_store_set_cs_pairs("OBJ_0001", &populated) == ESP_OK);

    assert(object_store_set_cs_pairs("OBJ_0001", NULL) == ESP_OK);

    object_store_profile_t reopened;
    assert(object_store_get_profile("OBJ_0001", &reopened) == ESP_OK);
    assert(reopened.cs_pairs.pair_count == 0U);
}

static void test_old_and_malformed_cs_pairs_are_safe(void)
{
    set_metadata(
        "{\"schema_version\":1,\"id\":\"OBJ_0001\",\"name\":\"FIELD\","
        "\"cs_pairs\":{\"pairs\":["
        "{\"node_a\":0,\"node_b\":1,\"valid\":true,\"distance_mm\":100,"
        "\"confidence\":900,\"attempts\":1,\"valid_samples\":10},"
        "{\"node_a\":0,\"node_b\":2,\"distance_mm\":\"bad\"}]}}"
    );

    object_store_profile_t profile;
    assert(object_store_get_profile("OBJ_0001", &profile) == ESP_OK);
    /* The malformed second entry is skipped entirely, not partially parsed. */
    assert(profile.cs_pairs.pair_count == 1U);
    assert(profile.cs_pairs.pairs[0].node_a == 0U);
    assert(profile.cs_pairs.pairs[0].node_b == 1U);
    assert(profile.cs_pairs.pairs[0].valid);
    assert(profile.cs_pairs.pairs[0].distance_mm == 100);
    assert(profile.cs_pairs.pairs[0].confidence == 900U);
}

static void test_object_with_no_cs_pairs_key_defaults_to_empty(void)
{
    set_metadata("{\"schema_version\":1,\"id\":\"OBJ_0001\",\"name\":\"FIELD\"}");

    object_store_profile_t profile;
    assert(object_store_get_profile("OBJ_0001", &profile) == ESP_OK);
    assert(profile.cs_pairs.pair_count == 0U);
}

int main(void)
{
    test_cs_pairs_write_close_reopen_round_trip();
    test_full_ranging_and_recording_evidence_coexist();
    test_cs_pairs_clear_with_null();
    test_old_and_malformed_cs_pairs_are_safe();
    test_object_with_no_cs_pairs_key_defaults_to_empty();
    puts("OBJECT_STORE_CS_PAIRS_ROUND_TRIP_HOST_PASS");
    return 0;
}

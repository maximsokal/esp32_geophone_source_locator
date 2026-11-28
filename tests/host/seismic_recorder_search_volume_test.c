#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "seismic_recorder_internal.h"
#include "seismic_recorder_search_volume.h"
#include "storage_manager.h"

/* The session's search volume sidecar (Issue #50): what a recording writes at its start is exactly what a calculation reads back. */

static char s_path[320];
static char s_text[256];
static bool s_present;
static esp_err_t s_write_err = ESP_OK;

esp_err_t seismic_recorder_fs_build_session_path(const char *object_id, const char *session_id, char *path, size_t path_size)
{
    const int written = snprintf(path, path_size, "/sdcard/objects/%s/sessions/%s", object_id, session_id);
    return written > 0 && (size_t)written < path_size ? ESP_OK : ESP_ERR_INVALID_SIZE;
}

esp_err_t storage_manager_atomic_write_text(const char *path, const char *text)
{
    if (s_write_err != ESP_OK) {
        return s_write_err;
    }
    snprintf(s_path, sizeof(s_path), "%s", path);
    snprintf(s_text, sizeof(s_text), "%s", text);
    s_present = true;
    return ESP_OK;
}

esp_err_t storage_manager_read_text(const char *path, char *buffer, size_t buffer_size)
{
    if (!s_present || strcmp(path, s_path) != 0) {
        return ESP_ERR_NOT_FOUND;
    }
    if (strlen(s_text) + 1U > buffer_size) {
        return ESP_ERR_INVALID_SIZE;
    }
    snprintf(buffer, buffer_size, "%s", s_text);
    return ESP_OK;
}

static void test_a_new_recording_writes_the_agreed_extents_and_reads_them_back(void)
{
    double horizontal = 7.0, below = 7.0;
    assert(seismic_recorder_read_session_search_volume("OBJ1", "S000001", &horizontal, &below) == ESP_ERR_NOT_FOUND);
    assert(horizontal == 0.0 && below == 0.0);                       /* an older session: no volume */
    assert(seismic_recorder_write_session_search_volume("OBJ1", "S000001") == ESP_OK);
    assert(strcmp(s_path, "/sdcard/objects/OBJ1/sessions/S000001/search-volume.json") == 0);
    assert(strcmp(s_text, "{\"version\":1,\"horizontal_m\":20,\"below_m\":20}") == 0);
    assert(seismic_recorder_read_session_search_volume("OBJ1", "S000001", &horizontal, &below) == ESP_OK);
    assert(horizontal == 20.0 && below == 20.0);
    assert(seismic_recorder_read_session_search_volume("OBJ1", "S000002", &horizontal, &below) == ESP_ERR_NOT_FOUND);
    s_write_err = ESP_FAIL;
    assert(seismic_recorder_write_session_search_volume("OBJ1", "S000003") == ESP_FAIL);
    s_write_err = ESP_OK;
}

static void test_only_a_complete_version_one_file_is_accepted(void)
{
    static const char *const refused[] = {
        "", "[]", "{}", "{\"version\":2,\"horizontal_m\":20,\"below_m\":20}",
        "{\"version\":1,\"horizontal_m\":20}", "{\"version\":1,\"below_m\":20}",
        "{\"version\":1,\"horizontal_m\":0,\"below_m\":20}", "{\"version\":1,\"horizontal_m\":20,\"below_m\":-1}",
        "{\"version\":1,\"horizontal_m\":101,\"below_m\":20}", "{\"version\":1,\"horizontal_m\":\"20\",\"below_m\":20}",
    };
    for (size_t i = 0U; i < sizeof(refused) / sizeof(refused[0]); ++i) {
        double horizontal = 7.0, below = 7.0;
        assert(seismic_recorder_search_volume_parse(refused[i], &horizontal, &below) == ESP_ERR_INVALID_RESPONSE);
        assert(horizontal == 0.0 && below == 0.0);
    }
    double horizontal = 0.0, below = 0.0;
    assert(seismic_recorder_search_volume_parse("{\"version\":1,\"horizontal_m\":12.5,\"below_m\":100}", &horizontal, &below) == ESP_OK);
    assert(horizontal == 12.5 && below == 100.0);
    char text[SEISMIC_RECORDER_SEARCH_VOLUME_MAX_BYTES];
    assert(seismic_recorder_search_volume_format(text, sizeof(text), 0.0, 20.0) == ESP_ERR_INVALID_ARG);
    assert(seismic_recorder_search_volume_format(text, 8U, 20.0, 20.0) == ESP_ERR_INVALID_SIZE);
}

int main(void)
{
    test_a_new_recording_writes_the_agreed_extents_and_reads_them_back();
    test_only_a_complete_version_one_file_is_accepted();
    puts("seismic_recorder_search_volume: OK");
    return 0;
}

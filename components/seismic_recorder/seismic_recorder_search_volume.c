#include "seismic_recorder_search_volume.h"

#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "cJSON.h"
#include "seismic_recorder_internal.h"
#include "storage_manager.h"

#ifdef ESP_PLATFORM
#include "freertos/FreeRTOS.h"
static portMUX_TYPE s_write_error_lock = portMUX_INITIALIZER_UNLOCKED;
#endif

#define SEARCH_VOLUME_PATH_SIZE 288U
#define SEARCH_VOLUME_ID_SIZE 64U

static char s_failed_object[SEARCH_VOLUME_ID_SIZE];
static char s_failed_session[SEARCH_VOLUME_ID_SIZE];
static esp_err_t s_failed_error = ESP_OK;

static bool extent_valid(double meters)
{
    return isfinite(meters) && meters > 0.0 && meters <= SEISMIC_RECORDER_SEARCH_MAX_EXTENT_M;
}

esp_err_t seismic_recorder_search_volume_format(char *out, size_t size, double horizontal_m, double below_m)
{
    if (out == NULL || !extent_valid(horizontal_m) || !extent_valid(below_m)) {
        return ESP_ERR_INVALID_ARG;
    }
    const int written = snprintf(out, size, "{\"version\":1,\"horizontal_m\":%g,\"below_m\":%g}", horizontal_m, below_m);
    return written > 0 && (size_t)written < size ? ESP_OK : ESP_ERR_INVALID_SIZE;
}

esp_err_t seismic_recorder_search_volume_parse(const char *json, double *horizontal_m_out, double *below_m_out)
{
    if (json == NULL || horizontal_m_out == NULL || below_m_out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    *horizontal_m_out = 0.0;
    *below_m_out = 0.0;
    cJSON *root = cJSON_Parse(json);
    const cJSON *version = root != NULL ? cJSON_GetObjectItemCaseSensitive(root, "version") : NULL;
    const cJSON *horizontal = root != NULL ? cJSON_GetObjectItemCaseSensitive(root, "horizontal_m") : NULL;
    const cJSON *below = root != NULL ? cJSON_GetObjectItemCaseSensitive(root, "below_m") : NULL;
    const bool ok = cJSON_IsNumber(version) && version->valuedouble == 1.0 &&
        cJSON_IsNumber(horizontal) && extent_valid(horizontal->valuedouble) &&
        cJSON_IsNumber(below) && extent_valid(below->valuedouble);
    if (ok) {
        *horizontal_m_out = horizontal->valuedouble;
        *below_m_out = below->valuedouble;
    }
    cJSON_Delete(root);
    return ok ? ESP_OK : ESP_ERR_INVALID_RESPONSE;
}

static esp_err_t search_volume_path(const char *object_id, const char *session_id, char path[SEARCH_VOLUME_PATH_SIZE])
{
    char session_path[256];
    const esp_err_t err = seismic_recorder_fs_build_session_path(object_id, session_id, session_path, sizeof(session_path));
    if (err != ESP_OK) {
        return err;
    }
    const int written = snprintf(path, SEARCH_VOLUME_PATH_SIZE, "%s/%s", session_path, SEISMIC_RECORDER_SEARCH_VOLUME_FILE);
    return written > 0 && (size_t)written < SEARCH_VOLUME_PATH_SIZE ? ESP_OK : ESP_ERR_INVALID_SIZE;
}

esp_err_t seismic_recorder_write_session_search_volume(const char *object_id, const char *session_id)
{
    if (object_id == NULL || session_id == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    char path[SEARCH_VOLUME_PATH_SIZE];
    char json[SEISMIC_RECORDER_SEARCH_VOLUME_MAX_BYTES];
    esp_err_t err = search_volume_path(object_id, session_id, path);
    if (err == ESP_OK) {
        err = seismic_recorder_search_volume_format(
            json, sizeof(json), SEISMIC_RECORDER_SEARCH_HORIZONTAL_M, SEISMIC_RECORDER_SEARCH_BELOW_M
        );
    }
    if (err == ESP_OK) {
        err = storage_manager_atomic_write_text(path, json);
    }
    char failed_object[SEARCH_VOLUME_ID_SIZE] = {0};
    char failed_session[SEARCH_VOLUME_ID_SIZE] = {0};
    if (err != ESP_OK) {
        (void)snprintf(failed_object, sizeof(failed_object), "%s", object_id);
        (void)snprintf(failed_session, sizeof(failed_session), "%s", session_id);
    }
#ifdef ESP_PLATFORM
    portENTER_CRITICAL(&s_write_error_lock);
#endif
    memcpy(s_failed_object, failed_object, sizeof(s_failed_object));
    memcpy(s_failed_session, failed_session, sizeof(s_failed_session));
    s_failed_error = err;
#ifdef ESP_PLATFORM
    portEXIT_CRITICAL(&s_write_error_lock);
#endif
    return err;
}

esp_err_t seismic_recorder_search_volume_write_error(const char *object_id, const char *session_id)
{
    if (object_id == NULL || session_id == NULL) return ESP_OK;
#ifdef ESP_PLATFORM
    portENTER_CRITICAL(&s_write_error_lock);
#endif
    const esp_err_t err = s_failed_error != ESP_OK &&
        strcmp(object_id, s_failed_object) == 0 && strcmp(session_id, s_failed_session) == 0 ? s_failed_error : ESP_OK;
#ifdef ESP_PLATFORM
    portEXIT_CRITICAL(&s_write_error_lock);
#endif
    return err;
}

esp_err_t seismic_recorder_read_session_search_volume(
    const char *object_id,
    const char *session_id,
    double *horizontal_m_out,
    double *below_m_out
)
{
    if (object_id == NULL || session_id == NULL || horizontal_m_out == NULL || below_m_out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    *horizontal_m_out = 0.0;
    *below_m_out = 0.0;
    char path[SEARCH_VOLUME_PATH_SIZE];
    char json[SEISMIC_RECORDER_SEARCH_VOLUME_MAX_BYTES + 1U];
    esp_err_t err = search_volume_path(object_id, session_id, path);
    if (err == ESP_OK) {
        err = storage_manager_read_text(path, json, sizeof(json));
    }
    return err == ESP_OK ? seismic_recorder_search_volume_parse(json, horizontal_m_out, below_m_out) : err;
}

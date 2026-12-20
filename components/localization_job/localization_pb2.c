#include "sdkconfig.h"
#if CONFIG_PB2_REMOTE_STORAGE
#include "localization_pb2.h"
#include "localization_config.h"
#include "localization_transfer.h"
#include "pb2_uart_bridge.h"
#include "seismic_recorder.h"
#include "storage_manager.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#define ARCHIVE_INPUT_MAX (16U * 1024U)
#define ARCHIVE_RESULT_MAX (192U * 1024U)

bool localization_pb2_archive_available(void)
{
    return pb2_uart_bridge_archive_supported();
}

static esp_err_t add_scan_binding(cJSON *geometry, const char *object, const char *session,
                                  seismic_recorder_localization_geometry_source_t source)
{
    if (source == SEISMIC_RECORDER_LOCALIZATION_GEOMETRY_APRILTAG_REGISTERED) {
        char frame[SEISMIC_RECORDER_REGISTRATION_SCAN_ID_SIZE] = {0};
        esp_err_t err = seismic_recorder_read_session_registration_scan_id(object, session, frame);
        if (err != ESP_OK) return err;
        if (!cJSON_AddStringToObject(geometry, "scan_frame_id", frame)) return ESP_ERR_NO_MEM;
    } else if (source == SEISMIC_RECORDER_LOCALIZATION_GEOMETRY_APRILTAG_LAYOUT) {
        seismic_recorder_tag_layout_t layout = {0};
        esp_err_t err = seismic_recorder_read_session_tag_layout(object, session, &layout);
        if (err != ESP_OK) return err;
        if (!layout.available) return ESP_ERR_INVALID_STATE;
        if (!cJSON_AddStringToObject(geometry, "scan_frame_id", layout.scan_frame_id)) return ESP_ERR_NO_MEM;
        cJSON *xyz = cJSON_AddArrayToObject(geometry, "main_scan_mm");
        if (!xyz) return ESP_ERR_NO_MEM;
        for (size_t i = 0; i < 3; ++i) {
            cJSON *value = cJSON_CreateNumber(layout.main_scan_mm[i]);
            if (!value || !cJSON_AddItemToArray(xyz, value)) {
                cJSON_Delete(value);
                return ESP_ERR_NO_MEM;
            }
        }
    }
    return ESP_OK;
}

static esp_err_t prepare_input(const char *path, const char *object, const char *session, const char *attempt,
                               const localization_calculate_config_t *config, uint32_t budget_ms)
{
    seismic_recorder_session_summary_t info = {0};
    esp_err_t err = seismic_recorder_get_session_summary(object, session, &info);
    if (err != ESP_OK) return err;
    if (!info.complete || !info.readable || !info.samples_written || !info.sample_rate_hz)
        return ESP_ERR_INVALID_STATE;
    object_store_geometry_t geometry = {0};
    seismic_recorder_localization_geometry_source_t source;
    err = seismic_recorder_read_session_localization_geometry(object, session, &geometry, &source, NULL);
    if (err != ESP_OK) return err;
    char *settings = NULL;
    err = localization_config_to_json(config, config->material[0] ? config->material : "custom", budget_ms, &settings);
    if (err != ESP_OK) return err;
    char samples[24];
    snprintf(samples, sizeof(samples), "%" PRIu64, (uint64_t)info.samples_written);
    cJSON *root = cJSON_CreateObject();
    const bool ready = root &&
        cJSON_AddStringToObject(root, "object_id", object) &&
        cJSON_AddStringToObject(root, "session_id", session) &&
        cJSON_AddStringToObject(root, "attempt", attempt) &&
        cJSON_AddNumberToObject(root, "sample_rate_hz", info.sample_rate_hz) &&
        cJSON_AddStringToObject(root, "samples_written", samples) &&
        cJSON_AddNumberToObject(root, "search_horizontal_m", config->search_horizontal_m) &&
        cJSON_AddNumberToObject(root, "search_below_m", config->search_below_m) &&
        localization_transfer_add_geometry(root, &geometry) &&
        cJSON_AddRawToObject(root, "config", settings);
    cJSON_free(settings);
    if (ready) {
        /* The outer geometry object is the phone export wrapper. PB2 reads the
         * source and registration in the inner object alongside pods. */
        cJSON *wrapper = cJSON_GetObjectItemCaseSensitive(root, "geometry");
        cJSON *node = cJSON_GetObjectItemCaseSensitive(wrapper, "geometry");
        err = cJSON_AddNumberToObject(node, "geometry_source", source)
            ? add_scan_binding(node, object, session, source) : ESP_ERR_NO_MEM;
    }
    char *text = ready && err == ESP_OK ? cJSON_PrintUnformatted(root) : NULL;
    cJSON_Delete(root);
    if (err != ESP_OK) return err;
    if (!text) return ESP_ERR_NO_MEM;
    err = strlen(text) <= ARCHIVE_INPUT_MAX ? storage_manager_atomic_write_text(path, text) : ESP_ERR_INVALID_SIZE;
    cJSON_free(text);
    return err;
}

static void remove_exchange_file(const char *path)
{
    if (storage_manager_operation_begin() != ESP_OK) return;
    if (unlink(path) != 0) ESP_LOGW("pb2_archive", "Cannot remove %s", path);
    storage_manager_operation_end();
}

/* The worker owns the attempt. A lost submit reply may be reconciled by polling,
 * but must never cause another job to be submitted. No storage lock while waiting. */
esp_err_t localization_pb2_run(const char *object, const char *session,
    const localization_calculate_config_t *config, uint32_t budget_ms, uint64_t attempt,
    localization_calculate_summary_t *summary)
{
    char id[24], input[LOCALIZATION_RUN_STORE_PATH_MAX], output[LOCALIZATION_RUN_STORE_PATH_MAX];
    snprintf(id, sizeof(id), "%" PRIu64, attempt);
    const int in_len = snprintf(input, sizeof(input), "%s/%s/sessions/%s/archive_input_%s.json",
                                STORAGE_MANAGER_OBJECTS_PATH, object, session, id);
    const int out_len = snprintf(output, sizeof(output), "%s/%s/sessions/%s/archive_result_%s.json",
                                 STORAGE_MANAGER_OBJECTS_PATH, object, session, id);
    if (in_len < 0 || (size_t)in_len >= sizeof(input) || out_len < 0 || (size_t)out_len >= sizeof(output))
        return ESP_ERR_INVALID_SIZE;
    if (config->stage_progress) config->stage_progress(1, config->stage_progress_context);
    esp_err_t err = prepare_input(input, object, session, id, config, budget_ms);
    if (err != ESP_OK) return err;
    const int64_t deadline = esp_timer_get_time() + ((int64_t)budget_ms + 30000) * 1000;
    bool done = false;
    if (config->stage_progress) config->stage_progress(4, config->stage_progress_context);
    err = pb2_uart_bridge_archive_submit(object, session, attempt);
    while (!done && (err == ESP_OK || err == ESP_ERR_TIMEOUT)) {
        if (esp_timer_get_time() >= deadline) {
            err = ESP_ERR_TIMEOUT;
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(250));
        uint8_t percent = 0;
        err = pb2_uart_bridge_archive_poll_progress(object, session, attempt, &done, &percent);
        if (err == ESP_OK && config->stage_progress)
            config->stage_progress(done ? 90U : percent ? percent : 5U, config->stage_progress_context);
    }
    remove_exchange_file(input);
    if (err != ESP_OK || !done) return err == ESP_OK ? ESP_FAIL : err;
    char *text = malloc(ARCHIVE_RESULT_MAX + 1U);
    if (!text) err = ESP_ERR_NO_MEM;
    else err = storage_manager_read_text(output, text, ARCHIVE_RESULT_MAX + 1U);
    if (err == ESP_OK) {
        if (config->stage_progress) config->stage_progress(95, config->stage_progress_context);
        err = localization_pb2_import(object, session, attempt, text, summary);
    }
    free(text);
    remove_exchange_file(output);
    return err;
}
#endif

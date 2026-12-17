#pragma once

#include <string.h>
#include "cJSON.h"
#include "object_store.h"
#include "localization_run_store.h"

/* Both remote engines consume the frozen session geometry and return the same record schema. */
/* Adds {"geometry": {"pods": [...], "anchored": ...}} under `parent`: the shape object_store_geometry_from_json reads. */
static inline bool localization_transfer_add_geometry(cJSON *parent, const object_store_geometry_t *geometry)
{
    cJSON *wrapper = cJSON_AddObjectToObject(parent, "geometry");
    cJSON *node = wrapper != NULL ? cJSON_AddObjectToObject(wrapper, "geometry") : NULL;
    cJSON *pods = node != NULL ? cJSON_AddArrayToObject(node, "pods") : NULL;
    if (node == NULL || pods == NULL || cJSON_AddBoolToObject(node, "anchored", geometry->anchored) == NULL) return false;
    for (size_t i = 0U; i < OBJECT_STORE_POD_COUNT; ++i) {
        const object_store_pod_geometry_t *pod = &geometry->pods[i];
        cJSON *item = cJSON_CreateObject();
        if (item == NULL || !cJSON_AddItemToArray(pods, item)) {
            cJSON_Delete(item);
            return false;
        }
        if (cJSON_AddBoolToObject(item, "computed", pod->computed) == NULL) return false;
        if (!pod->computed) continue;
        if (cJSON_AddBoolToObject(item, "leveled", pod->leveled) == NULL ||
            cJSON_AddNumberToObject(item, "x_mm", (double)pod->x_mm) == NULL ||
            cJSON_AddNumberToObject(item, "y_mm", (double)pod->y_mm) == NULL ||
            cJSON_AddNumberToObject(item, "z_mm", (double)pod->z_mm) == NULL ||
            cJSON_AddNumberToObject(item, "residual_mm", (double)pod->residual_mm) == NULL ||
            cJSON_AddNumberToObject(item, "uncertainty_mm", (double)pod->uncertainty_mm) == NULL ||
            cJSON_AddNumberToObject(item, "computed_at_ms", (double)pod->computed_at_ms) == NULL) {
            return false;
        }
    }
    return true;
}


/* Caller has bounded the array and allocated run_count records and one pick record. */
static inline esp_err_t localization_transfer_decode(
    const char *object_id, const char *session_id, const cJSON *runs_item, int run_count,
    const cJSON *picks_item, localization_run_record_t *records, localization_pick_record_t *picks)
{
    if (run_count <= 0 || run_count != cJSON_GetArraySize(runs_item)) return ESP_ERR_INVALID_ARG;
    esp_err_t err = ESP_OK;
    for (int i = 0; err == ESP_OK && i < run_count; ++i) {
        char *text = cJSON_PrintUnformatted(cJSON_GetArrayItem(runs_item, i));
        err = text != NULL ? localization_run_record_from_json(text, &records[i]) : ESP_ERR_NO_MEM;
        cJSON_free(text);
        /* A record that names another object or session must never be filed under this one. */
        if (err == ESP_OK &&
            (strcmp(records[i].object_id, object_id) != 0 || strcmp(records[i].session_id, session_id) != 0)) {
            err = ESP_ERR_INVALID_ARG;
        }
    }
    /* One upload represents one calculation. Reject mixed attempts and
     * duplicate output keys before reserving or writing any files. */
    for (int i = 1; err == ESP_OK && i < run_count; ++i) {
        if (records[i].computed_at_ms != records[0].computed_at_ms ||
            records[i].geometry_computed_at_ms != records[0].geometry_computed_at_ms) err = ESP_ERR_INVALID_ARG;
        for (int j = 0; j < i; ++j) {
            if (records[i].kind == records[j].kind &&
                strcmp(records[i].method_name, records[j].method_name) == 0) err = ESP_ERR_INVALID_ARG;
        }
    }
    const bool has_picks = cJSON_IsObject(picks_item);
    if (picks_item != NULL && !has_picks && !cJSON_IsNull(picks_item)) err = ESP_ERR_INVALID_ARG;
    if (err == ESP_OK && has_picks) {
        char *text = cJSON_PrintUnformatted(picks_item);
        err = text != NULL ? localization_pick_record_from_json(text, picks) : ESP_ERR_NO_MEM;
        cJSON_free(text);
        if (err == ESP_OK && (picks->computed_at_ms != records[0].computed_at_ms ||
            strcmp(picks->object_id, object_id) != 0 || strcmp(picks->session_id, session_id) != 0)) {
            err = ESP_ERR_INVALID_ARG;
        }
    }
    return err;
}

#include <assert.h>
#include <string.h>
#include "localization_pb2.h"
#include "localization_run_store.h"
#include "cJSON.h"

static size_t writes;
static size_t picks;

esp_err_t localization_run_store_write(const char *object, const char *session,
                                      const localization_run_record_t *record)
{
    assert(strcmp(object, record->object_id) == 0 && strcmp(session, record->session_id) == 0);
    assert(record->computed_at_ms == 44000);
    ++writes;
    return ESP_OK;
}

esp_err_t localization_run_store_write_picks(const char *object, const char *session,
                                            const localization_pick_record_t *record)
{
    assert(strcmp(object, record->object_id) == 0 && strcmp(session, record->session_id) == 0);
    assert(record->computed_at_ms == 44000);
    ++picks;
    return ESP_OK;
}

/* The storage service adds the request identity to the native engine response. */
void check_archive_import(const char *text)
{
    cJSON *root = cJSON_Parse(text);
    assert(root && cJSON_AddStringToObject(root, "object_id", "OBJ_0001"));
    assert(cJSON_AddStringToObject(root, "session_id", "S000001"));
    assert(cJSON_AddStringToObject(root, "attempt", "44000"));
    char *body = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    assert(body);
    localization_calculate_summary_t summary = {0};
    writes = picks = 0;
    assert(localization_pb2_import("OBJ_0001", "S000001", 44001, body, &summary) != ESP_OK);
    assert(!writes && !picks);
    assert(localization_pb2_import("OBJ_0001", "S000001", 44000, body, &summary) == ESP_OK);
    assert(summary.recommendation.successful && summary.methods_solved > 0);
    assert(summary.methods_persisted == writes && writes == 13 && picks == 1);
    assert(summary.timing_count == 13);
    cJSON_free(body);
}

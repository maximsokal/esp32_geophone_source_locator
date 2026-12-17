#include <assert.h>
#include <math.h>
#include <string.h>
#include "localization_pb2.h"
#include "localization_run_store.h"
#include "cJSON.h"

static size_t writes;
static size_t picks;
static size_t located;
static size_t fail_write;

esp_err_t localization_run_store_write(const char *object, const char *session,
                                      const localization_run_record_t *record)
{
    assert(strcmp(object, record->object_id) == 0 && strcmp(session, record->session_id) == 0);
    assert(record->computed_at_ms == 44000);
    if (strcmp(record->method_name, "tdoa_gauss_newton") == 0) {
        assert(record->solved);
        const double dx = record->source_position.x_m - .25;
        const double dy = record->source_position.y_m - .4;
        const double dz = record->source_position.z_m - .3;
        assert(hypot(hypot(dx, dy), dz) < .2);
        ++located;
    }
    ++writes;
    if (writes == fail_write) return ESP_ERR_NO_MEM;
    return ESP_OK;
}

esp_err_t localization_run_store_write_picks(const char *object, const char *session,
                                            const localization_pick_record_t *record)
{
    assert(strcmp(object, record->object_id) == 0 && strcmp(session, record->session_id) == 0);
    assert(record->computed_at_ms == 44000);
    ++picks;
    if (writes + picks == fail_write) return ESP_ERR_NO_MEM;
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
    cJSON *pick = cJSON_GetObjectItemCaseSensitive(root, "picks");
    assert(cJSON_IsObject(pick) && cJSON_AddNumberToObject(pick, "computed_at_ms", 44001));
    char *conflict = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    assert(body && conflict);
    localization_calculate_summary_t summary = {0};
    writes = picks = located = 0;
    assert(localization_pb2_import("OBJ_0001", "S000001", 44000, conflict, &summary) == ESP_ERR_INVALID_ARG);
    assert(!writes && !picks);
    cJSON_free(conflict);
    assert(localization_pb2_import("OBJ_0001", "S000001", 44001, body, &summary) != ESP_OK);
    assert(!writes && !picks);
    assert(localization_pb2_import("OBJ_0001", "S000001", 44000, body, &summary) == ESP_OK);
    assert(summary.recommendation.successful && summary.methods_solved > 0);
    assert(summary.methods_persisted == writes && writes == 13 && picks == 1);
    assert(located == 1);
    assert(summary.timing_count == 13);
    /* Reuse the previous successful summary. Fail in the middle of the
     * method list and again on the final picks write. Neither is complete. */
    for (fail_write = 7; fail_write <= 14; fail_write += 7) {
        writes = picks = located = 0;
        assert(localization_pb2_import("OBJ_0001", "S000001", 44000, body, &summary) == ESP_ERR_NO_MEM);
        assert(writes == (fail_write == 7 ? 7 : 13));
        assert(picks == (fail_write == 14 ? 1 : 0));
        assert(summary.methods_persisted == 0 && !summary.recommendation.successful);
    }
    fail_write = 0;
    cJSON_free(body);
}

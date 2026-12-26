/* ESP import and TFT selection. Replace only persistence with an in-memory sink. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "localization_pb2.h"
#include "localization_run_store.h"
#include "cJSON.h"

static localization_run_record_t saved[13];
static size_t count, picks;

esp_err_t localization_run_store_write(const char *object, const char *session,
                                       const localization_run_record_t *record)
{
    assert(count < 13 && !strcmp(object, record->object_id) && !strcmp(session, record->session_id));
    saved[count++] = *record;
    return ESP_OK;
}

esp_err_t localization_run_store_write_picks(const char *object, const char *session,
                                             const localization_pick_record_t *record)
{
    assert(!strcmp(object, record->object_id) && !strcmp(session, record->session_id));
    ++picks;
    return ESP_OK;
}

int main(void)
{
    static char json[131072];
    size_t n = fread(json, 1, sizeof(json), stdin);
    assert(n && n < sizeof(json) && !ferror(stdin));
    cJSON *root = cJSON_Parse(json);
    assert(root && cJSON_AddStringToObject(root, "object_id", "OBJ_0001"));
    assert(cJSON_AddStringToObject(root, "session_id", "S000001"));
    assert(cJSON_AddStringToObject(root, "attempt", "729785"));
    char *body = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    assert(body);
    localization_calculate_summary_t summary = {0};
    esp_err_t err = localization_pb2_import("OBJ_0001", "S000001", 729785, body, &summary);
    cJSON_free(body);
    assert(err == ESP_OK && count == 13 && picks == 1);
    const localization_run_record_t *best = localization_run_record_select_primary(saved, count, false, 0);
    printf("{\"tft\":\"%s\",\"runs\":[", best ? best->method_name : "none");
    for (size_t i = 0; i < count; ++i) {
        char *row = NULL;
        assert(localization_run_record_to_json(&saved[i], &row) == ESP_OK && row);
        printf("%s%s", i ? "," : "", row);
        free(row);
    }
    puts("]}");
    return 0;
}

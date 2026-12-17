#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../localization_pb2.h"
#include "localization_run_store.h"
#include "cJSON.h"

static unsigned writes;

esp_err_t localization_run_store_write(const char *object, const char *session,
                                       const localization_run_record_t *record)
{
    assert(!strcmp(object, "OBJ_0007") && !strcmp(session, "S000003"));
    assert(record->computed_at_ms == 123456789 && record->solved);
    ++writes;
    return ESP_OK;
}

esp_err_t localization_run_store_write_picks(const char *object, const char *session,
                                             const localization_pick_record_t *picks)
{
    (void)object; (void)session; (void)picks;
    ++writes;
    return ESP_ERR_INVALID_STATE;
}

int main(void)
{
    const localization_run_record_t record = {
        .schema_version = LOCALIZATION_RUN_SCHEMA_VERSION, .scan_provenance_present = true,
        .object_id = "OBJ_0007", .session_id = "S000003", .computed_at_ms = 123456789,
        .kind = LOCALIZATION_RUN_KIND_INDIVIDUAL_METHOD, .method_name = "tdoa_gauss_newton",
        .method_version = 1, .channel_mask_used = 15, .dimensionality = LOCALIZATION_DIMENSIONALITY_CAPABLE_3D,
        .geometry_computed_at_ms = 123400000, .propagation_model_name = "bench_calibration",
        .propagation_speed_mps = 340, .propagation_speed_uncertainty_mps = 1.25,
        .solved = true, .source_position = {1.25, 0.5, 2}, .emission_time_us = 987654321,
        .rms_residual_us = 0.42, .iterations = 6, .converged = true
    };
    char *json = NULL;
    assert(localization_run_record_to_json(&record, &json) == ESP_OK);
    char text[32768];
    localization_calculate_summary_t summary = {0};
    for (int test = 0; test < 6; ++test) {
        const int length = snprintf(text, sizeof(text),
            "{\"object_id\":\"OBJ_0007\",\"session_id\":\"S000003\",\"attempt\":\"%u\","
            "\"runs\":[%s%s%s],\"picks\":null,\"summary\":{"
            "\"timings\":[{\"method_name\":\"tdoa_gauss_newton\",\"duration_ms\":25,\"skipped_for_time\":false}],"
            "\"methods_total\":1,\"methods_completed\":1,\"methods_persisted\":1,"
            "\"methods_attempted\":1,\"methods_skipped_for_time\":0,\"methods_solved\":%d,"
            "\"successful\":true,\"action\":0,\"reason_summary\":\"ok\",\"flat_channel_mask\":0,"
            "\"identical_pair_mask\":0,\"participating_channel_count\":4}}",
            test == 0 ? 123456788U : 123456789U, json, test == 1 ? "," : "", test == 1 ? json : "",
            test == 2 ? 0 : 1);
        assert(length > 0 && (size_t)length < sizeof(text));
        if (test == 4) text[length-1] = 0;
        if (test == 5) {
            const char *keys[] = {"{", "\"runs\":[{", "\"source_position\":{", "\"summary\":{", "\"timings\":[{"};
            const char *fields[] = {"\"attempt\":\"123456789\",", "\"method_name\":\"wrong\",",
                                    "\"x_m\":99,", "\"methods_solved\":1,", "\"duration_ms\":99,"};
            for (size_t i = 0; i < sizeof(keys)/sizeof(keys[0]); ++i) {
                char *at = strstr(text, keys[i]);
                assert(at);
                at += strlen(keys[i]);
                const size_t extra = strlen(fields[i]);
                assert(strlen(text) + extra < sizeof(text));
                memmove(at + extra, at, strlen(at) + 1);
                memcpy(at, fields[i], extra);
                assert(localization_pb2_import("OBJ_0007", "S000003", 123456789, text, &summary)
                       == ESP_ERR_INVALID_ARG);
                assert(writes == 0);
                memmove(at, at + extra, strlen(at + extra) + 1);
            }
        }
        esp_err_t result = localization_pb2_import("OBJ_0007", test == 3 ? "S000004" : "S000003",
                                                  123456789, text, &summary);
        if (test < 5) assert(result != ESP_OK && writes == 0);
        else assert(result == ESP_OK && writes == 1 && summary.recommendation.successful &&
                    summary.methods_persisted == 1 && summary.methods_solved == 1 &&
                    summary.timing_count == 1 && summary.timings[0].duration_ms == 25);
    }
    cJSON_free(json);
    return 0;
}

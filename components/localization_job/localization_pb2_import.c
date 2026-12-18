#include "localization_pb2.h"
#include "localization_transfer.h"
#ifdef ESP_PLATFORM
#include "esp_log.h"
#endif
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* A second value can otherwise disappear in the first-match cJSON lookup.
 * Walk only the bounded levels of the transfer schema on the ESP task stack. */
static bool unique_fields(const cJSON *object)
{
    for (const cJSON *field = object->child; field; field = field->next) {
        if (cJSON_GetObjectItemCaseSensitive(object, field->string) != field) return false;
    }
    return true;
}

static bool unambiguous_record(const cJSON *record)
{
    if (!cJSON_IsObject(record) || !unique_fields(record)) return false;
    for (const cJSON *field = record->child; field; field = field->next) {
        if (cJSON_IsObject(field) && !unique_fields(field)) return false;
        if (cJSON_IsArray(field)) {
            for (const cJSON *item = field->child; item; item = item->next)
                if (cJSON_IsObject(item) && !unique_fields(item)) return false;
        }
    }
    return true;
}

static bool string_matches(const cJSON *root, const char *name, const char *expected)
{
    const cJSON *value = cJSON_GetObjectItemCaseSensitive(root, name);
    return cJSON_IsString(value) && !strcmp(value->valuestring, expected);
}

static int count_field(const cJSON *root, const char *key, int limit)
{
    const cJSON *value = cJSON_GetObjectItemCaseSensitive(root, key);
    if (!cJSON_IsNumber(value) || value->valueint < 0 || value->valueint > limit ||
        value->valuedouble != (double)value->valueint) return -1;
    return value->valueint;
}

static bool decode_timings(const cJSON *root, localization_calculate_summary_t *out)
{
    const cJSON *timings = cJSON_GetObjectItemCaseSensitive(root, "timings");
    if (!cJSON_IsArray(timings)) return false;
    const int count = cJSON_GetArraySize(timings);
    if (count < 0 || (size_t)count > LOCALIZATION_CALCULATE_MAX_TIMINGS) return false;
    for (int i = 0; i < count; ++i) {
        const cJSON *entry = cJSON_GetArrayItem(timings, i);
        const cJSON *method = cJSON_GetObjectItemCaseSensitive(entry, "method_name");
        const cJSON *skipped = cJSON_GetObjectItemCaseSensitive(entry, "skipped_for_time");
        const int duration = count_field(entry, "duration_ms", INT32_MAX);
        localization_calculate_method_timing_t *timing = &out->timings[i];
        if (duration < 0 || !cJSON_IsBool(skipped) || !cJSON_IsString(method) ||
            !method->valuestring[0] || strlen(method->valuestring) >= sizeof(timing->method_name)) return false;
        memcpy(timing->method_name, method->valuestring, strlen(method->valuestring) + 1U);
        timing->duration_ms = (uint32_t)duration;
        timing->skipped_for_time = cJSON_IsTrue(skipped);
    }
    out->timing_count = (size_t)count;
    return true;
}

static bool decode_summary(const cJSON *root, int count, int solved, localization_calculate_summary_t *out)
{
    const cJSON *success = cJSON_GetObjectItemCaseSensitive(root, "successful");
    const cJSON *reason = cJSON_GetObjectItemCaseSensitive(root, "reason_summary");
    const int action = count_field(root, "action", LOCALIZATION_RECOMMENDATION_MOVE_SENSORS);
    const int participating = count_field(root, "participating_channel_count", OBJECT_STORE_POD_COUNT);
    const int flat = count_field(root, "flat_channel_mask", 15);
    const int identical = count_field(root, "identical_pair_mask", 63);
    const int total = count_field(root, "methods_total", LOCALIZATION_RUN_STORE_MAX_RUNS_PER_SESSION);
    const int completed = count_field(root, "methods_completed", total);
    const int attempted = count_field(root, "methods_attempted", total);
    const int skipped = count_field(root, "methods_skipped_for_time", total);
    if (!cJSON_IsBool(success) || !cJSON_IsString(reason) ||
        strlen(reason->valuestring) >= sizeof(out->recommendation.reason_summary) ||
        action < 0 || participating < 0 || flat < 0 || identical < 0 ||
        total <= 0 || completed < 0 || attempted < 0 || skipped < 0 ||
        count_field(root, "methods_persisted", count) != count ||
        count_field(root, "methods_solved", count) != solved ||
        (cJSON_IsTrue(success) && !solved) || !decode_timings(root, out)) return false;

    out->methods_total = (size_t)total;
    out->methods_completed = (size_t)completed;
    out->methods_attempted = (size_t)attempted;
    out->methods_skipped_for_time = (size_t)skipped;
    out->methods_solved = (size_t)solved;
    out->participating_channel_count = (size_t)participating;
    out->channel_health.flat_channel_mask = (uint8_t)flat;
    out->channel_health.identical_pair_mask = (uint8_t)identical;
    out->recommendation.action = (localization_recommendation_action_t)action;
    out->recommendation.successful = cJSON_IsTrue(success);
    memcpy(out->recommendation.reason_summary, reason->valuestring, strlen(reason->valuestring) + 1U);
    return true;
}

/* The job already reserved this generation. Never retag a stale PB2 response. */
esp_err_t localization_pb2_import(const char *object, const char *session, uint64_t attempt,
                                  const char *text, localization_calculate_summary_t *summary)
{
    if (!summary) return ESP_ERR_INVALID_ARG;
    memset(summary, 0, sizeof(*summary));
    if (!object || !session || !text || !attempt) return ESP_ERR_INVALID_ARG;
    char id[24];
    snprintf(id, sizeof(id), "%" PRIu64, attempt);
#ifdef ESP_PLATFORM
    cJSON *root = cJSON_ParseWithOpts(text, NULL, true);
#else
    cJSON *root = cJSON_Parse(text);
#endif
    const cJSON *runs = cJSON_GetObjectItemCaseSensitive(root, "runs");
    const cJSON *pick = cJSON_GetObjectItemCaseSensitive(root, "picks");
    const bool has_picks = cJSON_IsObject(pick);
    const int count = cJSON_GetArraySize(runs);
    const cJSON *report = cJSON_GetObjectItemCaseSensitive(root, "summary");
    if (!string_matches(root, "object_id", object) || !string_matches(root, "session_id", session) ||
        !string_matches(root, "attempt", id) || !cJSON_IsArray(runs) || count < 1 ||
        (size_t)count > LOCALIZATION_RUN_STORE_MAX_RUNS_PER_SESSION || !pick ||
        !unique_fields(root) || !unambiguous_record(report) || (has_picks && !unambiguous_record(pick))) {
        cJSON_Delete(root);
        return ESP_ERR_INVALID_ARG;
    }
    for (const cJSON *run = runs->child; run; run = run->next) {
        if (!unambiguous_record(run)) {
            cJSON_Delete(root);
            return ESP_ERR_INVALID_ARG;
        }
    }
    localization_run_record_t *records = calloc((size_t)count, sizeof(*records));
    localization_pick_record_t *picks = calloc(1, sizeof(*picks));
    esp_err_t err = records && picks
        ? localization_transfer_decode(object, session, runs, count, pick, records, picks)
        : ESP_ERR_NO_MEM;
    if (err == ESP_OK) {
        int solved = 0;
        for (int i = 0; i < count; ++i) solved += records[i].solved ? 1 : 0;
        if (records[0].computed_at_ms != attempt ||
            !decode_summary(report, count, solved, summary))
            err = ESP_ERR_INVALID_ARG;
    }
#ifdef ESP_PLATFORM
    /* Reuse the validated wire status names while the response is still owned here. */
    if (err == ESP_OK && has_picks && !summary->recommendation.successful) {
        const cJSON *channels = cJSON_GetObjectItemCaseSensitive(pick, "channels");
        for (size_t i = 0; i < LOCALIZATION_PICK_RECORD_CHANNEL_COUNT; ++i) {
            const localization_pick_channel_t *channel = &picks->channels[i];
            const cJSON *entry = cJSON_GetArrayItem(channels, (int)i);
            const cJSON *status = cJSON_GetObjectItemCaseSensitive(entry, "status");
            ESP_LOGW("localization_job", "LOC_PICK PB2 session=%s ch=%u placed=%d status=%s arrival_sample=%u snr=%.1f",
                     session, (unsigned)i, channel->participating ? 1 : 0,
                     cJSON_IsString(status) ? status->valuestring : "unknown",
                     (unsigned)channel->pick.arrival_sample_index, (double)channel->pick.snr);
        }
    }
#endif
    cJSON_Delete(root);
    for (int i = 0; err == ESP_OK && i < count; ++i)
        err = localization_run_store_write(object, session, &records[i]);
    if (err == ESP_OK && has_picks) err = localization_run_store_write_picks(object, session, picks);
    if (err == ESP_OK) summary->methods_persisted = (size_t)count;
    else summary->recommendation.successful = false;
#ifdef ESP_PLATFORM
    /* Remote DSP traces stay on PB2. Report the validated attempt's actual rejection reasons here. */
    if (err == ESP_OK && !summary->recommendation.successful) {
        for (int i = 0; i < count; ++i) {
            if (!records[i].solved) {
                ESP_LOGW("localization_job", "LOC_REJECT PB2 session=%s method=%s reason=%s",
                         session, records[i].method_name, records[i].rejection_reason);
            }
        }
    }
#endif
    free(picks);
    free(records);
    return err;
}

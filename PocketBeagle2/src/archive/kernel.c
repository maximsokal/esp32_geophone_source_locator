#include <errno.h>
#include <math.h>
#include "scan_artifact_path.h"
#include "storage_manager.h"
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "cJSON.h"
#include "pb2/storage/read_ahead.h"
#include "localization_config.h"
#include "localization_job.h"
#include "localization_run_store.h"
#include "seismic_recorder_internal.h"

// Access is serialized in calculate_archive. The session lease covers both passes.
static struct {
    int fd, occupancy, scan;
    seismic_recorder_localization_geometry_source_t source;
    seismic_recorder_tag_layout_t tags;
    char registration[SEISMIC_RECORDER_REGISTRATION_SCAN_ID_SIZE];
    uint64_t size;
    // Only valid under this attempt's immutable file lease. The next attempt
    // clears both the read-ahead and all decoder positions, even on fd reuse.
    pb2_read_ahead_t cache;
    seismic_recorder_samples_reader_t cursors[128];
    size_t cursor_count;
    seismic_recorder_session_summary_t session;
    object_store_geometry_t geometry;
    cJSON *result;
    cJSON *runs;
    bool picks;
} job;

// The caller retains an exclusive worker lease and open files for this attempt.
// Reopening a pinned fd gives each stdio reader its own offset, without following user paths.
esp_err_t storage_manager_operation_begin(void)
{
    return job.occupancy >= 0 ? ESP_OK : ESP_ERR_NOT_FOUND;
}

void storage_manager_operation_end(void) { }

int scan_artifact_resolve(const char *base, const char *object, const char *session,
                          const char *name, char *path, size_t capacity)
{
    (void)base; (void)object; (void)session;
    int fd = !strcmp(name,"occupancy-v1.bin") ? job.occupancy :
             !strcmp(name,"scan-v1.bin") ? job.scan : -1;
    if (fd < 0) return -1;
    int count = snprintf(path,capacity,"/proc/self/fd/%d",fd);
    return count > 0 && (size_t)count < capacity ? 0 : -1;
}

int64_t esp_timer_get_time(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000000 + t.tv_nsec / 1000;
}

static esp_err_t read_at(void *ctx, uint64_t offset, void *buffer, size_t bytes)
{
    (void)ctx;
    if (offset > job.size || bytes > job.size - offset) return ESP_ERR_INVALID_SIZE;
    return pb2_read_exact(&job.cache, job.fd, job.size, offset, buffer, bytes) ? ESP_OK : ESP_FAIL;
}

esp_err_t seismic_recorder_get_session_summary(const char *object, const char *session,
                                               seismic_recorder_session_summary_t *summary)
{
    (void)object; (void)session;
    *summary = job.session;
    return ESP_OK;
}

esp_err_t seismic_recorder_read_session_localization_geometry(
    const char *object, const char *session, object_store_geometry_t *geometry,
    seismic_recorder_localization_geometry_source_t *source, esp_err_t *registered)
{
    (void)object; (void)session;
    *geometry = job.geometry;
    if (source) *source = job.source;
    if (registered) *registered = ESP_OK;
    return ESP_OK;
}

esp_err_t seismic_recorder_read_session_tag_layout(const char *object, const char *session, seismic_recorder_tag_layout_t *layout)
{
    (void)object; (void)session; *layout = job.tags;
    return job.tags.available ? ESP_OK : ESP_ERR_NOT_FOUND;
}

// Use the firmware's GEOSEIS v1/v2 decoder for the entire recording and for the selected window.
static esp_err_t walk(uint64_t start, seismic_frame_t *frames, size_t capacity,
                      seismic_recorder_scan_callback_t callback, void *context,
                      uint64_t *indices, bool *gaps, size_t *written, seismic_recorder_raw_window_stats_t *stats)
{
    if (!frames || !capacity) return ESP_ERR_INVALID_ARG;
    seismic_recorder_samples_reader_t reader = {0};
    esp_err_t err = seismic_recorder_samples_reader_open(read_at, NULL, job.size, &job.session, &reader);
    if (err != ESP_OK) return err;
    // A V2 frame number cannot be converted to a byte offset by multiplication:
    // blocks have variable lengths and may carry gaps. Resume a verified cursor.
    const size_t limit = sizeof(job.cursors) / sizeof(job.cursors[0]);
    const uint64_t stride = reader.logical_frame_count / limit + 1;
    size_t saved = 0;
    if (callback) job.cursor_count = 0;
    if (start && reader.header.version == SEISMIC_RECORDER_BINARY_VERSION_V2) {
        for (size_t i = job.cursor_count; i > 0; --i) {
            if (job.cursors[i - 1].logical_frame_position <= start) {
                reader = job.cursors[i - 1];
                break;
            }
        }
    }
    const uint64_t skip = start - reader.logical_frame_position;
    if (skip && (err = seismic_recorder_samples_reader_skip(read_at, NULL, &reader, skip)) != ESP_OK) return err;
    size_t pos = 0;
    if (stats) memset(stats, 0, sizeof(*stats));
    while (reader.logical_frame_position < reader.logical_frame_count && pos < capacity) {
        uint64_t first;
        bool gap;
        size_t count = 0, rails[SEISMIC_CHANNEL_COUNT] = {0}, examined = 0;
        err = seismic_recorder_samples_reader_next_ex(read_at, NULL, &reader, frames + pos, capacity - pos,
            &count, &first, &gap, stats ? rails : NULL, stats ? &examined : NULL);
        if (err != ESP_OK || !count) return ESP_ERR_INVALID_RESPONSE;
        if (callback) {
            if (reader.header.version == SEISMIC_RECORDER_BINARY_VERSION_V2 &&
                saved < limit && reader.logical_frame_position / stride > saved) {
                job.cursors[saved++] = reader;
            }
            err = callback(frames, count, first, gap, context);
            if (err != ESP_OK) return err;
        } else {
            for (size_t i = 0; i < count; ++i) {
                if (indices) indices[pos + i] = first + i;
                if (gaps) gaps[pos + i] = gap && i == 0;
            }
            if (stats) {
                stats->samples_examined += examined;
                for (size_t ch = 0; ch < SEISMIC_CHANNEL_COUNT; ++ch) stats->rail_sample_counts[ch] += rails[ch];
            }
            pos += count;
        }
    }
    if (written) *written = pos;
    if (reader.logical_frame_position != reader.logical_frame_count) return ESP_OK;
    err = seismic_recorder_samples_reader_finish(read_at, NULL, &reader);
    if (callback && err == ESP_OK) job.cursor_count = saved;
    return err;
}

esp_err_t seismic_recorder_scan_session(const char *object, const char *session, seismic_frame_t *buffer,
                                        size_t capacity, seismic_recorder_scan_callback_t callback, void *context)
{
    (void)object; (void)session;
    return walk(0, buffer, capacity, callback, context, NULL, NULL, NULL, NULL);
}

esp_err_t seismic_recorder_read_session_range_ex(const char *object, const char *session, uint64_t start,
    size_t max_frames, seismic_frame_t *frames, uint64_t *indices, bool *gaps, size_t *written,
    seismic_recorder_session_summary_t *summary, seismic_recorder_raw_window_stats_t *stats)
{
    (void)object; (void)session;
    if (summary) *summary = job.session;
    return walk(start, frames, max_frames, NULL, NULL, indices, gaps, written, stats);
}

esp_err_t localization_run_store_write(const char *object, const char *session, const localization_run_record_t *record)
{
    (void)object; (void)session;
    char *text = NULL;
    esp_err_t err = localization_run_record_to_json(record, &text);
    if (err != ESP_OK) return err;
    cJSON *item = cJSON_CreateRaw(text);
    free(text);
    if (item && cJSON_AddItemToArray(job.runs, item)) return ESP_OK;
    cJSON_Delete(item);
    return ESP_ERR_NO_MEM;
}

esp_err_t localization_run_store_write_picks(const char *object, const char *session, const localization_pick_record_t *record)
{
    (void)object; (void)session;
    char *text = NULL;
    esp_err_t err = localization_pick_record_to_json(record, &text);
    if (err != ESP_OK) return err;
    job.picks = cJSON_AddRawToObject(job.result, "picks", text) != NULL;
    free(text);
    return job.picks ? ESP_OK : ESP_ERR_NO_MEM;
}

static bool add_summary(const localization_calculate_summary_t *s)
{
    cJSON *out = cJSON_AddObjectToObject(job.result, "summary");
    cJSON *timings = out ? cJSON_AddArrayToObject(out, "timings") : NULL;
    if (!timings || s->timing_count > LOCALIZATION_CALCULATE_MAX_TIMINGS) return false;
    for (size_t i = 0; i < s->timing_count; ++i) {
        const localization_calculate_method_timing_t *t = &s->timings[i];
        cJSON *entry = cJSON_CreateObject();
        if (!entry || !cJSON_AddStringToObject(entry, "method_name", t->method_name) ||
            !cJSON_AddNumberToObject(entry, "duration_ms", t->duration_ms) ||
            !cJSON_AddBoolToObject(entry, "skipped_for_time", t->skipped_for_time) ||
            !cJSON_AddItemToArray(timings, entry)) {
            cJSON_Delete(entry);
            return false;
        }
    }
    return cJSON_AddNumberToObject(out,"participating_channel_count",s->participating_channel_count) &&
        cJSON_AddNumberToObject(out,"methods_total",s->methods_total) &&
        cJSON_AddNumberToObject(out,"methods_completed",s->methods_completed) &&
        cJSON_AddNumberToObject(out,"methods_attempted",s->methods_attempted) &&
        cJSON_AddNumberToObject(out,"methods_solved",s->methods_solved) &&
        cJSON_AddNumberToObject(out,"methods_persisted",s->methods_persisted) &&
        cJSON_AddNumberToObject(out,"methods_skipped_for_time",s->methods_skipped_for_time) &&
        cJSON_AddNumberToObject(out,"action",s->recommendation.action) &&
        cJSON_AddBoolToObject(out,"successful",s->recommendation.successful) &&
        cJSON_AddStringToObject(out,"reason_summary",s->recommendation.reason_summary) &&
        cJSON_AddNumberToObject(out,"flat_channel_mask",s->channel_health.flat_channel_mask) &&
        cJSON_AddNumberToObject(out,"identical_pair_mask",s->channel_health.identical_pair_mask);
}

/* cJSON lookups return the first match. Reject ambiguous geometry before
 * decoding so the selected sensor coordinates cannot depend on key order. */
static bool unique_geometry_fields(const cJSON *object)
{
    if (!cJSON_IsObject(object)) return false;
    const cJSON *field;
    cJSON_ArrayForEach(field, object) {
        if (cJSON_GetObjectItemCaseSensitive(object, field->string) != field) return false;
    }
    return true;
}

// Progress measures completed work. Leave room for transfer and import on ESP32.
typedef struct {
    void (*report)(uint32_t, void *);
    void *context;
} archive_progress_t;

static void archive_scanned(uint32_t percent, void *ctx)
{
    archive_progress_t *p = ctx;
    p->report(5U + percent * 35U / 100U, p->context);
}

static void archive_method(const char *name, bool completed, size_t count, size_t total, void *ctx)
{
    (void)name;
    (void)completed;
    archive_progress_t *p = ctx;
    if (total && count <= total) p->report(40U + (uint32_t)(count * 45U / total), p->context);
}

char *pb2_archive_run(int fd, const char *object, const char *session, const char *geometry, const char *settings,
                      uint64_t attempt, double horizontal, double below, uint32_t rate, uint64_t samples, int occupancy, int scan,
                      void (*progress)(uint32_t, void *), void *context)
{
    struct stat st;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size <= 0) return NULL;
    memset(&job, 0, sizeof(job));
    job.fd = fd;
    job.size = st.st_size;
    job.session.sample_rate_hz = rate;
    job.session.channel_count = SEISMIC_CHANNEL_COUNT;
    job.session.samples_written = samples;
    job.session.complete = job.session.readable = true;
    cJSON *root = cJSON_Parse(geometry);
    if (!root) return NULL;
    cJSON *node = cJSON_GetObjectItemCaseSensitive(root,"geometry");
    if (!node) node = root;
    if (!unique_geometry_fields(root) || (node != root && !unique_geometry_fields(node))) {
        cJSON_Delete(root);
        return NULL;
    }
    cJSON *source = cJSON_GetObjectItemCaseSensitive(node,"geometry_source");
    if (source && (!cJSON_IsNumber(source) || source->valueint != source->valuedouble ||
        source->valueint < 0 || source->valueint > SEISMIC_RECORDER_LOCALIZATION_GEOMETRY_MANUAL_CAL)) {
        cJSON_Delete(root);
        return NULL;
    }
    job.source = source ? source->valueint : SEISMIC_RECORDER_LOCALIZATION_GEOMETRY_CHANNEL_SOUNDING;
    if (!source) {
        const cJSON *origin = cJSON_GetObjectItemCaseSensitive(node, "provenance");
        const char *name = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(origin, "ranging_source"));
        if (name && strcmp(name, "MANUAL_CAL") == 0)
            job.source = SEISMIC_RECORDER_LOCALIZATION_GEOMETRY_MANUAL_CAL;
        else if (name && strcmp(name, "APRILTAG_LAYOUT") == 0)
            job.source = SEISMIC_RECORDER_LOCALIZATION_GEOMETRY_APRILTAG_LAYOUT;
    }
    job.occupancy = source ? occupancy : -1;
    job.scan = scan;
    const char *frame = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(node,"scan_frame_id"));
    if (job.source == SEISMIC_RECORDER_LOCALIZATION_GEOMETRY_APRILTAG_REGISTERED) {
        if (!frame || strlen(frame) >= sizeof(job.registration)) job.occupancy = -1;
        else strcpy(job.registration, frame);
    }
    if (job.source == SEISMIC_RECORDER_LOCALIZATION_GEOMETRY_APRILTAG_LAYOUT) {
        cJSON *main = cJSON_GetObjectItemCaseSensitive(node,"main_scan_mm");
        if (frame && strlen(frame) < sizeof(job.tags.scan_frame_id) && cJSON_IsArray(main) && cJSON_GetArraySize(main)==3) {
            strcpy(job.tags.scan_frame_id, frame);
            job.tags.available = true;
            for (int axis = 0; axis < 3; ++axis) {
                cJSON *coord = cJSON_GetArrayItem(main, axis);
                if (!cJSON_IsNumber(coord) || coord->valueint != coord->valuedouble) job.tags.available = false;
                else job.tags.main_scan_mm[axis] = coord->valueint;
            }
        }
    }
    if (node != root) {
        object_store_geometry_from_json(root, &job.geometry);
    } else {
        cJSON *wrapper = cJSON_CreateObject();
        if (wrapper && cJSON_AddItemReferenceToObject(wrapper,"geometry",root))
            object_store_geometry_from_json(wrapper, &job.geometry);
        cJSON_Delete(wrapper);
    }
    /* The profile reader tolerates invalid coordinates by dropping a pod.
     * An archive must preserve the requested set of computed channels. */
    const cJSON *pods = cJSON_GetObjectItemCaseSensitive(node, "pods");
    const int count = cJSON_GetArraySize(pods);
    if (!cJSON_IsArray(pods) || count > (int)OBJECT_STORE_POD_COUNT) {
        cJSON_Delete(root);
        return NULL;
    }
    for (int i = 0; i < count; ++i) {
        const cJSON *pod = cJSON_GetArrayItem(pods, i);
        const cJSON *computed = cJSON_GetObjectItemCaseSensitive(pod, "computed");
        if (!unique_geometry_fields(pod) || !cJSON_IsBool(computed) ||
            (cJSON_IsTrue(computed) && !job.geometry.pods[i].computed)) {
            cJSON_Delete(root);
            return NULL;
        }
    }
    cJSON_Delete(root);
    localization_calculate_config_t config = {0};
    uint32_t budget = 0;
    root = cJSON_Parse(settings);
    if (!root) return NULL;
    esp_err_t err = localization_config_from_json(root, &config, &budget);
    cJSON_Delete(root);
    if (err != ESP_OK) return NULL;
    archive_progress_t observer = {progress, context};
    if (progress) {
        config.stage_progress = archive_scanned;
        config.stage_progress_context = &observer;
        config.progress = archive_method;
        config.progress_context = &observer;
    }
    config.search_horizontal_m = horizontal;
    config.search_below_m = below;
    if (!budget) budget = LOCALIZATION_JOB_DEFAULT_BUDGET_MS;
    config.deadline_us = esp_timer_get_time() + (int64_t)budget * 1000;
    localization_calculate_summary_t summary = {0};
    char *json = NULL;
    job.result = cJSON_CreateObject();
    if (!job.result) return NULL;
    job.runs = cJSON_AddArrayToObject(job.result,"runs");
    if (job.runs && localization_calculate_run(object,session,&config,attempt,&summary) == ESP_OK &&
        summary.methods_persisted && summary.methods_persisted == (size_t)cJSON_GetArraySize(job.runs) &&
        (job.picks || cJSON_AddNullToObject(job.result,"picks")) && add_summary(&summary))
        json = cJSON_PrintUnformatted(job.result);
    cJSON_Delete(job.result);
    return json;
}

esp_err_t seismic_recorder_read_session_registration_scan_id(
    const char *object, const char *session, char scan[SEISMIC_RECORDER_REGISTRATION_SCAN_ID_SIZE])
{
    (void)object; (void)session;
    strcpy(scan, job.registration);
    return ESP_OK;
}

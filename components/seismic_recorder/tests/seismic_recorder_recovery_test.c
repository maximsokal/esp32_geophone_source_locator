#define _POSIX_C_SOURCE 200809L

#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#ifdef _WIN32
#include <direct.h>
#define mkdir(path, mode) _mkdir(path)
#define rmdir(path) _rmdir(path)
#else
#include <unistd.h>
#endif

#if PB2_TEST_LARGE_FILES
#include "pb2_sparse_fixture.h"
#include "pb2_remote_fs.h"
#include "freertos/task.h"
#endif

#define STORAGE_MANAGER_MOUNT_POINT "seismic_recorder_recovery_tmp"

#include "object_store.h"
#include "seismic_buffer.h"
#include "seismic_recorder.h"
#include "seismic_recorder_internal.h"
#include "storage_manager.h"

static seismic_recorder_snapshot_t fake_live_snapshot;
static bool fake_terminal_present;
static seismic_recorder_session_status_t fake_terminal_status;
static unsigned fake_metadata_write_calls;
static seismic_recorder_snapshot_t fake_last_metadata_snapshot;
static seismic_recorder_session_participation_t fake_last_participation;
static char fake_last_metadata_status[32];
static unsigned fake_storage_begin_calls;
static unsigned fake_storage_end_calls;

typedef enum
{
    RAW_HEADER_VALID = 0,
    RAW_HEADER_BAD_MAGIC,
    RAW_HEADER_BAD_VERSION,
    RAW_HEADER_BAD_CHANNEL_COUNT,
    RAW_HEADER_BAD_FRAME_SIZE,

} raw_header_variant_t;

static int make_directory(const char *path)
{
    if (mkdir(path, 0775) == 0 || errno == EEXIST) {
        return 0;
    }
    return -1;
}

static void remove_file_if_present(const char *path)
{
    if (remove(path) != 0) {
        assert(errno == ENOENT);
    }
}

static void reset_layout(void)
{
    const char *session_path = STORAGE_MANAGER_OBJECTS_PATH "/OBJ_0001/sessions/S000001";
    char path[256];

    (void)snprintf(path, sizeof(path), "%s/session.json", session_path);
    remove_file_if_present(path);
    (void)snprintf(path, sizeof(path), "%s/session.json.bak", session_path);
    remove_file_if_present(path);
    (void)snprintf(path, sizeof(path), "%s/session.json.tmp", session_path);
    remove_file_if_present(path);
    (void)snprintf(path, sizeof(path), "%s/samples.bin", session_path);
    remove_file_if_present(path);

    (void)rmdir(session_path);
    (void)rmdir(STORAGE_MANAGER_OBJECTS_PATH "/OBJ_0001/sessions");
    (void)rmdir(STORAGE_MANAGER_OBJECTS_PATH "/OBJ_0001");
    (void)rmdir(STORAGE_MANAGER_OBJECTS_PATH);
    (void)rmdir(STORAGE_MANAGER_ROOT_PATH);
    (void)rmdir(STORAGE_MANAGER_MOUNT_POINT);
}

static void make_layout(void)
{
    reset_layout();
    assert(make_directory(STORAGE_MANAGER_MOUNT_POINT) == 0);
    assert(make_directory(STORAGE_MANAGER_ROOT_PATH) == 0);
    assert(make_directory(STORAGE_MANAGER_OBJECTS_PATH) == 0);
    assert(make_directory(STORAGE_MANAGER_OBJECTS_PATH "/OBJ_0001") == 0);
    assert(make_directory(STORAGE_MANAGER_OBJECTS_PATH "/OBJ_0001/sessions") == 0);
    assert(make_directory(STORAGE_MANAGER_OBJECTS_PATH "/OBJ_0001/sessions/S000001") == 0);
}

static void reset_fakes(void)
{
    memset(&fake_live_snapshot, 0, sizeof(fake_live_snapshot));
    fake_terminal_present = false;
    fake_terminal_status = SEISMIC_RECORDER_SESSION_UNKNOWN;
    fake_metadata_write_calls = 0U;
    memset(&fake_last_metadata_snapshot, 0, sizeof(fake_last_metadata_snapshot));
    memset(&fake_last_participation, 0, sizeof(fake_last_participation));
    fake_last_metadata_status[0] = '\0';
    fake_storage_begin_calls = 0U;
    fake_storage_end_calls = 0U;
}

esp_err_t storage_manager_operation_begin(void)
{
    ++fake_storage_begin_calls;
    return ESP_OK;
}

void storage_manager_operation_end(void)
{
    ++fake_storage_end_calls;
}

esp_err_t object_store_get_profile(const char *object_id, object_store_profile_t *profile)
{
    if (object_id == NULL || profile == NULL || strcmp(object_id, "OBJ_0001") != 0) {
        return ESP_ERR_INVALID_ARG;
    }

    memset(profile, 0, sizeof(*profile));
    snprintf(profile->summary.id, sizeof(profile->summary.id), "%s", object_id);
    snprintf(profile->summary.name, sizeof(profile->summary.name), "Recovery test");
    return ESP_OK;
}

esp_err_t seismic_recorder_get_snapshot(seismic_recorder_snapshot_t *snapshot)
{
    if (snapshot == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    *snapshot = fake_live_snapshot;
    return ESP_OK;
}

esp_err_t seismic_recorder_fs_build_session_path(
    const char *object_id,
    const char *session_id,
    char *path,
    size_t path_size
)
{
    if (object_id == NULL || session_id == NULL || path == NULL || path_size == 0U) {
        return ESP_ERR_INVALID_ARG;
    }

    const int written = snprintf(
        path,
        path_size,
        "%s/%s/sessions/%s",
        STORAGE_MANAGER_OBJECTS_PATH,
        object_id,
        session_id
    );
    return written < 0 || written >= (int)path_size ? ESP_ERR_INVALID_SIZE : ESP_OK;
}

static void fill_fake_terminal_summary(
    const char *session_id,
    seismic_recorder_session_summary_t *summary
)
{
    memset(summary, 0, sizeof(*summary));
    snprintf(summary->session_id, sizeof(summary->session_id), "%s", session_id);
    snprintf(summary->source_name, sizeof(summary->source_name), "AD7606");
    summary->status = fake_terminal_status;
    summary->complete = fake_terminal_status == SEISMIC_RECORDER_SESSION_COMPLETE;
    summary->readable = fake_terminal_status != SEISMIC_RECORDER_SESSION_UNKNOWN;
    summary->recovered = fake_terminal_status == SEISMIC_RECORDER_SESSION_RECOVERED_ERROR;
    summary->sample_rate_hz = 500U;
    summary->channel_count = SEISMIC_CHANNEL_COUNT;
    summary->samples_written = fake_last_metadata_snapshot.samples_written;
    summary->dropped_frames_available = !summary->recovered;
    summary->recording_ms_available = !summary->recovered;
}

esp_err_t seismic_recorder_json_read_summary(
    const char *object_id,
    const char *session_id,
    seismic_recorder_session_summary_t *summary
)
{
    if (
        object_id == NULL ||
        session_id == NULL ||
        summary == NULL ||
        strcmp(object_id, "OBJ_0001") != 0 ||
        strcmp(session_id, "S000001") != 0
    ) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!fake_terminal_present) {
        return ESP_ERR_INVALID_RESPONSE;
    }

    fill_fake_terminal_summary(session_id, summary);
    return ESP_OK;
}

esp_err_t seismic_recorder_json_read_summary_known_present(
    const char *object_id,
    const char *session_id,
    seismic_recorder_session_summary_t *summary
)
{
    return seismic_recorder_json_read_summary(object_id, session_id, summary);
}

esp_err_t seismic_recorder_json_write_metadata(
    const object_store_profile_t *profile,
    const seismic_recorder_snapshot_t *snapshot,
    const char *status,
    const seismic_recorder_session_participation_t *participation
)
{
    assert(profile != NULL);
    assert(snapshot != NULL);
    assert(status != NULL);
    assert(participation != NULL);
    ++fake_metadata_write_calls;
    fake_last_metadata_snapshot = *snapshot;
    fake_last_participation = *participation;
    snprintf(fake_last_metadata_status, sizeof(fake_last_metadata_status), "%s", status);
    fake_terminal_present = true;
    fake_terminal_status = strcmp(status, "recovered_error") == 0
        ? SEISMIC_RECORDER_SESSION_RECOVERED_ERROR
        : strcmp(status, "complete") == 0
            ? SEISMIC_RECORDER_SESSION_COMPLETE
            : SEISMIC_RECORDER_SESSION_ERROR;
    return ESP_OK;
}

static bool fail_recovery_candidate_malloc;

static void *recovery_test_malloc(size_t size)
{
    if (fail_recovery_candidate_malloc) {
        fail_recovery_candidate_malloc = false;
        return NULL;
    }
    return malloc(size);
}


extern int cJSON_stub_fail_alloc_countdown;

/* When set, opening any session.json* candidate fails with this errno. */
static int fail_candidate_open_errno;

static FILE *recovery_test_fopen(const char *path, const char *mode)
{
    if (fail_candidate_open_errno != 0 && strstr(path, "session.json") != NULL) {
        errno = fail_candidate_open_errno;
        return NULL;
    }
    return fopen(path, mode);
}

#if PB2_TEST_LARGE_FILES
/* Real sparse files behind the host's 64-bit API. The narrow stat/tell
 * boundary still fails like ESP-IDF newlib on oversized files. */
static int pb2_test_stat32(const char *path, struct stat *info)
{
    host_file_stat_t full;
    if (host_file_stat(path, &full) != 0) return -1;
    if (full.st_size > INT32_MAX) {
        errno = EOVERFLOW;
        return -1;
    }
    return stat(path, info);
}

static long pb2_test_tell32(FILE *file)
{
    const int64_t position = host_file_tell(file);
    if (position > INT32_MAX) {
        errno = EOVERFLOW;
        return -1;
    }
    return (long)position;
}

int pb2_remote_fs_is_directory(const char *path, bool *is_dir)
{
    host_file_stat_t info;
    if (host_file_stat(path, &info) != 0) return -1;
    *is_dir = S_ISDIR(info.st_mode);
    return 0;
}

int pb2_remote_fs_file_size(const char *path, uint64_t *size)
{
    host_file_stat_t info;
    if (host_file_stat(path, &info) != 0) return -1;
    *size = (uint64_t)info.st_size;
    return 0;
}

ssize_t pb2_remote_fs_read_at(const char *path, uint64_t offset, void *data, size_t size)
{
    const int fd = host_file_open(path, O_RDONLY);
    if (fd < 0) return -1;
    const ssize_t n = host_file_read_at(fd, data, size, (int64_t)offset);
    assert(host_file_close(fd) == 0);
    return n;
}

ssize_t pb2_remote_fs_write_at(const char *path, uint64_t offset, const void *data, size_t size)
{
    const int fd = host_file_open(path, O_WRONLY);
    if (fd < 0) return -1;
    const ssize_t n = host_file_write_at(fd, data, size, (int64_t)offset);
    assert(host_file_close(fd) == 0);
    return n;
}

int pb2_remote_fs_resize(const char *path, uint64_t size)
{
    const int fd = host_file_open(path, O_WRONLY);
    if (fd < 0) return -1;
    const int result = host_file_resize(fd, (int64_t)size) == 0 && host_file_sync(fd) == 0 ? 0 : -1;
    assert(host_file_close(fd) == 0);
    return result;
}

void vTaskDelay(TickType_t delay) { assert(delay != 0); }

#define ftell(file) pb2_test_tell32(file)
#endif

#define malloc recovery_test_malloc
#include "../seismic_recorder_samples.c"
#define fopen recovery_test_fopen
#include "../seismic_recorder_recovery.c"
#undef fopen
#undef malloc

#if PB2_TEST_LARGE_FILES
#undef ftell
#define TAG TREE_TEST_TAG
#define stat(path, info) pb2_test_stat32(path, info)
#include "../../storage_manager/storage_manager_tree.c"
#undef stat
#undef TAG
#endif

static size_t read_file_bytes(const char *path, unsigned char *buffer, size_t capacity)
{
    FILE *file = fopen(path, "rb");
    assert(file != NULL);
    const size_t count = fread(buffer, 1U, capacity, file);
    assert(ferror(file) == 0);
    assert(fgetc(file) == EOF);
    assert(ferror(file) == 0);
    assert(fclose(file) == 0);
    return count;
}

static void write_candidate(const char *file_name, const char *text)
{
    char path[256];
    assert(
        snprintf(
            path,
            sizeof(path),
            "%s/OBJ_0001/sessions/S000001/%s",
            STORAGE_MANAGER_OBJECTS_PATH,
            file_name
        ) < (int)sizeof(path)
    );
    FILE *file = fopen(path, "wb");
    assert(file != NULL);
    assert(fputs(text, file) >= 0);
    assert(fclose(file) == 0);
}

static const char *valid_recording_metadata(void)
{
    return
        "{\"schema_version\":1,"
        "\"object_id\":\"OBJ_0001\","
        "\"session_id\":\"S000001\","
        "\"status\":\"recording\","
        "\"source\":\"AD7606\","
        "\"sample_rate_hz\":500,"
        "\"channel_count\":4}";
}


esp_err_t seismic_recorder_json_parse_participation_text(
    const char *json,
    seismic_recorder_session_participation_t *participation
)
{
    if (json == NULL || participation == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(participation, 0, sizeof(*participation));
    if (strstr(json, "\"schema_version\":2") != NULL) {
        participation->pods[0] = (seismic_recorder_pod_participation_t) {
            .assigned = true,
            .node_id_known = true,
            .node_id = 73U,
            .hardware_id_length = 2U,
            .hardware_id = {0xABU, 0xCDU},
            .position_source = SEISMIC_RECORDER_POSITION_SOURCE_CHANNEL_SOUNDING,
        };
    }
    return ESP_OK;
}


static const char *valid_recording_metadata_v2(void)
{
    return
        "{\"schema_version\":2,"
        "\"object_id\":\"OBJ_0001\","
        "\"session_id\":\"S000001\","
        "\"status\":\"recording\","
        "\"source\":\"AD7606\","
        "\"sample_rate_hz\":500,"
        "\"channel_count\":4}";
}


static const char *unsupported_recording_metadata_v3(void)
{
    return
        "{\"schema_version\":3,"
        "\"object_id\":\"OBJ_0001\","
        "\"session_id\":\"S000001\","
        "\"status\":\"recording\","
        "\"source\":\"AD7606\","
        "\"sample_rate_hz\":500,"
        "\"channel_count\":4}";
}

static uint64_t samples_file_size(void)
{
    char path[256];
    assert(
        snprintf(
            path,
            sizeof(path),
            "%s/OBJ_0001/sessions/S000001/samples.bin",
            STORAGE_MANAGER_OBJECTS_PATH
        ) < (int)sizeof(path)
    );
    struct stat info;
    assert(stat(path, &info) == 0);
    return (uint64_t)info.st_size;
}

static void write_raw(
    size_t full_frames,
    size_t trailing_bytes,
    raw_header_variant_t variant
)
{
    char path[256];
    assert(
        snprintf(
            path,
            sizeof(path),
            "%s/OBJ_0001/sessions/S000001/samples.bin",
            STORAGE_MANAGER_OBJECTS_PATH
        ) < (int)sizeof(path)
    );

    FILE *file = fopen(path, "wb");
    assert(file != NULL);

    seismic_recorder_binary_header_t header = {
        .magic = {'G', 'E', 'O', 'S', 'E', 'I', 'S', '1'},
        .version = SEISMIC_RECORDER_BINARY_VERSION,
        .channel_count = SEISMIC_CHANNEL_COUNT,
        .sample_rate_hz = 500U,
        .frame_size_bytes = sizeof(seismic_frame_t),
        .reserved = 0U,
    };

    if (variant == RAW_HEADER_BAD_MAGIC) header.magic[0] = 'X';
    if (variant == RAW_HEADER_BAD_VERSION) ++header.version;
    if (variant == RAW_HEADER_BAD_CHANNEL_COUNT) --header.channel_count;
    if (variant == RAW_HEADER_BAD_FRAME_SIZE) ++header.frame_size_bytes;

    assert(fwrite(&header, sizeof(header), 1U, file) == 1U);

    for (size_t index = 0U; index < full_frames; ++index) {
        seismic_frame_t frame = {
            .timestamp_us = (int64_t)(1000U + index * 2000U),
            .channel_uv = {(float)index, 2.0f, 3.0f, 4.0f},
        };
        assert(fwrite(&frame, sizeof(frame), 1U, file) == 1U);
    }

    const unsigned char tail[16] = {0xA5U};
    assert(trailing_bytes <= sizeof(tail));
    if (trailing_bytes > 0U) {
        assert(fwrite(tail, 1U, trailing_bytes, file) == trailing_bytes);
    }
    assert(fflush(file) == 0);
    assert(fclose(file) == 0);
}

static void assert_recovered(size_t expected_frames)
{
    size_t recovered = 99U;
    assert(
        seismic_recorder_recover_object_sessions(
            "OBJ_0001",
            NULL,
            NULL,
            &recovered
        ) == ESP_OK
    );
    assert(recovered == 1U);
    assert(fake_metadata_write_calls == 1U);
    assert(strcmp(fake_last_metadata_status, "recovered_error") == 0);
    assert(fake_last_metadata_snapshot.samples_written == expected_frames);
    assert(fake_last_metadata_snapshot.cadence.available == false);
    assert(fake_terminal_status == SEISMIC_RECORDER_SESSION_RECOVERED_ERROR);
    assert(fake_storage_begin_calls == fake_storage_end_calls);
}

static void test_bounded_source_name_copy(void)
{
    char long_source[501];
    memset(long_source, 'N', sizeof(long_source) - 1U);
    long_source[sizeof(long_source) - 1U] = '\0';

    char long_object_id[501];
    memset(long_object_id, 'O', sizeof(long_object_id) - 1U);
    long_object_id[sizeof(long_object_id) - 1U] = '\0';
    char long_session_id[501];
    memset(long_session_id, 'S', sizeof(long_session_id) - 1U);
    long_session_id[sizeof(long_session_id) - 1U] = '\0';

    seismic_recorder_snapshot_t snapshot = {0};
    seismic_recorder_recovery_copy_string(
        snapshot.object_id,
        sizeof(snapshot.object_id),
        long_object_id
    );
    seismic_recorder_recovery_copy_string(
        snapshot.session_id,
        sizeof(snapshot.session_id),
        long_session_id
    );
    assert(memcmp(
        snapshot.object_id,
        long_object_id,
        sizeof(snapshot.object_id) - 1U
    ) == 0);
    assert(snapshot.object_id[sizeof(snapshot.object_id) - 1U] == '\0');
    assert(memcmp(
        snapshot.session_id,
        long_session_id,
        sizeof(snapshot.session_id) - 1U
    ) == 0);
    assert(snapshot.session_id[sizeof(snapshot.session_id) - 1U] == '\0');

    char destination[16];
    seismic_recorder_recovery_copy_string(
        destination,
        sizeof(destination),
        long_source
    );
    assert(memcmp(destination, long_source, sizeof(destination) - 1U) == 0);
    assert(destination[sizeof(destination) - 1U] == '\0');

    seismic_recorder_recovery_copy_string(
        destination,
        sizeof(destination),
        "AD7606"
    );
    assert(strcmp(destination, "AD7606") == 0);

    seismic_recorder_recovery_copy_string(destination, sizeof(destination), "");
    assert(destination[0] == '\0');
}


static void test_partial_tail_salvage_and_idempotence(void)
{
    make_layout();
    reset_fakes();
    write_candidate("session.json", valid_recording_metadata());
    write_raw(2U, 7U, RAW_HEADER_VALID);

    const uint64_t expected = sizeof(seismic_recorder_binary_header_t) + 2U * sizeof(seismic_frame_t);
    assert(samples_file_size() == expected + 7U);
    assert_recovered(2U);
    assert(samples_file_size() == expected);

    size_t recovered = 99U;
    assert(seismic_recorder_recover_object_sessions("OBJ_0001", NULL, NULL, &recovered) == ESP_OK);
    assert(recovered == 0U);
    assert(fake_metadata_write_calls == 1U);
    assert(samples_file_size() == expected);
    reset_layout();
}


static void test_v2_metadata_is_recovered_and_v3_is_rejected(void)
{
    make_layout();
    reset_fakes();
    write_candidate("session.json", valid_recording_metadata_v2());
    write_raw(1U, 0U, RAW_HEADER_VALID);
    assert_recovered(1U);
    assert(fake_last_participation.pods[0].assigned);
    assert(fake_last_participation.pods[0].node_id_known);
    assert(fake_last_participation.pods[0].node_id == 73U);
    assert(fake_last_participation.pods[0].hardware_id_length == 2U);
    assert(fake_last_participation.pods[0].hardware_id[0] == 0xABU);
    assert(fake_last_participation.pods[0].hardware_id[1] == 0xCDU);
    assert(fake_last_participation.pods[0].position_source == SEISMIC_RECORDER_POSITION_SOURCE_CHANNEL_SOUNDING);
    reset_layout();

    make_layout();
    reset_fakes();
    write_candidate("session.json", unsupported_recording_metadata_v3());
    write_raw(1U, 0U, RAW_HEADER_VALID);
    const uint64_t original_size = samples_file_size();
    size_t recovered = 99U;
    assert(seismic_recorder_recover_object_sessions("OBJ_0001", NULL, NULL, &recovered) == ESP_OK);
    assert(recovered == 0U);
    assert(fake_metadata_write_calls == 0U);
    assert(samples_file_size() == original_size);
    assert(fake_storage_begin_calls == fake_storage_end_calls);
    reset_layout();
}

static void test_backup_and_temp_candidates(void)
{
    make_layout();
    reset_fakes();
    write_candidate("session.json", "{broken");
    write_candidate("session.json.bak", valid_recording_metadata());
    write_raw(1U, 0U, RAW_HEADER_VALID);
    assert_recovered(1U);
    reset_layout();

    make_layout();
    reset_fakes();
    write_candidate("session.json", "{broken");
    write_candidate("session.json.bak", "{also-broken");
    write_candidate("session.json.tmp", valid_recording_metadata());
    write_raw(3U, 0U, RAW_HEADER_VALID);
    assert_recovered(3U);
    reset_layout();
}

static void test_header_only_recovers_zero_frames(void)
{
    make_layout();
    reset_fakes();
    write_candidate("session.json", valid_recording_metadata());
    write_raw(0U, 0U, RAW_HEADER_VALID);
    assert_recovered(0U);
    assert(samples_file_size() == sizeof(seismic_recorder_binary_header_t));
    reset_layout();
}

static void test_invalid_headers_fail_closed(void)
{
    const raw_header_variant_t invalid[] = {
        RAW_HEADER_BAD_MAGIC,
        RAW_HEADER_BAD_VERSION,
        RAW_HEADER_BAD_CHANNEL_COUNT,
        RAW_HEADER_BAD_FRAME_SIZE,
    };

    for (size_t index = 0U; index < sizeof(invalid) / sizeof(invalid[0]); ++index) {
        make_layout();
        reset_fakes();
        write_candidate("session.json", valid_recording_metadata());
        write_raw(2U, 5U, invalid[index]);
        const uint64_t original_size = samples_file_size();

        size_t recovered = 99U;
        assert(seismic_recorder_recover_object_sessions("OBJ_0001", NULL, NULL, &recovered) == ESP_OK);
        assert(recovered == 0U);
        assert(fake_metadata_write_calls == 0U);
        assert(samples_file_size() == original_size);
        assert(fake_storage_begin_calls == fake_storage_end_calls);
        reset_layout();
    }
}

static void test_live_and_existing_terminal_sessions_are_authoritative(void)
{
    make_layout();
    reset_fakes();
    write_candidate("session.json", valid_recording_metadata());
    write_raw(2U, 9U, RAW_HEADER_VALID);
    const uint64_t original_size = samples_file_size();

    fake_live_snapshot.running = true;
    snprintf(fake_live_snapshot.object_id, sizeof(fake_live_snapshot.object_id), "OBJ_0001");
    snprintf(fake_live_snapshot.session_id, sizeof(fake_live_snapshot.session_id), "S000001");

    size_t recovered = 99U;
    assert(seismic_recorder_recover_object_sessions("OBJ_0001", NULL, NULL, &recovered) == ESP_OK);
    assert(recovered == 0U);
    assert(fake_metadata_write_calls == 0U);
    assert(samples_file_size() == original_size);
    reset_layout();

    make_layout();
    reset_fakes();
    write_candidate("session.json", valid_recording_metadata());
    write_raw(2U, 3U, RAW_HEADER_VALID);
    const uint64_t terminal_original_size = samples_file_size();
    fake_terminal_present = true;
    fake_terminal_status = SEISMIC_RECORDER_SESSION_ERROR;
    fake_last_metadata_snapshot.samples_written = 1U;

    recovered = 99U;
    assert(seismic_recorder_recover_object_sessions("OBJ_0001", NULL, NULL, &recovered) == ESP_OK);
    assert(recovered == 0U);
    assert(fake_metadata_write_calls == 0U);
    assert(samples_file_size() == terminal_original_size);
    reset_layout();
}

static bool stop_immediately(void *context)
{
    unsigned *calls = (unsigned *)context;
    ++(*calls);
    return true;
}

static void test_cooperative_stop_does_not_touch_session(void)
{
    make_layout();
    reset_fakes();
    write_candidate("session.json", valid_recording_metadata());
    write_raw(2U, 7U, RAW_HEADER_VALID);
    const uint64_t original_size = samples_file_size();
    unsigned stop_calls = 0U;
    size_t recovered = 99U;

    assert(
        seismic_recorder_recover_object_sessions(
            "OBJ_0001",
            stop_immediately,
            &stop_calls,
            &recovered
        ) == ESP_OK
    );
    assert(stop_calls == 1U);
    assert(recovered == 0U);
    assert(fake_metadata_write_calls == 0U);
    assert(samples_file_size() == original_size);
    reset_layout();
}

static void test_candidate_allocation_failure_leaves_files_untouched(void)
{
    make_layout();
    reset_fakes();
    write_candidate("session.json", valid_recording_metadata());
    write_raw(2U, 7U, RAW_HEADER_VALID);

    char metadata_path[256];
    char samples_path[256];
    assert(snprintf(
        metadata_path,
        sizeof(metadata_path),
        "%s/OBJ_0001/sessions/S000001/session.json",
        STORAGE_MANAGER_OBJECTS_PATH
    ) < (int)sizeof(metadata_path));
    assert(snprintf(
        samples_path,
        sizeof(samples_path),
        "%s/OBJ_0001/sessions/S000001/samples.bin",
        STORAGE_MANAGER_OBJECTS_PATH
    ) < (int)sizeof(samples_path));

    unsigned char metadata_before[256];
    unsigned char samples_before[128];
    const size_t metadata_size = read_file_bytes(
        metadata_path,
        metadata_before,
        sizeof(metadata_before)
    );
    const size_t samples_size = read_file_bytes(
        samples_path,
        samples_before,
        sizeof(samples_before)
    );
    size_t recovered = 99U;
    fail_recovery_candidate_malloc = true;
    assert(
        seismic_recorder_recover_object_sessions(
            "OBJ_0001",
            NULL,
            NULL,
            &recovered
        ) == ESP_ERR_NO_MEM
    );
    assert(!fail_recovery_candidate_malloc);
    assert(recovered == 0U);
    assert(fake_metadata_write_calls == 0U);

    unsigned char metadata_after[sizeof(metadata_before)];
    unsigned char samples_after[sizeof(samples_before)];
    assert(read_file_bytes(metadata_path, metadata_after, sizeof(metadata_after)) == metadata_size);
    assert(read_file_bytes(samples_path, samples_after, sizeof(samples_after)) == samples_size);
    assert(memcmp(metadata_after, metadata_before, metadata_size) == 0);
    assert(memcmp(samples_after, samples_before, samples_size) == 0);
    reset_layout();
}

static void snapshot_session_files(
    unsigned char *metadata,
    size_t *metadata_size,
    unsigned char *samples,
    size_t *samples_size
)
{
    char path[256];
    assert(snprintf(path, sizeof(path), "%s/OBJ_0001/sessions/S000001/session.json",
        STORAGE_MANAGER_OBJECTS_PATH) < (int)sizeof(path));
    *metadata_size = read_file_bytes(path, metadata, 512U);
    assert(snprintf(path, sizeof(path), "%s/OBJ_0001/sessions/S000001/samples.bin",
        STORAGE_MANAGER_OBJECTS_PATH) < (int)sizeof(path));
    *samples_size = read_file_bytes(path, samples, 128U);
}

static void test_metadata_exactly_at_buffer_limit_is_accepted(void)
{
    static char padded[SEISMIC_RECORDER_METADATA_BUFFER_SIZE + 1U];
    const char *json = valid_recording_metadata();
    const size_t json_length = strlen(json);
    assert(json_length < SEISMIC_RECORDER_METADATA_BUFFER_SIZE - 1U);
    memcpy(padded, json, json_length);
    memset(padded + json_length, ' ', SEISMIC_RECORDER_METADATA_BUFFER_SIZE - 1U - json_length);
    padded[SEISMIC_RECORDER_METADATA_BUFFER_SIZE - 1U] = '\0';

    make_layout();
    reset_fakes();
    write_candidate("session.json", padded);
    write_raw(1U, 0U, RAW_HEADER_VALID);
    assert_recovered(1U);
    reset_layout();

    /* One byte more is genuinely too large and stays fail-closed. */
    padded[SEISMIC_RECORDER_METADATA_BUFFER_SIZE - 1U] = ' ';
    padded[SEISMIC_RECORDER_METADATA_BUFFER_SIZE] = '\0';
    make_layout();
    reset_fakes();
    write_candidate("session.json", padded);
    write_raw(1U, 0U, RAW_HEADER_VALID);
    size_t recovered = 99U;
    assert(seismic_recorder_recover_object_sessions("OBJ_0001", NULL, NULL, &recovered) == ESP_OK);
    assert(recovered == 0U);
    assert(fake_metadata_write_calls == 0U);
    reset_layout();
}

static void test_candidate_read_error_is_operational_not_corruption(void)
{
    unsigned char metadata_before[512];
    unsigned char samples_before[128];
    size_t metadata_size = 0U;
    size_t samples_size = 0U;

    /* Valid primary, no fallback: the I/O error must surface unchanged. */
    make_layout();
    reset_fakes();
    write_candidate("session.json", valid_recording_metadata());
    write_raw(2U, 0U, RAW_HEADER_VALID);
    snapshot_session_files(metadata_before, &metadata_size, samples_before, &samples_size);
    size_t recovered = 99U;
    fail_candidate_open_errno = EIO;
    const esp_err_t err = seismic_recorder_recover_object_sessions(
        "OBJ_0001", NULL, NULL, &recovered);
    fail_candidate_open_errno = 0;
    assert(err == ESP_FAIL);
    assert(recovered == 0U);
    assert(fake_metadata_write_calls == 0U);
    unsigned char metadata_after[512];
    unsigned char samples_after[128];
    size_t metadata_after_size = 0U;
    size_t samples_after_size = 0U;
    snapshot_session_files(metadata_after, &metadata_after_size, samples_after, &samples_after_size);
    assert(metadata_after_size == metadata_size && samples_after_size == samples_size);
    assert(memcmp(metadata_after, metadata_before, metadata_size) == 0);
    assert(memcmp(samples_after, samples_before, samples_size) == 0);
    assert(fake_storage_begin_calls == fake_storage_end_calls);
    reset_layout();

    /* An unreadable primary must not fall back to an older .bak snapshot. */
    make_layout();
    reset_fakes();
    write_candidate("session.json", valid_recording_metadata());
    write_candidate("session.json.bak", valid_recording_metadata());
    write_raw(2U, 0U, RAW_HEADER_VALID);
    recovered = 99U;
    fail_candidate_open_errno = EIO;
    assert(seismic_recorder_recover_object_sessions("OBJ_0001", NULL, NULL, &recovered) == ESP_FAIL);
    fail_candidate_open_errno = 0;
    assert(recovered == 0U);
    assert(fake_metadata_write_calls == 0U);
    reset_layout();
}

static void test_candidate_parse_oom_is_operational_not_corruption(void)
{
    make_layout();
    reset_fakes();
    write_candidate("session.json", valid_recording_metadata());
    write_raw(2U, 0U, RAW_HEADER_VALID);
    size_t recovered = 99U;
    cJSON_stub_fail_alloc_countdown = 0;
    const esp_err_t err = seismic_recorder_recover_object_sessions(
        "OBJ_0001", NULL, NULL, &recovered);
    cJSON_stub_fail_alloc_countdown = -1;
    assert(err == ESP_ERR_NO_MEM);
    assert(recovered == 0U);
    assert(fake_metadata_write_calls == 0U);
    reset_layout();

    /* After memory returns, the very same session is recovered. */
    make_layout();
    reset_fakes();
    write_candidate("session.json", valid_recording_metadata());
    write_raw(2U, 0U, RAW_HEADER_VALID);
    assert_recovered(2U);
    reset_layout();
}

#if PB2_TEST_LARGE_FILES
static void make_large_sparse_v1(uint64_t frames)
{
    write_raw(0U, 0U, RAW_HEADER_VALID);
    const char *path = STORAGE_MANAGER_OBJECTS_PATH "/OBJ_0001/sessions/S000001/samples.bin";
    const uint64_t valid_bytes = sizeof(seismic_recorder_binary_header_t) + frames * sizeof(seismic_frame_t);
    const int fd = host_file_open(path, O_WRONLY);
    assert(fd >= 0);
    assert(host_file_mark_sparse(fd));
    assert(host_file_write_at(fd, "torn", 4, (int64_t)valid_bytes) == 4);
    assert(host_file_close(fd) == 0);
    host_file_stat_t full;
    assert(host_file_stat(path, &full) == 0 && (uint64_t)full.st_size == valid_bytes + 4);
    assert(host_file_stayed_sparse(path, 2U));
    struct stat narrow;
    assert(pb2_test_stat32(path, &narrow) == -1 && errno == EOVERFLOW);
    FILE *file = fopen(path, "rb");
    assert(file != NULL && host_file_seek(file, 0, SEEK_END) == 0);
    assert(pb2_test_tell32(file) == -1 && errno == EOVERFLOW);
    assert(fclose(file) == 0);
}

static void test_large_sparse_recovery(void)
{
    make_layout();
    reset_fakes();
    write_candidate("session.json", valid_recording_metadata());
    const uint64_t frames = (UINT64_C(4) << 30) / sizeof(seismic_frame_t) + 10;
    make_large_sparse_v1(frames);
    assert_recovered(frames);
    host_file_stat_t info;
    assert(host_file_stat(STORAGE_MANAGER_OBJECTS_PATH "/OBJ_0001/sessions/S000001/samples.bin", &info) == 0);
    assert((uint64_t)info.st_size == sizeof(seismic_recorder_binary_header_t) + frames * sizeof(seismic_frame_t));
    reset_layout();
}

static void test_large_sparse_recursive_delete(void)
{
    make_layout();
    reset_fakes();
    make_large_sparse_v1((UINT64_C(4) << 30) / sizeof(seismic_frame_t) + 10);
    assert(storage_manager_remove_tree(STORAGE_MANAGER_OBJECTS_PATH "/OBJ_0001") == ESP_OK);
    assert(fake_storage_begin_calls == 1 && fake_storage_end_calls == 1);
    struct stat info;
    assert(stat(STORAGE_MANAGER_OBJECTS_PATH "/OBJ_0001", &info) == -1 && errno == ENOENT);
    reset_layout();
}
#endif

int main(void)
{
#if PB2_TEST_LARGE_FILES
#if PB2_TEST_LARGE_FILES == 1
    (void)test_large_sparse_recursive_delete;
    test_large_sparse_recovery();
#else
    (void)test_large_sparse_recovery;
    test_large_sparse_recursive_delete();
#endif
#endif
    test_bounded_source_name_copy();
    test_partial_tail_salvage_and_idempotence();
    test_v2_metadata_is_recovered_and_v3_is_rejected();
    test_backup_and_temp_candidates();
    test_header_only_recovers_zero_frames();
    test_invalid_headers_fail_closed();
    test_live_and_existing_terminal_sessions_are_authoritative();
    test_cooperative_stop_does_not_touch_session();
    test_candidate_allocation_failure_leaves_files_untouched();
    test_metadata_exactly_at_buffer_limit_is_accepted();
    test_candidate_read_error_is_operational_not_corruption();
    test_candidate_parse_oom_is_operational_not_corruption();
    puts("seismic_recorder_recovery_test: PASS");
    return 0;
}

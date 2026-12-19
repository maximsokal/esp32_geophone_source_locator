/* Order, stop and failure behaviour of the archive recovery pass. */
#include <assert.h>
#include <dirent.h>
#include <stdio.h>
#include <string.h>

#include "object_recovery.h"
#include "object_recovery_internal.h"
#include "seismic_recorder.h"
#include "storage_manager.h"

static const char *const *s_names;
static size_t s_name_count, s_next_name;
static char s_trace[512];
static const char *s_remove_id, *s_fail_check, *s_fail_sessions, *s_marker;
static int s_held, s_stop_after = -1, s_checked;
static esp_err_t s_marker_error;

struct fake_dir { int open; } s_dir;
DIR *opendir(const char *path) { (void)path; assert(s_held == 1); s_next_name = 0U; return &s_dir; }
struct dirent *readdir(DIR *d)
{
    (void)d;
    static struct dirent entry;
    if (s_next_name == s_name_count) return NULL;
    snprintf(entry.d_name, sizeof(entry.d_name), "%s", s_names[s_next_name++]);
    return &entry;
}
int closedir(DIR *d) { (void)d; return 0; }

esp_err_t storage_manager_operation_begin(void) { ++s_held; return ESP_OK; }
void storage_manager_operation_end(void) { assert(s_held > 0); --s_held; }
esp_err_t storage_manager_read_text(const char *path, char *buffer, size_t size)
{
    (void)path;
    if (s_marker_error != ESP_OK) return s_marker_error;
    snprintf(buffer, size, "%s", s_marker);
    return ESP_OK;
}
int64_t esp_timer_get_time(void) { return 0; }
void object_recovery_test_log(const char *format, ...) { (void)format; }

static void trace(const char *what, const char *id)
{
    const size_t used = strlen(s_trace);
    snprintf(s_trace + used, sizeof(s_trace) - used, "%s:%s ", what, id + 4);
}

static esp_err_t check(const char *what, const char *id, bool *removed)
{
    assert(s_held == 1);
    ++s_checked;
    trace(what, id);
    *removed = s_remove_id && strcmp(id, s_remove_id) == 0;
    return s_fail_check && strcmp(id, s_fail_check) == 0 ? ESP_FAIL : ESP_OK;
}
esp_err_t object_recovery_check_one(const char *id, bool *r) { return check("sync", id, r); }
esp_err_t object_recovery_check_one_background(const char *id, bool *r) { return check("bg", id, r); }
esp_err_t object_recovery_check_one_boot(const char *id, bool *r) { return check("boot", id, r); }
esp_err_t object_recovery_migrate_legacy_scan(const char *id) { trace("scan", id); return ESP_OK; }
esp_err_t seismic_recorder_recover_object_sessions(const char *id,
    seismic_recorder_recovery_stop_requested_fn stop, void *context, size_t *count)
{
    assert(s_held == 0);                 /* sessions take storage in their own bounded windows */
    (void)stop; (void)context;
    if (count) *count = 0U;
    trace("rec", id);
    return s_fail_sessions && strcmp(id, s_fail_sessions) == 0 ? ESP_ERR_NO_MEM : ESP_OK;
}

static bool stop_requested(void *context) { (void)context; return s_stop_after >= 0 && s_checked >= s_stop_after; }

static const char *const NAMES[] = {"OBJ_0003", ".", "..", "OBJ_0001", "OBJ_00012", "notes.txt", "OBJ_0002"};

static void reset(void)
{
    s_names = NAMES;
    s_name_count = sizeof(NAMES) / sizeof(NAMES[0]);
    s_trace[0] = '\0';
    s_remove_id = s_fail_check = s_fail_sessions = NULL;
    s_stop_after = -1;
    s_checked = 0;
    s_marker_error = ESP_OK;
}

static void expect(const char *trace_text)
{
    if (strcmp(s_trace, trace_text) != 0) { printf("trace '%s'\nwanted '%s'\n", s_trace, trace_text); fflush(stdout); }
    assert(strcmp(s_trace, trace_text) == 0);
    assert(s_held == 0);
}

int main(void)
{
    reset();
    s_remove_id = "OBJ_0002";
    assert(object_recovery_run_cooperative(NULL, NULL, true) == ESP_OK);
    expect("bg:0001 rec:0001 scan:0001 bg:0002 bg:0003 rec:0003 scan:0003 ");

    reset();
    assert(object_recovery_run() == ESP_OK);
    expect("sync:0001 rec:0001 scan:0001 sync:0002 rec:0002 scan:0002 sync:0003 rec:0003 scan:0003 ");

    reset();
    s_stop_after = 1;
    assert(object_recovery_run_cooperative(stop_requested, NULL, false) == ESP_OK);
    expect("bg:0001 rec:0001 scan:0001 ");

    reset();
    s_fail_check = "OBJ_0002";
    assert(object_recovery_run_cooperative(NULL, NULL, false) == ESP_FAIL);
    expect("bg:0001 rec:0001 scan:0001 bg:0002 ");

    reset();
    s_fail_sessions = "OBJ_0001";
    assert(object_recovery_run_cooperative(NULL, NULL, false) == ESP_ERR_NO_MEM);
    expect("bg:0001 rec:0001 ");

    reset();
    s_marker = "OBJ_0002\r\n";
    assert(object_recovery_run_active() == ESP_OK);
    expect("boot:0002 ");

    reset();
    s_marker = "../../etc";
    assert(object_recovery_run_active() == ESP_OK);
    expect("");

    reset();
    s_marker_error = ESP_ERR_NOT_FOUND;
    assert(object_recovery_run_active() == ESP_OK);
    expect("");

    reset();
    s_marker_error = ESP_FAIL;
    assert(object_recovery_run_active() == ESP_FAIL);
    expect("");

    puts("PASS object_recovery_run");
    return 0;
}

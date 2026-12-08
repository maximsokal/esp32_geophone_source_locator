#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#ifdef _WIN32
#include <direct.h>
#define mkdir(path, mode) _mkdir(path)
#define rmdir _rmdir
#else
#include <unistd.h>
#endif

#include "object_store_internal.h"
#include "storage_manager.h"

#if PB2_TEST_DELETE_SCOPE_LARGE
#ifdef _MSC_VER
typedef ptrdiff_t ssize_t;
#endif
#include "pb2_remote_fs.h"
#define OBJECT_STORE_TEST_LARGE_SAMPLE STORAGE_MANAGER_OBJECTS_PATH "/OBJ_0001/sessions/S000001/samples.bin"
#define OBJECT_STORE_TEST_LARGE_BYTES (UINT64_C(5) * 1024U * 1024U * 1024U + 17U)

static int object_store_test_stat(const char *path, struct stat *info)
{
    if (strcmp(path, OBJECT_STORE_TEST_LARGE_SAMPLE) == 0) {
        errno = EOVERFLOW;
        return -1;
    }
    return stat(path, info);
}

int pb2_remote_fs_file_size(const char *path, uint64_t *size)
{
    if (strcmp(path, OBJECT_STORE_TEST_LARGE_SAMPLE) == 0) {
        *size = OBJECT_STORE_TEST_LARGE_BYTES;
        return 0;
    }
    struct stat info;
    if (stat(path, &info) != 0) return -1;
#ifdef _WIN32
    if ((info.st_mode & _S_IFMT) == _S_IFDIR) {
#else
    if (S_ISDIR(info.st_mode)) {
#endif
        errno = EISDIR;
        return -1;
    }
    *size = (uint64_t)info.st_size;
    return 0;
}
#endif

static unsigned remove_tree_calls;
static char removed_path[OBJECT_STORE_FS_PATH_SIZE];

static char active_id[OBJECT_STORE_ID_SIZE] = "OBJ_0001";
static esp_err_t metadata_validation_result = ESP_OK;
static esp_err_t active_save_result = ESP_OK;
static char activation_trace[32];
static size_t activation_trace_length;
static bool object_store_initialized = true;
static unsigned dir_entries_before_error;
static bool dir_read_error;

static struct dirent *object_store_test_readdir(DIR *directory)
{
    if (dir_read_error && dir_entries_before_error == 0U) {
        errno = EIO;
        return NULL;
    }
    struct dirent *entry = readdir(directory);
    if (dir_read_error && entry != NULL &&
        strcmp(entry->d_name, ".") != 0 && strcmp(entry->d_name, "..") != 0) {
        --dir_entries_before_error;
    }
    return entry;
}

static void activation_trace_push(char event)
{
    assert(activation_trace_length + 1U < sizeof(activation_trace));
    activation_trace[activation_trace_length++] = event;
    activation_trace[activation_trace_length] = '\0';
}

bool storage_manager_path_exists(const char *path)
{
    struct stat info;
    return path != NULL && stat(path, &info) == 0;
}

esp_err_t storage_manager_create_directory(const char *path)
{
    if (path == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    return mkdir(path, 0775) == 0 || errno == EEXIST ? ESP_OK : ESP_FAIL;
}

esp_err_t storage_manager_create_directory_exclusive(const char *path)
{
    if (path == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    errno = 0;
    if (mkdir(path, 0775) == 0) {
        return ESP_OK;
    }
    return errno == EEXIST ? ESP_ERR_INVALID_STATE : ESP_FAIL;
}

esp_err_t storage_manager_remove_tree(const char *path)
{
    ++remove_tree_calls;
    snprintf(removed_path, sizeof(removed_path), "%s", path != NULL ? path : "");
    return ESP_OK;
}

esp_err_t object_store_internal_begin_file_operation(void)
{
    activation_trace_push('B');
    return object_store_initialized ? ESP_OK : ESP_ERR_INVALID_STATE;
}

void object_store_internal_end_file_operation(void)
{
    activation_trace_push('E');
}

bool object_store_internal_is_initialized(void)
{
    return object_store_initialized;
}

esp_err_t object_store_internal_begin_state_operation(void)
{
    return ESP_OK;
}

void object_store_internal_end_state_operation(void)
{
}

esp_err_t object_store_json_read_name_locked(
    const char *object_id,
    char *name,
    size_t name_size
)
{
    activation_trace_push('V');
    if (metadata_validation_result != ESP_OK) {
        return metadata_validation_result;
    }
    (void)snprintf(name, name_size, "%s", object_id);
    return ESP_OK;
}

esp_err_t object_store_fs_save_active(const char *object_id)
{
    (void)object_id;
    activation_trace_push('A');
    return active_save_result;
}

void object_store_internal_set_active_id(const char *object_id)
{
    activation_trace_push('R');
    (void)snprintf(active_id, sizeof(active_id), "%s", object_id);
}

const char *object_store_internal_active_id(void)
{
    return active_id;
}

void object_store_internal_clear_active_id(void)
{
    active_id[0] = '\0';
}

void object_store_profile_cache_invalidate_membership_locked(void)
{
    activation_trace_push('C');
}

void object_store_profile_cache_note_active_locked(const char *object_id)
{
    (void)object_id;
    activation_trace_push('C');
}

void object_store_profile_cache_note_delete_locked(const char *object_id)
{
    (void)object_id;
}

esp_err_t object_store_fs_clear_active(void)
{
    return ESP_OK;
}

#include "../object_store_fs.c"
#define readdir object_store_test_readdir
#include "../object_store_fs_ids.c"
#include "../object_store_fs_objects.c"
#include "../object_store_archive_policy.c"
#if PB2_TEST_DELETE_SCOPE_LARGE
#define stat(...) object_store_test_stat(__VA_ARGS__)
#endif
#include "../object_store_fs_list.c"
#if PB2_TEST_DELETE_SCOPE_LARGE
#undef stat
#endif
#undef readdir
#include "../object_store_delete_fs.c"
#include "../object_store_lease.c"
#include "../object_store_mutations.c"
#include "../../object_format/object_format.c"

static void remove_test_tree(const char *path)
{
    struct stat info;
    if (stat(path, &info) != 0) return;
#ifdef _WIN32
    const bool is_directory = (info.st_mode & _S_IFMT) == _S_IFDIR;
#else
    const bool is_directory = S_ISDIR(info.st_mode);
#endif
    if (!is_directory) {
        (void)remove(path);
        return;
    }

    DIR *directory = opendir(path);
    if (directory != NULL) {
        struct dirent *entry;
        while ((entry = readdir(directory)) != NULL) {
            if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) continue;
            char child[512];
            const int written = snprintf(child, sizeof(child), "%s/%s", path, entry->d_name);
            if (written >= 0 && written < (int)sizeof(child)) remove_test_tree(child);
        }
        closedir(directory);
    }
    (void)rmdir(path);
}

static void remove_known_tree(void)
{
    remove_test_tree(STORAGE_MANAGER_MOUNT_POINT);
}

static void make_base_tree(void)
{
    remove_known_tree();
    assert(mkdir(STORAGE_MANAGER_MOUNT_POINT, 0775) == 0);
    assert(mkdir(STORAGE_MANAGER_ROOT_PATH, 0775) == 0);
    assert(mkdir(STORAGE_MANAGER_OBJECTS_PATH, 0775) == 0);
}

static void write_metadata(const char *object_id)
{
    char path[OBJECT_STORE_FS_PATH_SIZE];
    assert(object_store_fs_metadata_path(object_id, path, sizeof(path)) == ESP_OK);
    FILE *metadata = fopen(path, "wb");
    assert(metadata != NULL);
    assert(fputs("{}", metadata) >= 0);
    assert(fclose(metadata) == 0);
}

static void test_path_validation_and_copy(void)
{
    char path[OBJECT_STORE_FS_PATH_SIZE];
    assert(object_store_fs_object_path("OBJ_0001", path, sizeof(path)) == ESP_OK);
    assert(strcmp(path, STORAGE_MANAGER_OBJECTS_PATH "/OBJ_0001") == 0);
    assert(object_store_fs_metadata_path("OBJ_0001", path, sizeof(path)) == ESP_OK);
    assert(strcmp(path, STORAGE_MANAGER_OBJECTS_PATH "/OBJ_0001/object.json") == 0);
    assert(object_store_fs_object_path("OBJ_0001/..", path, sizeof(path)) == ESP_ERR_INVALID_ARG);
    assert(object_store_fs_metadata_path("OBJ_001", path, sizeof(path)) == ESP_ERR_INVALID_ARG);
    assert(object_store_fs_object_path(NULL, path, sizeof(path)) == ESP_ERR_INVALID_ARG);
    assert(object_store_fs_metadata_path("OBJ_0001", NULL, sizeof(path)) == ESP_ERR_INVALID_ARG);
    assert(object_store_fs_object_path("OBJ_0001", path, 1U) == ESP_ERR_INVALID_SIZE);

    char copied[OBJECT_STORE_ID_SIZE] = {0};
    object_store_fs_copy_id(copied, sizeof(copied), "OBJ_0042");
    assert(strcmp(copied, "OBJ_0042") == 0);
    memset(copied, 'x', sizeof(copied));
    object_store_fs_copy_id(copied, OBJECT_FORMAT_ID_TEXT_LENGTH, "OBJ_0042");
    assert(copied[0] == 'x');
}

static void test_next_id_uses_only_committed_directories(void)
{
    make_base_tree();
    assert(mkdir(STORAGE_MANAGER_OBJECTS_PATH "/OBJ_0002", 0775) == 0);
    assert(mkdir(STORAGE_MANAGER_OBJECTS_PATH "/OBJ_0007", 0775) == 0);
    assert(mkdir(STORAGE_MANAGER_OBJECTS_PATH "/OBJ_bad", 0775) == 0);
    write_metadata("OBJ_0002");

    FILE *file = fopen(STORAGE_MANAGER_OBJECTS_PATH "/OBJ_9999", "wb");
    assert(file != NULL);
    assert(fclose(file) == 0);

    char object_id[OBJECT_STORE_ID_SIZE] = {0};
    assert(object_store_fs_next_id(object_id, sizeof(object_id)) == ESP_OK);
    assert(strcmp(object_id, "OBJ_0003") == 0);
    assert(object_store_fs_next_id(NULL, sizeof(object_id)) == ESP_ERR_INVALID_ARG);
    assert(object_store_fs_next_id(object_id, OBJECT_STORE_ID_SIZE - 1U) == ESP_ERR_INVALID_ARG);
}

static void test_exclusive_layout_reports_ownership(void)
{
    make_base_tree();

    bool root_created = true;
    assert(object_store_fs_create_layout("OBJ_0001", &root_created) == ESP_OK);
    assert(root_created);
    assert(storage_manager_path_exists(STORAGE_MANAGER_OBJECTS_PATH "/OBJ_0001/sessions"));

    root_created = true;
    assert(object_store_fs_create_layout("OBJ_0001", &root_created) == ESP_ERR_INVALID_STATE);
    assert(!root_created);

    FILE *file = fopen(STORAGE_MANAGER_OBJECTS_PATH "/OBJ_0003", "wb");
    assert(file != NULL);
    assert(fclose(file) == 0);
    root_created = true;
    assert(object_store_fs_create_layout("OBJ_0003", &root_created) == ESP_ERR_INVALID_STATE);
    assert(!root_created);
    assert(storage_manager_path_exists(STORAGE_MANAGER_OBJECTS_PATH "/OBJ_0003"));

    assert(object_store_fs_create_layout("OBJ_0002", NULL) == ESP_ERR_INVALID_ARG);
    assert(object_store_fs_create_layout("OBJ_0002/..", &root_created) == ESP_ERR_INVALID_ARG);
}

static void write_file(const char *path, const char *text)
{
    FILE *file = fopen(path, "wb");
    assert(file != NULL);
    assert(fputs(text, file) >= 0);
    assert(fclose(file) == 0);
}

static void make_object_session(const char *object_id, const char *session_id)
{
    char path[OBJECT_STORE_FS_PATH_SIZE];
    const int written = snprintf(path, sizeof(path), "%s/%s/sessions/%s",
                                 STORAGE_MANAGER_OBJECTS_PATH, object_id, session_id);
    assert(written >= 0 && written < (int)sizeof(path));
    assert(storage_manager_create_directory(path) == ESP_OK);
}

static void test_delete_scope_counts_zero_one_and_many(void)
{
    object_store_delete_scope_t scope;
    bool root_created = false;

    make_base_tree();
    assert(object_store_fs_create_layout("OBJ_0001", &root_created) == ESP_OK);
    assert(root_created);
    write_metadata("OBJ_0001");
    assert(object_store_get_delete_scope("OBJ_0001", &scope) == ESP_OK);
    assert(scope.sessions == 0U && scope.artifacts == 0U && scope.localization_runs == 0U);
    char path[OBJECT_STORE_FS_PATH_SIZE];
    (void)snprintf(path, sizeof(path), "%s/OBJ_0001/object.json", STORAGE_MANAGER_OBJECTS_PATH);
    struct stat info;
    assert(stat(path, &info) == 0);
    const uint64_t metadata_bytes = (uint64_t)info.st_size;
    assert(scope.bytes == metadata_bytes);

    activation_trace_length = 0U;
    activation_trace[0] = '\0';
    object_store_initialized = false;
    assert(object_store_get_delete_scope("OBJ_0001", &scope) == ESP_OK);
    assert(activation_trace_length == 0U);
    object_store_initialized = true;

    make_object_session("OBJ_0001", "S000001");
    (void)snprintf(path, sizeof(path), "%s/OBJ_0001/sessions/S000001/scan-v1.bin", STORAGE_MANAGER_OBJECTS_PATH);
    write_file(path, "scan");
    (void)snprintf(path, sizeof(path), "%s/OBJ_0001/sessions/S000001/localization_run_tdoa_1.json", STORAGE_MANAGER_OBJECTS_PATH);
    write_file(path, "{}");
    assert(object_store_get_delete_scope("OBJ_0001", &scope) == ESP_OK);
    assert(scope.sessions == 1U && scope.artifacts == 1U && scope.localization_runs == 1U);

    make_object_session("OBJ_0001", "S000002");
    make_object_session("OBJ_0001", "S000003");
    (void)snprintf(path, sizeof(path), "%s/OBJ_0001/sessions/S000002/preview-v1.bin", STORAGE_MANAGER_OBJECTS_PATH);
    write_file(path, "preview");
    (void)snprintf(path, sizeof(path), "%s/OBJ_0001/sessions/S000002/occupancy-v1.bin", STORAGE_MANAGER_OBJECTS_PATH);
    write_file(path, "occupancy");
    (void)snprintf(path, sizeof(path), "%s/OBJ_0001/sessions/S000003/localization_run_eikonal_2.json", STORAGE_MANAGER_OBJECTS_PATH);
    write_file(path, "{}");
    (void)snprintf(path, sizeof(path), "%s/OBJ_0001/sessions/S000003/localization_picks_3.json", STORAGE_MANAGER_OBJECTS_PATH);
    write_file(path, "picks");
    assert(object_store_get_delete_scope("OBJ_0001", &scope) == ESP_OK);
    assert(scope.sessions == 3U && scope.artifacts == 4U && scope.localization_runs == 2U);
    assert(scope.bytes == metadata_bytes + 29U);

    assert(object_store_get_delete_scope(NULL, &scope) == ESP_ERR_INVALID_ARG);
    assert(object_store_get_delete_scope("OBJ_9999", &scope) == ESP_ERR_NOT_FOUND);
    remove_known_tree();
}

static void test_create_exists_list_and_delete_contracts(void)
{
    make_base_tree();
    bool root_created = false;
    assert(object_store_fs_create_layout("OBJ_0002", &root_created) == ESP_OK);
    assert(root_created);
    assert(storage_manager_path_exists(STORAGE_MANAGER_OBJECTS_PATH "/OBJ_0002/sessions"));
    write_metadata("OBJ_0002");
    assert(object_store_fs_object_exists("OBJ_0002"));
    assert(!object_store_fs_object_exists("OBJ_0003"));
    assert(!object_store_fs_object_exists("OBJ_0002/.."));

    assert(mkdir(STORAGE_MANAGER_OBJECTS_PATH "/OBJ_0007", 0775) == 0);
    object_store_summary_t objects[4] = {0};
    size_t count = 0U;
    assert(object_store_fs_list(objects, 4U, &count, "OBJ_0007") == ESP_OK);
    assert(count == 2U);
    assert(strcmp(objects[0].id, "OBJ_0002") == 0);
    assert(!objects[0].active);
    assert(strcmp(objects[1].id, "OBJ_0007") == 0);
    assert(objects[1].active);
    assert(object_store_fs_list(NULL, 4U, &count, NULL) == ESP_ERR_INVALID_ARG);
    assert(object_store_fs_list(objects, 0U, &count, NULL) == ESP_ERR_INVALID_ARG);

    remove_tree_calls = 0U;
    assert(object_store_fs_delete_object("OBJ_0002") == ESP_OK);
    assert(remove_tree_calls == 1U);
    assert(strcmp(removed_path, STORAGE_MANAGER_OBJECTS_PATH "/OBJ_0002") == 0);
    assert(object_store_fs_delete_object("OBJ_0002/..") == ESP_ERR_INVALID_ARG);
    remove_known_tree();
}

static void test_set_active_validates_before_commit(void)
{
    make_base_tree();
    bool root_created = false;
    assert(object_store_fs_create_layout("OBJ_0002", &root_created) == ESP_OK);
    assert(root_created);
    write_metadata("OBJ_0002");

    (void)snprintf(active_id, sizeof(active_id), "%s", "OBJ_0001");
    metadata_validation_result = ESP_ERR_INVALID_RESPONSE;
    active_save_result = ESP_OK;
    activation_trace_length = 0U;
    activation_trace[0] = '\0';

    assert(object_store_set_active("OBJ_0002") == ESP_ERR_INVALID_RESPONSE);
    assert(strcmp(active_id, "OBJ_0001") == 0);
    assert(strcmp(activation_trace, "BVE") == 0);

    metadata_validation_result = ESP_OK;
    active_save_result = ESP_FAIL;
    activation_trace_length = 0U;
    activation_trace[0] = '\0';

    assert(object_store_set_active("OBJ_0002") == ESP_FAIL);
    assert(strcmp(active_id, "OBJ_0001") == 0);
    assert(strcmp(activation_trace, "BVAE") == 0);

    active_save_result = ESP_OK;
    activation_trace_length = 0U;
    activation_trace[0] = '\0';

    assert(object_store_set_active("OBJ_0002") == ESP_OK);
    assert(strcmp(active_id, "OBJ_0002") == 0);
    assert(strcmp(activation_trace, "BVARCE") == 0);

    remove_known_tree();
}

static void test_object_lifetime_leases_block_delete(void)
{
    make_base_tree();
    bool root_created = false;
    assert(object_store_fs_create_layout("OBJ_0001", &root_created) == ESP_OK);
    assert(root_created);
    write_metadata("OBJ_0001");
    root_created = false;
    assert(object_store_fs_create_layout("OBJ_0002", &root_created) == ESP_OK);
    assert(root_created);
    write_metadata("OBJ_0002");

    object_store_lease_reset_locked();
    (void)snprintf(active_id, sizeof(active_id), "%s", "OBJ_0001");
    activation_trace_length = 0U;
    activation_trace[0] = '\0';
    remove_tree_calls = 0U;

    object_store_lease_t first = {0};
    object_store_lease_t second = {0};
    assert(object_store_lease_acquire("OBJ_0001", &first) == ESP_OK);
    assert(object_store_lease_acquire("OBJ_0001", &second) == ESP_OK);
    assert(first.token_id != 0U);
    assert(second.token_id != 0U);
    assert(first.token_id != second.token_id);

    bool leased = false;
    assert(object_store_object_is_leased("OBJ_0001", &leased) == ESP_OK);
    assert(leased);

    assert(object_store_delete("OBJ_0001") == ESP_ERR_INVALID_STATE);
    assert(strcmp(active_id, "OBJ_0001") == 0);
    assert(remove_tree_calls == 0U);

    assert(object_store_delete("OBJ_0002") == ESP_OK);
    assert(remove_tree_calls == 1U);
    assert(strcmp(removed_path, STORAGE_MANAGER_OBJECTS_PATH "/OBJ_0002") == 0);

    object_store_lease_t stale = first;
    assert(object_store_lease_release(&first) == ESP_OK);
    assert(first.token_id == 0U);
    assert(object_store_lease_release(&stale) == ESP_ERR_INVALID_STATE);
    assert(object_store_object_is_leased("OBJ_0001", &leased) == ESP_OK);
    assert(leased);

    assert(object_store_lease_release(&second) == ESP_OK);
    assert(second.token_id == 0U);
    assert(object_store_lease_release(&second) == ESP_OK);
    assert(object_store_object_is_leased("OBJ_0001", &leased) == ESP_OK);
    assert(!leased);

    assert(object_store_delete("OBJ_0001") == ESP_OK);
    assert(remove_tree_calls == 2U);
    assert(active_id[0] == '\0');

    remove_known_tree();
}

static void test_directory_read_error_discards_partial_results(void)
{
    make_base_tree();
    bool created;
    assert(object_store_fs_create_layout("OBJ_0001", &created) == ESP_OK);
    assert(object_store_fs_create_layout("OBJ_0002", &created) == ESP_OK);
    write_metadata("OBJ_0001");
    write_metadata("OBJ_0002");

    object_store_summary_t objects[2] = {0};
    size_t count = 0U;
    dir_read_error = true;
    dir_entries_before_error = 1U;
    assert(object_store_fs_list(objects, 2U, &count, NULL) == ESP_FAIL);
    assert(count == 0U);
    assert(objects[0].id[0] == '\0');

    object_store_delete_scope_t scope;
    dir_entries_before_error = 1U;
    assert(object_store_fs_get_delete_scope("OBJ_0001", &scope) == ESP_FAIL);
    assert(scope.bytes == 0U && scope.artifacts == 0U && scope.sessions == 0U);

    char next_id[OBJECT_STORE_ID_SIZE] = {0};
    dir_entries_before_error = 1U;
    assert(object_store_fs_next_id(next_id, sizeof(next_id)) == ESP_FAIL);
    assert(next_id[0] == '\0');
    dir_read_error = false;
    errno = EIO; /* A prior error must not be interpreted as readdir's normal EOF. */
    assert(object_store_fs_list(objects, 2U, &count, NULL) == ESP_OK);
    assert(count == 2U);
    assert(object_store_fs_next_id(next_id, sizeof(next_id)) == ESP_OK);
    assert(strcmp(next_id, "OBJ_0003") == 0);
    remove_known_tree();
}

#if PB2_TEST_DELETE_SCOPE_LARGE
static void test_delete_scope_counts_large_remote_file(void)
{
    make_base_tree();
    bool created;
    assert(object_store_fs_create_layout("OBJ_0001", &created) == ESP_OK);
    write_metadata("OBJ_0001");
    assert(mkdir(STORAGE_MANAGER_OBJECTS_PATH "/OBJ_0001/sessions/S000001", 0775) == 0);
    FILE *sample = fopen(OBJECT_STORE_TEST_LARGE_SAMPLE, "wb");
    assert(sample != NULL && fclose(sample) == 0);
    struct stat metadata;
    assert(stat(STORAGE_MANAGER_OBJECTS_PATH "/OBJ_0001/object.json", &metadata) == 0);

    object_store_delete_scope_t scope = {0};
    assert(object_store_get_delete_scope("OBJ_0001", &scope) == ESP_OK);
    assert(scope.bytes == (uint64_t)metadata.st_size + OBJECT_STORE_TEST_LARGE_BYTES);
    assert(scope.sessions == 1U && scope.artifacts == 1U && scope.localization_runs == 0U);
    remove_known_tree();
}
#endif

int main(void)
{
#if PB2_TEST_DELETE_SCOPE_LARGE
    test_delete_scope_counts_large_remote_file();
#endif
    test_directory_read_error_discards_partial_results();
    test_path_validation_and_copy();
    test_next_id_uses_only_committed_directories();
    test_exclusive_layout_reports_ownership();
    test_delete_scope_counts_zero_one_and_many();
    test_create_exists_list_and_delete_contracts();
    test_set_active_validates_before_commit();
    test_object_lifetime_leases_block_delete();
    return 0;
}

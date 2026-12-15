#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_vfs_ops.h"
#include "freertos/semphr.h"
#include "pb2_remote_fs.h"
#include "pb2_storage_wire.h"
#include "pb2_uart_bridge.h"

static uint64_t file_size = (UINT64_C(4) << 30) + 123;
static const uint64_t repair_offset = (UINT64_C(4) << 30) + 31;
static const char samples_path[] = "/sdcard/geolocator/samples.bin";
static const esp_vfs_fs_ops_t *fs;
static uint32_t generation = 1;
static bool mutex_held;
static bool timeout_next;
static bool busy_next_info;
static unsigned file_calls;
static unsigned directory_reads;
static bool remote_resized;
static bool remote_repair_written;
static bool remote_resize_synced;

static unsigned char expected_byte(uint64_t offset)
{
    return (unsigned char)((offset >> 31) + offset * 7U);
}

esp_err_t esp_vfs_register_fs(const char *path, const esp_vfs_fs_ops_t *ops, int flags, void *ctx)
{
    assert(strcmp(path, "/sdcard") == 0 && flags == ESP_VFS_FLAG_STATIC && ctx == NULL);
    fs = ops;
    return ESP_OK;
}

void *heap_caps_calloc(size_t count, size_t size, unsigned caps)
{
    assert(caps == (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    return calloc(count, size);
}

SemaphoreHandle_t xSemaphoreCreateMutex(void) { return &mutex_held; }
void vSemaphoreDelete(SemaphoreHandle_t semaphore) { assert(semaphore == &mutex_held); }
BaseType_t xSemaphoreTake(SemaphoreHandle_t semaphore, TickType_t ticks)
{
    assert(semaphore == &mutex_held && ticks != 0 && !mutex_held);
    mutex_held = true;
    return pdTRUE;
}
BaseType_t xSemaphoreGive(SemaphoreHandle_t semaphore)
{
    assert(semaphore == &mutex_held && mutex_held);
    mutex_held = false;
    return pdTRUE;
}

uint32_t pb2_uart_bridge_rpc_generation(void) { return generation; }

esp_err_t pb2_uart_bridge_rpc_at_generation(uint8_t type, uint8_t reply_type,
                                           const uint8_t *request, uint16_t request_size,
                                           uint8_t *reply, uint16_t reply_capacity,
                                           uint16_t *reply_size, uint32_t timeout_ms,
                                           uint32_t request_generation)
{
    assert(type == PB2_MSG_FILE_REQUEST && reply_type == PB2_MSG_FILE_RESPONSE);
    assert(timeout_ms > 0 && request_generation == generation);
    assert(reply_capacity == PB2_PROTO_MAX_PAYLOAD && request_size >= PB2_FS_HEADER_BYTES);
    ++file_calls;
    if (timeout_next) {
        timeout_next = false;
        ++generation;
        return ESP_ERR_TIMEOUT;
    }

    const pb2_fs_op_t op = (pb2_fs_op_t)request[0];
    const uint32_t handle = pb2_storage_get_u32(request + 4);
    const uint64_t offset = pb2_storage_get_u64(request + 8);
    const uint32_t count = pb2_storage_get_u32(request + 16);
    uint8_t *payload = reply + PB2_FS_HEADER_BYTES;
    uint32_t value_handle = 0;
    uint64_t value = 0;
    size_t body_size = 0;
    pb2_fs_status_t status = PB2_FS_OK;
    switch (op) {
        case PB2_FS_INFO:
            if (busy_next_info) {
                busy_next_info = false;
                status = PB2_FS_BUSY;
                break;
            }
            value = UINT64_C(64) << 30;
            pb2_storage_put_u64(payload, generation * (UINT64_C(8) << 30));
            body_size = sizeof(uint64_t);
            break;
        case PB2_FS_OPEN:
            assert(request[1] == PB2_FS_OPEN_READ ||
                   request[1] == PB2_FS_OPEN_WRITE ||
                   request[1] == (PB2_FS_OPEN_WRITE | PB2_FS_OPEN_CREATE | PB2_FS_OPEN_EXCL));
            /* Exercise handle number reuse after a PB2 reboot. */
            value_handle = request[1] == PB2_FS_OPEN_READ ? 77 : 78;
            break;
        case PB2_FS_CLOSE:
            assert(handle == 77 || handle == 78);
            break;
        case PB2_FS_STAT:
        case PB2_FS_FSTAT:
            value_handle = PB2_FS_REGULAR;
            value = file_size;
            break;
        case PB2_FS_READ_AT:
            assert(handle == 77 && count <= PB2_FS_DATA_BYTES);
            if (offset < file_size) {
                body_size = file_size - offset < count ? (size_t)(file_size - offset) : count;
                for (size_t i = 0; i < body_size; ++i) payload[i] = expected_byte(offset + i);
            }
            value = body_size;
            break;
        case PB2_FS_READ:
            assert(handle == 77);
            break;
        case PB2_FS_WRITE:
            assert(handle == 78 && request_size == PB2_FS_HEADER_BYTES + count);
            if (count == 3) {
                assert(memcmp(request + PB2_FS_HEADER_BYTES, "fix", count) == 0);
                remote_repair_written = true;
                value = 3;
            } else {
                assert(count == 11 && memcmp(request + PB2_FS_HEADER_BYTES, "partial I/O", count) == 0);
                value = 7;
            }
            break;
        case PB2_FS_SEEK:
            assert(handle == 78 && offset == repair_offset && count == 0);
            value = offset;
            break;
        case PB2_FS_TRUNCATE:
            assert(handle == 78 && offset == repair_offset + 3);
            remote_resized = true;
            break;
        case PB2_FS_FSYNC:
            assert(handle == 78);
            if (remote_resized) remote_resize_synced = true;
            break;
        case PB2_FS_OPENDIR:
            value_handle = 79;
            directory_reads = 0;
            break;
        case PB2_FS_READDIR:
            assert(handle == 79);
            if (directory_reads++ == 0) {
                value_handle = PB2_FS_REGULAR;
                body_size = sizeof("samples.bin");
                memcpy(payload, "samples.bin", body_size);
            }
            break;
        case PB2_FS_CLOSEDIR:
            assert(handle == 79);
            break;
        case PB2_FS_RENAME:
            status = PB2_FS_BUSY;
            break;
        default:
            assert(!"Unexpected filesystem request");
    }
    if (op == PB2_FS_OPEN || op == PB2_FS_STAT) {
        const char *path = (const char *)(request + PB2_FS_HEADER_BYTES);
        assert(request_size == PB2_FS_HEADER_BYTES + sizeof(samples_path) - sizeof("/sdcard") + 1);
        assert(strcmp(path, samples_path + sizeof("/sdcard") - 1) == 0);
    }
    pb2_storage_put_u32(reply + 4, (uint32_t)status);
    pb2_storage_put_u32(reply + 8, value_handle);
    pb2_storage_put_u64(reply + 12, value);
    *reply_size = (uint16_t)(PB2_FS_HEADER_BYTES + body_size);
    return ESP_OK;
}

int main(void)
{
    assert(pb2_remote_fs_register() == ESP_OK);
    assert(!pb2_remote_fs_available());
    uint64_t total, available, size;
    assert(pb2_remote_fs_refresh(&total, &available) == ESP_OK && pb2_remote_fs_available());
    assert(total == (UINT64_C(64) << 30) && available == (UINT64_C(8) << 30));
    busy_next_info = true;
    assert(pb2_remote_fs_refresh(&total, &available) != ESP_OK && pb2_remote_fs_available());
    assert(pb2_remote_fs_file_size(samples_path, &size) == 0 && size == file_size);
    struct stat narrow;
    const char *path = samples_path + sizeof("/sdcard") - 1;
    assert(fs->dir->stat(path, &narrow) == -1 && errno == EOVERFLOW);
#ifndef _WIN32
    const uint64_t original_size = file_size;
    file_size = 461597;
    assert(fs->dir->stat(path, &narrow) == 0);
    assert(narrow.st_blksize == PB2_FS_DATA_BYTES);
    file_size = original_size;
#endif

    unsigned char data[PB2_FS_DATA_BYTES + 6];
    const uint64_t offset = (UINT64_C(2) << 30) - 3;
    assert(pb2_remote_fs_read_at(samples_path, offset, data, sizeof(data)) == (ssize_t)sizeof(data));
    for (size_t i = 0; i < sizeof(data); ++i) assert(data[i] == expected_byte(offset + i));
    const uint64_t near_end = (UINT64_C(4) << 30) - 2;
    const ssize_t second_read = pb2_remote_fs_read_at(samples_path, near_end, data, sizeof(data));
    assert(second_read == 125);
    for (size_t i = 0; i < (size_t)second_read; ++i) assert(data[i] == expected_byte(near_end + i));
    assert(pb2_remote_fs_read_at(samples_path, file_size, data, sizeof(data)) == 0);
    assert(fs->dir->rename("/geolocator/a", "/geolocator/b") == -1 && errno == EBUSY);

    DIR *dir = fs->dir->opendir("/geolocator");
    assert(dir != NULL);
    struct dirent *entry = fs->dir->readdir(dir);
    assert(entry != NULL && entry->d_type == DT_REG && strcmp(entry->d_name, "samples.bin") == 0);
    errno = EBUSY;
    assert(fs->dir->readdir(dir) == NULL && errno == 0 && fs->dir->closedir(dir) == 0);

    const int writing = fs->open(path, O_WRONLY | O_CREAT | O_EXCL, 0660);
    assert(writing >= 0 && fs->write(writing, "partial I/O", 11) == 7);
    assert(fs->fsync(writing) == 0 && fs->close(writing) == 0);

    bool is_directory = true;
    assert(pb2_remote_fs_is_directory(samples_path, &is_directory) == 0 && !is_directory);
    assert(pb2_remote_fs_write_at(samples_path, repair_offset, "fix", 3) == 3 && remote_repair_written);
    assert(pb2_remote_fs_resize(samples_path, repair_offset + 3) == 0);
    assert(remote_resized && remote_resize_synced);
    assert(pb2_remote_fs_resize(samples_path, UINT64_MAX) == -1 && errno == EOVERFLOW);

    const int stale = fs->open(path, O_RDONLY, 0);
    assert(stale >= 0);
    timeout_next = true;
    assert(fs->read(stale, data, 1) == -1 && errno == ETIMEDOUT);
    assert(!pb2_remote_fs_available());
    assert(pb2_remote_fs_refresh(NULL, &available) == ESP_OK && pb2_remote_fs_available());
    assert(available == (UINT64_C(16) << 30));
    unsigned before = file_calls;
    assert(fs->read(stale, data, 1) == -1 && errno == EBADF);
    assert(fs->close(stale) == -1 && errno == EBADF && before == file_calls);
    const int fresh = fs->open(path, O_RDONLY, 0);
    assert(fresh == stale && fs->read(fresh, data, 1) == 0 && fs->close(fresh) == 0);
    ++generation;
    assert(!pb2_remote_fs_available());
    return 0;
}

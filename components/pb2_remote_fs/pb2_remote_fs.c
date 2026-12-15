#include "pb2_remote_fs.h"
#include "sdkconfig.h"

#include <errno.h>

#if CONFIG_PB2_REMOTE_STORAGE

#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "esp_heap_caps.h"
#include "esp_vfs.h"
#include "esp_vfs_ops.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "pb2_storage_wire.h"
#include "pb2_uart_bridge.h"

#define REMOTE_TIMEOUT_MS 1500U
#define REMOTE_OPEN_FILES 16

typedef struct {
    uint32_t handle;
    uint32_t generation;
} remote_handle_t;

typedef struct {
    DIR vfs_dir;
    remote_handle_t remote;
    struct dirent entry;
} remote_dir_t;

typedef struct {
    uint8_t request[PB2_PROTO_MAX_PAYLOAD];
    uint8_t response[PB2_PROTO_MAX_PAYLOAD];
    size_t response_size;
    remote_handle_t files[REMOTE_OPEN_FILES];
} remote_fs_t;

static SemaphoreHandle_t s_mutex;
static remote_fs_t *s_fs;
static atomic_bool s_available;
static atomic_uint s_ready_generation;

static int wire_errno(uint32_t status)
{
    switch (status) {
        case PB2_FS_OK: return 0;
        case PB2_FS_NOENT: return ENOENT;
        case PB2_FS_EXIST: return EEXIST;
        case PB2_FS_NOTDIR: return ENOTDIR;
        case PB2_FS_ISDIR: return EISDIR;
        case PB2_FS_NOSPC: return ENOSPC;
        case PB2_FS_BUSY: return EBUSY;
        case PB2_FS_INVAL: return EINVAL;
        case PB2_FS_BADF: return EBADF;
        case PB2_FS_ACCES: return EACCES;
        case PB2_FS_NOTEMPTY: return ENOTEMPTY;
        case PB2_FS_OVERFLOW: return EOVERFLOW;
        default: return EIO;
    }
}

static int fail(int error)
{
    errno = error;
    return -1;
}

static bool lock_fs(void)
{
    if (s_mutex == NULL || xSemaphoreTake(s_mutex, pdMS_TO_TICKS(REMOTE_TIMEOUT_MS)) != pdTRUE) {
        errno = ETIMEDOUT;
        return false;
    }
    return true;
}

static void unlock_fs(void)
{
    xSemaphoreGive(s_mutex);
}

uint32_t pb2_remote_fs_generation(void)
{
    const uint32_t generation = atomic_load(&s_ready_generation);
    return atomic_load(&s_available) && generation == pb2_uart_bridge_rpc_generation() ? generation : 0U;
}

bool pb2_remote_fs_available(void)
{
    return pb2_remote_fs_generation() != 0U;
}

static bool exchange(pb2_fs_op_t op, uint8_t flags, uint32_t handle,
                     uint64_t offset, uint32_t arg, size_t data_size)
{
    if (data_size > PB2_FS_DATA_BYTES) {
        errno = EOVERFLOW;
        return false;
    }
    const uint32_t generation = op == PB2_FS_INFO ? pb2_uart_bridge_rpc_generation() :
                                                   atomic_load(&s_ready_generation);
    if (op != PB2_FS_INFO && (!atomic_load(&s_available) ||
                            generation != pb2_uart_bridge_rpc_generation())) {
        errno = ENOTCONN;
        return false;
    }
    uint8_t *request = s_fs->request;
    request[0] = (uint8_t)op;
    request[1] = flags;
    request[2] = 0;
    request[3] = 0;
    pb2_storage_put_u32(request + 4, handle);
    pb2_storage_put_u64(request + 8, offset);
    pb2_storage_put_u32(request + 16, arg);

    uint16_t received = 0;
    const esp_err_t err = pb2_uart_bridge_rpc_at_generation(PB2_MSG_FILE_REQUEST, PB2_MSG_FILE_RESPONSE,
        request, (uint16_t)(PB2_FS_HEADER_BYTES + data_size), s_fs->response,
        sizeof(s_fs->response), &received, REMOTE_TIMEOUT_MS, generation);
    if (err != ESP_OK || received < PB2_FS_HEADER_BYTES ||
        generation != pb2_uart_bridge_rpc_generation()) {
        atomic_store(&s_available, false);
        errno = err == ESP_ERR_TIMEOUT ? ETIMEDOUT : EIO;
        return false;
    }
    s_fs->response_size = received - PB2_FS_HEADER_BYTES;
    const int error = wire_errno(pb2_storage_get_u32(s_fs->response + 4));
    if (error != 0) {
        errno = error;
        return false;
    }
    return true;
}

static uint32_t response_handle(void) { return pb2_storage_get_u32(s_fs->response + 8); }
static uint64_t response_value(void) { return pb2_storage_get_u64(s_fs->response + 12); }
static uint8_t *response_data(void) { return s_fs->response + PB2_FS_HEADER_BYTES; }

esp_err_t pb2_remote_fs_refresh(uint64_t *total, uint64_t *available)
{
    if (!lock_fs()) {
        return ESP_ERR_TIMEOUT;
    }
    const uint32_t generation = pb2_uart_bridge_rpc_generation();
    const bool replied = exchange(PB2_FS_INFO, 0, 0, 0, 0, 0);
    const bool ok = replied && s_fs->response_size == sizeof(uint64_t) &&
                    generation == pb2_uart_bridge_rpc_generation();
    if (ok) {
        if (total != NULL) *total = response_value();
        if (available != NULL) *available = pb2_storage_get_u64(response_data());
        atomic_store(&s_ready_generation, generation);
    }
    if (replied || errno != EBUSY) atomic_store(&s_available, ok);
    unlock_fs();
    return ok ? ESP_OK : ESP_ERR_INVALID_STATE;
}

static bool append_path(const char *path, size_t *used)
{
    if (path == NULL) {
        errno = EINVAL;
        return false;
    }
    if (path[0] == '\0') path = "/";
    const size_t remaining = PB2_FS_DATA_BYTES - *used;
    const size_t len = strnlen(path, remaining);
    if (len == remaining) {
        errno = ENAMETOOLONG;
        return false;
    }
    memcpy(s_fs->request + PB2_FS_HEADER_BYTES + *used, path, len + 1);
    *used += len + 1;
    return true;
}

static int path_request(pb2_fs_op_t op, const char *path, const char *other, uint32_t arg)
{
    if (!lock_fs()) return -1;
    size_t used = 0;
    const bool ok = append_path(path, &used) && (other == NULL || append_path(other, &used)) &&
                    exchange(op, 0, 0, 0, arg, used);
    unlock_fs();
    return ok ? 0 : -1;
}

static remote_handle_t *get_file(int fd)
{
    if (fd < 0 || fd >= REMOTE_OPEN_FILES || s_fs->files[fd].handle == 0 ||
        s_fs->files[fd].generation != pb2_uart_bridge_rpc_generation()) {
        errno = EBADF;
        return NULL;
    }
    return &s_fs->files[fd];
}

static int remote_open(const char *path, int flags, int mode)
{
    uint8_t wire_flags = 0;
    switch (flags & O_ACCMODE) {
        case O_RDONLY: wire_flags = PB2_FS_OPEN_READ; break;
        case O_WRONLY: wire_flags = PB2_FS_OPEN_WRITE; break;
        case O_RDWR: wire_flags = PB2_FS_OPEN_READ | PB2_FS_OPEN_WRITE; break;
        default: return fail(EINVAL);
    }
    if (flags & O_CREAT) wire_flags |= PB2_FS_OPEN_CREATE;
    if (flags & O_EXCL) wire_flags |= PB2_FS_OPEN_EXCL;
    if (flags & O_TRUNC) wire_flags |= PB2_FS_OPEN_TRUNC;
    if (flags & O_APPEND) wire_flags |= PB2_FS_OPEN_APPEND;
    if (!lock_fs()) return -1;
    int fd = 0;
    while (fd < REMOTE_OPEN_FILES && s_fs->files[fd].handle != 0) ++fd;
    size_t used = 0;
    const uint32_t generation = pb2_uart_bridge_rpc_generation();
    if (fd == REMOTE_OPEN_FILES) {
        fd = fail(EMFILE);
    } else if (!append_path(path, &used) ||
               !exchange(PB2_FS_OPEN, wire_flags, 0, 0, (uint32_t)mode & 0777U, used)) {
        fd = -1;
    } else if (response_handle() == 0) {
        fd = fail(EIO);
    } else {
        s_fs->files[fd] = (remote_handle_t){response_handle(), generation};
    }
    unlock_fs();
    return fd;
}

static int remote_close(int fd)
{
    /* ESP-IDF releases its fd even if this callback fails. The local slot
     * must also be released, including after a failed or interrupted RPC. */
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    const remote_handle_t *file = get_file(fd);
    const bool ok = file != NULL && exchange(PB2_FS_CLOSE, 0, file->handle, 0, 0, 0);
    if (fd >= 0 && fd < REMOTE_OPEN_FILES) s_fs->files[fd].handle = 0;
    unlock_fs();
    return ok ? 0 : -1;
}

static ssize_t transfer(int fd, void *out, const void *in, size_t size,
                        pb2_fs_op_t op, uint64_t offset)
{
    if (size > PTRDIFF_MAX || (op == PB2_FS_READ_AT && size > UINT64_MAX - offset)) {
        return fail(EINVAL);
    }
    if (!lock_fs()) return -1;
    const remote_handle_t *file = get_file(fd);
    size_t done = 0;
    bool ok = file != NULL;
    while (ok && done < size) {
        if (file->generation != pb2_uart_bridge_rpc_generation()) {
            fail(ESTALE);
            ok = false;
            break;
        }
        const size_t count = size - done > PB2_FS_DATA_BYTES ? PB2_FS_DATA_BYTES : size - done;
        const bool writing = op == PB2_FS_WRITE;
        if (writing) memcpy(s_fs->request + PB2_FS_HEADER_BYTES, (const uint8_t *)in + done, count);
        ok = exchange(op, 0, file->handle, op == PB2_FS_READ_AT ? offset + done : 0,
                      (uint32_t)count, writing ? count : 0);
        if (!ok) break;
        const uint64_t moved = response_value();
        if (moved > count || (!writing && moved != s_fs->response_size)) {
            fail(EIO);
            ok = false;
            break;
        }
        if (!writing && moved != 0) memcpy((uint8_t *)out + done, response_data(), (size_t)moved);
        done += (size_t)moved;
        if (moved < count) break;
    }
    unlock_fs();
    return ok || done > 0 ? (ssize_t)done : -1;
}

static ssize_t remote_read(int fd, void *out, size_t size) { return transfer(fd, out, NULL, size, PB2_FS_READ, 0); }
static ssize_t remote_write(int fd, const void *in, size_t size) { return transfer(fd, NULL, in, size, PB2_FS_WRITE, 0); }

static ssize_t remote_pread(int fd, void *out, size_t size, off_t offset)
{
    return offset < 0 ? fail(EINVAL) : transfer(fd, out, NULL, size, PB2_FS_READ_AT, (uint64_t)offset);
}

static off_t remote_seek(int fd, off_t offset, int whence)
{
    if (whence != SEEK_SET && whence != SEEK_CUR && whence != SEEK_END) return fail(EINVAL);
    if (!lock_fs()) return -1;
    const remote_handle_t *file = get_file(fd);
    off_t result = -1;
    const uint32_t origin = whence == SEEK_SET ? 0 : (whence == SEEK_CUR ? 1 : 2);
    if (file != NULL && exchange(PB2_FS_SEEK, 0, file->handle, (uint64_t)(int64_t)offset, origin, 0)) {
        result = response_value() <= INT32_MAX ? (off_t)response_value() : fail(EOVERFLOW);
    }
    unlock_fs();
    return result;
}

static int file_action(int fd, pb2_fs_op_t op, uint64_t offset)
{
    if (!lock_fs()) return -1;
    const remote_handle_t *file = get_file(fd);
    const bool ok = file != NULL && exchange(op, 0, file->handle, offset, 0, 0);
    unlock_fs();
    return ok ? 0 : -1;
}

static int remote_fsync(int fd) { return file_action(fd, PB2_FS_FSYNC, 0); }
static int remote_ftruncate(int fd, off_t length)
{
    return length < 0 ? fail(EINVAL) : file_action(fd, PB2_FS_TRUNCATE, (uint64_t)length);
}

static int load_stat(struct stat *st)
{
    const uint64_t size = response_value();
    const uint32_t type = response_handle();
    if (size > INT32_MAX) return fail(EOVERFLOW);
    if (type != PB2_FS_DIRECTORY && type != PB2_FS_REGULAR) return fail(EIO);
    memset(st, 0, sizeof(*st));
    st->st_mode = type == PB2_FS_DIRECTORY ? S_IFDIR | 0755 : S_IFREG | 0644;
    st->st_size = (off_t)size;
    /* ESP32-S3 newlib falls back to 128 bytes when this hint is zero.
     * Match one USB filesystem reply for scan and waveform reads. */
#ifndef _WIN32
    if (type == PB2_FS_REGULAR) st->st_blksize = PB2_FS_DATA_BYTES;
#endif
    st->st_nlink = 1;
    if (s_fs->response_size >= sizeof(uint64_t)) st->st_mtime = (time_t)pb2_storage_get_u64(response_data());
    return 0;
}

static int remote_stat(const char *path, struct stat *st)
{
    if (!lock_fs()) return -1;
    size_t used = 0;
    const bool ok = append_path(path, &used) && exchange(PB2_FS_STAT, 0, 0, 0, 0, used);
    const int result = ok ? load_stat(st) : -1;
    unlock_fs();
    return result;
}

static int remote_fstat(int fd, struct stat *st)
{
    if (!lock_fs()) return -1;
    const remote_handle_t *file = get_file(fd);
    const bool ok = file != NULL && exchange(PB2_FS_FSTAT, 0, file->handle, 0, 0, 0);
    const int result = ok ? load_stat(st) : -1;
    unlock_fs();
    return result;
}

static const char *remote_relative_path(const char *path)
{
    const size_t mount_length = sizeof("/sdcard") - 1;
    if (path == NULL || strncmp(path, "/sdcard", mount_length) != 0 ||
        (path[mount_length] != '/' && path[mount_length] != '\0')) {
        errno = EINVAL;
        return NULL;
    }
    return path + mount_length;
}

static int remote_path_info(const char *path, uint32_t *type, uint64_t *size)
{
    const char *relative = remote_relative_path(path);
    if (relative == NULL) return -1;
    if (!lock_fs()) return -1;
    size_t used = 0;
    const bool ok = append_path(relative, &used) && exchange(PB2_FS_STAT, 0, 0, 0, 0, used);
    int result = -1;
    if (ok) {
        *type = response_handle();
        if (*type == PB2_FS_REGULAR || *type == PB2_FS_DIRECTORY) {
            if (size != NULL) *size = response_value();
            result = 0;
        } else {
            fail(EIO);
        }
    }
    unlock_fs();
    return result;
}

int pb2_remote_fs_file_size(const char *path, uint64_t *size)
{
    if (size == NULL) return fail(EINVAL);
    uint32_t type;
    uint64_t bytes;
    if (remote_path_info(path, &type, &bytes) != 0) return -1;
    if (type != PB2_FS_REGULAR) return fail(EISDIR);
    *size = bytes;
    return 0;
}

int pb2_remote_fs_is_directory(const char *path, bool *is_dir)
{
    if (is_dir == NULL) return fail(EINVAL);
    uint32_t type;
    const int result = remote_path_info(path, &type, NULL);
    if (result == 0) *is_dir = type == PB2_FS_DIRECTORY;
    return result;
}

static ssize_t close_transfer(int fd, ssize_t count)
{
    const int previous_errno = errno;
    const int closed = remote_close(fd);
    if (count < 0) errno = previous_errno;
    return count < 0 || closed != 0 ? -1 : count;
}

ssize_t pb2_remote_fs_read_at(const char *path, uint64_t offset, void *data, size_t size)
{
    if (data == NULL) return fail(EINVAL);
    const char *relative = remote_relative_path(path);
    if (relative == NULL) return -1;
    const int fd = remote_open(relative, O_RDONLY, 0);
    if (fd < 0) return -1;
    const ssize_t count = transfer(fd, data, NULL, size, PB2_FS_READ_AT, offset);
    return close_transfer(fd, count);
}

static int seek_absolute(int fd, uint64_t offset)
{
    if (!lock_fs()) return -1;
    const remote_handle_t *file = get_file(fd);
    bool ok = file != NULL && exchange(PB2_FS_SEEK, 0, file->handle, offset, 0, 0);
    if (ok && response_value() != offset) {
        fail(EIO);
        ok = false;
    }
    unlock_fs();
    return ok ? 0 : -1;
}

ssize_t pb2_remote_fs_write_at(const char *path, uint64_t offset, const void *data, size_t size)
{
    if (data == NULL) return fail(EINVAL);
    if (offset > INT64_MAX || size > (uint64_t)INT64_MAX - offset || size > PTRDIFF_MAX) return fail(EOVERFLOW);
    const char *relative = remote_relative_path(path);
    if (relative == NULL) return -1;
    const int fd = remote_open(relative, O_WRONLY, 0);
    if (fd < 0) return -1;
    const ssize_t count = seek_absolute(fd, offset) == 0 ? remote_write(fd, data, size) : -1;
    return close_transfer(fd, count);
}

int pb2_remote_fs_resize(const char *path, uint64_t size)
{
    if (size > INT64_MAX) return fail(EOVERFLOW);
    const char *relative = remote_relative_path(path);
    if (relative == NULL) return -1;
    const int fd = remote_open(relative, O_WRONLY, 0);
    if (fd < 0) return -1;
    const int result = file_action(fd, PB2_FS_TRUNCATE, size) == 0 ? remote_fsync(fd) : -1;
    return (int)close_transfer(fd, result);
}

static DIR *remote_opendir(const char *path)
{
    remote_dir_t *dir = heap_caps_calloc(1, sizeof(*dir), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (dir == NULL) {
        errno = ENOMEM;
        return NULL;
    }
    if (!lock_fs()) {
        free(dir);
        return NULL;
    }
    size_t used = 0;
    dir->remote.generation = pb2_uart_bridge_rpc_generation();
    const bool ok = append_path(path, &used) && exchange(PB2_FS_OPENDIR, 0, 0, 0, 0, used);
    if (ok) dir->remote.handle = response_handle();
    unlock_fs();
    if (dir->remote.handle == 0) {
        if (ok) errno = EIO;
        free(dir);
        return NULL;
    }
    return &dir->vfs_dir;
}

static struct dirent *remote_readdir(DIR *base)
{
    remote_dir_t *dir = (remote_dir_t *)base;
    if (!lock_fs()) return NULL;
    struct dirent *result = NULL;
    if (dir->remote.generation != pb2_uart_bridge_rpc_generation()) {
        errno = EBADF;
    } else if (exchange(PB2_FS_READDIR, 0, dir->remote.handle, 0, 0, 0)) {
        const size_t size = s_fs->response_size;
        const uint32_t type = response_handle();
        if (size == 0) {
            errno = 0;
        } else if (size > sizeof(dir->entry.d_name) || strnlen((char *)response_data(), size) != size - 1 ||
                   (type != PB2_FS_DIRECTORY && type != PB2_FS_REGULAR)) {
            errno = EIO;
        } else {
            memset(&dir->entry, 0, sizeof(dir->entry));
            dir->entry.d_type = type == PB2_FS_DIRECTORY ? DT_DIR : DT_REG;
            memcpy(dir->entry.d_name, response_data(), size);
            result = &dir->entry;
        }
    }
    unlock_fs();
    return result;
}

static int remote_closedir(DIR *base)
{
    remote_dir_t *dir = (remote_dir_t *)base;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    const bool disconnected = dir->remote.generation != pb2_uart_bridge_rpc_generation();
    const bool ok = disconnected || exchange(PB2_FS_CLOSEDIR, 0, dir->remote.handle, 0, 0, 0);
    unlock_fs();
    free(dir);
    return ok ? 0 : -1;
}

static int remote_mkdir(const char *path, mode_t mode) { return path_request(PB2_FS_MKDIR, path, NULL, (uint32_t)mode & 0777U); }
static int remote_rmdir(const char *path) { return path_request(PB2_FS_RMDIR, path, NULL, 0); }
static int remote_rename(const char *src, const char *dst) { return path_request(PB2_FS_RENAME, src, dst, 0); }
static int remote_unlink(const char *path) { return path_request(PB2_FS_UNLINK, path, NULL, 0); }

static const esp_vfs_dir_ops_t s_dir_ops = {
    .stat = remote_stat,
    .unlink = remote_unlink,
    .rename = remote_rename,
    .opendir = remote_opendir,
    .readdir = remote_readdir,
    .closedir = remote_closedir,
    .mkdir = remote_mkdir,
    .rmdir = remote_rmdir,
    .ftruncate = remote_ftruncate,
};

static const esp_vfs_fs_ops_t s_fs_ops = {
    .write = remote_write,
    .lseek = remote_seek,
    .read = remote_read,
    .pread = remote_pread,
    .open = remote_open,
    .close = remote_close,
    .fstat = remote_fstat,
    .fsync = remote_fsync,
    .dir = &s_dir_ops,
};

esp_err_t pb2_remote_fs_register(void)
{
    if (s_fs != NULL) return ESP_OK;
    s_mutex = xSemaphoreCreateMutex();
    if (s_mutex == NULL) return ESP_ERR_NO_MEM;
    s_fs = heap_caps_calloc(1, sizeof(*s_fs), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    const esp_err_t err = s_fs != NULL
        ? esp_vfs_register_fs("/sdcard", &s_fs_ops, ESP_VFS_FLAG_STATIC, NULL)
        : ESP_ERR_NO_MEM;
    if (err != ESP_OK) {
        free(s_fs);
        s_fs = NULL;
        vSemaphoreDelete(s_mutex);
        s_mutex = NULL;
    }
    return err;
}

#else

esp_err_t pb2_remote_fs_register(void) { return ESP_ERR_NOT_SUPPORTED; }
esp_err_t pb2_remote_fs_refresh(uint64_t *total, uint64_t *available)
{
    (void)total;
    (void)available;
    return ESP_ERR_NOT_SUPPORTED;
}
uint32_t pb2_remote_fs_generation(void) { return 0U; }
bool pb2_remote_fs_available(void) { return false; }

int pb2_remote_fs_file_size(const char *path, uint64_t *size)
{
    (void)path;
    (void)size;
    errno = ENOSYS;
    return -1;
}

int pb2_remote_fs_is_directory(const char *path, bool *is_dir)
{
    (void)path;
    (void)is_dir;
    errno = ENOSYS;
    return -1;
}

ssize_t pb2_remote_fs_read_at(const char *path, uint64_t offset, void *data, size_t size)
{
    (void)path;
    (void)offset;
    (void)data;
    (void)size;
    errno = ENOSYS;
    return -1;
}

ssize_t pb2_remote_fs_write_at(const char *path, uint64_t offset, const void *data, size_t size)
{
    (void)path;
    (void)offset;
    (void)data;
    (void)size;
    errno = ENOSYS;
    return -1;
}

int pb2_remote_fs_resize(const char *path, uint64_t size)
{
    (void)path;
    (void)size;
    errno = ENOSYS;
    return -1;
}

#endif

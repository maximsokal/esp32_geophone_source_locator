#pragma once

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/stat.h>

#ifdef _WIN32
#include <io.h>
#include <windows.h>
#include <winioctl.h>

#ifdef _MSC_VER
typedef SSIZE_T ssize_t;
#endif
typedef struct _stat64 host_file_stat_t;
#define host_file_stat _stat64
#define host_file_tell _ftelli64
#define host_file_seek _fseeki64
#define host_file_close _close
#define host_file_sync _commit

#ifndef S_ISDIR
#define S_ISDIR(mode) (((mode) & _S_IFMT) == _S_IFDIR)
#endif
#ifndef S_ISREG
#define S_ISREG(mode) (((mode) & _S_IFMT) == _S_IFREG)
#endif

static inline int host_file_open(const char *path, int flags)
{
    return _open(path, flags | _O_BINARY, _S_IREAD | _S_IWRITE);
}

static inline bool host_file_mark_sparse(int fd)
{
    DWORD returned;
    return DeviceIoControl((HANDLE)_get_osfhandle(fd), FSCTL_SET_SPARSE,
        NULL, 0, NULL, 0, &returned, NULL) != 0;
}

static inline int host_file_resize(int fd, int64_t length)
{
    /* The CRT extends a file by writing zeros. Set EOF directly to keep holes. */
    const HANDLE handle = (HANDLE)_get_osfhandle(fd);
    LARGE_INTEGER end;
    end.QuadPart = length;
    if (SetFilePointerEx(handle, end, NULL, FILE_BEGIN) && SetEndOfFile(handle)) {
        return 0;
    }
    const DWORD error = GetLastError();
    errno = error == ERROR_DISK_FULL ? ENOSPC : (error == ERROR_ACCESS_DENIED ? EACCES : EIO);
    return -1;
}

static inline ssize_t host_file_read(int fd, void *data, size_t size)
{
    if (size > INT_MAX) {
        errno = EOVERFLOW;
        return -1;
    }
    return _read(fd, data, (unsigned)size);
}

static inline ssize_t host_file_read_at(int fd, void *data, size_t size, int64_t offset)
{
    return _lseeki64(fd, offset, SEEK_SET) < 0 ? -1 : host_file_read(fd, data, size);
}

static inline ssize_t host_file_write_at(int fd, const void *data, size_t size, int64_t offset)
{
    if (size > INT_MAX) {
        errno = EOVERFLOW;
        return -1;
    }
    return _lseeki64(fd, offset, SEEK_SET) < 0 ? -1 : _write(fd, data, (unsigned)size);
}

static inline bool host_file_stayed_sparse(const char *path, unsigned written_units)
{
    DWORD high = 0;
    SetLastError(NO_ERROR);
    const DWORD low = GetCompressedFileSizeA(path, &high);
    /* The workspace NTFS volume allocates sparse data in 64 KiB units. */
    return (low != INVALID_FILE_SIZE || GetLastError() == NO_ERROR) &&
        (((uint64_t)high << 32) | low) <= (uint64_t)written_units * 65536U;
}
#else
#include <unistd.h>

typedef struct stat host_file_stat_t;
#define host_file_stat stat
#define host_file_tell ftello
#define host_file_seek fseeko
#define host_file_close close
#define host_file_sync fsync
#define host_file_resize ftruncate
#define host_file_read_at pread
#define host_file_write_at pwrite

static inline int host_file_open(const char *path, int flags)
{
    return open(path, flags, 0600);
}

static inline bool host_file_mark_sparse(int fd)
{
    /* POSIX positional writes and truncation leave unwritten ranges as holes. */
    return fd >= 0;
}

static inline bool host_file_stayed_sparse(const char *path, unsigned written_units)
{
    (void)written_units;
    struct stat info;
    return stat(path, &info) == 0 && (uint64_t)info.st_blocks * 512U < 65536U;
}
#endif

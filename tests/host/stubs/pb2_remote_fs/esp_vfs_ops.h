#pragma once

#include "esp_err.h"
#include "esp_vfs.h"
#include <dirent.h>
#include <sys/stat.h>

#ifdef _MSC_VER
typedef int mode_t;
#define S_IFREG _S_IFREG
#define S_IFDIR _S_IFDIR
#define O_ACCMODE (_O_WRONLY | _O_RDWR)
/* MSVC's CRT has no portable POSIX error names for these two statuses. */
#ifndef ESTALE
#define ESTALE 116
#endif
#ifndef ENOTCONN
#define ENOTCONN 126
#endif
#endif

typedef struct {
    int (*stat)(const char *, struct stat *);
    int (*unlink)(const char *);
    int (*rename)(const char *, const char *);
    DIR *(*opendir)(const char *);
    struct dirent *(*readdir)(DIR *);
    int (*closedir)(DIR *);
    int (*mkdir)(const char *, mode_t);
    int (*rmdir)(const char *);
    int (*ftruncate)(int, off_t);
} esp_vfs_dir_ops_t;

typedef struct {
    ssize_t (*write)(int, const void *, size_t);
    off_t (*lseek)(int, off_t, int);
    ssize_t (*read)(int, void *, size_t);
    ssize_t (*pread)(int, void *, size_t, off_t);
    int (*open)(const char *, int, int);
    int (*close)(int);
    int (*fstat)(int, struct stat *);
    int (*fsync)(int);
    const esp_vfs_dir_ops_t *dir;
} esp_vfs_fs_ops_t;

esp_err_t esp_vfs_register_fs(const char *path, const esp_vfs_fs_ops_t *ops, int flags, void *ctx);

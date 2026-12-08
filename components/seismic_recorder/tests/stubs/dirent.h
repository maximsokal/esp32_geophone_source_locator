#pragma once

#ifndef _MSC_VER
#include_next <dirent.h>
#else

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>
#include <string.h>
#include <windows.h>

struct dirent
{
    char d_name[MAX_PATH];
};

typedef struct
{
    HANDLE handle;
    WIN32_FIND_DATAA data;
    bool first;
    struct dirent entry;
} DIR;

static DIR *opendir(const char *path)
{
    if (path == NULL) {
        errno = EINVAL;
        return NULL;
    }

    char pattern[MAX_PATH];
    const int written = snprintf(pattern, sizeof(pattern), "%s\\*", path);
    if (written < 0 || written >= (int)sizeof(pattern)) {
        errno = ENAMETOOLONG;
        return NULL;
    }

    DIR *directory = (DIR *)calloc(1U, sizeof(*directory));
    if (directory == NULL) {
        errno = ENOMEM;
        return NULL;
    }
    directory->handle = FindFirstFileA(pattern, &directory->data);
    if (directory->handle == INVALID_HANDLE_VALUE) {
        const DWORD error = GetLastError();
        errno = (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND) ? ENOENT :
                (error == ERROR_ACCESS_DENIED ? EACCES : EIO);
        free(directory);
        return NULL;
    }
    directory->first = true;
    return directory;
}

static struct dirent *readdir(DIR *directory)
{
    if (directory == NULL) {
        errno = EBADF;
        return NULL;
    }

    for (;;) {
        const BOOL available = directory->first
            ? TRUE
            : FindNextFileA(directory->handle, &directory->data);
        directory->first = false;
        if (!available) {
            if (GetLastError() != ERROR_NO_MORE_FILES) errno = EIO;
            return NULL;
        }
        if (strcmp(directory->data.cFileName, ".") == 0 ||
            strcmp(directory->data.cFileName, "..") == 0) {
            continue;
        }
        strncpy(directory->entry.d_name, directory->data.cFileName, MAX_PATH - 1U);
        directory->entry.d_name[MAX_PATH - 1U] = '\0';
        return &directory->entry;
    }
}

static int closedir(DIR *directory)
{
    if (directory == NULL) {
        errno = EBADF;
        return -1;
    }
    const BOOL closed = FindClose(directory->handle);
    free(directory);
    if (!closed) errno = EIO;
    return closed ? 0 : -1;
}

#endif

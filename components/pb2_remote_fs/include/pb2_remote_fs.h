#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#include "esp_err.h"

esp_err_t pb2_remote_fs_register(void);
esp_err_t pb2_remote_fs_refresh(uint64_t *total, uint64_t *available);
bool pb2_remote_fs_available(void);
uint32_t pb2_remote_fs_generation(void);
/* ESP-IDF uses 32-bit off_t. Archive readers that already track 64-bit
 * offsets use the same remote file service without narrowing those offsets. */
int pb2_remote_fs_file_size(const char *path, uint64_t *size);
int pb2_remote_fs_is_directory(const char *path, bool *is_dir);
ssize_t pb2_remote_fs_read_at(const char *path, uint64_t offset, void *data, size_t size);
ssize_t pb2_remote_fs_write_at(const char *path, uint64_t offset, const void *data, size_t size);
/* Resize an existing regular file and synchronize it before reporting success. */
int pb2_remote_fs_resize(const char *path, uint64_t size);

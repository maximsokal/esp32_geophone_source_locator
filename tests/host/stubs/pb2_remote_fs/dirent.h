#pragma once
#include <stdint.h>

typedef struct { uint16_t dd_vfs_idx, dd_rsv; } DIR;
struct dirent { unsigned d_ino; uint8_t d_type; char d_name[256]; };
#define DT_REG 1
#define DT_DIR 2

#ifdef __cplusplus
extern "C" {
#endif
DIR *opendir(const char *path);
struct dirent *readdir(DIR *directory);
int closedir(DIR *directory);
#ifdef __cplusplus
}
#endif

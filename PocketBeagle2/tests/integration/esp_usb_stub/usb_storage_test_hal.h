#pragma once
#include <stdbool.h>
#include <sys/types.h>
#include "esp_vfs_ops.h"
#ifdef __cplusplus
extern "C" {
#endif
void test_usb_attach(int fd);
void test_usb_drop(bool tx, bool rx);
const esp_vfs_fs_ops_t *test_usb_vfs(void);
#ifdef __cplusplus
}
#endif

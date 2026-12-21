#pragma once
#include <stdbool.h>
#include <sys/types.h>
#include "esp_vfs_ops.h"
#ifdef __cplusplus
extern "C" {
#endif
void test_usb_attach(int fd);
void test_usb_drop(bool tx, bool rx);
unsigned test_usb_read_requests(void);
bool test_usb_dropped_mkdir(void);
void test_usb_hold_info_ack(bool hold);
size_t test_usb_last_info_ack(void *data, size_t size);
bool test_usb_inject(const void *data, size_t size);
const esp_vfs_fs_ops_t *test_usb_vfs(void);
#ifdef __cplusplus
}
#endif

#pragma once
#include <stdbool.h>


void app_startup_run(void);
void app_startup_notify_remote_storage(void);
void app_startup_stop_remote_storage(void);
bool app_startup_remote_storage_running(void);
void app_startup_wait_for_remote_ui(void);

#pragma once
#include "esp_err.h"
#define STORAGE_MANAGER_OBJECTS_PATH ""
esp_err_t storage_manager_operation_begin(void);
void storage_manager_operation_end(void);

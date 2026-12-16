#pragma once
#include <stdbool.h>
#include "esp_err.h"
bool wifi_manager_is_running(void);
bool wifi_manager_is_radio_state_uncertain(void);
esp_err_t wifi_manager_start(void);
esp_err_t wifi_manager_stop(void);

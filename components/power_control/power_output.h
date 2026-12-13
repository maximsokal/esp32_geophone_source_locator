#pragma once

#include "power_control.h"


esp_err_t power_output_init(void);


void power_output_pulse_off(void);
esp_err_t power_output_pulse_off_guarded(power_shutdown_guard_t guard);

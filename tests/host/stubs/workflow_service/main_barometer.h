#pragma once

#include "../workflow_wfa/main_barometer.h"

#include <stdbool.h>

void main_barometer_cancel_polling(void);
void main_barometer_set_placement_polling(bool enable);
void main_barometer_cancel_height_reference_capture(uint16_t generation);

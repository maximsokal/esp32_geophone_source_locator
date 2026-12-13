#include <stdbool.h>
#pragma once

void object_recovery_stop_background(void);

void object_recovery_request_stop_background(void);
bool object_recovery_is_running(void);

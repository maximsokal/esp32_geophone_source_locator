#pragma once

#include <stdbool.h>

#ifndef SEISMIC_RECORDER_SESSION_ID_SIZE
#define SEISMIC_RECORDER_SESSION_ID_SIZE 16U
#endif

bool seismic_recorder_is_recording_object(const char *object_id);

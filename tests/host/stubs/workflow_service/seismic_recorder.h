#pragma once

#define SEISMIC_RECORDER_SESSION_ID_SIZE 16U

#include "../../../../components/seismic_recorder/include/seismic_recorder_tag_layout.h"
esp_err_t seismic_recorder_read_session_tag_layout(const char *object_id, const char *session_id,
    seismic_recorder_tag_layout_t *layout);

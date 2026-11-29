#pragma once

#include <stddef.h>

#include "esp_err.h"

/*
 * Issue #50: the source search volume a recording was made for, kept with the session as <session>/search-volume.json:
 *   {"version":1,"horizontal_m":20,"below_m":20}
 * Written once when the recording starts and never rewritten. A session without it (recorded before it, or when writing it failed) is searched only near
 * the sensors, as before.
 */

#define SEISMIC_RECORDER_SEARCH_VOLUME_FILE "search-volume.json"
#define SEISMIC_RECORDER_SEARCH_VOLUME_MAX_BYTES 128U
/* How far the volume of a new recording extends beyond the scanned envelope: on both sides in X and Y, and downward. */
#define SEISMIC_RECORDER_SEARCH_HORIZONTAL_M 20.0
#define SEISMIC_RECORDER_SEARCH_BELOW_M 20.0
#define SEISMIC_RECORDER_SEARCH_MAX_EXTENT_M 100.0

esp_err_t seismic_recorder_search_volume_format(char *out, size_t size, double horizontal_m, double below_m);

/* ESP_ERR_INVALID_RESPONSE for anything but version 1 with both extents in (0, SEISMIC_RECORDER_SEARCH_MAX_EXTENT_M]. */
esp_err_t seismic_recorder_search_volume_parse(const char *json, double *horizontal_m_out, double *below_m_out);

/* The extents of a new recording, written into its session directory. A failure is remembered for seismic_recorder_search_volume_write_error. */
esp_err_t seismic_recorder_write_session_search_volume(const char *object_id, const char *session_id);

/*
 * Why the session recorded last could not be given its search volume, so the operator is told that it will be searched near the sensors only.
 * ESP_OK for every other session (kept in RAM: after a restart such a session simply has no volume file).
 */
esp_err_t seismic_recorder_search_volume_write_error(const char *object_id, const char *session_id);

/* ESP_ERR_NOT_FOUND: the session has none. Outputs are zero on every failure. */
esp_err_t seismic_recorder_read_session_search_volume(
    const char *object_id,
    const char *session_id,
    double *horizontal_m_out,
    double *below_m_out
);

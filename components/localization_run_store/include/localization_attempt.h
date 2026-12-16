#pragma once

#include <stdint.h>
#include "esp_err.h"

/* The single live writer scans only on admission to a session. */
esp_err_t localization_run_store_resume_live(const char *object_id, const char *session_id, uint64_t *id);

/* Reserve a strictly increasing per-session generation. Until publication
 * both run and pick listings hide the generation, including after restart. */
esp_err_t localization_run_store_begin_attempt(const char *object_id, const char *session_id, uint64_t *id);
esp_err_t localization_run_store_publish_attempt(const char *object_id, const char *session_id, uint64_t id);

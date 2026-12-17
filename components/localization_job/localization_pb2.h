#pragma once
#include "localization_calculate.h"
#include "localization_archive_capacity.h"

esp_err_t localization_pb2_import(const char *object, const char *session, uint64_t attempt,
                                  const char *text, localization_calculate_summary_t *summary);

esp_err_t localization_pb2_run(const char *object, const char *session,
    const localization_calculate_config_t *config, uint32_t budget_ms, uint64_t attempt,
    localization_calculate_summary_t *summary);

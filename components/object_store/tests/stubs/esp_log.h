#pragma once

#include <stdint.h>

static inline void object_store_test_log(const char *tag, const char *format, ...)
{
    (void)tag;
    (void)format;
}

#define ESP_LOGI(...) object_store_test_log(__VA_ARGS__)
#define ESP_LOGW(...) object_store_test_log(__VA_ARGS__)
#define ESP_LOGE(...) object_store_test_log(__VA_ARGS__)

static inline uint32_t esp_log_timestamp(void) { return 0U; }

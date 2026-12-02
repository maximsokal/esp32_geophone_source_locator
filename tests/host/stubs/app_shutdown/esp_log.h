#pragma once

static inline void esp_log_noop(const char *tag, const char *fmt, ...)
{
    (void)tag;
    (void)fmt;
}

#define ESP_LOGI(tag, ...) esp_log_noop((tag), __VA_ARGS__)
#define ESP_LOGW(tag, ...) esp_log_noop((tag), __VA_ARGS__)
#define ESP_LOGE(tag, ...) esp_log_noop((tag), __VA_ARGS__)

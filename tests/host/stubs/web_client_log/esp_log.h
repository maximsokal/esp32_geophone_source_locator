#pragma once

#include <stdarg.h>

/* Defined by the test: it keeps every printed line. */
void test_esp_log(const char *tag, const char *format, ...);

#define ESP_LOGI(tag, ...) test_esp_log((tag), __VA_ARGS__)
#define ESP_LOGW(tag, ...) test_esp_log((tag), __VA_ARGS__)
#define ESP_LOGE(tag, ...) test_esp_log((tag), __VA_ARGS__)

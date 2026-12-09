#pragma once

#ifdef PB2_USB_TEST_CAPTURE_LOGS
void pb2_test_log_info(const char* tag, const char* format, ...) __attribute__((format(printf, 2, 3)));
#define ESP_LOGI(tag, ...) pb2_test_log_info(tag, __VA_ARGS__)
#else
#define ESP_LOGI(tag, fmt, ...) ((void)0)
#endif
#define ESP_LOGW(tag, fmt, ...) ((void)0)
#define ESP_LOGE(tag, fmt, ...) ((void)0)
#define ESP_LOGD(tag, fmt, ...) ((void)0)

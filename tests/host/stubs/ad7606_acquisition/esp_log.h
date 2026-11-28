#pragma once

#include <stdarg.h>

static inline void test_log(const char *tag, const char *format, ...)
{
    (void)tag;
    (void)format;
}

/* The format strings of warnings and errors, as they are printed: a test can tell whether a line was printed, and when. Defined by the test. */
void test_log_record(const char *format);

static inline void test_log_failure(const char *tag, const char *format, ...)
{
    (void)tag;
    test_log_record(format);
}

#define ESP_LOGI(...) test_log(__VA_ARGS__)
#define ESP_LOGW(...) test_log_failure(__VA_ARGS__)
#define ESP_LOGE(...) test_log_failure(__VA_ARGS__)

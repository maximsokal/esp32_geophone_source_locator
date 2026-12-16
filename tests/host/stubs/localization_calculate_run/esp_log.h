#pragma once

#define ESP_LOGE(tag, format, ...) ((void)0)
#define ESP_LOGW(tag, format, ...) ((void)0)
/* Keep log arguments type-checked even in silent host tests. */
#include <stdio.h>
#define ESP_LOGI(tag, ...) do { (void)(tag); if (0) (void)printf(__VA_ARGS__); } while (0)

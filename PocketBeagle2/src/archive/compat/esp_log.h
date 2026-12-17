#pragma once
#include <stdio.h>
#define ESP_LOGE(tag, ...) do {fprintf(stderr, "%s: ",tag); fprintf(stderr,__VA_ARGS__); fputc(10,stderr);} while(0)
#define ESP_LOGI ESP_LOGE
#define ESP_LOGW ESP_LOGE

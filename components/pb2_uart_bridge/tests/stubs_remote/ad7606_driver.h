#pragma once
#include <stdbool.h>
#include <stdint.h>
bool ad7606_raw_to_uv_for_config(int16_t raw, uint8_t os, uint32_t full_scale_mv, float *uv);

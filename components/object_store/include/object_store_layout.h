#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

/* Proposed placement only. Never implies current calibration or permission to record. */
typedef struct {
    uint32_t revision;
    bool tags;
    char frame[48];
    uint8_t identity[5][10]; /* channel order: node, hardware ID length, bytes */
    int32_t xyz[4][3];       /* node order, relative to MAIN in mm */
} object_store_layout_t;

esp_err_t object_store_layout_read(const char *id, object_store_layout_t *out);
/* Compare-and-swap. On success revision becomes the committed version. */
esp_err_t object_store_layout_save(const char *id, object_store_layout_t *layout);

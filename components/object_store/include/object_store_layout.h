#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include "esp_err.h"

/* Proposed placement only. Never implies current calibration or permission to record. */
typedef struct {
    uint32_t revision;
    bool tags;
    char frame[48];
    uint8_t identity[5][10]; /* channel order: node, hardware ID length, bytes */
    int32_t xyz[4][3];       /* node order, relative to MAIN in mm */
} object_store_layout_t;

#define OBJECT_STORE_LAYOUT_PAGE_SIZE 8U
typedef struct {
    object_store_layout_t placement;
    uint64_t saved_at_ms; /* Unix time, zero if the clock was not synchronized. */
} object_store_layout_entry_t;

typedef struct {
    object_store_layout_entry_t entries[OBJECT_STORE_LAYOUT_PAGE_SIZE];
    size_t count;
    uint32_t next_revision;
    uint32_t latest_revision;
} object_store_layout_page_t;

/* Start at revision zero for the latest page, then pass next_revision while nonzero. */
esp_err_t object_store_layout_history(const char *id, uint32_t start_revision, object_store_layout_page_t *page);

esp_err_t object_store_layout_read(const char *id, object_store_layout_t *out);
/* Compare-and-swap. On success revision becomes the committed version. */
esp_err_t object_store_layout_save(const char *id, object_store_layout_t *layout);

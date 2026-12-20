#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef struct {
    uint64_t first, last;
    uint16_t span[8];
} cable_window_t;

typedef struct {
    uint32_t generation;
    uint64_t last;
    uint16_t history[6][8], before[8], after[8];
    unsigned count, write, settling, observations;
    bool pending;
} cable_watch_t;

/* Diagnostic only. Bit 0 is V1. Zero or multiple bits cannot identify a cable. */
bool cable_window_parse(const char *text, cable_window_t *window);
void cable_watch_reset(cable_watch_t *watch, uint32_t generation);
bool cable_watch_start(cable_watch_t *watch);
bool cable_watch_observe(cable_watch_t *watch, const cable_window_t *window, uint8_t *candidates);

#include "app_cable_watch.h"

#include <string.h>

static bool decimal(const char **p, const char *prefix, uint64_t *value)
{
    const size_t size = strlen(prefix);
    if (strncmp(*p, prefix, size) != 0) return false;
    const char *start = *p + size;
    *p = start;
    *value = 0;
    while (**p >= '0' && **p <= '9') {
        const unsigned digit = (unsigned)(**p - '0');
        if (*value > (UINT64_MAX - digit) / 10U) return false;
        *value = *value * 10U + digit;
        ++*p;
    }
    return *p != start;
}

bool cable_window_parse(const char *text, cable_window_t *window)
{
    uint64_t count, value;
    if (!decimal(&text, "ADC8 v=1 first=", &window->first) ||
        !decimal(&text, " last=", &window->last) || !decimal(&text, " n=", &count) ||
        count < 400U || count > 600U || window->last < window->first ||
        window->last - window->first != count - 1U) return false;
    for (unsigned i = 0; i < 8; ++i) {
        if (!decimal(&text, i ? "," : " gaps=0 frst_bad=0 ab_bad=0 map_bad=0 span=", &value) ||
            value > UINT16_MAX) return false;
        window->span[i] = (uint16_t)value;
    }
    return *text == ' ' || *text == 0;
}

void cable_watch_reset(cable_watch_t *watch, uint32_t generation)
{
    memset(watch, 0, sizeof(*watch));
    watch->generation = generation;
}

bool cable_watch_start(cable_watch_t *watch)
{
    if (watch->count < 3U || watch->pending) return false;
    for (unsigned i = 0; i < 8; ++i) {
        // Require activity in at least two windows. Ignore a single unplug spike.
        uint16_t largest = 0, second = 0;
        for (unsigned j = 0; j < watch->count; ++j) {
            const uint16_t span = watch->history[j][i];
            if (span > largest) { second = largest; largest = span; }
            else if (span > second) second = span;
        }
        watch->before[i] = second;
        watch->after[i] = 0;
    }
    watch->settling = 1; // the first arriving window may straddle the disconnect
    watch->observations = 0;
    watch->pending = true;
    return true;
}

bool cable_watch_observe(cable_watch_t *watch, const cable_window_t *window, uint8_t *candidates)
{
    *candidates = 0;
    if (watch->count && window->first != watch->last + 1U)
        cable_watch_reset(watch, watch->generation);
    watch->last = window->last;
    memcpy(watch->history[watch->write], window->span, sizeof(window->span));
    watch->write = (watch->write + 1U) % 6U;
    if (watch->count < 6U) ++watch->count;
    if (!watch->pending) return false;
    if (watch->settling) {
        --watch->settling;
        return false;
    }
    for (unsigned i = 0; i < 8; ++i) {
        if (window->span[i] > watch->after[i]) watch->after[i] = window->span[i];
    }
    if (++watch->observations < 2U) return false;
    // Observed quiet inputs spanned <=13 codes. Require two quiet windows
    // and at least a fourfold drop from above the 32-code (~5 mV) band.
    for (unsigned i = 0; i < 8; ++i) {
        if (watch->before[i] > 32U && watch->after[i] <= 32U &&
            watch->before[i] >= 4U * watch->after[i]) *candidates |= (uint8_t)(1U << i);
    }
    watch->pending = false;
    return true;
}

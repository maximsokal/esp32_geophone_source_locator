#include "app_cable_watch.h"

#include <assert.h>
#include <stdio.h>

static bool sample(cable_watch_t *w, unsigned t, unsigned active, uint8_t *mask)
{
    cable_window_t x = {.first = t * 500U, .last = t * 500U + 499U};
    for (unsigned i = 0; i < 8; ++i)
        x.span[i] = (uint16_t)((active & (1U << i)) ? 2000 + i : 13);
    return cable_watch_observe(w, &x, mask);
}

static void run_step(unsigned dropped, bool gap)
{
    cable_watch_t w;
    cable_watch_reset(&w, 7);
    assert(!cable_watch_start(&w));
    uint8_t mask = 0;
    for (unsigned t = 0; t < 8; ++t) assert(!sample(&w, t, 0xff, &mask));
    assert(cable_watch_start(&w));
    assert(!sample(&w, 8, 0xff, &mask));
    assert(!sample(&w, gap ? 11 : 9, 255U - dropped, &mask));
    assert(sample(&w, gap ? 12 : 10, 255U - dropped, &mask) == !gap);
    assert(mask == (gap ? 0U : dropped));
    assert(!w.pending);
    assert(!sample(&w, 13, 0, &mask));
}

int main(void)
{
    cable_window_t x;
    assert(cable_window_parse("ADC8 v=1 first=4294967296 last=4294967795 n=500 gaps=0 frst_bad=0 ab_bad=0 map_bad=0 span=0,2,3,65535,5,6,7,8 ab_mask=0", &x));
    assert(x.span[3] == 65535 && x.first == 4294967296ULL && x.span[7] == 8);
    assert(!cable_window_parse("ADC8 v=1 first=18446744073709551616 last=499 n=500", &x));
    assert(!cable_window_parse("ADC8 v=1 first=0 last=499 n=500 gaps=0 frst_bad=0 ab_bad=1 map_bad=0 span=0,2,3,4,5,6,7,8", &x));
    assert(!cable_window_parse("ADC8 v=1 first=0 last=499 n=500 gaps=0 frst_bad=0 ab_bad=0 map_bad=0 span=0,2,3,4,5,6,7,65536", &x));
    for (unsigned i = 0; i < 256; ++i) {
        run_step(i, false);
        run_step(i, true);
    }
    cable_watch_t w = {0};
    uint8_t mask;
    for (unsigned t = 0; t < 6; ++t) assert(!sample(&w, t, t == 5 ? 255 : 0, &mask));
    assert(cable_watch_start(&w));
    assert(!sample(&w, 6, 0, &mask));
    assert(!sample(&w, 7, 0, &mask));
    assert(sample(&w, 8, 0, &mask) && mask == 0);
    puts("cable_watch OK");
    return 0;
}

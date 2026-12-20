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
    assert(!cable_window_parse("ADC8 v=1 first=0 last=499 n=500 gaps=0 frst_bad=0 ab_bad=0 map_bad=0 span=0,2,3,4,5,6,7,8 ab_mask=1", &x));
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
    pb2_cable_event_t event = {0};
    cable_watch_reset(&w, 8);
    w.before[3] = 26845;
    w.after[3] = 339;
    cable_watch_result(&w, 0, &event);
    assert(event.result == PB2_CABLE_DROP && event.input == 4 && event.after == 339);
    cable_watch_result(&w, 1, &event);
    assert(event.result == PB2_CABLE_UNCLEAR && !event.input);
    w.before[3] = 16 * 339 - 1;
    cable_watch_result(&w, 0, &event);
    assert(event.result == PB2_CABLE_UNCLEAR && !event.input);
    w.before[0] = 25174;
    w.after[0] = 18;
    cable_watch_result(&w, 1, &event);
    assert(event.result == PB2_CABLE_QUIET && event.input == 1 && event.before == 25174);
    pb2_adc8_t adc = {0};
    const char *body = " A12345678=0,-1,2,3,4,5,6,7 lo=0,-2,0,-32768,0,0,0,0 hi=0,0,3,32767,5,6,7,8"
                       " lo_at=0,1,2,3,4,5,6,7 hi_at=8,9,10,11,12,13,14,499 lost=0";
    x = (cable_window_t){.first = 0, .last = 499, .span = {0,2,3,65535,5,6,7,8}};
    assert(cable_adc8_parse(body, &x, &adc));
    assert(adc.low[3] == -32768 && adc.high[3] == 32767 && adc.latest[1] == -1);
    assert(!cable_adc8_parse(" A12345678=32768,1,2,3,4,5,6,7", &x, &adc));
    x.last = 498;
    assert(!cable_adc8_parse(body, &x, &adc));
    x.span[0] = 1;
    x.last = 499;
    assert(!cable_adc8_parse(body, &x, &adc));
    puts("cable_watch OK");
    return 0;
}

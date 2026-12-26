/* Reuse the pin-driven ADC8 fixture and its assertions without changing the unit test. */
#define main geophone_regression_main
#include "geophone_calibration_test.c"
#undef main

int main(void)
{
    init_fixture();
    run(GEO_OK);
    assert(snapshot().timing.status == GEO_TIMING_OK);
    delay_us[2] = 1000;
    run(GEO_OK);
    geo_timing_result_t delayed = snapshot().timing;
    assert(delayed.status == GEO_TIMING_SKEW && abs(delayed.delay_us[2] - 1000) < 90);
    fprintf(stderr, "G3 +1000 us detected, estimate %+d us, spread %u us\n",
            delayed.delay_us[2], delayed.spread_us);
    delay_us[2] = 0;
    run(GEO_COIL_OPEN);
    assert(!correction.valid);
    run(GEO_OK);
    const geo_cal_result_t result = snapshot();
    puts("[");
    for (unsigned i = 0; i < 4; ++i) {
        const geo_cal_channel_t *ch = &result.channels[i];
        printf("{\"gain\":%g,\"zero_mv\":%g,\"measured_gain\":%.9g,\"measured_zero_mv\":%.9g,"
               "\"ohm\":%.9g,\"scale\":%.9g,\"offset\":%.9g}%s\n",
               gains[i], zero[i], ch->gain, ch->offset_mv, ch->resistance_ohm,
               correction.scale[i], correction.offset[i], i == 3 ? "" : ",");
    }
    puts("]");
    return 0;
}

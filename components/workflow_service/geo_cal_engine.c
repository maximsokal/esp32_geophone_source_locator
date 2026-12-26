#include "geo_cal_engine.h"

#include <math.h>
#include <string.h>

/* KiCad sheet 13. Power-down selects the MCP4725 1 kOhm pull-down.
 * Keep the mass stationary at zero between relay changes and the step. */
const geo_drive_t geo_sequence[GC_COUNT] = {
    [GC_REF]       = {1500, false, false, false, false},
    [GC_ZERO]      = {0, true, false, false, true},
    [GC_P1]        = {70, true, false, false, false},
    [GC_P2]        = {150, true, false, false, false},
    [GC_P3]        = {240, true, false, false, false},
    [GC_P4]        = {300, true, false, false, false},
    [GC_N1]        = {380, true, false, true, false},
    [GC_N2]        = {300, true, false, true, false},
    [GC_N3]        = {210, true, false, true, false},
    [GC_N4]        = {150, true, false, true, false},
    [GC_TOP]       = {500, true, false, false, false},
    [GC_BOTTOM]    = {0, true, false, true, false},
    [GC_REST]      = {0, true, true, false, true},
    [GC_STEP]      = {1650, true, true, false, false},
    [GC_PATH_ZERO] = {0, false, true, false, true},
    [GC_PATH]      = {100, false, true, false, false},
    [GC_RELEASE]   = {100, false, false, false, false},
    [GC_RETURN]    = {0, false, false, false, true},
};

static const unsigned amps[] = {0, 1, 4, 5};
static const unsigned coils[] = {2, 3, 6, 7};
static const float mv_per_code = 5000.0f / 32768.0f;
/* ADC8 v1 emits nominally one second at 500 Hz. Wait 300 ms for the
 * relay, RC and preview latency before accepting an entire stable window. */
enum { SETTLE_FRAMES = 150, MIN_FRAMES = 400, MAX_FRAMES = 600 };

static void fault(geo_cal_channel_t *ch, geo_cal_fault_t reason)
{
    if (ch->fault == GEO_OK) ch->fault = reason;
}

/* Fit a common slope and two intercepts. The GPIO high level and R4..R6
 * tolerances shift all negative points equally. Never use that shift as gain. */
static void fit(geo_cal_channel_t *ch, const float x[8], const float y[8])
{
    double mx[2] = {0}, my[2] = {0}, xx = 0, xy = 0;
    for (unsigned j = 0; j < 8; ++j) {
        mx[j/4] += x[j] / 4.0;
        my[j/4] += y[j] / 4.0;
    }
    for (unsigned j = 0; j < 8; ++j) {
        const double dx = x[j] - mx[j/4];
        xx += dx * dx;
        xy += dx * (y[j] - my[j/4]);
    }
    if (xx < 1.0) {
        fault(ch, GEO_AMP);
        return;
    }
    ch->gain = (float)(xy / xx);
    for (unsigned j = 0; j < 8; ++j) {
        const double residual = y[j] - my[j/4] - ch->gain * (x[j] - mx[j/4]);
        ch->nonlinearity_mv = fmaxf(ch->nonlinearity_mv, (float)fabs(residual));
    }
    /* Prototype limits, in mV at the ADC, for nominal x1000 DAT378 modules. */
    if (ch->gain < 700 || ch->gain > 1300 || fabsf(ch->offset_mv) > 500 ||
        ch->noise_mv > 100 || ch->nonlinearity_mv > 75 ||
        fabs(my[0] - mx[0] * ch->gain - ch->offset_mv) > 100 ||
        y[4] >= ch->offset_mv - 200 || y[7] >= ch->offset_mv - 1800)
        fault(ch, GEO_AMP);
}

static void measure_pair(geo_cal_channel_t *ch, float mv, float source)
{
    ch->steady_mv = mv;
    if (mv < 5) fault(ch, GEO_SHORT);
    else if (mv > 1000) fault(ch, GEO_CABLE_OPEN);
    else if (mv >= 100) fault(ch, GEO_COIL_OPEN);
    else if (mv < 36 || mv > 52) fault(ch, GEO_RESISTANCE);
    else if (ch->peak_mv < mv + 10 || ch->peak_mv > 3.5f * mv) fault(ch, GEO_MOTION);
    /* 10k injection resistor. Subtract the parallel ADC input conductance.
     * This is the entire pair (including shunt and cable), not the bare coil. */
    if (mv > 0 && mv < 1000 && source > 1.01f * mv)
        ch->resistance_ohm = 10000.0f * mv / (source - 1.01f * mv);
}

static void observe(geo_engine_t *e, unsigned i, const pb2_adc8_t *w)
{
    geo_cal_channel_t *ch = &e->result.channels[i];
    const unsigned a = amps[i], g = coils[i];
    const float y = w->latest[a] * mv_per_code, v = w->latest[g] * mv_per_code;
    const float span = (w->high[a] - w->low[a]) * mv_per_code;
    const float ripple = (w->high[g] - w->low[g]) * mv_per_code;
    const geo_phase_t phase = e->phase;
    /* Each spare ADC input is downstream of 10k into 1M, except with K5..8 on. */
    const float dac = 1.01f * v;
    if (phase <= GC_BOTTOM) {
        const float nominal = geo_sequence[phase].mv;
        if (fabsf(dac - nominal) > 5 + nominal * 0.08f || ripple > 5)
            fault(ch, GEO_AMP);
    }
    if (phase == GC_REF) {
        e->excitation_mv[i] = dac * 1.1f;
    } else if (phase == GC_ZERO) {
        ch->offset_mv = y;
        ch->noise_mv = span;
    } else if (phase >= GC_P1 && phase <= GC_N4) {
        const unsigned j = phase - GC_P1;
        e->x[i][j] = dac / 101.0f;
        e->y[i][j] = y;
        if (span > 150) fault(ch, GEO_AMP);
        if (phase == GC_N4) fit(ch, e->x[i], e->y[i]);
    } else if (phase == GC_TOP || phase == GC_BOTTOM) {
        const bool top = phase == GC_TOP;
        if (top) ch->clip_positive_mv = y;
        else ch->clip_negative_mv = y;
        const float excursion = top ? y - ch->offset_mv : ch->offset_mv - y;
        const float last = top ? e->y[i][3] - ch->offset_mv : ch->offset_mv - e->y[i][7];
        if (excursion < 2000 || excursion < last - 50 || fabsf(y) >= 4990 || span > 150)
            fault(ch, GEO_AMP);
    } else if (phase == GC_REST) {
        if (fabsf(v) > 4 || ripple > 5) fault(ch, GEO_RESISTANCE);
        e->baseline[i] = v;
    } else if (phase == GC_STEP) {
        measure_pair(ch, v - e->baseline[i], e->excitation_mv[i]);
        if (ripple > 8) fault(ch, GEO_MOTION);
    } else if (phase == GC_PATH_ZERO) {
        e->baseline[i] = y;
        if (fabsf(v) > 3 || fabsf(y - ch->offset_mv) > 300) fault(ch, GEO_PATH);
    } else if (phase == GC_PATH) {
        ch->path_mv = y - e->baseline[i];
        if (v < 1.8f || v > 3.5f || fabsf(ch->path_mv - ch->gain * v) > 450 || span > 200)
            fault(ch, GEO_PATH);
    } else if (phase == GC_RELEASE) {
        if (fabsf(dac - 100) > 12 || fabsf(y - ch->offset_mv) > 600) fault(ch, GEO_PATH);
    } else if (fabsf(v) > 4) fault(ch, GEO_PATH);
}

void geo_engine_begin(geo_engine_t *e, uint32_t generation, uint64_t index)
{
    memset(e, 0, sizeof(*e));
    e->result.state = GEO_CAL_RUNNING;
    e->generation = generation;
    e->settle_index = index + SETTLE_FRAMES;
}

bool geo_engine_window(geo_engine_t *e, const pb2_adc8_t *w, uint64_t index)
{
    if (e->result.state != GEO_CAL_RUNNING || w->last <= e->previous_end) return false;
    if (w->generation != e->generation || w->last > index || w->first > w->last ||
        w->last - w->first < MIN_FRAMES - 1U || w->last - w->first >= MAX_FRAMES ||
        (e->previous_end && w->first != e->previous_end + 1)) {
        e->result.state = GEO_CAL_FAILED;
        return true;
    }
    e->previous_end = w->last;
    if (e->phase == GC_STEP) {
        for (unsigned i = 0; i < 4; ++i) {
            geo_cal_channel_t *ch = &e->result.channels[i];
            ch->peak_mv = fmaxf(ch->peak_mv, w->high[coils[i]] * mv_per_code - e->baseline[i]);
        }
    }
    if (w->first < e->settle_index) return false;
    bool passed = true;
    for (unsigned i = 0; i < 4; ++i) {
        observe(e, i, w);
        if (e->result.channels[i].fault != GEO_OK) passed = false;
    }
    ++e->phase;
    e->result.progress = 100U * e->phase / GC_COUNT;
    if (e->phase == GC_COUNT) e->result.state = passed ? GEO_CAL_CALIBRATED : GEO_CAL_FAILED;
    else if (e->phase == GC_ZERO && !passed) e->result.state = GEO_CAL_FAILED;
    e->settle_index = index + SETTLE_FRAMES;
    return true;
}

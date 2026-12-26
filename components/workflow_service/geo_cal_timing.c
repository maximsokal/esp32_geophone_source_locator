#include "sdkconfig.h"
#include "geo_cal_service.h"

#if GEO_CAL_BOARD
#include "geo_cal_engine.h"
#include "seismic_buffer.h"
#include <math.h>

/* C401 and R401..403 give a nominal 8.6 ms time constant, so the
 * 20..80% interval spans about six 500 Hz samples. Only compare simultaneous
 * crossings, never the I2C write time or the USB packet arrival time. */
enum { FRAMES = 64, PLATEAU = 4, EDGES = 6, PERIOD_US = 2000,
       SKEW_LIMIT_US = 500, REPEAT_LIMIT_US = 250, GUARD_US = 100 };

static struct {
    bool armed, rising;
    uint64_t cursor, last_index;
    float lag[4][EDGES];
    seismic_frame_t frames[FRAMES];
    uint64_t indices[FRAMES];
} capture;

static bool correct_source(const seismic_buffer_info_t *info)
{
    return info->source == SEISMIC_SOURCE_AD7606 && info->sample_rate_hz == 500;
}

void geo_timing_arm(geo_phase_t phase, uint64_t last_index)
{
    capture.armed = false;
    /* Three up and three down steps. Neither relay nor POL changes here. */
    capture.rising = phase >= GC_P2 && phase <= GC_P4;
    if (!capture.rising && !(phase >= GC_N2 && phase <= GC_N4)) return;
    seismic_buffer_info_t info;
    size_t n;
    if (seismic_buffer_copy_latest(capture.frames, 1, &n, &info) != ESP_OK ||
        !correct_source(&info) || !n || info.total_frames < PLATEAU) return;
    capture.cursor = info.total_frames - PLATEAU;
    capture.last_index = last_index;
    capture.armed = true;
}

static bool crossing(unsigned ch, float *time_us)
{
    float start = 0, end = 0;
    for (unsigned i = 0; i < PLATEAU; ++i) {
        start += capture.frames[i].channel_uv[ch] / PLATEAU;
        end += capture.frames[FRAMES - 1 - i].channel_uv[ch] / PLATEAU;
    }
    const float span = end - start;
    /* Smallest step at minimum allowed gain is ~416 mV. */
    if (!isfinite(span) || (capture.rising ? span : -span) < 300000.0f) return false;
    float previous = 0;
    unsigned first = 0, last = 0;
    bool found = false;
    for (unsigned i = 0; i < FRAMES; ++i) {
        const float value = (capture.frames[i].channel_uv[ch] - start) / span;
        if (!isfinite(value) || value < -0.05f || value > 1.05f ||
            (i < PLATEAU && fabsf(value) > 0.02f) ||
            (i >= FRAMES - PLATEAU && fabsf(value - 1) > 0.02f) ||
            value < previous - 0.03f) return false;
        if (!first && value >= 0.2f) first = i;
        if (!last && value >= 0.8f) last = i;
        if (previous < 0.5f && value >= 0.5f) {
            if (found || value - previous < 0.04f) return false;
            *time_us = ((float)i - 1 + (0.5f - previous) / (value - previous)) * PERIOD_US;
            found = true;
        }
        previous = value;
    }
    /* Reject unresolved instantaneous jumps and slow drift. */
    return found && first >= PLATEAU && last >= first + 3 && last <= first + 12;
}

static void summarize(geo_timing_result_t *result)
{
    float median[4], lo = 0, hi = 0;
    for (unsigned ch = 0; ch < 4; ++ch) {
        float sorted[EDGES];
        for (unsigned i = 0; i < EDGES; ++i) {
            const float v = capture.lag[ch][i];
            unsigned j = i;
            while (j && sorted[j - 1] > v) {
                sorted[j] = sorted[j - 1];
                --j;
            }
            sorted[j] = v;
        }
        median[ch] = (sorted[2] + sorted[3]) * 0.5f;
        lo = fminf(lo, median[ch]);
        hi = fmaxf(hi, median[ch]);
    }
    /* Check repeatability for every pair, including channels other than G1.
     * Missing or conflicting evidence cannot certify timing. */
    float deviation = 0;
    for (unsigned i = 0; i < EDGES; ++i) {
        float low = 0, high = 0;
        for (unsigned ch = 0; ch < 4; ++ch) {
            const float error = capture.lag[ch][i] - median[ch];
            low = fminf(low, error);
            high = fmaxf(high, error);
        }
        deviation = fmaxf(deviation, high - low);
    }
    const float spread = hi - lo;
    /* Linear interpolation of an 8.6 ms exponential on a 2 ms grid can
     * shift the crossing by ~60 us. Leave a dead band even on identical runs. */
    if (deviation > REPEAT_LIMIT_US ||
        fabsf(spread - SKEW_LIMIT_US) <= fmaxf(GUARD_US, deviation)) return;
    result->status = spread > SKEW_LIMIT_US ? GEO_TIMING_SKEW : GEO_TIMING_OK;
    result->spread_us = (unsigned)lroundf(spread);
    for (unsigned ch = 0; ch < 4; ++ch) result->delay_us[ch] = (int)lroundf(median[ch]);
}

void geo_timing_poll(geo_timing_result_t *result)
{
    if (!capture.armed || result->edges >= EDGES) return;
    uint64_t cursor = capture.cursor, dropped;
    size_t n;
    seismic_buffer_info_t info;
    if (seismic_buffer_copy_since_with_source_indices(&cursor, capture.frames, capture.indices,
            FRAMES, &n, &dropped, &info) != ESP_OK || dropped || !correct_source(&info)) {
        capture.armed = false;
        return;
    }
    if (n < FRAMES) return;
    capture.armed = false;
    if (capture.indices[PLATEAU - 1] < capture.last_index) return;
    for (unsigned i = 1; i < FRAMES; ++i) {
        if (capture.indices[i] != capture.indices[i - 1] + 1) return;
    }
    float time[4];
    for (unsigned ch = 0; ch < 4; ++ch) {
        if (!crossing(ch, &time[ch])) return;
    }
    for (unsigned ch = 0; ch < 4; ++ch)
        capture.lag[ch][result->edges] = time[ch] - time[0];
    if (++result->edges == EDGES) summarize(result);
}
#endif

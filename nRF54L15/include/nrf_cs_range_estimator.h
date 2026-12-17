#ifndef NRF_CS_RANGE_ESTIMATOR_H
#define NRF_CS_RANGE_ESTIMATOR_H

/* Include after the NCS cs_de API. One input report, updated in place.
 * The caller owns the scratch buffer and retains the stock estimate. */
#include <string.h>
#include "nrf_cs_distance_method.h"
#include "nrf_cs_measurement_quality.h"
#include "nrf_cs_ifft_quality.h"
#include "nrf_cs_iq_gap_fill.h"
#include "nrf_cs_tone_stats.h"

typedef struct {
    int32_t distance_mm;
    uint16_t confidence;
    uint16_t candidate_flags;
    uint16_t peak_floor_x10;
    float rejected_fill_m;
    nrf_cs_confidence_reason_t reason;
    nrf_cs_distance_method_t method;
} nrf_cs_range_result_t;

static inline nrf_cs_range_result_t nrf_cs_range_estimate(
    cs_de_report_t *report, bool quality_ok, const uint16_t *counts,
    nrf_cs_tone_stats_t tone_stats, uint16_t threshold, float *scratch)
{
    const uint16_t good_tones = tone_stats.usable;
    const float stock_ifft_m = report->distance_estimates[0].ifft;     /* the library's own, before the gap fill */
    uint16_t peak_floor_x10 = 0U;
    float peak_floor_ratio = NAN;
    bool interpolation_skipped = false;
    float rejected_fill_m = NAN;
    if (report->tone_quality[0] == CS_DE_TONE_QUALITY_OK &&
        isfinite(report->distance_estimates[0].ifft) &&
        report->distance_estimates[0].best == report->distance_estimates[0].ifft) {
        memset(scratch, 0, 2U * CONFIG_BT_CS_DE_NFFT_SIZE * sizeof(float));
        cs_de_combined_iq_calculate(&report->iq_tones[0], scratch);
        const bool gaps_filled = nrf_cs_iq_gap_fill(scratch, counts, CS_DE_NUM_CHANNELS) > 0U;
        const float checked_ifft = cs_de_ifft(scratch);
        if (gaps_filled) {
            const float phase = report->distance_estimates[0].phase_slope;
            const nrf_cs_candidates_t raw = nrf_cs_distance_candidates(stock_ifft_m, phase, NAN);
            const nrf_cs_candidates_t filled = nrf_cs_distance_candidates(checked_ifft, phase, NAN);
            /* Both PBR methods use the same offset. Keep a usable original
             * unless filling improves agreement with a usable phase estimate. */
            if ((filled.flags & NRF_CS_CANDIDATE_IFFT) &&
                (!(raw.flags & NRF_CS_CANDIDATE_IFFT) ||
                 ((raw.flags & NRF_CS_CANDIDATE_PHASE) &&
                  fabsf(checked_ifft - phase) < fabsf(stock_ifft_m - phase)))) {
                report->distance_estimates[0].ifft = checked_ifft;
                report->distance_estimates[0].best = checked_ifft;
            } else {
                rejected_fill_m = checked_ifft;
                /* Restore the unfilled spectrum for the retained estimate. */
                memset(scratch, 0, 2U * CONFIG_BT_CS_DE_NFFT_SIZE * sizeof(float));
                cs_de_combined_iq_calculate(&report->iq_tones[0], scratch);
                (void)cs_de_ifft(scratch);
            }
        }
        const float ratio = nrf_cs_ifft_selected_contrast(scratch, CONFIG_BT_CS_DE_NFFT_SIZE,
            report->distance_estimates[0].ifft, &interpolation_skipped);
        if (isfinite(ratio) && ratio > 0.0f) {
            peak_floor_ratio = ratio;
            const float scaled = ratio * 10.0f + 0.5f;
            peak_floor_x10 = scaled >= 65535.0f ? UINT16_MAX : (uint16_t)scaled;
        }
    }
    /* NCS 3.4 skips best selection when PBR tones are bad, even if RTT is available. */
    if (quality_ok && report->tone_quality[0] == CS_DE_TONE_QUALITY_BAD &&
        !isfinite(report->distance_estimates[0].best) && isfinite(report->distance_estimates[0].rtt) &&
        report->distance_estimates[0].rtt > 0.0f) {
        report->distance_estimates[0].best = report->distance_estimates[0].rtt;
    }
    /* The SDK can also choose its clamped zero RTT as best when both PBR methods failed. */
    if (!isfinite(report->distance_estimates[0].ifft) &&
        !isfinite(report->distance_estimates[0].phase_slope) &&
        (!isfinite(report->distance_estimates[0].rtt) || report->distance_estimates[0].rtt <= 0.0f)) {
        report->distance_estimates[0].best = NAN;
    }
    const nrf_cs_candidates_t candidates = nrf_cs_distance_candidates(
        report->distance_estimates[0].ifft, report->distance_estimates[0].phase_slope,
        report->distance_estimates[0].rtt);
    /* CS-ESTIMATOR-01: record which estimate "best" came from, in the attempt record the ESP32 reads. */
    nrf_cs_distance_method_t distance_method = nrf_cs_distance_method_of(
        nrf_cs_distance_mm_from_m(report->distance_estimates[0].ifft),
        nrf_cs_distance_mm_from_m(report->distance_estimates[0].phase_slope),
        nrf_cs_distance_mm_from_m(report->distance_estimates[0].rtt),
        nrf_cs_distance_mm_from_m(report->distance_estimates[0].best));
    const bool phase_fallback = distance_method == NRF_CS_DISTANCE_METHOD_IFFT &&
        !(candidates.flags & NRF_CS_CANDIDATE_IFFT) && (candidates.flags & NRF_CS_CANDIDATE_PHASE) &&
        report->tone_quality[0] == CS_DE_TONE_QUALITY_OK;
    if (phase_fallback) {
        distance_method = NRF_CS_DISTANCE_METHOD_PHASE;
        report->distance_estimates[0].best = report->distance_estimates[0].phase_slope;
        peak_floor_ratio = NAN; /* Never award IFFT contrast to phase slope. */
    }
    const bool pbr_valid = isfinite(report->distance_estimates[0].ifft) ||
        isfinite(report->distance_estimates[0].phase_slope);
    const float rtt = report->distance_estimates[0].rtt;
    const bool rtt_valid = isfinite(rtt) && rtt > 0.0f;
    const float best = report->distance_estimates[0].best;
    const float ifft = report->distance_estimates[0].ifft;
    const float phase_slope = report->distance_estimates[0].phase_slope;
    nrf_cs_range_result_t result = {
        .method = distance_method, .candidate_flags = candidates.flags,
        .peak_floor_x10 = peak_floor_x10, .rejected_fill_m = rejected_fill_m,
        .distance_mm = NRF_CS_DISTANCE_UNAVAILABLE,
        .reason = phase_fallback ? NRF_CS_CONFIDENCE_REASON_PHASE_FALLBACK :
            nrf_cs_measurement_confidence_reason_with_methods(good_tones, threshold,
                pbr_valid, rtt_valid, best, rtt, peak_floor_ratio, tone_stats.longest_gap,
                ifft, phase_slope, interpolation_skipped),
    };
    if (quality_ok && isfinite(best) && candidates.mm[distance_method] != NRF_CS_DISTANCE_UNAVAILABLE) {
        result.distance_mm = candidates.mm[distance_method];
        /* Uncalibrated RTT cannot promote a fallback phase candidate. */
        result.confidence = nrf_cs_measurement_confidence_with_methods(good_tones, threshold,
            pbr_valid, !phase_fallback && rtt_valid, best, rtt, peak_floor_ratio,
            tone_stats.longest_gap, ifft, phase_slope, interpolation_skipped);
    }
    return result;
}

#endif

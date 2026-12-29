#ifndef NRF_CS_DISTANCE_METHOD_H
#define NRF_CS_DISTANCE_METHOD_H

#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * Which of the three estimates of the Nordic distance library produced the distance of one Channel Sounding attempt.
 *
 * cs_de_calc() (NCS v3.4.0, subsys/bluetooth/cs_de/cs_de.c set_best_estimate) fills three independent estimates and then
 * copies the first finite one into "best": IFFT, else phase slope, else RTT. On the bench the three disagree by metres
 * (2026-11-02: 0->4 IFFT 6.1 m, phase 9.4 m, RTT 4.7 m), so the method behind a distance has to be in the log and in
 * the attempt record, otherwise a bad distance cannot be traced to the method that made it.
 */

/* An estimate the library did not make (not finite, negative): no millimetre value. */
#define NRF_CS_DISTANCE_UNAVAILABLE INT32_MIN

/* Bits of the provider quality flags (uint16, in every attempt record); bits 0..3 are in nrf_cs_pair_runtime_zephyr.h. */
#define NRF_CS_PROVIDER_METHOD_IFFT  (1U << 4)
#define NRF_CS_PROVIDER_METHOD_PHASE (1U << 5)
#define NRF_CS_PROVIDER_METHOD_RTT   (1U << 6)
#define NRF_CS_PROVIDER_METHOD_MASK  (NRF_CS_PROVIDER_METHOD_IFFT | NRF_CS_PROVIDER_METHOD_PHASE | NRF_CS_PROVIDER_METHOD_RTT)
/* Optional per-attempt evidence in the existing 16-bit field. Older radios
 * leave both clear, so the score alone never implies a specific cause. */
#define NRF_CS_PROVIDER_PEAK_COMPENSATED (1U << 7)
#define NRF_CS_PROVIDER_METHODS_DISAGREE (1U << 8)

typedef enum {
    NRF_CS_DISTANCE_METHOD_NONE = 0,    /* no estimate, or "best" is not one of the three */
    NRF_CS_DISTANCE_METHOD_IFFT,
    NRF_CS_DISTANCE_METHOD_PHASE,
    NRF_CS_DISTANCE_METHOD_RTT,
} nrf_cs_distance_method_t;

/* Metres of the library to whole millimetres; NRF_CS_DISTANCE_UNAVAILABLE when not finite, negative or absurd. */
static inline int32_t nrf_cs_distance_mm_from_m(float metres)
{
    if (!isfinite(metres) || metres < 0.0f || metres > 2000000.0f) return NRF_CS_DISTANCE_UNAVAILABLE;
    return (int32_t)(metres * 1000.0f + 0.5f);
}

/*
 * The method behind "best", decided the way the library decides (IFFT, then phase slope, then RTT) and accepted only when
 * the chosen estimate really equals "best": a library that changes its rule shows up as NONE, never as a wrong name.
 */
static inline nrf_cs_distance_method_t nrf_cs_distance_method_of(
    int32_t ifft_mm, int32_t phase_mm, int32_t rtt_mm, int32_t best_mm)
{
    if (best_mm == NRF_CS_DISTANCE_UNAVAILABLE) return NRF_CS_DISTANCE_METHOD_NONE;
    if (ifft_mm != NRF_CS_DISTANCE_UNAVAILABLE) {
        return ifft_mm == best_mm ? NRF_CS_DISTANCE_METHOD_IFFT : NRF_CS_DISTANCE_METHOD_NONE;
    }
    if (phase_mm != NRF_CS_DISTANCE_UNAVAILABLE) {
        return phase_mm == best_mm ? NRF_CS_DISTANCE_METHOD_PHASE : NRF_CS_DISTANCE_METHOD_NONE;
    }
    if (rtt_mm != NRF_CS_DISTANCE_UNAVAILABLE) {
        return rtt_mm == best_mm ? NRF_CS_DISTANCE_METHOD_RTT : NRF_CS_DISTANCE_METHOD_NONE;
    }
    return NRF_CS_DISTANCE_METHOD_NONE;
}

static inline uint16_t nrf_cs_distance_method_flag(nrf_cs_distance_method_t method)
{
    switch (method) {
        case NRF_CS_DISTANCE_METHOD_IFFT: return NRF_CS_PROVIDER_METHOD_IFFT;
        case NRF_CS_DISTANCE_METHOD_PHASE: return NRF_CS_PROVIDER_METHOD_PHASE;
        case NRF_CS_DISTANCE_METHOD_RTT: return NRF_CS_PROVIDER_METHOD_RTT;
        default: return 0U;
    }
}

/*
 * Constant excess of the phase-based distance (IFFT, phase slope) on the Seeed XIAO nRF54L15 with the external antenna.
 * Evidence: two bench pairs of true distance 2.0 m read 3.65 m and 3.94 m (bench logs 2026-11-05, +1.65 m and +1.94 m),
 * and the Seeed reference ras_initiator subtracts a similar offset ("~1.75m offset at short range"; DevZone 125048).
 * The value comes from those two pairs and that note: it is board and antenna specific, not a calibrated study.
 */
#define NRF_CS_PBR_DISTANCE_OFFSET_MM 1800

/*
 * The distance to report from the raw distance of one method. Phase-based methods lose the offset; a raw value that is not
 * longer than the offset cannot be a real measurement. RTT has its own, unmeasured offset and is passed through. Returns
 * false (output untouched) when there is no usable distance.
 */
static inline bool nrf_cs_distance_calibrate_mm(
    int32_t raw_mm, nrf_cs_distance_method_t method, int32_t *calibrated_mm)
{
    if (calibrated_mm == NULL) return false;
    switch (method) {
        case NRF_CS_DISTANCE_METHOD_IFFT:
        case NRF_CS_DISTANCE_METHOD_PHASE:
            if (raw_mm <= NRF_CS_PBR_DISTANCE_OFFSET_MM) return false;
            *calibrated_mm = raw_mm - NRF_CS_PBR_DISTANCE_OFFSET_MM;
            return true;
        case NRF_CS_DISTANCE_METHOD_RTT:
            if (raw_mm < 0) return false;
            *calibrated_mm = raw_mm;
            return true;
        default:
            return false;
    }
}

/* Independent range checks, distinct from bits 0..3 (provider quality),
 * bits 4..6 (selected method), and bits 7..8 (confidence cap reasons).
 * These bits do not imply accuracy, agreement or permission to switch method. */
#define NRF_CS_CANDIDATE_IFFT  (1U << 9)
#define NRF_CS_CANDIDATE_PHASE (1U << 10)
#define NRF_CS_CANDIDATE_RTT   (1U << 11)

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(
    ((NRF_CS_PROVIDER_METHOD_MASK | NRF_CS_PROVIDER_PEAK_COMPENSATED |
      NRF_CS_PROVIDER_METHODS_DISAGREE) &
     (NRF_CS_CANDIDATE_IFFT | NRF_CS_CANDIDATE_PHASE | NRF_CS_CANDIDATE_RTT)) == 0U,
    "NRF_CS_CANDIDATE_* must not collide with provider quality/method/cap bits");
_Static_assert(
    (NRF_CS_CANDIDATE_IFFT & (NRF_CS_CANDIDATE_PHASE | NRF_CS_CANDIDATE_RTT)) == 0U &&
    (NRF_CS_CANDIDATE_PHASE & NRF_CS_CANDIDATE_RTT) == 0U,
    "NRF_CS_CANDIDATE_* bits must be distinct");
_Static_assert(
    ((NRF_CS_CANDIDATE_IFFT | NRF_CS_CANDIDATE_PHASE | NRF_CS_CANDIDATE_RTT) & 0x000FU) == 0U,
    "NRF_CS_CANDIDATE_* must not overlap bits 0..3");
#endif

typedef struct {
    int32_t mm[4]; /* indexed by nrf_cs_distance_method_t, NONE stays unavailable */
    uint16_t flags;
} nrf_cs_candidates_t;

static inline nrf_cs_candidates_t nrf_cs_distance_candidates(float ifft, float phase, float rtt)
{
    const float metres[] = {0, ifft, phase, rtt};
    const uint16_t bits[] = {0, NRF_CS_CANDIDATE_IFFT, NRF_CS_CANDIDATE_PHASE, NRF_CS_CANDIDATE_RTT};
    nrf_cs_candidates_t result = {.mm = {NRF_CS_DISTANCE_UNAVAILABLE}};
    for (unsigned i = NRF_CS_DISTANCE_METHOD_IFFT; i <= NRF_CS_DISTANCE_METHOD_RTT; ++i) {
        result.mm[i] = NRF_CS_DISTANCE_UNAVAILABLE;
        const double raw = (double)metres[i] * 1000.0;
        if (isfinite(raw) && raw >= 0.5 && raw <= 2000000000.0 &&
            nrf_cs_distance_calibrate_mm((int32_t)(raw + 0.5), (nrf_cs_distance_method_t)i, &result.mm[i])) {
            result.flags |= bits[i];
        }
    }
    return result;
}

/* From the flags of an attempt record; NONE also when more than one method bit is set. */
static inline nrf_cs_distance_method_t nrf_cs_distance_method_from_flags(uint16_t flags)
{
    switch (flags & NRF_CS_PROVIDER_METHOD_MASK) {
        case NRF_CS_PROVIDER_METHOD_IFFT: return NRF_CS_DISTANCE_METHOD_IFFT;
        case NRF_CS_PROVIDER_METHOD_PHASE: return NRF_CS_DISTANCE_METHOD_PHASE;
        case NRF_CS_PROVIDER_METHOD_RTT: return NRF_CS_DISTANCE_METHOD_RTT;
        default: return NRF_CS_DISTANCE_METHOD_NONE;
    }
}

static inline const char *nrf_cs_distance_method_name(nrf_cs_distance_method_t method)
{
    switch (method) {
        case NRF_CS_DISTANCE_METHOD_IFFT: return "ifft";
        case NRF_CS_DISTANCE_METHOD_PHASE: return "phase";
        case NRF_CS_DISTANCE_METHOD_RTT: return "rtt";
        default: return "none";
    }
}

#endif

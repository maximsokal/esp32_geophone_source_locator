#define main ble6_replay_original_main
#include "ble6_research_replay.c"
#undef main

static void policy(float ifft, float phase, float rtt, float best, float peak,
                   const uint16_t counts[75], bool tone_ok, bool quality_ok, int32_t out[5])
{
    ble6_legacy_policy(ifft, phase, rtt, best, peak, counts, tone_ok, quality_ok, 512U, out);
}

/* Exercise the installed Nordic picker and interpolation on the replay
 * FFT shim. The aggregate policy fixtures below retain the historical
 * replay baseline and cannot establish current firmware behaviour. */
static void test_nordic_single_path(void)
{
    for (int sign = -1; sign <= 1; ++sign) {
        float iq[1024] = {0};
        const double delay = 12.0 + sign * 0.125;
        for (unsigned i = 0; i < 75; ++i) {
            const double phi = -6.283185307179586 * i * delay / 512.0;
            iq[2*i] = (float)cos(phi);
            iq[2*i+1] = (float)sin(phi);
        }
        const float m = cs_de_ifft(iq);
        assert(fabs(m - delay * 299792458.0 / 1024000000.0) < 0.002);
        assert(nrf_cs_ifft_on_bin_grid(m, 512) == (sign == 0));
        bool skipped;
        const float ratio = nrf_cs_ifft_selected_contrast(iq, 512, m, &skipped);
        assert(!skipped && ratio > 10.0f);
        assert(nrf_cs_measurement_confidence_with_methods(75,15,true,true,m,m,ratio,0,m,m,skipped) >= 500U);
    }
}

int main(void)
{
    test_nordic_single_path();
    uint16_t counts[75], saved[75];
    for (size_t i = 0; i < 75; ++i) counts[i] = 1;
    memcpy(saved, counts, sizeof(counts));
    int32_t out[5];
    const nrf_cs_candidates_t alt = nrf_cs_distance_candidates(1.799f, 2.190f, NAN);
    assert(alt.flags == NRF_CS_CANDIDATE_PHASE && alt.mm[NRF_CS_DISTANCE_METHOD_PHASE] == 390);
    assert(alt.mm[NRF_CS_DISTANCE_METHOD_IFFT] == NRF_CS_DISTANCE_UNAVAILABLE);
    /* Inject the same post-SDK estimates as handler probe scenario 15.
     * Full coverage gives the maximum possible single-method confidence. */
    cs_de_report_t report = {0};
    report.tone_quality[0] = CS_DE_TONE_QUALITY_OK;
    report.distance_estimates[0] = (cs_de_dist_estimates_t){1.799f, 2.190f, NAN, 1.799f};
    float scratch[2 * CONFIG_BT_CS_DE_NFFT_SIZE];
    replay_estimate(&report, true, counts, scratch, out);
    assert(out[0] == 390 && out[1] == 400 && out[2] == NRF_CS_CONFIDENCE_REASON_PHASE_FALLBACK);
    assert(out[3] == NRF_CS_DISTANCE_METHOD_PHASE && out[4] == 1);
    /* Preserve the previous rejection as a historical control. */
    policy(1.799f, 2.190f, NAN, 1.799f, 60.0f, counts, true, true, out);
    assert(out[4] == 0 && out[0] == NRF_CS_DISTANCE_UNAVAILABLE);
    controls = stdout; /* Collect the two diagnostic scores without a second IQ pass. */
    const float ifft = 3.676f, phase = 5.0f, rtt = 3.389f, best = ifft;
    policy(ifft, phase, rtt, best, 60.0f, counts, true, true, out);
    assert(no_disagreement > 500 && no_grid == 400);
    assert(out[0] == 1876 && out[1] == 400 && out[2] == NRF_CS_CONFIDENCE_REASON_METHODS_DISAGREE);
    assert(out[3] == NRF_CS_DISTANCE_METHOD_IFFT && out[4] == 1);
    assert(ifft == 3.676f && phase == 5.0f && rtt == 3.389f && best == ifft);
    assert(memcmp(counts, saved, sizeof(counts)) == 0);

    const float grid = 10.0f * NRF_CS_IFFT_SPEED_OF_LIGHT_MPS / (2.0f * 512.0f * NRF_CS_IFFT_TONE_SPACING_HZ);
    policy(grid, grid, grid, grid, 60.0f, counts, true, true, out);
    assert(out[4] == 1 && out[1] == 400 && out[2] == NRF_CS_CONFIDENCE_REASON_PEAK_COMPENSATED);
    assert(no_grid > 500 && no_disagreement == 400);
    policy(grid, grid + 2.0f, grid, grid, 60.0f, counts, true, true, out);
    assert(out[1] == 400 && no_disagreement == 400 && no_grid == 400);
    controls = NULL;
    for (size_t i = 0; i < 30; ++i) counts[i] = 0;
    policy(3.676f, 3.656f, NAN, 3.676f, 60.0f, counts, true, true, out);
    assert(out[4] == 1 && out[1] < 500 && out[2] == NRF_CS_CONFIDENCE_REASON_WIDE_GAP);
    memcpy(counts, saved, sizeof(counts));

    policy(1.800f, 1.810f, NAN, 1.800f, 60.0f, counts, true, true, out);
    assert(out[4] == 0 && out[0] == NRF_CS_DISTANCE_UNAVAILABLE && out[1] == 0);
    policy(1.801f, 1.810f, NAN, 1.801f, 60.0f, counts, true, true, out);
    assert(out[4] == 1 && out[0] == 1 && out[3] == NRF_CS_DISTANCE_METHOD_IFFT);
    policy(NAN, 3.552f, NAN, 3.552f, 60.0f, counts, true, true, out);
    assert(out[4] == 1 && out[0] == 1752 && out[3] == NRF_CS_DISTANCE_METHOD_PHASE);
    policy(NAN, NAN, 2.996f, NAN, NAN, counts, false, true, out);
    assert(out[4] == 1 && out[0] == 2996 && out[3] == NRF_CS_DISTANCE_METHOD_RTT);
    policy(NAN, NAN, 0.0f, 0.0f, NAN, counts, false, true, out);
    assert(out[4] == 0 && out[0] == NRF_CS_DISTANCE_UNAVAILABLE && out[1] == 0);
    policy(3.676f, 3.656f, 3.389f, 3.676f, 60.0f, counts, true, false, out);
    assert(out[4] == 0 && out[1] == 0);
    policy(NAN, NAN, NAN, NAN, NAN, counts, true, true, out);
    assert(out[4] == 0 && out[1] == 0);
    policy(INFINITY, NAN, NAN, INFINITY, NAN, counts, true, true, out);
    assert(out[4] == 0 && out[1] == 0);
    policy(-2.0f, NAN, NAN, -2.0f, NAN, counts, true, true, out);
    assert(out[4] == 0 && out[1] == 0);
    return 0;
}

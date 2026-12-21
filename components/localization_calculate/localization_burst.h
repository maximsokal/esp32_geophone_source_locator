/* Secondary search for short, broadband events when the long-window picks
 * cannot support a fix. Only the detector is binned. Timing stays at ADC rate.
 * Private to localization_calculate.c. All waveform pointers borrow voltage
 * samples (uV); indices and lengths count ADC samples unless marked as bins.
 * Candidate lists own their values. No borrowed pointer escapes the search. */
#pragma once

enum {
    BURST_BINS_PER_SECOND = 8000,
    BURST_SLOW_BINS_PER_SECOND = 1000,
    BURST_HISTORY = 32,       /* adjacent 16-bin means, 2 or 16 ms each */
    BURST_WARMUP = 256,       /* 32 or 256 ms of background */
    BURST_REFRACTORY = 64,    /* group crossings of the same wave packet */
    BURST_LIMIT = 64,         /* per station, fail closed on overflow */
    BURST_CONTEXT = 128,      /* full-rate scratch, 16 or 128 ms */
    BURST_LEAD = 80,          /* LTA plus longest detail width */
    BURST_LTA = 64,
    BURST_NOISE = 48,
    BURST_BASELINE = 8,
    BURST_SIGNAL = 4,
    BURST_LOOKAHEAD = 2,
    BURST_MIN_BIN = 2,
    BURST_SPIKE_RADIUS_HZ = 4000
};

typedef struct {
    geophone_channel_pick_t pick[BURST_LIMIT];
    size_t count;
} burst_list_t;

/* Adjacent mean differences (Haar details) cancel a constant and attenuate
 * slow drift. Keep independent background powers for each time scale. */
static inline bool burst_crossing(const double *ring, size_t end, double *power, double min_snr)
{
    unsigned votes = 0;
    for (unsigned band = 0, width = 1; band < 3; ++band, width *= 4) {
        double detail = 0;
        for (unsigned i = 0; i < width; ++i) {
            detail += ring[(end-i) % BURST_HISTORY] - ring[(end-i-width) % BURST_HISTORY];
        }
        const double energy = detail * detail;
        if (energy > min_snr * min_snr * power[band]) ++votes;
        const size_t age = end + 2 - BURST_HISTORY;
        power[band] += (energy - power[band]) / (age < BURST_WARMUP ? age : BURST_WARMUP);
    }
    return votes >= 2;
}

static inline bool burst_refine(const float *x, size_t end, size_t bin, uint32_t hz,
                         const geophone_channel_pick_config_t *base, float *scratch,
                         geophone_channel_pick_t *pick)
{
    const size_t start = end - BURST_LEAD * bin;
    const size_t baseline = BURST_BASELINE * bin;
    double sum = 0;
    for (size_t i = start-baseline; i < start; ++i) sum += x[i];
    for (size_t i = 0; i < BURST_CONTEXT * bin; ++i) {
        scratch[i] = (float)(x[start+i] - sum / baseline);
        sum += (double)x[start+i] - x[start+i-baseline];
    }
    geophone_channel_pick_config_t cfg = *base;
    cfg.noise_window_samples = BURST_NOISE * bin;
    cfg.sta_window_samples = bin;
    cfg.lta_window_samples = BURST_LTA * bin;
    cfg.refine_lookback_samples = bin;
    cfg.refine_lookahead_samples = BURST_LOOKAHEAD * bin;
    cfg.snr_signal_window_samples = BURST_SIGNAL * bin;
    geophone_event_candidate_t c;
    if (!geophone_event_pick_candidate_after(scratch, BURST_CONTEXT * bin, hz, &cfg,
                                             BURST_LTA * bin, &c) || !c.complete ||
        c.pick.status != GEOPHONE_PICK_ACCEPTED ||
        c.pick.arrival_sample_index > (BURST_LEAD + BURST_LOOKAHEAD) * bin) return false;
    *pick = c.pick;
    pick->arrival_sample_index += start;
    pick->arrival_time_s = (float)(localization_calculate_pick_sample_position(pick) / hz);
    return true;
}

static inline bool burst_scan(const float *x, size_t n, size_t bin, uint32_t hz,
                       const localization_calculate_config_t *config, float *scratch, burst_list_t *list)
{
    double ring[BURST_HISTORY], power[3] = {0};
    size_t next = BURST_WARMUP + BURST_HISTORY;
    for (size_t k = 0; k + BURST_CONTEXT - BURST_LEAD < n / bin; ++k) {
        if (k % BURST_WARMUP == 0 && config->deadline_us > 0 && monotonic_us() >= config->deadline_us) return false;
        double sum = 0;
        for (size_t i = k*bin; i < (k+1)*bin; ++i) sum += x[i];
        if (!isfinite(sum)) return false;
        ring[k % BURST_HISTORY] = sum;
        if (k+1 < BURST_HISTORY || !burst_crossing(ring,k,power,config->pick_config.minimum_snr) || k < next) continue;
        geophone_channel_pick_t pick;
        if (burst_refine(x,(k+1)*bin,bin,hz,&config->pick_config,scratch,&pick)) {
            if (list->count == BURST_LIMIT) {
                ESP_LOGI(TAG, "LOC_BURST candidate limit reached, bin_samples=%u", (unsigned)bin);
                return false;
            }
            list->pick[list->count++] = pick;
            next = k + BURST_REFRACTORY;
        }
    }
    return true;
}

/* Both pointers are interior to a validated context with a preceding sample.
 * Compare the first 1 or 8 ms after demeaning, allowing opposite polarities.
 * A single ADC glitch cannot supply a waveform. */
static inline bool burst_similar(const float *a, const float *b, size_t n)
{
    double x = 0, y = 0, xx = 0, yy = 0, xy = 0, ax = 0, by = 0;
    for (size_t i = 0; i < n; ++i) {
        const double u = (double)a[i]-a[-1], v = (double)b[i]-b[-1];
        x += u; y += v; xx += u*u; yy += v*v; xy += u*v;
        ax = fmax(ax,u*u); by = fmax(by,v*v);
    }
    if (xx <= 3*ax || yy <= 3*by) return false;
    xy -= x*y/n;
    xx -= x*x/n;
    yy -= y*y/n;
    return xx > 0 && yy > 0 && xy*xy >= 0.64*xx*yy;
}

static inline bool associate_burst(float *const *samples, size_t n, uint32_t hz, size_t bin,
                          const localization_calculate_config_t *config,
                          localization_event_channel_input_t *channels, double axis_error_m)
{
    if (bin < BURST_MIN_BIN || n/bin < BURST_WARMUP + BURST_CONTEXT) return false;
    bool matched = false;

    burst_list_t *lists = heap_caps_calloc(OBJECT_STORE_POD_COUNT, sizeof(*lists), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    float *scratch = heap_caps_malloc(sizeof(float)*BURST_CONTEXT*bin, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!lists || !scratch) {
        ESP_LOGW(TAG, "LOC_BURST insufficient scratch, bin_samples=%u", (unsigned)bin);
        goto done;
    }
    for (size_t ch = 0; ch < OBJECT_STORE_POD_COUNT; ++ch) {
        if (!samples[ch] || channels[ch].pick.status == GEOPHONE_PICK_REJECTED_SATURATED) continue;
        if (!burst_scan(samples[ch],n,bin,hz,config,scratch,&lists[ch])) goto done;
    }
    ESP_LOGI(TAG,"LOC_BURST bin_samples=%u candidates=%u,%u,%u,%u", (unsigned)bin,
             (unsigned)lists[0].count,(unsigned)lists[1].count,(unsigned)lists[2].count,(unsigned)lists[3].count);
    const double speed = localization_calculate_gate_min_speed_mps(config);
    if (!(speed > 0)) goto done;
    const double slack = 1 + fmin((double)bin,3.0*config->timing_uncertainty_us*hz/1e6);
    const geophone_channel_pick_t *best[OBJECT_STORE_POD_COUNT] = {0};
    size_t support = 0;
    bool tied = false;
    unsigned close_pairs = 0, correlated = 0;
    /* Enumerate subsets by their first station. Every pair must agree. */
    for (unsigned mask = 1; mask < (1U << OBJECT_STORE_POD_COUNT); ++mask) {
        if (config->deadline_us > 0 && monotonic_us() >= config->deadline_us) goto done;
        unsigned first = 0, count = 0;
        for (unsigned i = 0; i < OBJECT_STORE_POD_COUNT; ++i) {
            if (!(mask & (1U << i))) continue;
            if (count == 0) first = i;
            ++count;
        }
        if (count < LOCALIZATION_DIMENSIONALITY_MIN_PLANAR_2D || count < support) continue;
        for (size_t k = 0; k < lists[first].count; ++k) {
            const geophone_channel_pick_t *set[OBJECT_STORE_POD_COUNT] = {0};
            set[first] = &lists[first].pick[k];
            bool ok = true;
            for (unsigned i = first+1; ok && i < OBJECT_STORE_POD_COUNT; ++i) {
                if (!(mask & (1U << i))) continue;
                for (size_t j = 0; j < lists[i].count; ++j) {
                    const geophone_channel_pick_t *p = &lists[i].pick[j];
                    bool match = true;
                    for (unsigned l = first; l < i && match; ++l) {
                        if (!set[l]) continue;
                        const localization_point3d_t a = channels[l].sensor_position, b = channels[i].sensor_position;
                        const double dist = localization_max_baseline_m(a, b, axis_error_m);
                        const double dt = localization_calculate_pick_sample_position(p) -
                                          localization_calculate_pick_sample_position(set[l]);
                        if (fabs(dt) > dist*hz/speed + slack) {
                            match = false;
                            break;
                        }
                        ++close_pairs;
                        match = burst_similar(samples[i]+p->arrival_sample_index,
                                          samples[l]+set[l]->arrival_sample_index,BURST_BASELINE*bin);
                        if (match) ++correlated;
                    }
                    if (!match) continue;
                    if (set[i]) { ok = false; break; }
                    set[i] = p;
                }
                if (!set[i]) ok = false;
            }
            if (!ok) continue;
            if (count == support) { tied = true; continue; }
            for (size_t i = 0; i < OBJECT_STORE_POD_COUNT; ++i) best[i] = set[i];
            support = count;
            tied = false;
        }
    }
    ESP_LOGI(TAG,"LOC_BURST delay_matches=%u shape_matches=%u tied=%d",close_pairs,correlated,(int)tied);
    matched = support != 0; /* Equal-support events veto a second attempt at a different scale. */
    if (support && !tied) {
        for (size_t i = 0; i < OBJECT_STORE_POD_COUNT; ++i) {
            if (best[i]) channels[i].pick = *best[i];
            else if (channels[i].pick.status == GEOPHONE_PICK_ACCEPTED)
                channels[i].pick.status = GEOPHONE_PICK_REJECTED_INCONSISTENT;
        }
        ESP_LOGI(TAG,"LOC_BURST associated=%u bin_samples=%u",(unsigned)support,(unsigned)bin);
    }
done:
    heap_caps_free(scratch);
    heap_caps_free(lists);
    return matched;
}

/* A single ADC code carrying almost all of the energy in half a
 * millisecond is a spike, even if it trips the long STA/LTA on every input. */
static inline bool burst_is_spike(const float *x, size_t n, uint32_t hz, size_t index)
{
    const size_t radius = hz / BURST_SPIKE_RADIUS_HZ;
    if (radius < 4 || index < radius || index >= n-radius) return false;
    double sum = 0, energy = 0, peak = 0;
    for (size_t j = index-radius; j <= index+radius; ++j) sum += x[j];
    const double mean = sum / (2*radius+1);
    for (size_t j = index-radius; j <= index+radius; ++j) {
        const double value = x[j]-mean;
        energy += value*value;
        peak = fmax(peak,value*value);
    }
    return peak > 0.90 * energy;
}

static inline size_t recover_burst(float *const *samples, size_t n, uint32_t hz,
                          const localization_calculate_config_t *config,
                          localization_event_channel_input_t *channels, unsigned flat_mask, double axis_error_m)
{
    float *active[OBJECT_STORE_POD_COUNT];
    size_t available = 0, accepted = 0;
    for (size_t i = 0; i < OBJECT_STORE_POD_COUNT; ++i) {
        if (channels[i].pick.status == GEOPHONE_PICK_ACCEPTED) ++accepted;
        active[i] = (flat_mask & (1U << i)) ? NULL : samples[i];
        if (active[i] && channels[i].pick.status != GEOPHONE_PICK_REJECTED_SATURATED) ++available;
    }
    if (available < LOCALIZATION_DIMENSIONALITY_MIN_PLANAR_2D ||
        accepted >= LOCALIZATION_DIMENSIONALITY_MIN_PLANAR_2D) return 0;
    const size_t fast = hz / BURST_BINS_PER_SECOND;
    const size_t slow = hz / BURST_SLOW_BINS_PER_SECOND;
    if (associate_burst(active,n,hz,fast,config,channels,axis_error_m)) return fast * BURST_BASELINE;
    if (associate_burst(active,n,hz,slow,config,channels,axis_error_m)) return slow * BURST_BASELINE;
    return 0;
}

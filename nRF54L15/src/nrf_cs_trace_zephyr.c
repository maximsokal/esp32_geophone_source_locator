#include "nrf_cs_trace_zephyr.h"

#include "nrf_cs_trace.h"

#include <math.h>

#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>

/* A line is ~100 characters, about 9 ms of UART at 115200: a few per 50 ms main-loop pass keep up with a cycle. */
#define NRF_CS_TRACE_LINES_PER_DRAIN 4U

#if defined(CONFIG_APP_NRF_VERBOSE_LOG) && CONFIG_APP_NRF_VERBOSE_LOG

static nrf_cs_trace_t s_trace;
static struct k_spinlock s_trace_lock;
static bool s_trace_ready;
static uint32_t s_attempt_id;
static uint32_t s_attempt_start_ms;

static void push_locked(nrf_cs_trace_entry_t *entry)
{
    k_spinlock_key_t key = k_spin_lock(&s_trace_lock);
    if (!s_trace_ready) {
        nrf_cs_trace_init(&s_trace);
        s_trace_ready = true;
    }
    entry->t_ms = k_uptime_get_32();
    /* Events that belong to the attempt in progress carry the time since it was accepted. */
    entry->elapsed_ms = entry->attempt_id != 0U && entry->attempt_id == s_attempt_id
        ? entry->t_ms - s_attempt_start_ms : NRF_CS_TRACE_NO_ELAPSED;
    (void)nrf_cs_trace_push(&s_trace, entry);
    k_spin_unlock(&s_trace_lock, key);
}

void nrf_cs_trace_zephyr_execute(uint32_t attempt_id, uint8_t initiator, uint8_t reflector,
    uint8_t attempt_number, uint8_t pair_index, uint32_t budget_ms)
{
    s_attempt_id = attempt_id;
    s_attempt_start_ms = k_uptime_get_32();
    nrf_cs_trace_entry_t entry = {
        .kind = NRF_CS_TRACE_EXECUTE, .attempt_id = attempt_id, .a = (int32_t)budget_ms,
        .b = (int32_t)(((uint32_t)initiator << 24U) | ((uint32_t)reflector << 16U) |
                       ((uint32_t)attempt_number << 8U) | pair_index),
    };
    push_locked(&entry);
}

void nrf_cs_trace_zephyr_event(const char *label, uint32_t attempt_id, int status, uint8_t phase)
{
    nrf_cs_trace_entry_t entry = {
        .kind = NRF_CS_TRACE_EVENT, .attempt_id = attempt_id, .label = label, .a = status, .phase = phase,
    };
    push_locked(&entry);
}

void nrf_cs_trace_zephyr_timeout(uint32_t attempt_id, uint8_t phase, uint32_t budget_ms)
{
    nrf_cs_trace_entry_t entry = {
        .kind = NRF_CS_TRACE_TIMEOUT, .attempt_id = attempt_id, .a = (int32_t)budget_ms, .phase = phase,
    };
    push_locked(&entry);
}

void nrf_cs_trace_zephyr_result(uint32_t attempt_id, uint8_t outcome, int32_t distance_mm,
    uint16_t confidence, uint8_t phase, const nrf_cs_pair_adapter_timing_t *timing)
{
    nrf_cs_trace_entry_t entry = {
        .kind = NRF_CS_TRACE_RESULT, .attempt_id = attempt_id, .label = nrf_cs_trace_outcome_name(outcome),
        .a = distance_mm, .b = (int32_t)confidence, .phase = phase,
    };
    if (timing != NULL && timing->valid) {
        entry.flags = NRF_CS_TRACE_FLAG_TIMING |
            (timing->budget_exceeded ? NRF_CS_TRACE_FLAG_OVER_BUDGET : 0U) |
            (timing->timeout_during_cleanup ? NRF_CS_TRACE_FLAG_TIMEOUT_IN_CLEANUP : 0U);
        entry.c = (int32_t)timing->measured_ms;
        entry.d = (int32_t)timing->cleanup_ms;
    }
    push_locked(&entry);
}

void nrf_cs_trace_zephyr_rf(uint32_t attempt_id, uint32_t signal_word, uint32_t quality_word)
{
    nrf_cs_trace_entry_t entry = {
        .kind = NRF_CS_TRACE_RF, .attempt_id = attempt_id, .a = (int32_t)signal_word, .b = (int32_t)quality_word,
    };
    push_locked(&entry);
}

void nrf_cs_trace_zephyr_estimates(uint32_t attempt_id, float ifft_m, float phase_slope_m, float rtt_m, float best_m,
    uint8_t tones_planned, uint8_t tones_usable, uint8_t tones_gap, uint8_t tones_lead, uint8_t tones_tail,
    uint16_t peak_floor_x10, float stock_ifft_m, float rejected_fill_m, uint8_t method_flag, const char *why)
{
    nrf_cs_trace_entry_t entry = {
        .kind = NRF_CS_TRACE_ESTIMATES, .attempt_id = attempt_id, .a = nrf_cs_distance_mm_from_m(ifft_m),
        .b = nrf_cs_distance_mm_from_m(phase_slope_m), .c = nrf_cs_distance_mm_from_m(rtt_m), .d = nrf_cs_distance_mm_from_m(best_m),
        .tones_planned = tones_planned, .tones_usable = tones_usable, .tones_gap = tones_gap,
        .tones_lead = tones_lead, .tones_tail = tones_tail, .peak_floor_x10 = peak_floor_x10,
        .e = nrf_cs_distance_mm_from_m(isfinite(rejected_fill_m) ? rejected_fill_m : stock_ifft_m),
        .why = why, .flags = method_flag | (isfinite(rejected_fill_m) ?
            NRF_CS_TRACE_FLAG_REJECTED_FILL : NRF_CS_TRACE_FLAG_STOCK_IFFT),
    };
    push_locked(&entry);
}

void nrf_cs_trace_zephyr_console_drain(void)
{
    char line[NRF_CS_TRACE_LINE_CAPACITY];

    for (uint32_t printed = 0U; printed < NRF_CS_TRACE_LINES_PER_DRAIN; ++printed) {
        nrf_cs_trace_entry_t entry;
        bool have = false;
        uint32_t dropped = 0U;

        k_spinlock_key_t key = k_spin_lock(&s_trace_lock);
        if (s_trace_ready) {
            dropped = nrf_cs_trace_take_dropped(&s_trace);
            have = dropped == 0U && nrf_cs_trace_pop(&s_trace, &entry);
        }
        k_spin_unlock(&s_trace_lock, key);

        if (dropped != 0U) {
            if (nrf_cs_trace_format_dropped(dropped, line, sizeof(line)) >= 0) printk("%s\n", line);
            continue;
        }
        if (!have) return;
        if (nrf_cs_trace_format(&entry, line, sizeof(line)) >= 0) printk("%s\n", line);
    }
}

#else

void nrf_cs_trace_zephyr_execute(uint32_t attempt_id, uint8_t initiator, uint8_t reflector,
    uint8_t attempt_number, uint8_t pair_index, uint32_t budget_ms)
{
    (void)attempt_id; (void)initiator; (void)reflector; (void)attempt_number; (void)pair_index; (void)budget_ms;
}

void nrf_cs_trace_zephyr_event(const char *label, uint32_t attempt_id, int status, uint8_t phase)
{
    (void)label; (void)attempt_id; (void)status; (void)phase;
}

void nrf_cs_trace_zephyr_timeout(uint32_t attempt_id, uint8_t phase, uint32_t budget_ms)
{
    (void)attempt_id; (void)phase; (void)budget_ms;
}

void nrf_cs_trace_zephyr_result(uint32_t attempt_id, uint8_t outcome, int32_t distance_mm,
    uint16_t confidence, uint8_t phase, const nrf_cs_pair_adapter_timing_t *timing)
{
    (void)attempt_id; (void)outcome; (void)distance_mm; (void)confidence; (void)phase; (void)timing;
}

void nrf_cs_trace_zephyr_rf(uint32_t attempt_id, uint32_t signal_word, uint32_t quality_word)
{
    (void)attempt_id; (void)signal_word; (void)quality_word;
}

void nrf_cs_trace_zephyr_estimates(uint32_t attempt_id, float ifft_m, float phase_slope_m, float rtt_m, float best_m,
    uint8_t tones_planned, uint8_t tones_usable, uint8_t tones_gap, uint8_t tones_lead, uint8_t tones_tail,
    uint16_t peak_floor_x10, float stock_ifft_m, float rejected_fill_m, uint8_t method_flag, const char *why)
{
    (void)attempt_id; (void)ifft_m; (void)phase_slope_m; (void)rtt_m; (void)best_m;
    (void)tones_planned; (void)tones_usable; (void)tones_gap; (void)tones_lead; (void)tones_tail; (void)peak_floor_x10;
    (void)stock_ifft_m; (void)rejected_fill_m; (void)method_flag; (void)why;
}

void nrf_cs_trace_zephyr_console_drain(void) {}

#endif

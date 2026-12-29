#include <assert.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <crtdbg.h>
#include <windows.h>
#endif

#include "nrf_bme280.h"
#include "nrf_cs_cycle_protocol.h"
#include "nrf_cs_cycle_runtime.h"
#include "nrf_cs_distance_method.h"
#include "nrf_cs_pair_runtime_zephyr.h"
#include "nrf_cs_scheduler.h"
#include "nrf_sensor_bus.h"

/* Deterministic 64-bit PRNG for PDD */
static uint64_t splitmix64(uint64_t *state)
{
    uint64_t z = (*state += UINT64_C(0x9E3779B97F4A7C15));
    z = (z ^ (z >> 30)) * UINT64_C(0xBF58476D1CE4E5B9);
    z = (z ^ (z >> 27)) * UINT64_C(0x94D049BB133111EB);
    return z ^ (z >> 31);
}

/* =========================================================================
 * BUG-1: Bitmask collision in provider_quality_flags
 * ========================================================================= */
static int ctrl_flags_and_describe(void)
{
    nrf_cs_cycle_record_t rec = {
        .execution = 0U,
        .attempt = 1U,
        .outcome = NRF_CS_OUTCOME_SUCCESS,
        .distance_mm = 1200,
        .confidence = 800U,
        .provider_quality_flags =
            NRF_CS_PROVIDER_METHOD_IFFT |
            NRF_CS_PROVIDER_QUALITY_TONE_OK |
            NRF_CS_PROVIDER_QUALITY_PBR_VALID |
            NRF_CS_PROVIDER_QUALITY_RTT_VALID,
    };
    char line[160];
    int n = nrf_cs_cycle_record_describe(&rec, line, sizeof(line));
    if (n <= 0 || strstr(line, "method=ifft") == NULL || strstr(line, "cap=") != NULL) {
        fprintf(stderr, "CTRL_FAIL: unexpected describe output: %s\n", line);
        return 1;
    }
    return 0;
}

static int tdd_bug1_flag_bit_collision(void)
{
    const struct {
        const char *name;
        uint16_t bit;
    } flags[] = {
        {"REALTIME_RAS", NRF_CS_PROVIDER_QUALITY_REALTIME_RAS},
        {"TONE_OK", NRF_CS_PROVIDER_QUALITY_TONE_OK},
        {"PBR_VALID", NRF_CS_PROVIDER_QUALITY_PBR_VALID},
        {"RTT_VALID", NRF_CS_PROVIDER_QUALITY_RTT_VALID},
        {"METHOD_IFFT", NRF_CS_PROVIDER_METHOD_IFFT},
        {"METHOD_PHASE", NRF_CS_PROVIDER_METHOD_PHASE},
        {"METHOD_RTT", NRF_CS_PROVIDER_METHOD_RTT},
        {"PEAK_COMPENSATED", NRF_CS_PROVIDER_PEAK_COMPENSATED},
        {"METHODS_DISAGREE", NRF_CS_PROVIDER_METHODS_DISAGREE},
        {"CANDIDATE_IFFT", NRF_CS_CANDIDATE_IFFT},
        {"CANDIDATE_PHASE", NRF_CS_CANDIDATE_PHASE},
        {"CANDIDATE_RTT", NRF_CS_CANDIDATE_RTT},
    };
    const size_t count = sizeof(flags) / sizeof(flags[0]);
    for (size_t i = 0U; i < count; ++i) {
        for (size_t j = i + 1U; j < count; ++j) {
            if ((flags[i].bit & flags[j].bit) != 0U) {
                fprintf(stderr,
                        "BUG-1 PROVEN: %s (0x%04x) collides with %s (0x%04x)\n",
                        flags[i].name, (unsigned)flags[i].bit,
                        flags[j].name, (unsigned)flags[j].bit);
                return 1;
            }
        }
    }
    return 0;
}

/* =========================================================================
 * BUG-4: Relay window skipping & grant aborting active execution mid-gap
 * ========================================================================= */
static uint64_t g_cycle_now_ms;
static unsigned g_cycle_aborts;

static uint64_t cycle_now_cb(void *ctx)
{
    (void)ctx;
    return g_cycle_now_ms;
}

static void cycle_abort_cb(void *ctx)
{
    (void)ctx;
    ++g_cycle_aborts;
}

static void build_relay_runtime(
    nrf_cs_cycle_runtime_t *rt,
    const nrf_cs_node_id_t *nodes,
    size_t node_count,
    nrf_cs_node_id_t local_node,
    nrf_cs_scheduler_t *sched_out)
{
    nrf_cs_policy_t policy = {
        .pair_timeout_ms = 500U,
        .max_attempts = 3U,
        .min_confidence = 500U,
        .samples_per_pair = 3U,
        .full_rotation = true,
        .relay_order = true,
    };
    assert(nrf_cs_scheduler_init(sched_out, &policy) == NRF_CS_OK);
    assert(nrf_cs_scheduler_start_cycle(sched_out, nodes, node_count) == NRF_CS_OK);

    nrf_cs_cycle_runtime_ops_t ops = {
        .context = NULL,
        .now_ms = cycle_now_cb,
        .abort_attempt = cycle_abort_cb,
    };
    nrf_cs_cycle_runtime_init(rt, &ops);

    nrf_cs_cycle_plan_t plan = {
        .request_id = 1U,
        .cycle_id = sched_out->cycle_id,
        .membership_generation = (uint16_t)sched_out->cycle_membership_generation,
        .pair_timeout_ms = (uint16_t)policy.pair_timeout_ms,
        .max_attempts = policy.max_attempts,
        .samples_per_pair = policy.samples_per_pair,
        .min_confidence = policy.min_confidence,
        .full_rotation = policy.full_rotation,
        .step_count = (uint8_t)sched_out->execution_count,
        .node_count = (uint8_t)sched_out->node_count,
        .self_node = local_node,
    };
    assert(nrf_cs_cycle_runtime_accept_plan(rt, local_node, &plan) == 0);

    for (size_t first = 0U; first < sched_out->execution_count; first += NRF_CS_CYCLE_STEPS_PER_CHUNK) {
        nrf_cs_cycle_plan_steps_t chunk;
        memset(&chunk, 0, sizeof(chunk));
        size_t cnt = sched_out->execution_count - first;
        if (cnt > NRF_CS_CYCLE_STEPS_PER_CHUNK) cnt = NRF_CS_CYCLE_STEPS_PER_CHUNK;
        chunk.request_id = (uint32_t)(2U + first);
        chunk.cycle_id = sched_out->cycle_id;
        chunk.first_step = (uint8_t)first;
        chunk.step_count = (uint8_t)cnt;
        for (size_t i = 0U; i < cnt; ++i) {
            chunk.steps[i].initiator = sched_out->executions[first + i].initiator;
            chunk.steps[i].reflector = sched_out->executions[first + i].reflector;
        }
        assert(nrf_cs_cycle_runtime_accept_steps(rt, &chunk) == 0);
    }

    const uint32_t win_ms = nrf_cs_cycle_window_ms(
        (uint16_t)policy.pair_timeout_ms, policy.samples_per_pair, policy.max_attempts);
    const uint32_t run_ms = nrf_cs_cycle_run_ms((uint8_t)sched_out->execution_count, win_ms);
    nrf_cs_cycle_go_t go = {
        .request_id = 100U,
        .cycle_id = sched_out->cycle_id,
        .total_timeout_ms = run_ms + NRF_CS_CYCLE_TOTAL_MARGIN_MS,
    };
    assert(nrf_cs_cycle_runtime_go(rt, &go) == 0);
}

static int ctrl_cycle_relay_normal(void)
{
    const nrf_cs_node_id_t nodes[3] = {0U, 1U, 2U};
    nrf_cs_scheduler_t sched;
    nrf_cs_cycle_runtime_t rt;
    g_cycle_now_ms = 1000U;
    g_cycle_aborts = 0U;
    build_relay_runtime(&rt, nodes, 3U, 0U, &sched);

    nrf_cs_cycle_runtime_tick(&rt);
    if (rt.window != 0U) {
        fprintf(stderr, "CTRL_FAIL: expected window 0, got %u\n", (unsigned)rt.window);
        return 1;
    }
    return 0;
}

static int tdd_bug4a_relay_tick_skips_window(void)
{
    const nrf_cs_node_id_t nodes[3] = {0U, 1U, 2U};
    nrf_cs_scheduler_t sched;
    nrf_cs_cycle_runtime_t rt;
    g_cycle_now_ms = 1000U;
    g_cycle_aborts = 0U;
    build_relay_runtime(&rt, nodes, 3U, 1U, &sched);

    /* Find first two executions where node 1 is initiator (e1 < e2). */
    uint8_t e1 = 0xFFU, e2 = 0xFFU;
    for (uint8_t e = 0U; e < rt.step_count; ++e) {
        if (rt.steps[e].initiator == 1U) {
            if (e1 == 0xFFU) e1 = e;
            else if (e2 == 0xFFU) { e2 = e; break; }
        }
    }
    assert(e1 != 0xFFU && e2 != 0xFFU && e1 > 0U && e2 > e1);

    /* Two predecessor releases arrive before tick() runs. */
    nrf_cs_cycle_runtime_peer_released(&rt);
    nrf_cs_cycle_runtime_peer_released(&rt);
    nrf_cs_cycle_runtime_tick(&rt);

    if (rt.window != e1) {
        fprintf(stderr,
                "BUG-4a PROVEN: tick() skipped unclosed window e1=%u and jumped to e2=%u (window=%u)\n",
                (unsigned)e1, (unsigned)e2, (unsigned)rt.window);
        return 1;
    }
    return 0;
}

static int tdd_bug4b_relay_grant_aborts_active_execution(void)
{
    const nrf_cs_node_id_t nodes[3] = {0U, 1U, 2U};
    nrf_cs_scheduler_t sched;
    nrf_cs_cycle_runtime_t rt;
    g_cycle_now_ms = 1000U;
    g_cycle_aborts = 0U;
    build_relay_runtime(&rt, nodes, 3U, 1U, &sched);

    uint8_t e1 = 0xFFU, e2 = 0xFFU;
    for (uint8_t e = 0U; e < rt.step_count; ++e) {
        if (rt.steps[e].initiator == 1U) {
            if (e1 == 0xFFU) e1 = e;
            else if (e2 == 0xFFU) { e2 = e; break; }
        }
    }
    assert(e1 != 0xFFU && e2 != 0xFFU && e1 > 0U && e2 > e1);

    /* Open e1 via release and start+fail attempt 1 (still in ATTEMPT_GAP_MS, retries left). */
    nrf_cs_cycle_runtime_peer_released(&rt);
    nrf_cs_cycle_runtime_tick(&rt);
    assert(rt.window == e1);
    g_cycle_now_ms += NRF_CS_CYCLE_RELAY_SETTLE_MS;
    nrf_cs_cycle_runtime_tick(&rt);
    nrf_cs_step_t step;
    assert(nrf_cs_cycle_runtime_take_start(&rt, &step));
    nrf_cs_cycle_runtime_start_result(&rt, &step, 0);
    g_cycle_now_ms += 100U;
    nrf_cs_measurement_t fail_m = {.outcome = NRF_CS_OUTCOME_TIMEOUT};
    assert(nrf_cs_cycle_runtime_step_done(&rt, &step, &fail_m) == 0);
    assert(!rt.execution_done && !rt.attempt_active);

    /* Directed I2C grant for e2-1 arrives while e1 is mid-execution between attempts. */
    nrf_cs_cycle_turn_t turn = {
        .go_request_id = rt.go_request_id,
        .cycle_id = rt.cycle_id,
        .execution = (uint8_t)(e2 - 1U),
        .initiator = rt.steps[e2 - 1U].initiator,
    };
    (void)nrf_cs_cycle_runtime_grant(&rt, &turn);
    nrf_cs_cycle_runtime_tick(&rt);

    if (rt.window != e1) {
        fprintf(stderr,
                "BUG-4b PROVEN: grant() during ATTEMPT_GAP_MS aborted unfinished e1=%u and jumped to window=%u\n",
                (unsigned)e1, (unsigned)rt.window);
        return 1;
    }
    return 0;
}

static int tdd_bug4c_unfinished_slot_window_protected(void)
{
    const nrf_cs_node_id_t nodes[3] = {0U, 1U, 2U};
    nrf_cs_scheduler_t sched;
    nrf_cs_cycle_runtime_t rt;
    g_cycle_now_ms = 1000U;
    g_cycle_aborts = 0U;
    build_relay_runtime(&rt, nodes, 3U, 1U, &sched);

    uint8_t e1 = 0xFFU, e2 = 0xFFU;
    for (uint8_t e = 0U; e < rt.step_count; ++e) {
        if (rt.steps[e].initiator == 1U) {
            if (e1 == 0xFFU) e1 = e;
            else if (e2 == 0xFFU) { e2 = e; break; }
        }
    }
    assert(e1 != 0xFFU && e2 != 0xFFU && e1 > 0U && e2 > e1);

    /* Enter e1 via its time slot (no release), complete attempt 1 with failure, still in gap. */
    g_cycle_now_ms = rt.t0_ms + (uint64_t)e1 * rt.window_ms + NRF_CS_CYCLE_GO_SKEW_MS;
    nrf_cs_cycle_runtime_tick(&rt);
    assert(rt.window == e1);
    nrf_cs_step_t step;
    assert(nrf_cs_cycle_runtime_take_start(&rt, &step));
    nrf_cs_cycle_runtime_start_result(&rt, &step, 0);
    g_cycle_now_ms += 100U;
    nrf_cs_measurement_t fail_m = {.outcome = NRF_CS_OUTCOME_TIMEOUT};
    assert(nrf_cs_cycle_runtime_step_done(&rt, &step, &fail_m) == 0);
    assert(!rt.execution_done && !rt.attempt_active);

    nrf_cs_cycle_turn_t turn = {
        .go_request_id = rt.go_request_id,
        .cycle_id = rt.cycle_id,
        .execution = (uint8_t)(e2 - 1U),
        .initiator = rt.steps[e2 - 1U].initiator,
    };
    if (nrf_cs_cycle_runtime_grant(&rt, &turn)) {
        fprintf(stderr, "BUG-4c: grant() accepted during unfinished slot window e1=%u\n", (unsigned)e1);
        return 1;
    }
    nrf_cs_cycle_runtime_tick(&rt);
    if (rt.window != e1) {
        fprintf(stderr, "BUG-4c: tick() left unfinished slot window e1=%u -> %u\n",
                (unsigned)e1, (unsigned)rt.window);
        return 1;
    }
    return 0;
}

static int tdd_bug4d_expired_window_closes_and_advances(void)
{
    const nrf_cs_node_id_t nodes[3] = {0U, 1U, 2U};
    nrf_cs_scheduler_t sched;
    nrf_cs_cycle_runtime_t rt;
    g_cycle_now_ms = 1000U;
    g_cycle_aborts = 0U;
    build_relay_runtime(&rt, nodes, 3U, 1U, &sched);

    uint8_t e1 = 0xFFU;
    for (uint8_t e = 0U; e < rt.step_count; ++e) {
        if (rt.steps[e].initiator == 1U) { e1 = e; break; }
    }
    assert(e1 != 0xFFU);

    nrf_cs_cycle_runtime_peer_released(&rt);
    nrf_cs_cycle_runtime_tick(&rt);
    g_cycle_now_ms += NRF_CS_CYCLE_RELAY_SETTLE_MS;
    nrf_cs_cycle_runtime_tick(&rt);
    nrf_cs_step_t step;
    assert(nrf_cs_cycle_runtime_take_start(&rt, &step));
    nrf_cs_cycle_runtime_start_result(&rt, &step, 0);
    assert(rt.attempt_active);

    /* Advance past e1's window deadline without completing the attempt. */
    g_cycle_now_ms = rt.window_deadline_ms;
    nrf_cs_cycle_runtime_tick(&rt);
    if (g_cycle_aborts != 1U || rt.window == e1 || rt.record_count != 1U ||
        rt.records[0].outcome != NRF_CS_OUTCOME_TIMEOUT) {
        fprintf(stderr, "BUG-4d: expired window did not abort/close cleanly (aborts=%u window=%u)\n",
                g_cycle_aborts, (unsigned)rt.window);
        return 1;
    }
    return 0;
}

static int tdd_bug4e_duplicate_release_does_not_credit_future_duty(void)
{
    const nrf_cs_node_id_t nodes[3] = {0U, 1U, 2U};
    nrf_cs_scheduler_t sched;
    nrf_cs_cycle_runtime_t rt;
    g_cycle_now_ms = 1000U;
    g_cycle_aborts = 0U;
    build_relay_runtime(&rt, nodes, 3U, 1U, &sched);

    uint8_t e1 = 0xFFU, e2 = 0xFFU;
    for (uint8_t e = 0U; e < rt.step_count; ++e) {
        if (rt.steps[e].initiator == 1U) {
            if (e1 == 0xFFU) e1 = e;
            else if (e2 == 0xFFU) { e2 = e; break; }
        }
    }
    assert(e1 != 0xFFU && e2 != 0xFFU && e1 > 0U && e2 > e1);

    /* First release opens e1. Duplicate/late release while e1 is open must NOT set bit (e2 - 1). */
    nrf_cs_cycle_runtime_peer_released(&rt);
    nrf_cs_cycle_runtime_tick(&rt);
    assert(rt.window == e1);
    const uint32_t mask_before = rt.released_mask;
    nrf_cs_cycle_runtime_peer_released(&rt);
    if (rt.released_mask != mask_before) {
        fprintf(stderr, "BUG-4e: duplicate release while e1 open modified released_mask 0x%x -> 0x%x\n",
                (unsigned)mask_before, (unsigned)rt.released_mask);
        return 1;
    }
    return 0;
}

static int pdd_bug4_relay_never_skips_unclosed_ready_window(void)
{
    uint64_t seed = UINT64_C(0x5EED2026);
    const nrf_cs_node_id_t all_nodes[5] = {0U, 1U, 2U, 3U, 4U};

    for (unsigned trial = 0U; trial < 80U; ++trial) {
        const size_t n_nodes = 3U + (size_t)(splitmix64(&seed) % 3U); /* 3, 4, or 5 */
        nrf_cs_scheduler_t sched;
        nrf_cs_cycle_runtime_t rts[5];
        bool active[5] = {false};
        nrf_cs_step_t steps[5];
        uint64_t due_ms[5] = {0U};
        uint8_t prev_win[5];

        g_cycle_now_ms = 1000U;
        g_cycle_aborts = 0U;
        for (size_t n = 0U; n < n_nodes; ++n) {
            build_relay_runtime(&rts[n], all_nodes, n_nodes, (nrf_cs_node_id_t)n, &sched);
            prev_win[n] = rts[n].window;
        }

        const unsigned max_ticks = (rts[0].run_ms / 25U) + 100U;
        for (unsigned tick = 0U; tick < max_ticks; ++tick) {
            bool all_done = true;
            for (size_t n = 0U; n < n_nodes; ++n) {
                if (rts[n].state == NRF_CS_CYCLE_STATE_RUNNING) all_done = false;
            }
            if (all_done) break;

            for (size_t n = 0U; n < n_nodes; ++n) {
                nrf_cs_cycle_runtime_t *rt = &rts[n];
                if (rt->state != NRF_CS_CYCLE_STATE_RUNNING) continue;

                if (active[n] && g_cycle_now_ms >= due_ms[n]) {
                    const uint8_t e = rt->window;
                    nrf_cs_measurement_t m = {.outcome = NRF_CS_OUTCOME_SUCCESS, .distance_mm = 1500, .confidence = 900U};
                    if ((splitmix64(&seed) % 5U) == 0U) m = (nrf_cs_measurement_t){.outcome = NRF_CS_OUTCOME_TIMEOUT};
                    const bool final = nrf_cs_cycle_runtime_commit_disconnect(rt, &m);
                    active[n] = false;
                    assert(nrf_cs_cycle_runtime_step_done(rt, &steps[n], &m) == 0);
                    if (final && e + 1U < rt->step_count) {
                        const nrf_cs_node_id_t refl = rt->steps[e].reflector;
                        const uint64_t r = splitmix64(&seed) % 10U;
                        if (r < 6U) {
                            nrf_cs_cycle_runtime_peer_released(&rts[refl]);
                            if (r == 0U) nrf_cs_cycle_runtime_peer_released(&rts[refl]); /* duplicate */
                        } else if (r < 9U) {
                            nrf_cs_cycle_turn_t turn = {
                                .go_request_id = rts[refl].go_request_id,
                                .cycle_id = rts[refl].cycle_id,
                                .execution = e,
                                .initiator = (nrf_cs_node_id_t)n,
                            };
                            (void)nrf_cs_cycle_runtime_grant(&rts[refl], &turn);
                        }
                    }
                }

                prev_win[n] = rt->window;
                nrf_cs_cycle_runtime_tick(rt);
                if (rt->state == NRF_CS_CYCLE_STATE_RUNNING && rt->window != 0xFFU && rt->window != prev_win[n]) {
                    const uint8_t start_e = prev_win[n] == 0xFFU ? 0U : (uint8_t)(prev_win[n] + 1U);
                    for (uint8_t e = start_e; e < rt->window; ++e) {
                        if (e > 0U && rt->steps[e].initiator == (nrf_cs_node_id_t)n &&
                            (rt->closed_mask & (UINT32_C(1) << e)) == 0U &&
                            (rt->released_mask & (UINT32_C(1) << (e - 1U))) != 0U) {
                            fprintf(stderr,
                                    "PDD_FAIL BUG-4: seed=0x%llx trial=%u n_nodes=%zu local=%zu "
                                    "jumped prev=%u -> window=%u skipping ready unclosed e=%u\n",
                                    (unsigned long long)seed, trial, n_nodes, n,
                                    (unsigned)prev_win[n], (unsigned)rt->window, (unsigned)e);
                            return 1;
                        }
                    }
                }

                nrf_cs_step_t st;
                if (nrf_cs_cycle_runtime_take_start(rt, &st)) {
                    nrf_cs_cycle_runtime_start_result(rt, &st, 0);
                    active[n] = true;
                    steps[n] = st;
                    due_ms[n] = g_cycle_now_ms + 50U + (splitmix64(&seed) % 150U);
                }
            }
            g_cycle_now_ms += 25U;
        }
        for (size_t n = 0U; n < n_nodes; ++n) {
            if (rts[n].state != NRF_CS_CYCLE_STATE_COMPLETE) {
                fprintf(stderr, "PDD_FAIL BUG-4: trial=%u node=%zu did not complete (state=%u)\n",
                        trial, n, (unsigned)rts[n].state);
                return 1;
            }
        }
    }
    return 0;
}

/* =========================================================================
 * BUG-7: NULL function pointer dereference in nrf_bme280_read_env() after async init
 * ========================================================================= */
typedef struct {
    uint8_t ctrl_hum;
    uint8_t ctrl_meas;
    uint8_t config;
} fake_bme_t;

static int fake_bme_transfer(
    void *ctx,
    uint8_t address,
    const uint8_t *wdata,
    size_t wlen,
    uint8_t *rdata,
    size_t rlen)
{
    fake_bme_t *bme = (fake_bme_t *)ctx;
    if (address != NRF_BME280_ADDRESS_PRIMARY) return -5;
    if (wlen >= 1U && rlen == 0U) {
        if (wlen == 2U) {
            if (wdata[0] == 0xF2U) bme->ctrl_hum = wdata[1];
            else if (wdata[0] == 0xF4U) bme->ctrl_meas = wdata[1];
            else if (wdata[0] == 0xF5U) bme->config = wdata[1];
        }
        return 0;
    }
    if (wlen == 1U && rlen > 0U) {
        const uint8_t reg = wdata[0];
        memset(rdata, 0, rlen);
        if (reg == 0xD0U) {
            rdata[0] = NRF_BME280_CHIP_ID;
        } else if (reg == 0x88U) {
            /* Minimal valid calibration: dig_t1=27504, dig_p1=36477 */
            rdata[0] = 0x70U; rdata[1] = 0x6BU;
            rdata[6] = 0x7DU; rdata[7] = 0x8EU;
        } else if (reg == 0xF2U) {
            rdata[0] = bme->ctrl_hum;
            rdata[1] = 0x00U;
            rdata[2] = bme->ctrl_meas;
            rdata[3] = bme->config;
        } else if (reg == 0xF3U) {
            rdata[0] = 0x00U;
            if (rlen >= 2U) rdata[1] = 0x54U; /* sleep after forced */
            if (rlen >= 3U) rdata[2] = bme->config;
        } else if (reg == 0xF4U) {
            rdata[0] = bme->ctrl_meas;
        } else if (reg == 0xF5U) {
            rdata[0] = bme->config;
        } else if (reg == 0xF7U) {
            rdata[0] = 0x50U; rdata[3] = 0x7EU; rdata[6] = 0x70U;
        }
        return 0;
    }
    return -5;
}

static void fake_delay_ms(void *ctx, uint32_t ms)
{
    (void)ctx;
    (void)ms;
}

static int ctrl_bme280_sync_read_env(void)
{
    fake_bme_t fake = {0};
    nrf_sensor_bus_t bus = {.transfer = fake_bme_transfer, .context = &fake};
    nrf_bme280_t dev;
    if (nrf_bme280_init(&dev, &bus, fake_delay_ms, NULL) != NRF_BME280_OK) {
        return 1;
    }
    nrf_env_sample_t sample;
    if (nrf_bme280_read_env(&dev, &sample) != NRF_BME280_OK) {
        return 1;
    }
    return 0;
}

static int tdd_bug7_bme280_async_read_env_null_delay(void)
{
    fake_bme_t fake = {0};
    nrf_sensor_bus_t bus = {.transfer = fake_bme_transfer, .context = &fake};
    nrf_bme280_t dev;
    assert(nrf_bme280_begin_async(&dev, &bus, NULL, NULL) == NRF_BME280_PENDING);
    uint64_t now = 0U;
    nrf_bme280_result_t r = NRF_BME280_PENDING;
    for (unsigned i = 0U; i < 20U && r == NRF_BME280_PENDING; ++i) {
        r = nrf_bme280_step_async(&dev, now);
        now += 10U;
    }
    assert(r == NRF_BME280_OK);
    assert(dev.delay_ms == NULL);

    nrf_env_sample_t sample;
    /* Contract: must return NRF_BME280_ERR_ARGUMENT instead of jumping to NULL! */
    const int rc = nrf_bme280_read_env(&dev, &sample);
    if (rc != NRF_BME280_ERR_ARGUMENT) {
        fprintf(stderr, "BUG-7: expected NRF_BME280_ERR_ARGUMENT, got %d\n", rc);
        return 1;
    }
    return 0;
}

/* =========================================================================
 * BUG-9: uint8_t overflow of execution->attempts in nrf_cs_scheduler
 * ========================================================================= */
static int ctrl_scheduler_normal_attempts(void)
{
    nrf_cs_policy_t policy = {
        .pair_timeout_ms = 500U,
        .max_attempts = 3U,
        .min_confidence = 500U,
        .samples_per_pair = 3U,
    };
    nrf_cs_scheduler_t sched;
    const nrf_cs_node_id_t nodes[2] = {0U, 1U};
    assert(nrf_cs_scheduler_init(&sched, &policy) == NRF_CS_OK);
    assert(nrf_cs_scheduler_start_cycle(&sched, nodes, 2U) == NRF_CS_OK);

    nrf_cs_step_t step;
    while (nrf_cs_scheduler_next_step(&sched, &step) == NRF_CS_STEP_READY) {
        if (step.attempt_number == 0U) return 1;
        nrf_cs_measurement_t m = {
            .outcome = NRF_CS_OUTCOME_SUCCESS,
            .distance_mm = 2000,
            .confidence = 900U,
        };
        assert(nrf_cs_scheduler_complete_step(&sched, &step, &m) == NRF_CS_OK);
    }
    return 0;
}

static int tdd_bug9_scheduler_attempts_u8_wrap(void)
{
    nrf_cs_policy_t excessive = {
        .pair_timeout_ms = 500U,
        .max_attempts = 251U,
        .min_confidence = 500U,
        .samples_per_pair = 6U,
    };
    nrf_cs_scheduler_t sched;
    const nrf_cs_node_id_t nodes[2] = {0U, 1U};
    if (nrf_cs_scheduler_init(&sched, &excessive) != NRF_CS_ERR_ARGUMENT) {
        fprintf(stderr, "BUG-9: excessive policy (6+251-1=256) was not rejected\n");
        return 1;
    }

    nrf_cs_policy_t boundary = {
        .pair_timeout_ms = 500U,
        .max_attempts = 250U,
        .min_confidence = 500U,
        .samples_per_pair = 6U,
    };
    assert(nrf_cs_scheduler_init(&sched, &boundary) == NRF_CS_OK);
    assert(nrf_cs_scheduler_start_cycle(&sched, nodes, 2U) == NRF_CS_OK);

    nrf_cs_step_t step;
    unsigned n = 0U;
    while (nrf_cs_scheduler_next_step(&sched, &step) == NRF_CS_STEP_READY) {
        ++n;
        if (step.attempt_number == 0U) {
            fprintf(stderr, "BUG-9 PROVEN: uint8_t attempts wrapped to 0 on step %u\n", n);
            return 1;
        }
        nrf_cs_measurement_t m = {0};
        if (n <= 5U) {
            m.outcome = NRF_CS_OUTCOME_SUCCESS;
            m.distance_mm = 2000;
            m.confidence = 900U;
        } else {
            m.outcome = NRF_CS_OUTCOME_TIMEOUT;
        }
        assert(nrf_cs_scheduler_complete_step(&sched, &step, &m) == NRF_CS_OK);
    }
    return 0;
}

static int pdd_bug9_scheduler_attempt_number_strictly_positive(void)
{
    uint64_t seed = UINT64_C(0x99992026);
    const nrf_cs_node_id_t nodes[2] = {0U, 1U};

    for (unsigned trial = 0U; trial < 50U; ++trial) {
        nrf_cs_policy_t policy = {
            .pair_timeout_ms = 500U,
            .max_attempts = (uint8_t)(245U + (splitmix64(&seed) % 11U)), /* 245..255 */
            .min_confidence = 500U,
            .samples_per_pair = (uint8_t)(1U + (splitmix64(&seed) % NRF_CS_MAX_SAMPLES_PER_EXECUTION)),
        };
        nrf_cs_scheduler_t sched;
        if (nrf_cs_scheduler_init(&sched, &policy) != NRF_CS_OK) continue;
        assert(nrf_cs_scheduler_start_cycle(&sched, nodes, 2U) == NRF_CS_OK);

        nrf_cs_step_t step;
        unsigned count = 0U;
        while (nrf_cs_scheduler_next_step(&sched, &step) == NRF_CS_STEP_READY) {
            ++count;
            if (step.attempt_number == 0U) {
                fprintf(stderr,
                        "PDD_FAIL BUG-9: seed=0x%llx trial=%u samples=%u max_attempts=%u step=%u wrapped attempt_number=0\n",
                        (unsigned long long)seed, trial,
                        (unsigned)policy.samples_per_pair,
                        (unsigned)policy.max_attempts, count);
                return 1;
            }
            nrf_cs_measurement_t m = {0};
            if (count < policy.samples_per_pair) {
                m.outcome = NRF_CS_OUTCOME_SUCCESS;
                m.distance_mm = 2000;
                m.confidence = 900U;
            } else {
                m.outcome = NRF_CS_OUTCOME_TIMEOUT;
            }
            assert(nrf_cs_scheduler_complete_step(&sched, &step, &m) == NRF_CS_OK);
        }
    }
    return 0;
}

int main(int argc, char **argv)
{
#ifdef _WIN32
    SetErrorMode(SEM_NOGPFAULTERRORBOX | SEM_FAILCRITICALERRORS);
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
#endif
    const char *mode = argc > 1 ? argv[1] : "all";
    if (strcmp(mode, "all") == 0) {
        if (ctrl_flags_and_describe() != 0) return 1;
        if (ctrl_cycle_relay_normal() != 0) return 1;
        if (ctrl_bme280_sync_read_env() != 0) return 1;
        if (ctrl_scheduler_normal_attempts() != 0) return 1;
        return 0;
    }
    if (strcmp(mode, "ctrl_flags_and_describe") == 0) return ctrl_flags_and_describe();
    if (strcmp(mode, "tdd_bug1_flag_bit_collision") == 0) return tdd_bug1_flag_bit_collision();
    if (strcmp(mode, "ctrl_cycle_relay_normal") == 0) return ctrl_cycle_relay_normal();
    if (strcmp(mode, "tdd_bug4a_relay_tick_skips_window") == 0) return tdd_bug4a_relay_tick_skips_window();
    if (strcmp(mode, "tdd_bug4b_relay_grant_aborts_active_execution") == 0) return tdd_bug4b_relay_grant_aborts_active_execution();
    if (strcmp(mode, "tdd_bug4c_unfinished_slot_window_protected") == 0) return tdd_bug4c_unfinished_slot_window_protected();
    if (strcmp(mode, "tdd_bug4d_expired_window_closes_and_advances") == 0) return tdd_bug4d_expired_window_closes_and_advances();
    if (strcmp(mode, "tdd_bug4e_duplicate_release_does_not_credit_future_duty") == 0) return tdd_bug4e_duplicate_release_does_not_credit_future_duty();
    if (strcmp(mode, "pdd_bug4_relay_never_skips_unclosed_ready_window") == 0) return pdd_bug4_relay_never_skips_unclosed_ready_window();
    if (strcmp(mode, "ctrl_bme280_sync_read_env") == 0) return ctrl_bme280_sync_read_env();
    if (strcmp(mode, "tdd_bug7_bme280_async_read_env_null_delay") == 0) return tdd_bug7_bme280_async_read_env_null_delay();
    if (strcmp(mode, "ctrl_scheduler_normal_attempts") == 0) return ctrl_scheduler_normal_attempts();
    if (strcmp(mode, "tdd_bug9_scheduler_attempts_u8_wrap") == 0) return tdd_bug9_scheduler_attempts_u8_wrap();
    if (strcmp(mode, "pdd_bug9_scheduler_attempt_number_strictly_positive") == 0) return pdd_bug9_scheduler_attempt_number_strictly_positive();

    fprintf(stderr, "Unknown case: %s\n", mode);
    return 2;
}

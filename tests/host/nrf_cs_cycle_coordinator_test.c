#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "nrf_cs_cycle_coordinator.h"
#include "nrf_cs_cycle_replay.h"
#include "nrf_cs_cycle_runtime.h"
#include "nrf_upstream_protocol.h"

/*
 * The coordinator talks to real nrf_cs_cycle_runtime nodes through a fake I2C bus. Time is virtual:
 * every bus transfer costs a few milliseconds and the nodes are ticked every 50 ms while the
 * coordinator sleeps, the way the main loop of a node does.
 */
#define TICK_MS 50U
#define MAX_LOG 256U

typedef struct {
    nrf_cs_cycle_runtime_t rt;
    nrf_cs_node_id_t id;
    uint8_t reply[NRF_CS_CYCLE_RESULT_LENGTH];
    bool reply_selected;
    unsigned executes;
    unsigned plan_writes;
    /* fault injection */
    unsigned fail_plan_writes; /* drop this many PLAN frames (NACK) */
    bool fail_go;
    unsigned corrupt_result_reads;
    bool never_answers_results;
    bool stale_go;
    bool ignore_go;
    bool short_first_page;
    bool noise_record;     /* adds a record for an execution this node does not own */
    bool pending_measurement;
    uint64_t complete_at_ms;
    nrf_cs_step_t pending_step;
    bool stale_cycle_id;   /* status answers carry another cycle's id */
    unsigned corrupt_cycle_status_reads;
    unsigned fail_release_writes; /* drop this many release frames (NACK) */
    unsigned ignored_release_writes; /* acknowledge this many release frames but do nothing */
    unsigned release_writes;
} sim_node_t;

typedef struct {
    uint64_t at_ms;
    nrf_cs_node_id_t node;
    bool is_write;
    uint8_t type;
} bus_log_t;

static uint64_t g_now;
static uint32_t g_ble_latency_ms;
static uint32_t g_result_latency_ms;
static uint32_t g_bus_hz = 100000U;
static sim_node_t g_nodes[NRF_CS_MAX_NODES];
static size_t g_node_count;
static bus_log_t g_log[MAX_LOG];
static size_t g_log_count;
static bool g_block_window17;
static bool g_duplicate_attempt17;
static bool g_main_unreadable;
static bool g_main_early_complete;
static bool g_main_complete_after_12;
static unsigned g_noise_injected;
static unsigned g_abort_after_polls;
static unsigned g_abort_after_plan_writes;
static nrf_cs_node_id_t g_main;
static unsigned g_always_fail_mask; /* executions that never work */
static uint64_t g_main_complete_seen_ms; /* when MAIN first answered a status read with COMPLETE */
static bool g_relay_releases;       /* an initiator that ends its execution lets the reflector know (disconnect reason) */

static uint64_t fake_now(void *context) { (void)context; return g_now; }

/* Address and data bytes each need nine clock pulses; round up to virtual milliseconds. */
static uint32_t transfer_ms(size_t length)
{
    return (uint32_t)(((length + 1U) * 9000U + g_bus_hz - 1U) / g_bus_hz);
}

static nrf_cs_measurement_t scripted(unsigned execution, unsigned attempt)
{
#if defined(NRF_CS_COORDINATOR_GOLDEN)
    return golden_measurement(execution, attempt);
#else
    nrf_cs_measurement_t m = {0};
    if ((g_always_fail_mask & (1U << execution)) != 0U) {
        m.outcome = NRF_CS_OUTCOME_TRANSPORT_ERROR;
        return m;
    }
    if (execution % 3U == 0U && attempt == 1U) {
        m.outcome = NRF_CS_OUTCOME_TIMEOUT;
        return m;
    }
    m.outcome = NRF_CS_OUTCOME_SUCCESS;
    m.distance_mm = (int32_t)(1000U + 10U * execution + 3U * attempt);
    m.confidence = 800U;
    m.provider_quality_flags = (uint16_t)(execution & 0x3U);
    return m;
#endif
}

static sim_node_t *find(nrf_cs_node_id_t id);

#ifndef NRF_CS_COORDINATOR_ATTEMPT_LATENCY
#define NRF_CS_COORDINATOR_ATTEMPT_LATENCY(step, execution) g_ble_latency_ms
#endif

static bool drop_turn_11;
static bool no_link;
static unsigned lost_execution, grants_accepted;
static uint64_t failed_at, next_at;
static unsigned turn_writes, turn_fault;
/* Line noise: no STATUS read gets through in [from, to). */
static uint64_t g_noise_from_ms, g_noise_to_ms;
static void tick_nodes(void)
{
    for (size_t n = 0U; n < g_node_count; ++n) {
        sim_node_t *sim = &g_nodes[n];
        nrf_cs_step_t step;
        nrf_cs_cycle_runtime_tick(&sim->rt);
        if (nrf_cs_cycle_runtime_take_start(&sim->rt, &step)) {
            if (no_link && sim->rt.window == lost_execution + 1U && !next_at) next_at = g_now;
            ++sim->executes;
            nrf_cs_cycle_runtime_start_result(&sim->rt, &step, 0);
            sim->pending_step = step;
            sim->complete_at_ms = g_now + NRF_CS_COORDINATOR_ATTEMPT_LATENCY(&step, sim->rt.window);
            sim->pending_measurement = true;
        }
        if (sim->pending_measurement && g_now >= sim->complete_at_ms) {
            const nrf_cs_measurement_t outcome = scripted(sim->rt.window, sim->pending_step.attempt_number);
            const uint8_t execution = sim->rt.window;
            const bool final = g_relay_releases && !(no_link && execution == lost_execution) && nrf_cs_cycle_runtime_commit_disconnect(&sim->rt, &outcome);
            assert(nrf_cs_cycle_runtime_step_done(&sim->rt, &sim->pending_step, &outcome) == 0);
            if (no_link && execution == lost_execution && sim->rt.execution_done) failed_at = g_now;
            sim->pending_measurement = false;
            if (final && !(drop_turn_11 && execution == 11U)) {
                sim_node_t *reflector = find(sim->rt.steps[execution].reflector);
                if (reflector != NULL) nrf_cs_cycle_runtime_peer_released(&reflector->rt);
            }
        }
    }
}

static void fake_sleep(void *context, uint32_t ms)
{
    (void)context;
    while (ms > 0U) {
        const uint32_t step = ms < TICK_MS ? ms : TICK_MS;
        g_now += step;
        ms -= step;
        tick_nodes();
    }
}

static sim_node_t *find(nrf_cs_node_id_t id)
{
    for (size_t n = 0U; n < g_node_count; ++n) {
        if (g_nodes[n].id == id) return &g_nodes[n];
    }
    return NULL;
}

static void log_op(nrf_cs_node_id_t node, bool is_write, uint8_t type)
{
    if (g_log_count < MAX_LOG) g_log[g_log_count++] = (bus_log_t){g_now, node, is_write, type};
}

static int fake_write(void *context, nrf_cs_node_id_t node, const uint8_t *frame, size_t length)
{
    (void)context;
    sim_node_t *sim = find(node);
    g_now += transfer_ms(length);
    log_op(node, true, length > 3U ? frame[3] : 0U);
    if (sim == NULL || length < 4U) return -1;
    sim->reply_selected = false;
    switch (frame[3]) {
    case NRF_CS_CYCLE_MESSAGE_PLAN: {
        nrf_cs_cycle_plan_t plan;
        ++sim->plan_writes;
        if (sim->fail_plan_writes > 0U) { --sim->fail_plan_writes; return -1; }
        if (nrf_cs_cycle_decode_plan(frame, length, &plan) == 0) (void)nrf_cs_cycle_runtime_accept_plan(&sim->rt, node, &plan);
        return 0;
    }
    case NRF_CS_CYCLE_MESSAGE_PLAN_STEPS: {
        nrf_cs_cycle_plan_steps_t chunk;
        if (nrf_cs_cycle_decode_plan_steps(frame, length, &chunk) == 0) (void)nrf_cs_cycle_runtime_accept_steps(&sim->rt, &chunk);
        return 0;
    }
    case NRF_CS_CYCLE_MESSAGE_GO: {
        nrf_cs_cycle_go_t go;
        if (sim->ignore_go) return 0;
        if (sim->fail_go) return -1;
        if (nrf_cs_cycle_decode_go(frame, length, &go) == 0) (void)nrf_cs_cycle_runtime_go(&sim->rt, &go);
        return 0;
    }
    case NRF_CS_CYCLE_MESSAGE_TURN: {
        nrf_cs_cycle_turn_t turn;
        assert(nrf_cs_cycle_decode_turn(frame, length, &turn) == 0);
        ++turn_writes;
        if (turn_fault == 3 || (turn_fault == 1 && turn_writes == 1)) return -1;
        assert(turn.execution == lost_execution);
        /* Acknowledged on the wire, then dropped by the node: bad CRC. */
        if (turn_fault == 5 && turn_writes == 1) return 0;
        /* A noise burst that outlasts every try of one hand-off. */
        if (turn_fault == 6 && turn_writes <= NRF_CS_COORD_WRITE_TRIES) return -1;
        if (nrf_cs_cycle_runtime_grant(&sim->rt, &turn)) ++grants_accepted;
        /* Delivery succeeded but the controller did not observe the ACK. */
        if (turn_fault == 4 && turn_writes == 1) return -1;
        return 0;
    }
    case NRF_CS_CYCLE_MESSAGE_RESULT_REQUEST: {
        nrf_cs_cycle_result_request_t request;
        nrf_cs_cycle_result_t page;
        if (nrf_cs_cycle_decode_result_request(frame, length, &request) != 0) return 0;
        if (request.page == NRF_CS_CYCLE_RESULT_RELEASE_PAGE) {
            ++sim->release_writes;
            if (sim->fail_release_writes > 0U) { --sim->fail_release_writes; return -1; }
            if (sim->ignored_release_writes > 0U) { --sim->ignored_release_writes; return 0; }
            /* Same cycle-ID check as the production TWIS handler. A rejected write still ACKs. */
            if (sim->rt.cycle_id == 0U || sim->rt.cycle_id == request.cycle_id) {
                nrf_cs_cycle_runtime_release(&sim->rt);
            }
        } else if (nrf_cs_cycle_runtime_result_page(&sim->rt, request.request_id, request.page, &page) == 0 &&
                   page.cycle_id == request.cycle_id && !sim->never_answers_results) {
            if (sim->short_first_page && page.page == 0U && page.record_total > 9U) {
                --page.record_total;
                page.page_count = (uint8_t)nrf_cs_cycle_result_page_count(page.record_total);
                sim->short_first_page = false;
            }
            /* One extra record at the end of the last page; every page then reports the larger total. */
            if (sim->noise_record && (page.record_total % NRF_CS_CYCLE_RESULTS_PER_PAGE) != 0U) {
                ++page.record_total;
                if (page.page == page.page_count - 1U) {
                    for (uint8_t e = 0U; e < sim->rt.step_count; ++e) {
                        if (sim->rt.steps[e].initiator == node) continue;
                        page.records[page.record_count++] = (nrf_cs_cycle_record_t){
                            .execution = e, .attempt = 1U, .outcome = NRF_CS_OUTCOME_SUCCESS,
                            .distance_mm = 99999, .confidence = 900U};
                        ++g_noise_injected;
                        break;
                    }
                }
            }
            if (g_duplicate_attempt17) {
                for (unsigned i = 0; i < page.record_count; ++i) {
                    if (page.records[i].execution == 17U && page.records[i].attempt == 9U)
                        page.records[i].attempt = 8U;
                }
            }
            assert(nrf_cs_cycle_encode_result(&page, sim->reply) == 0);
            if (sim->corrupt_result_reads > 0U) { --sim->corrupt_result_reads; sim->reply[30] ^= 0x5AU; }
            sim->reply_selected = true;
        }
        return 0;
    }
    default:
        return 0;
    }
}

static int fake_read(void *context, nrf_cs_node_id_t node, uint8_t *frame, size_t length)
{
    (void)context;
    sim_node_t *sim = find(node);
    g_now += transfer_ms(length);
    log_op(node, false, 0U);
    if (sim == NULL) return -1;
    if (node == g_main && g_main_unreadable && length == NRF_CS_CYCLE_STATUS_LENGTH) return -1;
    if (length == NRF_CS_CYCLE_STATUS_LENGTH && g_now >= g_noise_from_ms && g_now < g_noise_to_ms) return -1;
    memset(frame, 0, length);
    if (sim->reply_selected && length == NRF_CS_CYCLE_RESULT_LENGTH) {
        g_now += g_result_latency_ms;
        memcpy(frame, sim->reply, length);
        sim->reply_selected = false;
        return 0;
    }
    if (nrf_cs_cycle_runtime_reply_active(&sim->rt) && length == NRF_CS_CYCLE_STATUS_LENGTH) {
        nrf_cs_cycle_status_t status;
        nrf_cs_cycle_runtime_status(&sim->rt, 0U, &status);
        if (no_link && turn_fault == 2 && sim->rt.steps[lost_execution].reflector == node)
            status.turn_supported = false;
        if (g_block_window17 && node == g_nodes[4].id && g_main_complete_seen_ms) {
            status.state = NRF_CS_CYCLE_STATE_RUNNING;
            status.pairs_done = 17U;
        }
        if (sim->stale_go) ++status.request_id;
        if (sim->stale_cycle_id) status.cycle_id += 1U;
        if (node == g_main && (g_main_early_complete ||
            (g_main_complete_after_12 && (g_nodes[3].rt.closed_mask & (1U << 11)) != 0U))) {
            status.state = NRF_CS_CYCLE_STATE_COMPLETE;
            status.pairs_done = status.pairs_total;
        }
        if (node == g_main && status.state == NRF_CS_CYCLE_STATE_COMPLETE && g_main_complete_seen_ms == 0U) {
            g_main_complete_seen_ms = g_now;
        }
        assert(nrf_cs_cycle_encode_status(&status, frame) == 0);
        if (sim->corrupt_cycle_status_reads > 0U) {
            --sim->corrupt_cycle_status_reads;
            frame[10] ^= 0x80U; /* Change the reported cycle ID without updating its CRC. */
        }
        return 0;
    }
    if (length == NRF_UPSTREAM_PROTOCOL_STATUS_LENGTH) {
        const nrf_upstream_status_t status = {
            .hardware_id_length = 1U, .hardware_id = {node}, .node_id = node,
            .role = NRF_UPSTREAM_ROLE_REMOTE, .lifecycle = NRF_UPSTREAM_LIFECYCLE_READY,
            .target_address = NRF_UPSTREAM_ADDRESS_REMOTE,
            .flags = NRF_UPSTREAM_STATUS_FLAG_ASSIGNED | NRF_UPSTREAM_STATUS_FLAG_TARGET_REGISTERED,
        };
        assert(nrf_upstream_protocol_encode_status(&status, frame) == NRF_UPSTREAM_RESULT_OK);
    }
    return 0;
}

static unsigned main_polls_after_go(void)
{
    uint64_t go_at = 0U;
    for (size_t i = 0U; i < g_log_count; ++i) {
        if (g_log[i].is_write && g_log[i].type == NRF_CS_CYCLE_MESSAGE_GO) go_at = g_log[i].at_ms;
    }
    if (go_at == 0U) return 0U;
    unsigned polls = 0U;
    for (size_t i = 0U; i < g_log_count; ++i) {
        if (!g_log[i].is_write && g_log[i].node == g_main && g_log[i].at_ms > go_at) ++polls;
    }
    return polls;
}

static bool fake_should_abort(void *context)
{
    (void)context;
    if (g_abort_after_plan_writes != 0U) {
        unsigned plans = 0U;
        for (size_t i = 0U; i < g_log_count; ++i) {
            if (g_log[i].is_write && g_log[i].type == NRF_CS_CYCLE_MESSAGE_PLAN) ++plans;
        }
        if (plans >= g_abort_after_plan_writes) return true;
    }
    if (g_abort_after_polls == 0U) return false;
    return main_polls_after_go() >= g_abort_after_polls;
}

static const nrf_cs_cycle_coordinator_ops_t g_ops = {
    .now_ms = fake_now, .sleep_ms = fake_sleep, .write_node = fake_write, .read_node = fake_read,
    .should_abort = fake_should_abort,
};

static void setup(size_t node_count, nrf_cs_node_id_t *ids)
{
    const nrf_cs_cycle_runtime_ops_t ops = {.now_ms = fake_now};
    memset(g_nodes, 0, sizeof(g_nodes));
    g_node_count = node_count;
    g_log_count = 0U;
    g_now = 100000U;
    g_ble_latency_ms = 0U;
    g_result_latency_ms = 0U;
    g_main_unreadable = false;
    g_main_early_complete = false;
    g_main_complete_after_12 = false;
    g_abort_after_polls = 0U;
    g_abort_after_plan_writes = 0U;
    g_always_fail_mask = 0U;
    g_relay_releases = false;
    g_main_complete_seen_ms = 0U;
    g_noise_from_ms = g_noise_to_ms = 0U;
    for (size_t n = 0U; n < node_count; ++n) {
        ids[n] = (nrf_cs_node_id_t)(10U * (n + 1U));
        g_nodes[n].id = ids[n];
        nrf_cs_cycle_runtime_init(&g_nodes[n].rt, &ops);
    }
    g_main = ids[0];
}

static const nrf_cs_policy_t k_policy = {
    .pair_timeout_ms = 500U, .max_attempts = 3U, .min_confidence = 500U, .samples_per_pair = 3U, .full_rotation = true,
};

static void start_scheduler(nrf_cs_scheduler_t *scheduler, const nrf_cs_node_id_t *ids, size_t count, const nrf_cs_policy_t *policy)
{
    assert(nrf_cs_scheduler_init(scheduler, policy) == NRF_CS_OK);
    assert(nrf_cs_scheduler_start_cycle(scheduler, ids, count) == NRF_CS_OK);
}

/* What the ESP32 would have measured by driving every step itself. */
static void run_live(nrf_cs_scheduler_t *scheduler)
{
    nrf_cs_step_t step;
    for (;;) {
        const nrf_cs_result_t next = nrf_cs_scheduler_next_step(scheduler, &step);
        if (next == NRF_CS_CYCLE_COMPLETE) return;
        assert(next == NRF_CS_STEP_READY);
        const nrf_cs_measurement_t m = scripted((unsigned)scheduler->active_execution_index, step.attempt_number);
        assert(nrf_cs_scheduler_complete_step(scheduler, &step, &m) == NRF_CS_OK);
    }
}

static void assert_same_pairs(const nrf_cs_scheduler_t *a, const nrf_cs_scheduler_t *b)
{
    assert(nrf_cs_scheduler_pair_count(a) == nrf_cs_scheduler_pair_count(b));
    for (size_t i = 0U; i < nrf_cs_scheduler_pair_count(a); ++i) {
        const nrf_cs_pair_result_t *x = nrf_cs_scheduler_pair_at(a, i);
        const nrf_cs_pair_result_t *y = nrf_cs_scheduler_pair_at(b, i);
        assert(x->node_a == y->node_a && x->node_b == y->node_b);
        assert(x->state == y->state && x->distance_mm == y->distance_mm && x->confidence == y->confidence);
        assert(x->attempts == y->attempts && x->valid_samples == y->valid_samples);
        assert(x->last_failure == y->last_failure && x->single_direction == y->single_direction);
    }
}

static unsigned count_ops(uint64_t from_ms, uint64_t to_ms, bool writes, nrf_cs_node_id_t only_not)
{
    unsigned n = 0U;
    for (size_t i = 0U; i < g_log_count; ++i) {
        if (g_log[i].at_ms < from_ms || g_log[i].at_ms >= to_ms) continue;
        if (g_log[i].is_write != writes) continue;
        if (only_not != 0U && g_log[i].node == only_not) continue;
        ++n;
    }
    return n;
}

static uint64_t last_go_end(void)
{
    uint64_t last = 0U;
    for (size_t i = 0U; i < g_log_count; ++i) {
        if (g_log[i].is_write && g_log[i].type == NRF_CS_CYCLE_MESSAGE_GO) last = g_log[i].at_ms;
    }
    return last;
}

static void test_budget_and_arguments(void)
{
    nrf_cs_scheduler_t scheduler;
    nrf_cs_cycle_collected_t out;
    nrf_cs_cycle_report_t report;
    nrf_cs_node_id_t ids[NRF_CS_MAX_NODES];
    nrf_cs_policy_t bad = k_policy;

    /* 4 nodes, full rotation: 12 executions of (300 + 5 * 650) ms, plus margins. */
    assert(nrf_cs_cycle_coordinator_budget_ms(&k_policy, 12U, 4U) ==
           12U * 3550U + NRF_CS_CYCLE_TOTAL_MARGIN_MS + NRF_CS_COORD_COLLECT_GRACE_MS + 4U * 2500U);
    assert(nrf_cs_cycle_coordinator_budget_ms(NULL, 12U, 4U) == 0U);
    bad.max_attempts = 0U;
    assert(nrf_cs_cycle_coordinator_budget_ms(&bad, 12U, 4U) == 0U);

    setup(4U, ids);
    start_scheduler(&scheduler, ids, 4U, &k_policy);
    assert(nrf_cs_cycle_coordinate(NULL, &scheduler, g_main, 1U, &out, &report) == NRF_CS_COORD_ERR_ARGUMENT);
    assert(nrf_cs_cycle_coordinate(&g_ops, NULL, g_main, 1U, &out, &report) == NRF_CS_COORD_ERR_ARGUMENT);
    assert(nrf_cs_cycle_coordinate(&g_ops, &scheduler, 99U, 1U, &out, &report) == NRF_CS_COORD_ERR_ARGUMENT);
    nrf_cs_scheduler_t unstarted;
    assert(nrf_cs_scheduler_init(&unstarted, &k_policy) == NRF_CS_OK);
    assert(nrf_cs_cycle_coordinate(&g_ops, &unstarted, g_main, 1U, &out, &report) == NRF_CS_COORD_ERR_ARGUMENT);
    assert(g_log_count == 0U); /* nothing reached the bus */
}

static void test_happy_path_matches_live_scheduler(void)
{
    nrf_cs_scheduler_t scheduler, live;
    nrf_cs_cycle_collected_t out;
    nrf_cs_cycle_report_t report;
    nrf_cs_node_id_t ids[NRF_CS_MAX_NODES];

    setup(4U, ids);
    g_always_fail_mask = 1U << 5; /* one execution never works */
    start_scheduler(&scheduler, ids, 4U, &k_policy);
    start_scheduler(&live, ids, 4U, &k_policy);

    assert(nrf_cs_cycle_coordinate(&g_ops, &scheduler, g_main, 100U, &out, &report) == NRF_CS_COORD_OK);
    assert(report.plan_mask == 0x0FU && report.go_mask == 0x0FU && report.collected_mask == 0x0FU);
    assert(report.release_mask == 0x0FU);
    assert(report.window_ms == 3550U && report.run_ms == 12U * 3550U);
    assert(report.main_complete && report.main_state == NRF_CS_CYCLE_STATE_COMPLETE);

    /* Replaying the node records gives the live scheduler's pair results. */
    assert(nrf_cs_cycle_replay(&scheduler, out.nodes, out.node_count) == 0);
    run_live(&live);
    assert(nrf_cs_scheduler_is_complete(&scheduler) && nrf_cs_scheduler_is_complete(&live));
    assert_same_pairs(&scheduler, &live);
    /* The failing execution really cost its pair: the sample set is smaller than a clean pair's. */
    bool saw_failed = false;
    for (size_t i = 0U; i < nrf_cs_scheduler_pair_count(&scheduler); ++i) {
        if (nrf_cs_scheduler_pair_at(&scheduler, i)->single_direction) saw_failed = true;
    }
    assert(saw_failed);

    /* Every node started the cycle once, and every node was released afterwards. */
    for (size_t n = 0U; n < g_node_count; ++n) {
        assert(g_nodes[n].executes > 0U);
        assert(!nrf_cs_cycle_runtime_reply_active(&g_nodes[n].rt));
    }
    /* Every node got a plan before anything was started. */
    for (size_t n = 0U; n < g_node_count; ++n) assert(g_nodes[n].plan_writes == 1U);
}

/* Relay: the same cycle, in the order where each reflector is the next initiator, ends when MAIN says so. */
static void test_relay_main_early_does_not_truncate_remote_pairs(void)
{
    nrf_cs_scheduler_t scheduler, live;
    nrf_cs_cycle_collected_t out;
    nrf_cs_cycle_report_t report;
    nrf_cs_node_id_t ids[NRF_CS_MAX_NODES];
    nrf_cs_policy_t policy = k_policy;
    policy.relay_order = true;
    setup(5U, ids);
    g_main_complete_after_12 = true;
    g_relay_releases = true;
    g_ble_latency_ms = 300U;
    start_scheduler(&scheduler, ids, 5U, &policy);
    start_scheduler(&live, ids, 5U, &policy);
    assert(nrf_cs_cycle_coordinate(&g_ops, &scheduler, g_main, 100U, &out, &report) == NRF_CS_COORD_OK);
    assert(report.collected_mask == 0x1FU);
    assert(nrf_cs_cycle_replay(&scheduler, out.nodes, out.node_count) == 0);
    run_live(&live);
    assert_same_pairs(&scheduler, &live);
}

static void test_relay_cycle_ends_when_main_says_so_and_matches_the_live_scheduler(void)
{
    nrf_cs_scheduler_t scheduler, live;
    nrf_cs_cycle_collected_t out;
    nrf_cs_cycle_report_t report;
    nrf_cs_node_id_t ids[NRF_CS_MAX_NODES];
    nrf_cs_policy_t policy = k_policy;
    policy.relay_order = true;

    setup(4U, ids);
    g_relay_releases = true;
    g_ble_latency_ms = 300U;
    g_always_fail_mask = 1U << 5;
    start_scheduler(&scheduler, ids, 4U, &policy);
    start_scheduler(&live, ids, 4U, &policy);

    assert(nrf_cs_cycle_coordinate(&g_ops, &scheduler, g_main, 100U, &out, &report) == NRF_CS_COORD_OK);
    assert(report.plan_mask == 0x0FU && report.go_mask == 0x0FU && report.collected_mask == 0x0FU);
    assert(report.release_mask == 0x0FU);
    assert(report.main_complete && report.relay_early);
    assert(report.run_ms == 12U * 3550U);
    /* 12 executions of about 3 x (300 + 150) ms instead of 12 slots of 3.55 s. */
    assert(report.waited_ms < report.run_ms / 2U);
    assert(report.waited_ms >= NRF_CS_COORD_RELAY_SETTLE_MS);
    /* The results are read only a settle time after MAIN said it is over: the last initiator lets go a moment before it
     * records its last attempt. */
    assert(g_main_complete_seen_ms != 0U);
    uint64_t first_read_ms = 0U;
    for (size_t i = 0U; i < g_log_count && first_read_ms == 0U; ++i) {
        if (g_log[i].is_write && g_log[i].type == NRF_CS_CYCLE_MESSAGE_RESULT_REQUEST && g_log[i].at_ms > last_go_end()) {
            first_read_ms = g_log[i].at_ms;
        }
    }
    assert(first_read_ms >= g_main_complete_seen_ms + NRF_CS_COORD_RELAY_SETTLE_MS);
    assert(nrf_cs_cycle_replay(&scheduler, out.nodes, out.node_count) == 0);
    run_live(&live);
    assert(nrf_cs_scheduler_is_complete(&scheduler) && nrf_cs_scheduler_is_complete(&live));
    assert_same_pairs(&scheduler, &live);
    for (size_t n = 0U; n < g_node_count; ++n) assert(!nrf_cs_cycle_runtime_reply_active(&g_nodes[n].rt));
}

/* No release arrives (old firmware, lost disconnect): the plan still runs on its slots and is collected only after them. */
static void test_relay_plan_without_releases_waits_for_the_slots(void)
{
    nrf_cs_scheduler_t scheduler;
    nrf_cs_cycle_collected_t out;
    nrf_cs_cycle_report_t report;
    nrf_cs_node_id_t ids[NRF_CS_MAX_NODES];
    nrf_cs_policy_t policy = k_policy;
    policy.relay_order = true;

    setup(4U, ids);
    g_relay_releases = false;
    g_ble_latency_ms = 300U;
    start_scheduler(&scheduler, ids, 4U, &policy);
    assert(nrf_cs_cycle_coordinate(&g_ops, &scheduler, g_main, 100U, &out, &report) == NRF_CS_COORD_OK);
    assert(!report.relay_early && report.collected_mask == 0x0FU);
    assert(report.waited_ms >= report.run_ms);
}

/* Asking a node other than the one the circuit ends at proves nothing about the whole cycle: nothing is believed early. */
static void test_early_answer_is_not_believed_from_a_node_that_does_not_end_the_cycle(void)
{
    nrf_cs_scheduler_t scheduler;
    nrf_cs_cycle_collected_t out;
    nrf_cs_cycle_report_t report;
    nrf_cs_node_id_t ids[NRF_CS_MAX_NODES];
    nrf_cs_policy_t policy = k_policy;
    policy.relay_order = true;

    setup(4U, ids);
    g_relay_releases = true;
    g_ble_latency_ms = 300U;
    start_scheduler(&scheduler, ids, 4U, &policy);
    assert(nrf_cs_cycle_coordinate(&g_ops, &scheduler, ids[1], 100U, &out, &report) == NRF_CS_COORD_OK);
    assert(!report.relay_early);
    assert(report.waited_ms >= report.run_ms);

    /* The pair-by-pair order is no chain either: the old rule holds. */
    setup(4U, ids);
    g_relay_releases = true;
    g_ble_latency_ms = 300U;
    start_scheduler(&scheduler, ids, 4U, &k_policy);
    assert(nrf_cs_cycle_coordinate(&g_ops, &scheduler, g_main, 100U, &out, &report) == NRF_CS_COORD_OK);
    assert(!report.relay_early && report.waited_ms >= report.run_ms);
}

static void test_bus_is_silent_while_nodes_range(void)
{
    nrf_cs_scheduler_t scheduler;
    nrf_cs_cycle_collected_t out;
    nrf_cs_cycle_report_t report;
    nrf_cs_node_id_t ids[NRF_CS_MAX_NODES];

    setup(4U, ids);
    start_scheduler(&scheduler, ids, 4U, &k_policy);
    assert(nrf_cs_cycle_coordinate(&g_ops, &scheduler, g_main, 100U, &out, &report) == NRF_CS_COORD_OK);

    const uint64_t go_end = last_go_end();
    const uint64_t run_end = go_end + report.run_ms;
    /* Nothing is written and only MAIN is read between the last GO and the end of the run. */
    assert(count_ops(go_end + 1U, run_end, true, 0U) == 0U);
    assert(count_ops(go_end + 1U, run_end, false, g_main) == 0U);
    /* MAIN is polled sparsely: at most one read per poll period. */
    const unsigned main_reads = count_ops(go_end + 1U, run_end, false, 0U);
    assert(main_reads >= 1U);
    assert(main_reads <= report.run_ms / 5000U + 1U);
    uint64_t previous = 0U;
    for (size_t i = 0U; i < g_log_count; ++i) {
        if (g_log[i].at_ms <= go_end || g_log[i].at_ms >= run_end) continue;
        if (previous != 0U) assert(g_log[i].at_ms - previous >= 5000U);
        previous = g_log[i].at_ms;
    }
    /* Once the plan went out and GO is done, the run is longer than a handful of polls. */
    assert(report.polls >= 2U);
}

static void test_early_main_completion_keeps_bus_quiet_until_all_windows_end(void)
{
    nrf_cs_scheduler_t scheduler;
    nrf_cs_cycle_collected_t out;
    nrf_cs_cycle_report_t report;
    nrf_cs_node_id_t ids[NRF_CS_MAX_NODES];
    setup(4U, ids);
    g_main_early_complete = true;
    start_scheduler(&scheduler, ids, 4U, &k_policy);
    assert(nrf_cs_cycle_coordinate(&g_ops, &scheduler, g_main, 100U, &out, &report) == NRF_CS_COORD_OK);
    const uint64_t go_end = last_go_end();
    assert(report.waited_ms >= report.run_ms);
    assert(count_ops(go_end + 1U, go_end + report.run_ms, true, 0U) == 0U);
    assert(count_ops(go_end + 1U, go_end + report.run_ms, false, g_main) == 0U);
}

static void test_plan_failure_starts_nothing(void)
{
    nrf_cs_scheduler_t scheduler;
    nrf_cs_cycle_collected_t out;
    nrf_cs_cycle_report_t report;
    nrf_cs_node_id_t ids[NRF_CS_MAX_NODES];

    setup(4U, ids);
    g_nodes[2].fail_plan_writes = 100U; /* the third node never takes its plan */
    start_scheduler(&scheduler, ids, 4U, &k_policy);
    assert(nrf_cs_cycle_coordinate(&g_ops, &scheduler, g_main, 100U, &out, &report) == NRF_CS_COORD_ERR_PLAN);
    assert(report.plan_mask == 0x03U && report.go_mask == 0U);
    for (size_t i = 0U; i < g_log_count; ++i) {
        assert(!(g_log[i].is_write && g_log[i].type == NRF_CS_CYCLE_MESSAGE_GO));
    }
    for (size_t n = 0U; n < g_node_count; ++n) assert(!nrf_cs_cycle_runtime_running(&g_nodes[n].rt));
    assert(g_nodes[2].plan_writes == NRF_CS_COORD_WRITE_TRIES);

    /* A single dropped frame is retried and the cycle goes on. */
    setup(4U, ids);
    g_nodes[1].fail_plan_writes = 1U;
    start_scheduler(&scheduler, ids, 4U, &k_policy);
    assert(nrf_cs_cycle_coordinate(&g_ops, &scheduler, g_main, 100U, &out, &report) == NRF_CS_COORD_OK);
    assert(g_nodes[1].plan_writes == 2U);
}

static void test_go_failure_costs_only_that_node(void)
{
    nrf_cs_scheduler_t scheduler;
    nrf_cs_cycle_collected_t out;
    nrf_cs_cycle_report_t report;
    nrf_cs_node_id_t ids[NRF_CS_MAX_NODES];

    setup(4U, ids);
    g_nodes[3].fail_go = true;
    start_scheduler(&scheduler, ids, 4U, &k_policy);
    assert(nrf_cs_cycle_coordinate(&g_ops, &scheduler, g_main, 100U, &out, &report) == NRF_CS_COORD_PARTIAL);
    assert(report.go_mask == 0x07U && report.collected_mask == 0x07U);
    assert(g_nodes[3].executes == 0U);
    /* The silent node's executions come out as timeouts; the others keep their samples. */
    const int missing = nrf_cs_cycle_replay(&scheduler, out.nodes, out.node_count);
    assert(missing > 0);
    bool good_pair = false;
    for (size_t i = 0U; i < nrf_cs_scheduler_pair_count(&scheduler); ++i) {
        const nrf_cs_pair_result_t *pair = nrf_cs_scheduler_pair_at(&scheduler, i);
        if (pair->node_a != ids[3] && pair->node_b != ids[3]) {
            assert(pair->state == NRF_CS_PAIR_VALID);
            good_pair = true;
        }
    }
    assert(good_pair);

    /* Nobody started at all: the coordinator gives up before waiting. */
    setup(4U, ids);
    for (size_t n = 0U; n < 4U; ++n) g_nodes[n].fail_go = true;
    start_scheduler(&scheduler, ids, 4U, &k_policy);
    const uint64_t before = g_now;
    assert(nrf_cs_cycle_coordinate(&g_ops, &scheduler, g_main, 100U, &out, &report) == NRF_CS_COORD_ERR_GO);
    assert(g_now - before < 5000U);
}

static void test_flaky_result_reads_are_retried(void)
{
    nrf_cs_scheduler_t scheduler, live;
    nrf_cs_cycle_collected_t out;
    nrf_cs_cycle_report_t report;
    nrf_cs_node_id_t ids[NRF_CS_MAX_NODES];

    setup(4U, ids);
    g_nodes[1].corrupt_result_reads = 2U;
    g_nodes[2].corrupt_result_reads = 4U;
    start_scheduler(&scheduler, ids, 4U, &k_policy);
    start_scheduler(&live, ids, 4U, &k_policy);
    assert(nrf_cs_cycle_coordinate(&g_ops, &scheduler, g_main, 100U, &out, &report) == NRF_CS_COORD_OK);
    assert(report.collected_mask == 0x0FU);
    assert(nrf_cs_cycle_replay(&scheduler, out.nodes, out.node_count) == 0);
    run_live(&live);
    assert_same_pairs(&scheduler, &live);

    /* A node that never answers costs its executions, not the whole cycle. */
    setup(4U, ids);
    g_nodes[2].never_answers_results = true;
    start_scheduler(&scheduler, ids, 4U, &k_policy);
    assert(nrf_cs_cycle_coordinate(&g_ops, &scheduler, g_main, 100U, &out, &report) == NRF_CS_COORD_PARTIAL);
    assert(report.collected_mask == 0x0BU);
    assert(report.release_mask == 0x0BU && nrf_cs_cycle_runtime_reply_active(&g_nodes[2].rt));
}

static void test_unreadable_main_still_collects_after_deadline(void)
{
    nrf_cs_scheduler_t scheduler, live;
    nrf_cs_cycle_collected_t out;
    nrf_cs_cycle_report_t report;
    nrf_cs_node_id_t ids[NRF_CS_MAX_NODES];

    setup(4U, ids);
    g_main_unreadable = true;
    start_scheduler(&scheduler, ids, 4U, &k_policy);
    start_scheduler(&live, ids, 4U, &k_policy);
    assert(nrf_cs_cycle_coordinate(&g_ops, &scheduler, g_main, 100U, &out, &report) == NRF_CS_COORD_OK);
    assert(!report.main_status_seen && !report.main_complete);
    assert(report.waited_ms >= report.run_ms + NRF_CS_CYCLE_TOTAL_MARGIN_MS);
    assert(nrf_cs_cycle_replay(&scheduler, out.nodes, out.node_count) == 0);
    run_live(&live);
    assert_same_pairs(&scheduler, &live);
}

/* Virtual time one abort may spend releasing nodes: every node, every try, bus time plus the pause. */
static uint32_t abort_release_bound_ms(size_t nodes)
{
    return (uint32_t)(nodes * NRF_CS_COORD_RELEASE_TRIES *
        (transfer_ms(NRF_CS_CYCLE_RESULT_REQUEST_LENGTH) + transfer_ms(NRF_CS_CYCLE_STATUS_LENGTH) + 20U));
}

/* Time of the n-th poll of MAIN after GO (what the abort condition counts). */
static uint64_t time_of_main_read(unsigned n)
{
    uint64_t go_at = 0U;
    for (size_t i = 0U; i < g_log_count; ++i) {
        if (g_log[i].is_write && g_log[i].type == NRF_CS_CYCLE_MESSAGE_GO) go_at = g_log[i].at_ms;
    }
    unsigned seen = 0U;
    for (size_t i = 0U; i < g_log_count; ++i) {
        if (!g_log[i].is_write && g_log[i].node == g_main && g_log[i].at_ms > go_at && ++seen == n) {
            return g_log[i].at_ms;
        }
    }
    return 0U;
}

static void test_abort_stops_waiting_and_releases_every_node(void)
{
    nrf_cs_scheduler_t scheduler;
    nrf_cs_cycle_collected_t out;
    nrf_cs_cycle_report_t report;
    nrf_cs_node_id_t ids[NRF_CS_MAX_NODES];

    setup(4U, ids);
    g_abort_after_polls = 2U;
    start_scheduler(&scheduler, ids, 4U, &k_policy);
    assert(nrf_cs_cycle_coordinate(&g_ops, &scheduler, g_main, 100U, &out, &report) == NRF_CS_COORD_ERR_ABORTED);
    assert(report.waited_ms < report.run_ms);
    assert(report.collected_mask == 0U && report.release_mask == 0U);

    /* The nodes were really ranging when the abort came ... */
    for (size_t n = 0U; n < g_node_count; ++n) assert(g_nodes[n].plan_writes == 1U);
    /* ... and none of them is left running the rest of the cycle. */
    for (size_t n = 0U; n < g_node_count; ++n) {
        assert(!nrf_cs_cycle_runtime_running(&g_nodes[n].rt));
        assert(!nrf_cs_cycle_runtime_reply_active(&g_nodes[n].rt));
    }
    assert(report.abort_release_mask == 0x0FU);
    /* The abort costs a bounded amount of bus time, not the remaining cycle. */
    const uint64_t abort_seen = time_of_main_read(2U);
    assert(abort_seen != 0U && g_now - abort_seen <= abort_release_bound_ms(4U));
}

static void test_abort_during_plan_phase_releases_every_node(void)
{
    nrf_cs_scheduler_t scheduler;
    nrf_cs_cycle_collected_t out;
    nrf_cs_cycle_report_t report;
    nrf_cs_node_id_t ids[NRF_CS_MAX_NODES];

    setup(4U, ids);
    g_abort_after_plan_writes = 2U; /* two nodes hold a plan, two have none */
    start_scheduler(&scheduler, ids, 4U, &k_policy);
    assert(nrf_cs_cycle_coordinate(&g_ops, &scheduler, g_main, 100U, &out, &report) == NRF_CS_COORD_ERR_ABORTED);
    assert(report.go_mask == 0U);
    for (size_t n = 0U; n < g_node_count; ++n) {
        assert(!g_nodes[n].rt.plan_valid); /* a half-delivered plan does not survive */
        assert(!nrf_cs_cycle_runtime_running(&g_nodes[n].rt));
    }
    assert(report.abort_release_mask == 0x0FU);
}

static void test_abort_release_failures_are_reported_and_bounded(void)
{
    nrf_cs_scheduler_t scheduler;
    nrf_cs_cycle_collected_t out;
    nrf_cs_cycle_report_t report;
    nrf_cs_node_id_t ids[NRF_CS_MAX_NODES];

    setup(5U, ids);
    g_abort_after_polls = 2U;
    for (size_t n = 0U; n < 5U; ++n) g_nodes[n].fail_release_writes = 100U; /* every node unreachable */
    start_scheduler(&scheduler, ids, 5U, &k_policy);
    assert(nrf_cs_cycle_coordinate(&g_ops, &scheduler, g_main, 100U, &out, &report) == NRF_CS_COORD_ERR_ABORTED);
    assert(report.abort_release_mask == 0U);
    const uint64_t abort_seen = time_of_main_read(2U);
    assert(abort_seen != 0U && g_now - abort_seen <= abort_release_bound_ms(5U));
    for (size_t n = 0U; n < 5U; ++n) assert(g_nodes[n].release_writes >= NRF_CS_COORD_RELEASE_TRIES);

    /* One unreachable node does not stop the others from being released. */
    setup(4U, ids);
    g_abort_after_polls = 2U;
    g_nodes[2].fail_release_writes = 100U;
    start_scheduler(&scheduler, ids, 4U, &k_policy);
    assert(nrf_cs_cycle_coordinate(&g_ops, &scheduler, g_main, 100U, &out, &report) == NRF_CS_COORD_ERR_ABORTED);
    assert(report.abort_release_mask == 0x0BU);
    assert(nrf_cs_cycle_runtime_running(&g_nodes[2].rt));
    assert(!nrf_cs_cycle_runtime_running(&g_nodes[0].rt) && !nrf_cs_cycle_runtime_running(&g_nodes[1].rt) &&
           !nrf_cs_cycle_runtime_running(&g_nodes[3].rt));
}

static void test_acknowledged_release_is_not_a_confirmed_release(void)
{
    nrf_cs_scheduler_t scheduler;
    nrf_cs_cycle_collected_t out;
    nrf_cs_cycle_report_t report;
    nrf_cs_node_id_t ids[NRF_CS_MAX_NODES];

    /* Node 2 takes the release frame on the bus but keeps ranging. */
    setup(4U, ids);
    g_abort_after_polls = 2U;
    g_nodes[2].ignored_release_writes = 100U;
    start_scheduler(&scheduler, ids, 4U, &k_policy);
    assert(nrf_cs_cycle_coordinate(&g_ops, &scheduler, g_main, 100U, &out, &report) == NRF_CS_COORD_ERR_ABORTED);
    assert(nrf_cs_cycle_runtime_running(&g_nodes[2].rt));
    assert(report.abort_release_mask == 0x0BU);      /* node 2 is not released ... */
    assert(report.abort_release_sent_mask == 0x0FU); /* ... although every frame was acknowledged */
    assert(g_nodes[2].release_writes >= NRF_CS_COORD_RELEASE_TRIES);
    const uint64_t abort_seen = time_of_main_read(2U);
    assert(abort_seen != 0U && g_now - abort_seen <= abort_release_bound_ms(4U));

    /* The same holds for the release that clears a stale node before the plan. */
    setup(4U, ids);
    g_abort_after_polls = 2U;
    g_nodes[2].fail_release_writes = 100U; /* node 2 keeps the cycle ... */
    start_scheduler(&scheduler, ids, 4U, &k_policy);
    assert(nrf_cs_cycle_coordinate(&g_ops, &scheduler, g_main, 100U, &out, &report) == NRF_CS_COORD_ERR_ABORTED);
    assert(nrf_cs_cycle_runtime_running(&g_nodes[2].rt));
    g_abort_after_polls = 0U;
    g_nodes[2].fail_release_writes = 0U;
    g_nodes[2].ignored_release_writes = 100U; /* ... and now acknowledges without acting */
    (void)nrf_cs_scheduler_abort_cycle(&scheduler, NRF_CS_FAILURE_TRANSPORT);
    assert(nrf_cs_scheduler_start_cycle(&scheduler, ids, 4U) == NRF_CS_OK);
    assert(nrf_cs_cycle_coordinate(&g_ops, &scheduler, g_main, 200U, &out, &report) == NRF_CS_COORD_ERR_PLAN);
    assert(report.prerelease_mask == 0x0BU);
    assert(report.prerelease_sent_mask == 0x0FU);
    assert(report.plan_mask == 0U && report.go_mask == 0U);
}

static void test_release_that_needs_a_second_try_is_confirmed(void)
{
    nrf_cs_scheduler_t scheduler;
    nrf_cs_cycle_collected_t out;
    nrf_cs_cycle_report_t report;
    nrf_cs_node_id_t ids[NRF_CS_MAX_NODES];

    setup(4U, ids);
    g_abort_after_polls = 2U;
    g_nodes[1].ignored_release_writes = 1U; /* the first release is lost, the retry lands */
    start_scheduler(&scheduler, ids, 4U, &k_policy);
    assert(nrf_cs_cycle_coordinate(&g_ops, &scheduler, g_main, 100U, &out, &report) == NRF_CS_COORD_ERR_ABORTED);
    assert(!nrf_cs_cycle_runtime_running(&g_nodes[1].rt));
    assert(report.abort_release_mask == 0x0FU && report.abort_release_sent_mask == 0x0FU);
    assert(g_nodes[1].release_writes >= 2U);
}

static void test_cycle_after_lost_release_still_runs_on_every_node(void)
{
    nrf_cs_scheduler_t aborted, live;
    nrf_cs_cycle_collected_t out;
    nrf_cs_cycle_report_t report;
    nrf_cs_node_id_t ids[NRF_CS_MAX_NODES];
    nrf_cs_policy_t policy = k_policy;
    policy.require_both_directions = true;

    /* BACK aborts the first cycle, but node 2 never hears the release and keeps ranging. */
    setup(4U, ids);
    g_abort_after_polls = 2U;
    g_nodes[2].fail_release_writes = 100U;
    start_scheduler(&aborted, ids, 4U, &policy);
    assert(nrf_cs_cycle_coordinate(&g_ops, &aborted, g_main, 100U, &out, &report) == NRF_CS_COORD_ERR_ABORTED);
    assert(nrf_cs_cycle_runtime_running(&g_nodes[2].rt));

    /* The next cycle (a new cycle id) clears the leftover before planning, so every node takes part. */
    g_abort_after_polls = 0U;
    g_nodes[2].fail_release_writes = 0U;
    const uint32_t old_cycle_id = aborted.cycle_id;
    g_nodes[2].corrupt_cycle_status_reads = 1U;
    (void)nrf_cs_scheduler_abort_cycle(&aborted, NRF_CS_FAILURE_TRANSPORT);
    assert(nrf_cs_scheduler_start_cycle(&aborted, ids, 4U) == NRF_CS_OK);
    assert(aborted.cycle_id != old_cycle_id);
    start_scheduler(&live, ids, 4U, &policy);
    assert(nrf_cs_cycle_coordinate(&g_ops, &aborted, g_main, 200U, &out, &report) == NRF_CS_COORD_OK);
    assert(report.plan_mask == 0x0FU && report.go_mask == 0x0FU && report.collected_mask == 0x0FU);
    assert(nrf_cs_cycle_replay(&aborted, out.nodes, out.node_count) == 0);
    run_live(&live);
    assert_same_pairs(&aborted, &live);
    for (size_t n = 0U; n < g_node_count; ++n) assert(!nrf_cs_cycle_runtime_reply_active(&g_nodes[n].rt));
    assert(report.prerelease_mask == 0x0FU);
}

static void test_noise_records_and_foreign_status_are_ignored(void)
{
    nrf_cs_scheduler_t scheduler, live;
    nrf_cs_cycle_collected_t out;
    nrf_cs_cycle_report_t report;
    nrf_cs_node_id_t ids[NRF_CS_MAX_NODES];

    /* A record for an execution another node owns must not reach the replay. */
    setup(4U, ids);
    g_noise_injected = 0U;
    for (size_t n = 0U; n < 4U; ++n) g_nodes[n].noise_record = true;
    start_scheduler(&scheduler, ids, 4U, &k_policy);
    start_scheduler(&live, ids, 4U, &k_policy);
    assert(nrf_cs_cycle_coordinate(&g_ops, &scheduler, g_main, 100U, &out, &report) == NRF_CS_COORD_OK);
    assert(g_noise_injected > 0U);
    size_t own = 0U;
    for (size_t i = 0U; i < out.node_count; ++i) {
        for (size_t r = 0U; r < out.nodes[i].count; ++r) {
            assert(scheduler.executions[out.nodes[i].records[r].execution].initiator == out.nodes[i].node);
            assert(out.nodes[i].records[r].distance_mm != 99999);
            ++own;
        }
    }
    assert(own == out.record_count);
    assert(nrf_cs_cycle_replay(&scheduler, out.nodes, out.node_count) == 0);
    run_live(&live);
    assert_same_pairs(&scheduler, &live);

    /* A status that belongs to another cycle is not MAIN's answer. */
    setup(4U, ids);
    g_nodes[0].stale_cycle_id = true;
    start_scheduler(&scheduler, ids, 4U, &k_policy);
    assert(nrf_cs_cycle_coordinate(&g_ops, &scheduler, g_main, 100U, &out, &report) == NRF_CS_COORD_OK);
    assert(!report.main_status_seen && !report.main_complete);
    assert(report.waited_ms >= report.run_ms + NRF_CS_CYCLE_TOTAL_MARGIN_MS);
}

static void test_five_nodes_all_pairs(void)
{
    nrf_cs_scheduler_t scheduler, live;
    nrf_cs_cycle_collected_t out;
    nrf_cs_cycle_report_t report;
    nrf_cs_node_id_t ids[NRF_CS_MAX_NODES];

    setup(5U, ids);
    start_scheduler(&scheduler, ids, 5U, &k_policy);
    start_scheduler(&live, ids, 5U, &k_policy);
    assert(nrf_cs_cycle_coordinate(&g_ops, &scheduler, g_main, 100U, &out, &report) == NRF_CS_COORD_OK);
    assert(scheduler.execution_count == 20U && report.run_ms == 20U * 3550U);
    assert(report.collected_mask == 0x1FU);
    assert(nrf_cs_cycle_replay(&scheduler, out.nodes, out.node_count) == 0);
    run_live(&live);
    assert_same_pairs(&scheduler, &live);
    for (size_t i = 0U; i < nrf_cs_scheduler_pair_count(&scheduler); ++i) {
        assert(nrf_cs_scheduler_pair_at(&scheduler, i)->state == NRF_CS_PAIR_VALID);
    }
}

static const nrf_cs_cycle_report_t *progress_report;
static unsigned finished_reports, last_progress;

static void check_progress(void *context, uint8_t done, uint8_t total)
{
    (void)context;
    assert(total == 20U && done <= total && done >= last_progress);
    if (done < total) last_progress = done;
    if (done == total) {
        assert(progress_report->collected_mask == 0x1FU);
        ++finished_reports;
    }
}

static void test_field_policy_progress(void)
{
    const nrf_cs_policy_t policy = {
        .pair_timeout_ms = 2400U, .max_attempts = 2U, .min_confidence = 500U,
        .samples_per_pair = 9U, .full_rotation = true, .relay_order = true,
        .require_both_directions = true,
    };
    for (unsigned cancel = 0; cancel <= 1; ++cancel) {
        nrf_cs_node_id_t ids[NRF_CS_MAX_NODES];
        nrf_cs_scheduler_t scheduler;
        nrf_cs_cycle_collected_t out;
        nrf_cs_cycle_report_t report;
        setup(5U, ids);
        g_bus_hz = 100000U;
        g_ble_latency_ms = 500U;
        g_relay_releases = true;
        g_main_complete_after_12 = true;
        if (cancel) g_abort_after_polls = 41U;
        start_scheduler(&scheduler, ids, 5U, &policy);
        nrf_cs_cycle_coordinator_ops_t ops = g_ops;
        ops.progress = check_progress;
        progress_report = &report;
        finished_reports = last_progress = 0;
        int result = nrf_cs_cycle_coordinate(&ops, &scheduler, g_main, 100U, &out, &report);
        assert(report.run_ms == 516000U);
        printf("field policy cancel=%u result=%d wait=%u polls=%u collected=%u\n",
               cancel, result, (unsigned)report.waited_ms, (unsigned)report.polls, (unsigned)report.collected_mask);
        assert(result == (cancel ? NRF_CS_COORD_ERR_ABORTED : NRF_CS_COORD_OK));
        assert(finished_reports == (cancel ? 0U : 1U));
        if (!cancel) assert(last_progress >= 12U);
        if (cancel) {
            assert(report.main_complete && !report.collected_mask && report.abort_release_mask == 0x1FU);
            assert(report.waiting_mask && report.waiting_state == NRF_CS_CYCLE_STATE_RUNNING);
        } else {
            assert(report.relay_early && !report.waiting_mask);
            assert(nrf_cs_cycle_replay(&scheduler, out.nodes, out.node_count) == 0);
            assert(nrf_cs_scheduler_pair_count(&scheduler) == 10U);
            for (size_t i = 0; i < 10; ++i)
                assert(nrf_cs_scheduler_pair_at(&scheduler, i)->state == NRF_CS_PAIR_VALID);
        }
        progress_report = NULL;
    }
}

static void test_workflow_policy_with_phase_latency(void)
{
    const uint32_t rates[] = {25000U, 50000U, 100000U};
    for (size_t r = 0U; r < sizeof(rates) / sizeof(rates[0]); ++r) {
        for (size_t nodes = 3U; nodes <= 5U; ++nodes) {
            nrf_cs_node_id_t ids[NRF_CS_MAX_NODES];
            nrf_cs_scheduler_t scheduler;
            nrf_cs_cycle_collected_t out;
            nrf_cs_cycle_report_t report;
            setup(nodes, ids);
            g_bus_hz = rates[r];
            /* Virtual setup/security 100 ms + procedure 300 ms + cleanup 100 ms. */
            g_ble_latency_ms = 500U;
            g_result_latency_ms = 100U;
            start_scheduler(&scheduler, ids, nodes, &k_policy);
            const uint64_t started = g_now;
            const uint32_t budget = nrf_cs_cycle_coordinator_budget_ms(&k_policy, nodes * (nodes - 1U), nodes);
            assert(nrf_cs_cycle_coordinate(&g_ops, &scheduler, g_main, 500U, &out, &report) == NRF_CS_COORD_OK);
            assert(g_now - started <= budget);
            assert(report.collected_mask == (1U << nodes) - 1U);
            assert(nrf_cs_cycle_replay(&scheduler, out.nodes, out.node_count) == 0);
            for (size_t i = 0U; i < nrf_cs_scheduler_pair_count(&scheduler); ++i)
                assert(nrf_cs_scheduler_pair_at(&scheduler, i)->state == NRF_CS_PAIR_VALID);
            assert(count_ops(last_go_end() + 1U, last_go_end() + report.run_ms, true, 0U) == 0U);
        }
    }
}

/*
 * REMOTE_ONLY ids (4 REMOTE, no nRF MAIN): the nodes are 1..4 and the status node is the lowest of them. These are
 * regression guards for the coordinator's contract, not new behaviour: it already takes any node of the cycle as the
 * status node, and refuses one that is not in the cycle (a MAIN stand-in).
 */
static void use_remote_only_ids(nrf_cs_node_id_t *ids)
{
    for (size_t n = 0U; n < g_node_count; ++n) {
        ids[n] = (nrf_cs_node_id_t)(n + 1U);
        g_nodes[n].id = ids[n];
    }
    g_main = ids[0];
}

static void test_remote_only_ids_with_the_lowest_node_as_status_node(void)
{
    nrf_cs_scheduler_t scheduler, live;
    nrf_cs_cycle_collected_t out;
    nrf_cs_cycle_report_t report;
    nrf_cs_node_id_t ids[NRF_CS_MAX_NODES];

    setup(4U, ids);
    use_remote_only_ids(ids);
    start_scheduler(&scheduler, ids, 4U, &k_policy);
    start_scheduler(&live, ids, 4U, &k_policy);
    assert(nrf_cs_cycle_coordinate(&g_ops, &scheduler, 0U, 100U, &out, &report) == NRF_CS_COORD_ERR_ARGUMENT);
    assert(g_log_count == 0U); /* a node that is not in the cycle never reaches the bus */

    assert(nrf_cs_cycle_coordinate(&g_ops, &scheduler, ids[0], 100U, &out, &report) == NRF_CS_COORD_OK);
    assert(report.plan_mask == 0x0FU && report.go_mask == 0x0FU && report.collected_mask == 0x0FU);
    assert(report.release_mask == 0x0FU);
    assert(report.main_status_seen); /* the status node answered */
    const uint64_t go_end = last_go_end();
    /* While the nodes range, only the status node is read and nothing is written. */
    assert(count_ops(go_end + 1U, go_end + report.run_ms, true, 0U) == 0U);
    assert(count_ops(go_end + 1U, go_end + report.run_ms, false, ids[0]) == 0U);
    assert(count_ops(go_end + 1U, go_end + report.run_ms, false, 0U) >= 1U);
    assert(nrf_cs_cycle_replay(&scheduler, out.nodes, out.node_count) == 0);
    run_live(&live);
    assert_same_pairs(&scheduler, &live);
    for (size_t n = 0U; n < g_node_count; ++n) {
        assert(g_nodes[n].executes > 0U);
        assert(!nrf_cs_cycle_runtime_reply_active(&g_nodes[n].rt));
    }
}

static void test_remote_only_status_node_loss_is_bounded_and_collects_the_rest(void)
{
    nrf_cs_scheduler_t scheduler;
    nrf_cs_cycle_collected_t out;
    nrf_cs_cycle_report_t report;
    nrf_cs_node_id_t ids[NRF_CS_MAX_NODES];

    setup(4U, ids);
    use_remote_only_ids(ids);
    g_main_unreadable = true; /* the status node never answers a status read */
    start_scheduler(&scheduler, ids, 4U, &k_policy);
    assert(nrf_cs_cycle_coordinate(&g_ops, &scheduler, g_main, 100U, &out, &report) == NRF_CS_COORD_OK);
    assert(!report.main_status_seen && !report.main_complete);
    assert(report.waited_ms <= report.run_ms + NRF_CS_CYCLE_TOTAL_MARGIN_MS + NRF_CS_COORD_SLEEP_SLICE_MS);
    assert(report.collected_mask == 0x0FU && report.release_mask == 0x0FU);
    assert(nrf_cs_cycle_replay(&scheduler, out.nodes, out.node_count) == 0);
}

static void test_remote_only_status_from_another_cycle_is_ignored(void)
{
    nrf_cs_scheduler_t scheduler;
    nrf_cs_cycle_collected_t out;
    nrf_cs_cycle_report_t report;
    nrf_cs_node_id_t ids[NRF_CS_MAX_NODES];

    setup(4U, ids);
    use_remote_only_ids(ids);
    g_nodes[0].stale_cycle_id = true;
    start_scheduler(&scheduler, ids, 4U, &k_policy);
    assert(nrf_cs_cycle_coordinate(&g_ops, &scheduler, g_main, 100U, &out, &report) == NRF_CS_COORD_OK);
    assert(!report.main_status_seen && !report.main_complete);
    assert(report.waited_ms >= report.run_ms + NRF_CS_CYCLE_TOTAL_MARGIN_MS);
}

static bool g_stalled;
static void observe_wait(void *context, uint8_t node, uint8_t window, uint8_t initiator,
                         uint8_t reflector, uint32_t elapsed_ms, const char *reason)
{
    const nrf_cs_scheduler_t *schedule = context;
    if (strcmp(reason, "stalled") != 0) return;
    assert(node == schedule->nodes[4] && window == 17U);
    assert(initiator == schedule->executions[window].initiator && reflector == schedule->executions[window].reflector);
    assert(elapsed_ms >= 25800U + NRF_CS_COORD_RELAY_SETTLE_MS);
    g_stalled = true;
}

static void test_relay_blocked_window17(bool duplicate, bool targeted)
{
    const nrf_cs_policy_t policy = {.pair_timeout_ms=2400U, .max_attempts=2U, .min_confidence=500U,
        .samples_per_pair=9U, .full_rotation=true, .relay_order=true, .require_both_directions=true};
    nrf_cs_scheduler_t scheduler;
    nrf_cs_cycle_collected_t out;
    nrf_cs_cycle_report_t report;
    nrf_cs_node_id_t ids[NRF_CS_MAX_NODES];
    setup(5U,ids);
    g_relay_releases = true;
    g_block_window17 = true;
    g_stalled = false;
    g_duplicate_attempt17 = duplicate;
    start_scheduler(&scheduler,ids,5U,&policy);
    nrf_cs_cycle_coordinator_ops_t ops = g_ops;
    ops.context = &scheduler;
    ops.waiting = observe_wait;
    const int result = nrf_cs_cycle_coordinate(&ops, &scheduler, g_main, 100U, &out, &report);
    assert(g_stalled && report.stalled_mask == 0x10U);
    g_block_window17 = false;
    g_duplicate_attempt17 = false;
    assert(result == NRF_CS_COORD_PARTIAL);
    assert(report.waiting_window == 17U && report.waiting_node == ids[4]);
    assert(report.waited_ms < report.run_ms && g_now - g_main_complete_seen_ms < 35000U);
    assert(report.release_mask == 0x1FU && report.collected_mask == 0x0FU);
    unsigned retained = 0;
    for (size_t i = 0; i < out.nodes[4].count; ++i) {
        const nrf_cs_cycle_record_t *r = &out.nodes[4].records[i];
        assert(r->execution <= 17U);
        if (r->execution == 17U) ++retained;
    }
    assert(retained == (duplicate ? 0U : policy.samples_per_pair));
    assert(nrf_cs_cycle_replay(&scheduler,out.nodes,out.node_count) > 0);
    unsigned valid = 0;
    for (size_t i=0; i<scheduler.pair_count; ++i) valid += scheduler.pairs[i].state == NRF_CS_PAIR_VALID;
    assert(valid >= 6U && valid < 10U);

    /* A new measurement must work on the same five runtimes. Keep
     * their clocks, release state and result buffers across the boundary. */
    const uint32_t prior_cycle = scheduler.cycle_id;
    assert(nrf_cs_scheduler_start_cycle(&scheduler, ids, 5U) == NRF_CS_OK);
    assert(scheduler.cycle_id != prior_cycle);
    if (targeted) {
        /* Retry only G4's missing directions, with the original five members.
         * A duplicate invalidates window 17 too. The retry renumbers from zero. */
        size_t count = 0;
        for (size_t i = duplicate ? 17U : 18U; i < scheduler.execution_count; ++i) {
            if (scheduler.executions[i].initiator == ids[4])
                scheduler.executions[count++] = scheduler.executions[i];
        }
        assert(count == (duplicate ? 2U : 1U));
        scheduler.execution_count = count;
        assert(nrf_cs_cycle_coordinate(&g_ops, &scheduler, g_main, 101U, &out, &report) == NRF_CS_COORD_OK);
        assert(report.go_mask == 0x1FU && report.release_mask == 0x1FU);
        assert(report.stalled_mask == 0U && report.collected_mask == 0x10U);
        for (unsigned i = 0; i < 4; ++i) assert(out.nodes[i].count == 0U);
        for (size_t e = 0; e < count; ++e) {
            unsigned successes = 0;
            for (size_t j = 0; j < out.nodes[4].count; ++j) {
                const nrf_cs_cycle_record_t *r = &out.nodes[4].records[j];
                assert(r->execution < count);
                if (r->execution == e && r->outcome == NRF_CS_OUTCOME_SUCCESS &&
                    r->confidence >= policy.min_confidence) ++successes;
            }
            assert(successes == policy.samples_per_pair);
        }
        return;
    }
    assert(nrf_cs_cycle_coordinate(&g_ops, &scheduler, g_main, 101U, &out, &report) == NRF_CS_COORD_OK);
    assert(report.stalled_mask == 0U && report.collected_mask == 0x1FU);
    assert(nrf_cs_cycle_replay(&scheduler, out.nodes, out.node_count) == 0);
    assert(nrf_cs_scheduler_executions_done(&scheduler) == 20U);
    assert(scheduler.pair_count == 10U);
    for (size_t i = 0; i < scheduler.pair_count; ++i)
        assert(scheduler.pairs[i].state == NRF_CS_PAIR_VALID);
}

static void test_relay_faults(void)
{
    const nrf_cs_policy_t policy = {.pair_timeout_ms=2400U, .max_attempts=2U, .min_confidence=500U,
        .samples_per_pair=9U, .full_rotation=true, .relay_order=true, .require_both_directions=true};
    for (unsigned fault = 0; fault < 5; ++fault) {
        nrf_cs_scheduler_t s;
        nrf_cs_cycle_collected_t out;
        nrf_cs_cycle_report_t report;
        nrf_cs_node_id_t ids[NRF_CS_MAX_NODES];
        setup(5U, ids);
        g_relay_releases = true;
        drop_turn_11 = g_main_complete_after_12 = fault == 0;
        g_nodes[2].short_first_page = fault == 1;
        g_nodes[4].ignore_go = fault == 2;
        g_nodes[4].stale_go = fault == 3;
        if (fault == 4) g_nodes[4].corrupt_cycle_status_reads = 2U;
        start_scheduler(&s, ids, 5U, &policy);
        const int rc = nrf_cs_cycle_coordinate(&g_ops, &s, g_main, 100U, &out, &report);
        drop_turn_11 = false;
        if (fault == 2 || fault == 3) {
            assert(rc == NRF_CS_COORD_ERR_GO && report.abort_release_mask == 0x1FU);
            assert(report.go_mask == 0x1FU && report.started_mask == 0x0FU);
            continue;
        }
        assert(rc == NRF_CS_COORD_OK && report.collected_mask == 0x1FU);
        assert(report.started_mask == 0x1FU);
        assert(!g_nodes[2].short_first_page);
        assert(out.nodes[2].count == g_nodes[2].executes);
        if (fault == 0) assert(report.waited_ms >= 12U * report.window_ms);
        assert(nrf_cs_cycle_replay(&s, out.nodes, out.node_count) == 0);
        for (size_t i = 0; i < 10; ++i) assert(nrf_cs_scheduler_pair_at(&s, i)->state == NRF_CS_PAIR_VALID);
    }
}

static void observe_directions(void *ctx, uint32_t accepted, uint32_t measuring)
{
    (void)ctx; (void)accepted; (void)measuring;
}

static void test_no_link_on_turn(unsigned execution, unsigned fault)
{
    const nrf_cs_policy_t policy = {.pair_timeout_ms=2400U, .max_attempts=2U, .min_confidence=500U,
        .samples_per_pair=9U, .full_rotation=true, .relay_order=true, .require_both_directions=true};
    nrf_cs_scheduler_t s;
    nrf_cs_cycle_collected_t out;
    nrf_cs_cycle_report_t report;
    nrf_cs_node_id_t ids[NRF_CS_MAX_NODES];
    setup(5U, ids);
    failed_at = next_at = turn_writes = 0;
    turn_fault = fault;
    lost_execution = execution;
    grants_accepted = 0;
    g_relay_releases = no_link = true;
    g_always_fail_mask = 1U << execution;
    start_scheduler(&s, ids, 5U, &policy);
    nrf_cs_cycle_coordinator_ops_t ops = g_ops;
    ops.directions = observe_directions;
    const int rc = nrf_cs_cycle_coordinate(&ops, &s, g_main, 100U, &out, &report);
    if (fault == 2 || fault == 3) {
        assert(failed_at && !next_at && rc == NRF_CS_COORD_PARTIAL);
        assert(report.turn_written_mask == 0 && report.turn_failed_mask == (fault == 2 ? 0U : (1U << execution)));
        assert(turn_writes == (fault == 2 ? 0U : NRF_CS_COORD_TURN_SENDS * NRF_CS_COORD_WRITE_TRIES));
        no_link = false;
        return;
    }
    assert(report.turn_written_mask == (1U << execution) && report.turn_failed_mask == 0);
    assert(turn_writes == (fault == 0 ? 1U : fault == 6 ? NRF_CS_COORD_WRITE_TRIES + 1U : 2U));
    assert(grants_accepted == 1U);
    assert(failed_at && next_at > failed_at && next_at - failed_at < (fault >= 5 ? 5050U : 3050U));
    assert(rc == NRF_CS_COORD_OK && report.collected_mask == 0x1fU);
    no_link = false;
}

/* Monitored relay under I2C noise. dead: the bus never comes back. */
static void test_status_noise(bool dead)
{
    const nrf_cs_policy_t policy = {.pair_timeout_ms=2400U, .max_attempts=2U, .min_confidence=500U,
        .samples_per_pair=9U, .full_rotation=true, .relay_order=true, .require_both_directions=true};
    nrf_cs_scheduler_t s;
    nrf_cs_cycle_collected_t out;
    nrf_cs_cycle_report_t report;
    nrf_cs_node_id_t ids[NRF_CS_MAX_NODES];
    setup(5U, ids);
    g_relay_releases = true;
    g_ble_latency_ms = 500U;
    g_noise_from_ms = g_now + 30000U;
    g_noise_to_ms = dead ? UINT64_MAX : g_noise_from_ms + 10000U;
    start_scheduler(&s, ids, 5U, &policy);
    nrf_cs_cycle_coordinator_ops_t ops = g_ops;
    ops.directions = observe_directions;
    const int rc = nrf_cs_cycle_coordinate(&ops, &s, g_main, 100U, &out, &report);
    printf("status noise dead=%u rc=%d waited=%u\n", dead, rc, (unsigned)report.waited_ms);
    if (dead) {
        /* Forgiveness is bounded: one window on top of the ordinary idle limit. */
        assert(rc == NRF_CS_COORD_PARTIAL);
        assert(report.waited_ms < 30000U + report.window_ms + 2U * policy.pair_timeout_ms + 4000U);
        return;
    }
    assert(rc == NRF_CS_COORD_OK && report.collected_mask == 0x1FU);
    assert(nrf_cs_cycle_replay(&s, out.nodes, out.node_count) == 0);
    for (size_t i = 0; i < 10; ++i) assert(nrf_cs_scheduler_pair_at(&s, i)->state == NRF_CS_PAIR_VALID);
}

int main(void)
{
    test_status_noise(false);
    test_status_noise(true);
    test_no_link_on_turn(11, 5);
    test_no_link_on_turn(11, 6);
    for (unsigned e = 0; e < 19; ++e) {
        test_no_link_on_turn(e, 0);
        test_no_link_on_turn(e, 1);
        test_no_link_on_turn(e, 4);
    }
    test_no_link_on_turn(11, 2);
    test_no_link_on_turn(11, 3);
    test_relay_faults();
    test_relay_blocked_window17(false, false);
    test_relay_blocked_window17(true, false);
    test_relay_blocked_window17(false, true);
    test_relay_blocked_window17(true, true);
    test_budget_and_arguments();
    test_workflow_policy_with_phase_latency();
    test_field_policy_progress();
    const uint32_t rates[] = {25000U, 50000U, 100000U};
    for (size_t i = 0U; i < sizeof(rates) / sizeof(rates[0]); ++i) {
        g_bus_hz = rates[i];
        test_happy_path_matches_live_scheduler();
        test_relay_cycle_ends_when_main_says_so_and_matches_the_live_scheduler();
        test_relay_main_early_does_not_truncate_remote_pairs();
        test_relay_plan_without_releases_waits_for_the_slots();
        test_early_answer_is_not_believed_from_a_node_that_does_not_end_the_cycle();
        test_bus_is_silent_while_nodes_range();
        test_early_main_completion_keeps_bus_quiet_until_all_windows_end();
        test_flaky_result_reads_are_retried();
        test_noise_records_and_foreign_status_are_ignored();
    }
    test_plan_failure_starts_nothing();
    test_go_failure_costs_only_that_node();
    test_unreadable_main_still_collects_after_deadline();
    test_abort_stops_waiting_and_releases_every_node();
    test_abort_during_plan_phase_releases_every_node();
    test_abort_release_failures_are_reported_and_bounded();
    test_cycle_after_lost_release_still_runs_on_every_node();
    test_acknowledged_release_is_not_a_confirmed_release();
    test_release_that_needs_a_second_try_is_confirmed();
    test_five_nodes_all_pairs();
    test_remote_only_ids_with_the_lowest_node_as_status_node();
    test_remote_only_status_node_loss_is_bounded_and_collects_the_rest();
    test_remote_only_status_from_another_cycle_is_ignored();
    puts("nrf_cs_cycle_coordinator tests passed");
    return 0;
}

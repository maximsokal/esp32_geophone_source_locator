#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

#include "nrf_cs_cycle_replay.h"
#include "nrf_cs_cycle_runtime.h"

#define MAX_SIM_NODES NRF_CS_MAX_NODES

static uint64_t g_now;

typedef struct {
    nrf_cs_cycle_runtime_t rt;
    nrf_cs_node_id_t id;
    bool active;
    uint64_t due_ms;
    nrf_cs_step_t step;
    nrf_cs_measurement_t outcome;
    unsigned latency_ms;      /* time an attempt needs; above the timeout it never finishes in time */
    int refuse;               /* start result: 0 accept, >0 busy, <0 refuse */
    int busy_first;           /* answer busy (>0) this many times before accepting */
    bool always_succeed;      /* ignore the script: every attempt succeeds */
    unsigned executes;
    unsigned aborts;
    uint64_t last_end_ms;     /* when the previous attempt ended (finished, refused or aborted) */
} sim_node_t;

static uint64_t fake_now(void *context) { (void)context; return g_now; }

/* Deterministic outcome of attempt `attempt` of execution `execution`, shared by both drivers. */
static nrf_cs_measurement_t scripted(unsigned execution, unsigned attempt)
{
    nrf_cs_measurement_t m = {0};
    if (execution % 3U == 0U && attempt == 1U) {
        m.outcome = NRF_CS_OUTCOME_TIMEOUT;
        return m;
    }
    if (execution % 5U == 2U) {
        m.outcome = NRF_CS_OUTCOME_TRANSPORT_ERROR; /* never works: the retry budget must end it */
        return m;
    }
    if (execution % 4U == 1U && attempt == 2U) {
        m.outcome = NRF_CS_OUTCOME_SUCCESS; /* accepted by the BLE side, rejected by min_confidence */
        m.distance_mm = 5000; m.confidence = 100U;
        return m;
    }
    m.outcome = NRF_CS_OUTCOME_SUCCESS;
    m.distance_mm = (int32_t)(1000U + 10U * execution + 3U * attempt);
    m.confidence = 800U;
    m.provider_quality_flags = (uint16_t)(execution & 0x3U);
    return m;
}

static int sim_execute(sim_node_t *sim, const nrf_cs_step_t *step)
{
    ++sim->executes;
    if (sim->busy_first > 0) {
        --sim->busy_first;
        return 1; /* BLE busy: not an attempt */
    }
    /* BLE needs a pause after an attempt to clean up and advertise again. */
    assert(sim->last_end_ms == 0U || g_now >= sim->last_end_ms + NRF_CS_CYCLE_ATTEMPT_GAP_MS);
    if (sim->refuse != 0) {
        sim->last_end_ms = g_now;
        return sim->refuse;
    }
    assert(!sim->active);
    assert(step->initiator == sim->id);
    /* An attempt starts only after the GO skew margin and only when a whole timeout still fits. */
    const uint64_t offset = g_now - sim->rt.t0_ms - (uint64_t)sim->rt.window * sim->rt.window_ms;
    assert(offset >= NRF_CS_CYCLE_GO_SKEW_MS);
    assert(sim->rt.window_ms - offset >= sim->rt.pair_timeout_ms);
    assert(sim->rt.steps[sim->rt.window].initiator == sim->id);
    sim->active = true;
    sim->step = *step;
    sim->due_ms = g_now + sim->latency_ms;
    sim->outcome = scripted(sim->rt.window, step->attempt_number);
    if (sim->always_succeed) {
        sim->outcome = (nrf_cs_measurement_t){.outcome = NRF_CS_OUTCOME_SUCCESS, .distance_mm = 1500, .confidence = 900U};
    }
    return 0;
}

static void sim_abort(void *context)
{
    sim_node_t *sim = context;
    ++sim->aborts;
    sim->active = false;
    sim->last_end_ms = g_now;
}

/* One tick as the firmware glue does it: prepare, take the attempt, start it, report how that went. */
static void sim_tick(sim_node_t *sim)
{
    nrf_cs_step_t step;
    nrf_cs_cycle_runtime_tick(&sim->rt);
    if (nrf_cs_cycle_runtime_take_start(&sim->rt, &step)) {
        assert(!nrf_cs_cycle_runtime_take_start(&sim->rt, &step)); /* an attempt is handed out once */
        const int result = sim_execute(sim, &step);
        nrf_cs_cycle_runtime_start_result(&sim->rt, &step, result);
    }
}

static nrf_cs_policy_t make_policy(void)
{
    return (nrf_cs_policy_t){
        .pair_timeout_ms = 500U, .max_attempts = 3U, .min_confidence = 500U,
        .samples_per_pair = 3U, .full_rotation = true,
    };
}

static void init_sim(sim_node_t *sim, nrf_cs_node_id_t id)
{
    const nrf_cs_cycle_runtime_ops_t ops = {.context = sim, .now_ms = fake_now, .abort_attempt = sim_abort};
    memset(sim, 0, sizeof(*sim));
    sim->id = id;
    sim->latency_ms = 300U;
    nrf_cs_cycle_runtime_init(&sim->rt, &ops);
}

/* What the ESP32 does before the quiet time: build the plan from a scheduler cycle and hand it out. */
static size_t send_plan(sim_node_t *sims, size_t count, const nrf_cs_scheduler_t *planner, uint32_t request_base)
{
    for (size_t n = 0U; n < count; ++n) {
        nrf_cs_cycle_plan_t plan = {
            .request_id = request_base + (uint32_t)n, .cycle_id = planner->cycle_id,
            .membership_generation = (uint16_t)planner->cycle_membership_generation,
            .pair_timeout_ms = (uint16_t)planner->policy.pair_timeout_ms,
            .max_attempts = planner->policy.max_attempts, .samples_per_pair = planner->policy.samples_per_pair,
            .min_confidence = planner->policy.min_confidence, .full_rotation = planner->policy.full_rotation,
            .step_count = (uint8_t)planner->execution_count, .node_count = (uint8_t)planner->node_count,
            .self_node = sims[n].id,
        };
        assert(nrf_cs_cycle_runtime_accept_plan(&sims[n].rt, sims[n].id, &plan) == 0);
        assert(!nrf_cs_cycle_runtime_plan_ready(&sims[n].rt));
        for (size_t first = 0U; first < planner->execution_count; first += NRF_CS_CYCLE_STEPS_PER_CHUNK) {
            nrf_cs_cycle_plan_steps_t chunk = {.request_id = request_base + 100U, .cycle_id = planner->cycle_id, .first_step = (uint8_t)first};
            const size_t left = planner->execution_count - first;
            chunk.step_count = (uint8_t)(left < NRF_CS_CYCLE_STEPS_PER_CHUNK ? left : NRF_CS_CYCLE_STEPS_PER_CHUNK);
            for (uint8_t i = 0U; i < chunk.step_count; ++i) {
                chunk.steps[i].initiator = planner->executions[first + i].initiator;
                chunk.steps[i].reflector = planner->executions[first + i].reflector;
            }
            assert(nrf_cs_cycle_runtime_accept_steps(&sims[n].rt, &chunk) == 0);
        }
        assert(nrf_cs_cycle_runtime_plan_ready(&sims[n].rt));
    }
    return planner->execution_count;
}

/* GO reaches the nodes 20 ms apart; then simulated time runs until every node finished. */
static void run_cycle(sim_node_t *sims, size_t count, uint32_t cycle_id)
{
    const nrf_cs_policy_t policy = make_policy();
    const uint32_t window = nrf_cs_cycle_window_ms((uint16_t)policy.pair_timeout_ms, policy.samples_per_pair, policy.max_attempts);
    const uint64_t start = g_now;
    const uint32_t run_ms = nrf_cs_cycle_run_ms(sims[0].rt.step_count, window);
    bool sent[MAX_SIM_NODES] = {false};
    size_t completed = 0U;

    while (completed < count) {
        for (size_t n = 0U; n < count; ++n) {
            if (!sent[n] && g_now >= start + 20U * n) {
                const nrf_cs_cycle_go_t go = {.request_id = 900U + (uint32_t)n, .cycle_id = cycle_id, .total_timeout_ms = run_ms + NRF_CS_CYCLE_TOTAL_MARGIN_MS};
                assert(nrf_cs_cycle_runtime_go(&sims[n].rt, &go) == 0);
                assert(nrf_cs_cycle_runtime_go(&sims[n].rt, &go) == 0); /* a repeated GO changes nothing */
                sent[n] = true;
            }
        }
        for (size_t n = 0U; n < count; ++n) {
            if (!sent[n]) continue;
            sim_node_t *sim = &sims[n];
            if (sim->active && g_now >= sim->due_ms) {
                sim->active = false;
                sim->last_end_ms = g_now;
                assert(nrf_cs_cycle_runtime_step_done(&sim->rt, &sim->step, &sim->outcome) == 0);
            }
            sim_tick(sim);
        }
        completed = 0U;
        for (size_t n = 0U; n < count; ++n) {
            if (sims[n].rt.state == NRF_CS_CYCLE_STATE_COMPLETE) ++completed;
        }
        g_now += 25U;
        assert(g_now - start < (uint64_t)run_ms + 10000U); /* the cycle must end by itself */
    }
}

/* The reference: the ESP32 drives every step itself, like the old authority did. */
static void run_live(nrf_cs_scheduler_t *scheduler)
{
    nrf_cs_step_t step;
    while (nrf_cs_scheduler_next_step(scheduler, &step) == NRF_CS_STEP_READY) {
        const nrf_cs_measurement_t m = scripted((unsigned)scheduler->active_execution_index, step.attempt_number);
        assert(nrf_cs_scheduler_complete_step(scheduler, &step, &m) == NRF_CS_OK);
    }
    assert(nrf_cs_scheduler_is_complete(scheduler));
}

static void assert_same_pairs(const nrf_cs_scheduler_t *a, const nrf_cs_scheduler_t *b)
{
    assert(nrf_cs_scheduler_pair_count(a) == nrf_cs_scheduler_pair_count(b));
    for (size_t i = 0U; i < nrf_cs_scheduler_pair_count(a); ++i) {
        const nrf_cs_pair_result_t *x = nrf_cs_scheduler_pair_at(a, i);
        const nrf_cs_pair_result_t *y = nrf_cs_scheduler_pair_at(b, i);
        assert(x->node_a == y->node_a && x->node_b == y->node_b && x->state == y->state);
        assert(x->distance_mm == y->distance_mm && x->confidence == y->confidence);
        assert(x->spread_mm == y->spread_mm && x->valid_samples == y->valid_samples);
        assert(x->attempts == y->attempts && x->last_failure == y->last_failure);
        assert(x->provider_quality_flags == y->provider_quality_flags);
        assert(x->scheduler_quality_flags == y->scheduler_quality_flags);
        assert(x->rejected_samples == y->rejected_samples && x->single_direction == y->single_direction);
        assert(x->direction_disagreement_mm == y->direction_disagreement_mm);
    }
}

/* Reads every node's pages the way the ESP32 will, then replays them. */
static size_t collect_records(sim_node_t *sim, nrf_cs_cycle_record_t *out, size_t capacity)
{
    nrf_cs_cycle_result_t page;
    size_t count = 0U;
    if (nrf_cs_cycle_runtime_result_page(&sim->rt, 5U, 0U, &page) != 0) return 0U;
    const uint8_t pages = page.page_count;
    for (uint8_t p = 0U; p < pages; ++p) {
        uint8_t frame[NRF_CS_CYCLE_RESULT_LENGTH];
        nrf_cs_cycle_result_t decoded;
        assert(nrf_cs_cycle_runtime_result_page(&sim->rt, 5U, p, &page) == 0);
        assert(nrf_cs_cycle_encode_result(&page, frame) == 0);          /* goes through the real wire format */
        assert(nrf_cs_cycle_decode_result(frame, sizeof(frame), &decoded) == 0);
        for (uint8_t i = 0U; i < decoded.record_count; ++i) {
            assert(count < capacity);
            out[count++] = decoded.records[i];
        }
    }
    assert(count == sim->rt.record_count);
    return count;
}

static void test_autonomous_cycle_matches_live_scheduler(size_t node_count)
{
    static const nrf_cs_node_id_t ids[] = {0U, 1U, 2U, 3U, 4U};
    const nrf_cs_policy_t policy = make_policy();
    nrf_cs_scheduler_t planner, live, replay;
    sim_node_t sims[MAX_SIM_NODES];

    g_now = 1000U;
    assert(nrf_cs_scheduler_init(&planner, &policy) == NRF_CS_OK);
    assert(nrf_cs_scheduler_start_cycle(&planner, ids, node_count) == NRF_CS_OK);
    assert(nrf_cs_scheduler_init(&live, &policy) == NRF_CS_OK);
    assert(nrf_cs_scheduler_start_cycle(&live, ids, node_count) == NRF_CS_OK);
    assert(nrf_cs_scheduler_init(&replay, &policy) == NRF_CS_OK);
    assert(nrf_cs_scheduler_start_cycle(&replay, ids, node_count) == NRF_CS_OK);
    assert(live.cycle_id == planner.cycle_id && replay.cycle_id == planner.cycle_id);

    for (size_t n = 0U; n < node_count; ++n) init_sim(&sims[n], ids[n]);
    assert(send_plan(sims, node_count, &planner, 10U) == planner.execution_count);
    run_cycle(sims, node_count, planner.cycle_id);

    static nrf_cs_cycle_record_t storage[MAX_SIM_NODES][NRF_CS_CYCLE_MAX_RECORDS];
    nrf_cs_cycle_node_records_t nodes[MAX_SIM_NODES];
    size_t total_records = 0U;
    for (size_t n = 0U; n < node_count; ++n) {
        nodes[n].node = ids[n];
        nodes[n].records = storage[n];
        nodes[n].count = collect_records(&sims[n], storage[n], NRF_CS_CYCLE_MAX_RECORDS);
        total_records += nodes[n].count;
        assert(sims[n].aborts == 0U);          /* every attempt finished inside its window */
    }
    assert(total_records > planner.execution_count);

    run_live(&live);
    assert(nrf_cs_cycle_replay(&replay, nodes, node_count) == 0); /* no attempt is missing */
    assert(nrf_cs_scheduler_is_complete(&replay));
    assert_same_pairs(&live, &replay);

    /* Each node made exactly the attempts the scheduler would have issued: no more, no fewer. */
    for (size_t e = 0U; e < planner.execution_count; ++e) {
        const nrf_cs_execution_t *reference = &live.executions[e];
        size_t made = 0U;
        for (size_t n = 0U; n < node_count; ++n) {
            for (size_t i = 0U; i < nodes[n].count; ++i) {
                if (nodes[n].records[i].execution == e) ++made;
            }
        }
        assert(made == reference->attempts);
    }

    /* The windows ran in plan order: each record belongs to the execution its node initiates. */
    for (size_t n = 0U; n < node_count; ++n) {
        for (size_t i = 0U; i < nodes[n].count; ++i) {
            assert(planner.executions[nodes[n].records[i].execution].initiator == ids[n]);
        }
    }
    /* Status after the cycle: complete, every window counted. */
    nrf_cs_cycle_status_t status;
    nrf_cs_cycle_runtime_status(&sims[0].rt, 0U, &status);
    assert(status.state == NRF_CS_CYCLE_STATE_COMPLETE && status.pairs_done == status.pairs_total);
    assert(status.pairs_total == planner.execution_count && status.failure == NRF_CS_CYCLE_FAILURE_NONE);
    assert(nrf_cs_cycle_runtime_reply_active(&sims[0].rt));
    nrf_cs_cycle_runtime_release(&sims[0].rt);
    assert(!nrf_cs_cycle_runtime_reply_active(&sims[0].rt));
    nrf_cs_cycle_runtime_status(&sims[0].rt, 0U, &status);
    assert(status.state == NRF_CS_CYCLE_STATE_IDLE && status.cycle_id == 0U);

    /* A cycle nobody released frees itself, so normal STATUS reads come back on their own. */
    assert(nrf_cs_cycle_runtime_reply_active(&sims[1].rt));
    const uint64_t planned_end = sims[1].rt.t0_ms + sims[1].rt.run_ms;
    const uint64_t hold_from = sims[1].rt.finished_ms > planned_end ? sims[1].rt.finished_ms : planned_end;
    g_now = hold_from + NRF_CS_CYCLE_REPLY_HOLD_MS - 1U;
    nrf_cs_cycle_runtime_tick(&sims[1].rt);
    assert(nrf_cs_cycle_runtime_reply_active(&sims[1].rt));
    g_now += 1U;
    nrf_cs_cycle_runtime_tick(&sims[1].rt);
    assert(!nrf_cs_cycle_runtime_reply_active(&sims[1].rt));

    /* A node that never reported leaves its attempts missing, but the replay still completes. */
    nrf_cs_scheduler_t partial;
    assert(nrf_cs_scheduler_init(&partial, &policy) == NRF_CS_OK);
    assert(nrf_cs_scheduler_start_cycle(&partial, ids, node_count) == NRF_CS_OK);
    nodes[1].count = 0U;
    const int missing = nrf_cs_cycle_replay(&partial, nodes, node_count);
    assert(missing > 0 && nrf_cs_scheduler_is_complete(&partial));
}

/* An attempt that outlives its window is cancelled and reported as a timeout; the next window is clean. */
static void test_attempt_that_never_finishes_is_aborted_at_window_end(void)
{
    static const nrf_cs_node_id_t ids[] = {0U, 1U, 2U};
    const nrf_cs_policy_t policy = make_policy();
    nrf_cs_scheduler_t planner;
    sim_node_t sims[3];

    g_now = 5000U;
    assert(nrf_cs_scheduler_init(&planner, &policy) == NRF_CS_OK);
    assert(nrf_cs_scheduler_start_cycle(&planner, ids, 3U) == NRF_CS_OK);
    for (size_t n = 0U; n < 3U; ++n) init_sim(&sims[n], ids[n]);
    sims[0].latency_ms = 60000U; /* node 0 never finishes anything */
    send_plan(sims, 3U, &planner, 10U);
    run_cycle(sims, 3U, planner.cycle_id);

    assert(sims[0].aborts > 0U);
    nrf_cs_cycle_record_t records[NRF_CS_CYCLE_MAX_RECORDS];
    const size_t count = collect_records(&sims[0], records, NRF_CS_CYCLE_MAX_RECORDS);
    assert(count > 0U);
    for (size_t i = 0U; i < count; ++i) {
        assert(records[i].outcome == NRF_CS_OUTCOME_TIMEOUT);
    }
    /* Nodes 1 and 2 were not disturbed by node 0's stuck attempts. */
    assert(sims[1].aborts == 0U && sims[2].aborts == 0U);
    assert(sims[1].rt.record_count > 0U && sims[2].rt.record_count > 0U);
    for (size_t n = 0U; n < 3U; ++n) assert(sims[n].rt.state == NRF_CS_CYCLE_STATE_COMPLETE);
}

/* The BLE-idle diagnostic image refuses every attempt: the cycle still ends on time, all failures. */
static void test_refused_attempts_are_failures_not_stalls(void)
{
    static const nrf_cs_node_id_t ids[] = {0U, 1U, 2U};
    const nrf_cs_policy_t policy = make_policy();
    nrf_cs_scheduler_t planner, replay;
    sim_node_t sims[3];

    g_now = 9000U;
    assert(nrf_cs_scheduler_init(&planner, &policy) == NRF_CS_OK);
    assert(nrf_cs_scheduler_start_cycle(&planner, ids, 3U) == NRF_CS_OK);
    assert(nrf_cs_scheduler_init(&replay, &policy) == NRF_CS_OK);
    assert(nrf_cs_scheduler_start_cycle(&replay, ids, 3U) == NRF_CS_OK);
    for (size_t n = 0U; n < 3U; ++n) {
        init_sim(&sims[n], ids[n]);
        sims[n].refuse = -ENOTSUP;
    }
    send_plan(sims, 3U, &planner, 10U);
    run_cycle(sims, 3U, planner.cycle_id);

    static nrf_cs_cycle_record_t storage[3][NRF_CS_CYCLE_MAX_RECORDS];
    nrf_cs_cycle_node_records_t nodes[3];
    for (size_t n = 0U; n < 3U; ++n) {
        nodes[n].node = ids[n];
        nodes[n].records = storage[n];
        nodes[n].count = collect_records(&sims[n], storage[n], NRF_CS_CYCLE_MAX_RECORDS);
        for (size_t i = 0U; i < nodes[n].count; ++i) assert(storage[n][i].outcome == NRF_CS_OUTCOME_TRANSPORT_ERROR);
    }
    assert(nrf_cs_cycle_replay(&replay, nodes, 3U) == 0);
    for (size_t i = 0U; i < nrf_cs_scheduler_pair_count(&replay); ++i) {
        assert(nrf_cs_scheduler_pair_at(&replay, i)->state == NRF_CS_PAIR_RETRY_EXHAUSTED);
    }
}

/* A late attempt must not start when a whole timeout no longer fits in the window. */
static void test_no_attempt_starts_without_room_in_the_window(void)
{
    sim_node_t sim;
    nrf_cs_cycle_plan_t plan = {
        .request_id = 1U, .cycle_id = 4U, .membership_generation = 1U, .pair_timeout_ms = 500U,
        .max_attempts = 3U, .samples_per_pair = 3U, .min_confidence = 500U, .full_rotation = true,
        .step_count = 2U, .node_count = 2U, .self_node = 0U,
    };
    nrf_cs_cycle_plan_steps_t chunk = {.request_id = 2U, .cycle_id = 4U, .first_step = 0U, .step_count = 2U};
    const uint32_t window = nrf_cs_cycle_window_ms(500U, 3U, 3U);
    const nrf_cs_cycle_go_t go = {.request_id = 3U, .cycle_id = 4U, .total_timeout_ms = window * 2U + NRF_CS_CYCLE_TOTAL_MARGIN_MS};

    g_now = 100000U;
    init_sim(&sim, 0U);
    chunk.steps[0] = (nrf_cs_cycle_step_t){.initiator = 0U, .reflector = 1U};
    chunk.steps[1] = (nrf_cs_cycle_step_t){.initiator = 1U, .reflector = 0U};
    assert(nrf_cs_cycle_runtime_accept_plan(&sim.rt, 0U, &plan) == 0);
    assert(nrf_cs_cycle_runtime_accept_steps(&sim.rt, &chunk) == 0);
    assert(nrf_cs_cycle_runtime_go(&sim.rt, &go) == 0);

    const uint64_t t0 = g_now;
    g_now = t0 + NRF_CS_CYCLE_GO_SKEW_MS - 1U;
    sim_tick(&sim);
    assert(sim.executes == 0U);                      /* too early: the skew margin has not passed */
    g_now = t0 + NRF_CS_CYCLE_GO_SKEW_MS;
    sim_tick(&sim);
    assert(sim.executes == 1U && sim.active);
    sim.active = false;                               /* the attempt fails right away */
    {
        const nrf_cs_measurement_t failed = {.outcome = NRF_CS_OUTCOME_TIMEOUT};
        assert(nrf_cs_cycle_runtime_step_done(&sim.rt, &sim.step, &failed) == 0);
    }
    /* Only 100 ms of the window are left, less than the 500 ms an attempt may take. */
    g_now = t0 + window - 100U;
    sim_tick(&sim);
    sim_tick(&sim);
    assert(sim.executes == 1U && sim.rt.window_exhausted && !sim.rt.attempt_active);
    /* The next window belongs to node 1, so node 0 stays idle. */
    g_now = t0 + window + NRF_CS_CYCLE_GO_SKEW_MS + 1000U;
    sim_tick(&sim);
    assert(sim.executes == 1U && sim.rt.window == 1U);
    /* After the last window the cycle completes. */
    g_now = t0 + (uint64_t)window * 2U;
    nrf_cs_cycle_runtime_tick(&sim.rt);
    assert(sim.rt.state == NRF_CS_CYCLE_STATE_COMPLETE);
    assert(sim.rt.record_count == 1U);
}

/* A busy BLE side delays an attempt without spending the retry budget. */
static void test_busy_ble_side_delays_but_does_not_fail_an_attempt(void)
{
    sim_node_t sim;
    nrf_cs_cycle_plan_t plan = {
        .request_id = 1U, .cycle_id = 4U, .membership_generation = 1U, .pair_timeout_ms = 500U,
        .max_attempts = 3U, .samples_per_pair = 1U, .min_confidence = 500U, .full_rotation = true,
        .step_count = 2U, .node_count = 2U, .self_node = 0U,
    };
    nrf_cs_cycle_plan_steps_t chunk = {.request_id = 2U, .cycle_id = 4U, .first_step = 0U, .step_count = 2U};
    const uint32_t window = nrf_cs_cycle_window_ms(500U, 1U, 3U);
    const nrf_cs_cycle_go_t go = {.request_id = 3U, .cycle_id = 4U, .total_timeout_ms = window * 2U + NRF_CS_CYCLE_TOTAL_MARGIN_MS};

    g_now = 200000U;
    init_sim(&sim, 0U);
    sim.busy_first = 4;
    sim.always_succeed = true;
    chunk.steps[0] = (nrf_cs_cycle_step_t){.initiator = 0U, .reflector = 1U};
    chunk.steps[1] = (nrf_cs_cycle_step_t){.initiator = 1U, .reflector = 0U};
    assert(nrf_cs_cycle_runtime_accept_plan(&sim.rt, 0U, &plan) == 0);
    assert(nrf_cs_cycle_runtime_accept_steps(&sim.rt, &chunk) == 0);
    assert(nrf_cs_cycle_runtime_go(&sim.rt, &go) == 0);

    const uint64_t t0 = g_now;
    uint64_t first_real_start = 0U;
    while (g_now < t0 + window) {
        g_now += 10U;
        if (sim.active && g_now >= sim.due_ms) {
            sim.active = false;
            sim.last_end_ms = g_now;
            assert(nrf_cs_cycle_runtime_step_done(&sim.rt, &sim.step, &sim.outcome) == 0);
        }
        const unsigned before = sim.executes;
        sim_tick(&sim);
        if (sim.active && first_real_start == 0U) first_real_start = g_now;
        (void)before;
    }
    /* Four busy answers (each retried after 50 ms) pushed the real start later, but the attempt then
     * succeeded and the single sample ended the execution: exactly one recorded attempt. */
    assert(first_real_start >= t0 + NRF_CS_CYCLE_GO_SKEW_MS + 4U * NRF_CS_CYCLE_BUSY_RETRY_MS);
    assert(sim.executes == 5U);
    assert(sim.rt.record_count == 1U && sim.rt.records[0].attempt == 1U);
    assert(sim.rt.records[0].outcome == NRF_CS_OUTCOME_SUCCESS);
}

static void test_plan_intake_rules(void)
{
    sim_node_t sim;
    nrf_cs_cycle_plan_t plan = {
        .request_id = 1U, .cycle_id = 4U, .membership_generation = 1U, .pair_timeout_ms = 500U,
        .max_attempts = 3U, .samples_per_pair = 3U, .min_confidence = 500U, .full_rotation = true,
        .step_count = 6U, .node_count = 3U, .self_node = 1U,
    };
    nrf_cs_cycle_plan_steps_t chunk = {.request_id = 2U, .cycle_id = 4U, .first_step = 0U, .step_count = 6U};
    const nrf_cs_cycle_go_t go = {.request_id = 3U, .cycle_id = 4U, .total_timeout_ms = 120000U};

    g_now = 100U;
    init_sim(&sim, 1U);
    for (uint8_t i = 0U; i < 6U; ++i) {
        chunk.steps[i] = (nrf_cs_cycle_step_t){.initiator = (uint8_t)(i % 3U), .reflector = (uint8_t)((i + 1U) % 3U)};
    }
    /* Nothing works before a plan, and a plan for another node is refused. */
    assert(nrf_cs_cycle_runtime_accept_steps(&sim.rt, &chunk) == -1);
    assert(nrf_cs_cycle_runtime_go(&sim.rt, &go) == -1);
    assert(nrf_cs_cycle_runtime_accept_plan(&sim.rt, 2U, &plan) == -1);
    assert(nrf_cs_cycle_runtime_accept_plan(&sim.rt, 1U, &plan) == 0);
    /* GO needs the complete step list and the right cycle. */
    assert(nrf_cs_cycle_runtime_go(&sim.rt, &go) == -1);
    nrf_cs_cycle_plan_steps_t wrong = chunk; wrong.cycle_id = 5U;
    assert(nrf_cs_cycle_runtime_accept_steps(&sim.rt, &wrong) == -1);
    wrong = chunk; wrong.first_step = 3U; /* 3 + 6 steps overruns the six-step plan */
    assert(nrf_cs_cycle_runtime_accept_steps(&sim.rt, &wrong) == -1);
    chunk.step_count = 3U;
    assert(nrf_cs_cycle_runtime_accept_steps(&sim.rt, &chunk) == 0);
    assert(!nrf_cs_cycle_runtime_plan_ready(&sim.rt) && nrf_cs_cycle_runtime_go(&sim.rt, &go) == -1);
    chunk.first_step = 3U;
    assert(nrf_cs_cycle_runtime_accept_steps(&sim.rt, &chunk) == 0);
    assert(nrf_cs_cycle_runtime_plan_ready(&sim.rt));
    nrf_cs_cycle_go_t bad_go = go; bad_go.cycle_id = 9U;
    assert(nrf_cs_cycle_runtime_go(&sim.rt, &bad_go) == -1);
    bad_go = go; bad_go.total_timeout_ms = 1000U; /* shorter than the windows need */
    assert(nrf_cs_cycle_runtime_go(&sim.rt, &bad_go) == -1);
    assert(nrf_cs_cycle_runtime_go(&sim.rt, &go) == 0);
    assert(nrf_cs_cycle_runtime_running(&sim.rt));

    /* While running: no new plan, no other GO, a repeated GO is fine. */
    assert(nrf_cs_cycle_runtime_accept_plan(&sim.rt, 1U, &plan) == -2);
    assert(nrf_cs_cycle_runtime_accept_steps(&sim.rt, &chunk) == -2);
    assert(nrf_cs_cycle_runtime_go(&sim.rt, &go) == 0);
    nrf_cs_cycle_go_t other = go; other.request_id = 4U;
    assert(nrf_cs_cycle_runtime_go(&sim.rt, &other) == -2);

    /* Abort ends it as FAILED and keeps the reply visible until released. */
    nrf_cs_cycle_runtime_abort(&sim.rt, NRF_CS_CYCLE_FAILURE_ABORTED);
    nrf_cs_cycle_status_t status;
    nrf_cs_cycle_runtime_status(&sim.rt, 7U, &status);
    assert(status.state == NRF_CS_CYCLE_STATE_FAILED && status.failure == NRF_CS_CYCLE_FAILURE_ABORTED);
    assert(status.request_id == 7U && nrf_cs_cycle_runtime_reply_active(&sim.rt));
    assert(!nrf_cs_cycle_runtime_running(&sim.rt));
    nrf_cs_cycle_runtime_tick(&sim.rt); /* a stopped cycle ignores ticks */
    assert(nrf_cs_cycle_runtime_accept_plan(&sim.rt, 1U, &plan) == 0); /* and a new plan may follow */
}

static void test_status_progress_and_result_page_limits(void)
{
    static const nrf_cs_node_id_t ids[] = {0U, 1U, 2U};
    const nrf_cs_policy_t policy = make_policy();
    nrf_cs_scheduler_t planner;
    sim_node_t sims[3];
    nrf_cs_cycle_status_t status;
    nrf_cs_cycle_result_t page;

    g_now = 20000U;
    assert(nrf_cs_scheduler_init(&planner, &policy) == NRF_CS_OK);
    assert(nrf_cs_scheduler_start_cycle(&planner, ids, 3U) == NRF_CS_OK);
    for (size_t n = 0U; n < 3U; ++n) init_sim(&sims[n], ids[n]);
    send_plan(sims, 3U, &planner, 10U);

    nrf_cs_cycle_runtime_status(&sims[0].rt, 0U, &status);
    assert(status.state == NRF_CS_CYCLE_STATE_IDLE);
    assert(nrf_cs_cycle_runtime_result_page(&sims[0].rt, 1U, 0U, &page) != 0); /* no cycle, no pages */

    const uint32_t window = nrf_cs_cycle_window_ms(500U, 3U, 3U);
    const nrf_cs_cycle_go_t go = {.request_id = 50U, .cycle_id = planner.cycle_id, .total_timeout_ms = window * 6U + NRF_CS_CYCLE_TOTAL_MARGIN_MS};
    assert(nrf_cs_cycle_runtime_go(&sims[1].rt, &go) == 0);
    nrf_cs_cycle_runtime_status(&sims[1].rt, 0U, &status);
    assert(status.state == NRF_CS_CYCLE_STATE_RUNNING && status.request_id == 50U && status.pairs_done == 0U);

    g_now += (uint64_t)window * 2U + 10U; /* two windows have passed */
    nrf_cs_cycle_runtime_tick(&sims[1].rt);
    nrf_cs_cycle_runtime_status(&sims[1].rt, 0U, &status);
    assert(status.pairs_done == 2U && status.pairs_total == 6U && status.elapsed_ms >= window * 2U);
    assert(nrf_cs_cycle_runtime_result_page(&sims[1].rt, 0U, 0U, &page) != 0); /* a zero request id is invalid */
    assert(nrf_cs_cycle_runtime_result_page(&sims[1].rt, 1U, 9U, &page) != 0);  /* page beyond the records */
}

/* A callback can run before the next tick has closed its expired window. */
static void test_late_success_cannot_escape_window_deadline(void)
{
    const nrf_cs_node_id_t ids[] = {0U, 1U, 2U};
    const nrf_cs_policy_t policy = make_policy();
    nrf_cs_scheduler_t planner;
    sim_node_t sims[3];
    g_now = 1000U;
    assert(nrf_cs_scheduler_init(&planner, &policy) == NRF_CS_OK);
    assert(nrf_cs_scheduler_start_cycle(&planner, ids, 3U) == NRF_CS_OK);
    for (size_t n = 0; n < 3; ++n) init_sim(&sims[n], ids[n]);
    send_plan(sims, 3U, &planner, 10U);
    const nrf_cs_cycle_go_t go = {.request_id=50U, .cycle_id=planner.cycle_id,
        .total_timeout_ms=120000U};
    assert(nrf_cs_cycle_runtime_go(&sims[0].rt, &go) == 0);
    g_now += NRF_CS_CYCLE_GO_SKEW_MS;
    sim_tick(&sims[0]);
    assert(sims[0].active);
    const nrf_cs_measurement_t success = {.outcome=NRF_CS_OUTCOME_SUCCESS,
        .distance_mm=1000, .confidence=900};
    g_now = sims[0].rt.t0_ms + sims[0].rt.window_ms;
    assert(nrf_cs_cycle_runtime_step_done(&sims[0].rt, &sims[0].step, &success) == 0);
    assert(sims[0].rt.record_count == 1);
    assert(sims[0].rt.records[0].outcome == NRF_CS_OUTCOME_TIMEOUT);
    assert(sims[0].rt.records[0].confidence == 0);
    assert(nrf_cs_cycle_runtime_step_done(&sims[0].rt, &sims[0].step, &success) == -1);
}

/*
 * Relay. The sim below is the firmware glue in miniature: when an attempt ends, the initiator asks would_finish() before
 * it disconnects, and if the answer is yes the node on the other end gets peer_released() (the disconnect reason).
 */
/* Inference from silence: what the firmware glue reads from the incoming link of each reflector. */
static bool g_infer_silence;
static unsigned g_red_failures;
static bool g_link_up[MAX_SIM_NODES];
static uint64_t g_link_end[MAX_SIM_NODES];

typedef struct {
    uint64_t finished_at[MAX_SIM_NODES];       /* when each node went COMPLETE, 0 while it runs */
    uint64_t exec_first_start[NRF_CS_CYCLE_MAX_STEPS];
    uint64_t exec_last_end[NRF_CS_CYCLE_MAX_STEPS];
    unsigned releases_sent;
    unsigned releases_dropped;
    unsigned overlaps;
    uint64_t cycle_end;
} relay_run_t;

static size_t node_index_of(const sim_node_t *sims, size_t count, nrf_cs_node_id_t id)
{
    for (size_t n = 0U; n < count; ++n) if (sims[n].id == id) return n;
    assert(false);
    return 0U;
}

/* drop_execution: the release of this execution is lost (the initiator vanished); -1 keeps all of them. */
static void run_relay_cycle(sim_node_t *sims, size_t count, const nrf_cs_scheduler_t *planner, bool deliver_releases,
    int drop_execution, int late_release_ms, relay_run_t *run)
{
    const uint32_t window = nrf_cs_cycle_window_ms((uint16_t)planner->policy.pair_timeout_ms,
        planner->policy.samples_per_pair, planner->policy.max_attempts);
    const uint32_t run_ms = nrf_cs_cycle_run_ms((uint8_t)planner->execution_count, window);
    const uint64_t start = g_now;
    bool sent[MAX_SIM_NODES] = {false};
    size_t completed = 0U;
    int running_execution = -1;     /* the one execution that has an attempt in the air (never two at once) */
    bool late_pending=false;
    size_t late_target=0U;
    uint64_t late_due=0U;

    memset(run, 0, sizeof(*run));
    memset(g_link_up, 0, sizeof(g_link_up));
    memset(g_link_end, 0, sizeof(g_link_end));
    while (completed < count) {
        for (size_t n = 0U; n < count; ++n) {
            if (!sent[n] && g_now >= start + 20U * n) {
                const nrf_cs_cycle_go_t go = {.request_id = 900U + (uint32_t)n, .cycle_id = planner->cycle_id,
                    .total_timeout_ms = run_ms + NRF_CS_CYCLE_TOTAL_MARGIN_MS};
                assert(nrf_cs_cycle_runtime_go(&sims[n].rt, &go) == 0);
                sent[n] = true;
            }
        }
        for (size_t n = 0U; n < count; ++n) {
            if (!sent[n]) continue;
            sim_node_t *sim = &sims[n];
            if (sim->active && g_now >= sim->due_ms) {
                const uint8_t e = sim->rt.window;
                const bool final = nrf_cs_cycle_runtime_would_finish(&sim->rt, &sim->outcome);
                sim->active = false;
                sim->last_end_ms = g_now;
                assert(nrf_cs_cycle_runtime_step_done(&sim->rt, &sim->step, &sim->outcome) == 0);
                run->exec_last_end[e] = g_now;
                running_execution = -1;
                {
                    const size_t link = node_index_of(sims, count, sim->rt.steps[e].reflector);
                    g_link_up[link] = false;
                    g_link_end[link] = g_now;
                }
                if (final) {                   /* the soundness of the prediction: the execution really is over */
                    assert(sim->rt.execution_done || sim->rt.window_exhausted ||
                           sim->rt.window_deadline_ms - (g_now + NRF_CS_CYCLE_ATTEMPT_GAP_MS) < sim->rt.pair_timeout_ms);
                    if (deliver_releases && (int)e != drop_execution) {
                        const size_t target=node_index_of(sims,count,sim->rt.steps[e].reflector);
                        if(e==0U && late_release_ms>=0){
                            late_pending=true;late_target=target;
                            late_due=sims[target].rt.t0_ms+window+(unsigned)late_release_ms;
                        }else{
                            nrf_cs_cycle_runtime_peer_released(&sims[target].rt);
                            ++run->releases_sent;
                        }
                    } else {
                        ++run->releases_dropped;
                    }
                }
            }
            nrf_cs_step_t step;
            if (g_infer_silence && !g_link_up[n] && g_link_end[n] != 0U) {
                nrf_cs_cycle_runtime_peer_silent(&sim->rt, (uint32_t)(g_now - g_link_end[n]));
            }
            nrf_cs_cycle_runtime_tick(&sim->rt);
            if(late_pending && n==late_target && g_now>=late_due){
                assert(sim->rt.window==1U && sim->rt.attempts==0U && !sim->rt.attempt_active);
                nrf_cs_cycle_runtime_peer_released(&sim->rt);
                late_pending=false;++run->releases_sent;
                nrf_cs_cycle_runtime_tick(&sim->rt);
            }
            if (nrf_cs_cycle_runtime_take_start(&sim->rt, &step)) {
                const uint8_t e = sim->rt.window;
                assert(step.initiator == sim->id && sim->rt.steps[e].initiator == sim->id);
                assert(sim->last_end_ms == 0U || g_now >= sim->last_end_ms + NRF_CS_CYCLE_ATTEMPT_GAP_MS);
                if (running_execution != -1 && running_execution != (int)e) ++run->overlaps;
                running_execution = e;
                g_link_up[node_index_of(sims, count, step.reflector)] = true;
                if (run->exec_first_start[e] == 0U) run->exec_first_start[e] = g_now;
                sim->active = true;
                sim->step = step;
                sim->due_ms = g_now + sim->latency_ms;
                sim->outcome = (nrf_cs_measurement_t){.outcome = NRF_CS_OUTCOME_SUCCESS,
                    .distance_mm = 1000 + 10 * (int32_t)e, .confidence = 900U};
                nrf_cs_cycle_runtime_start_result(&sim->rt, &step, 0);
            }
        }
        completed = 0U;
        for (size_t n = 0U; n < count; ++n) {
            if (sims[n].rt.state == NRF_CS_CYCLE_STATE_COMPLETE) {
                ++completed;
                if (run->finished_at[n] == 0U) run->finished_at[n] = g_now;
            }
        }
        g_now += 25U;
        assert(g_now - start < (uint64_t)run_ms + 10000U);
    }
    run->cycle_end = g_now - start;
}

static void relay_setup(sim_node_t *sims, size_t count, nrf_cs_scheduler_t *planner)
{
    static const nrf_cs_node_id_t ids[] = {0U, 1U, 2U, 3U, 4U};
    const nrf_cs_policy_t policy = {
        .pair_timeout_ms = 500U, .max_attempts = 2U, .min_confidence = 500U, .samples_per_pair = 3U,
        .full_rotation = true, .relay_order = true,
    };

    g_now = 1000U;
    assert(nrf_cs_scheduler_init(planner, &policy) == NRF_CS_OK);
    assert(nrf_cs_scheduler_start_cycle(planner, ids, count) == NRF_CS_OK);
    for (size_t n = 0U; n < count; ++n) init_sim(&sims[n], ids[n]);
    assert(send_plan(sims, count, planner, 10U) == planner->execution_count);
}

static void test_late_release_before_first_own_attempt_does_not_credit_future_duty(void)
{
    const unsigned offsets[]={0U,149U,150U,299U};
    for(size_t count=3U;count<=5U;++count)for(unsigned offset=0U;offset<4U;++offset){
        nrf_cs_scheduler_t planner;
        sim_node_t sims[MAX_SIM_NODES];
        static const nrf_cs_node_id_t ids[]={0U,1U,2U,3U,4U};
        const nrf_cs_policy_t policy={.pair_timeout_ms=2400U,.max_attempts=2U,.min_confidence=500U,
            .samples_per_pair=9U,.full_rotation=true,.relay_order=true,.require_both_directions=true};
        g_now=1000U;
        assert(nrf_cs_scheduler_init(&planner,&policy)==NRF_CS_OK);
        assert(nrf_cs_scheduler_start_cycle(&planner,ids,count)==NRF_CS_OK);
        for(size_t n=0;n<count;++n)init_sim(&sims[n],ids[n]);
        assert(send_plan(sims,count,&planner,10U)==planner.execution_count);
        sim_node_t *sim=&sims[node_index_of(sims,count,planner.executions[0].reflector)];
        const nrf_cs_cycle_go_t go={.request_id=77U,.cycle_id=planner.cycle_id,.total_timeout_ms=600000U};
        assert(nrf_cs_cycle_runtime_go(&sim->rt,&go)==0);
        g_now=sim->rt.t0_ms+sim->rt.window_ms+offsets[offset];
        nrf_cs_cycle_runtime_tick(&sim->rt);
        assert(sim->rt.window==1U && sim->rt.attempts==0U && !sim->rt.attempt_active);
        const uint64_t slot_ready=sim->rt.attempt_ready_ms;
        assert(slot_ready==g_now-offsets[offset]+NRF_CS_CYCLE_GO_SKEW_MS);
        for(unsigned guard=0U;guard<4U;++guard){
            nrf_cs_cycle_runtime_t control=sim->rt;
            const uint64_t before=g_now;
            if(guard==0U)control.attempts=1U;
            else if(guard==1U)control.attempt_active=true;
            else if (guard == 2U) g_now = control.window_deadline_ms;
            else {
                g_now = control.window_deadline_ms - control.pair_timeout_ms + 1U;
                nrf_cs_cycle_runtime_tick(&control);
                assert(control.window_exhausted && control.attempts == 0U);
            }
            nrf_cs_cycle_runtime_peer_released(&control);
            assert(control.released_mask==0U && control.attempt_ready_ms==slot_ready);
            g_now=before;
        }
        {
            nrf_cs_cycle_runtime_t started = sim->rt;
            nrf_cs_step_t active;
            const uint64_t before = g_now;
            g_now = slot_ready;
            nrf_cs_cycle_runtime_tick(&started);
            assert(nrf_cs_cycle_runtime_take_start(&started, &active));
            nrf_cs_cycle_runtime_peer_released(&started);
            nrf_cs_cycle_runtime_tick(&started);
            assert(started.window == 1U && started.attempt_active && started.record_count == 0U);
            const nrf_cs_measurement_t good = {
                .outcome = NRF_CS_OUTCOME_SUCCESS, .distance_mm = 4131, .confidence = 900U,
            };
            assert(nrf_cs_cycle_runtime_step_done(&started, &active, &good) == 0);
            assert(started.record_count == 1U && started.records[0].execution == 1U);
            assert(started.records[0].outcome == NRF_CS_OUTCOME_SUCCESS && started.records[0].distance_mm == 4131);
            g_now = before;
        }
        nrf_cs_cycle_runtime_peer_released(&sim->rt);
        printf("late release nodes=%u offset=%u mask=%u ready=%llu slot_ready=%llu\n",(unsigned)count,
            offsets[offset],(unsigned)sim->rt.released_mask,(unsigned long long)sim->rt.attempt_ready_ms,(unsigned long long)slot_ready);
        fflush(stdout);
        assert(sim->rt.released_mask==1U);
        const uint64_t relay_ready=g_now+NRF_CS_CYCLE_RELAY_SETTLE_MS;
        assert(sim->rt.attempt_ready_ms==(relay_ready<slot_ready?relay_ready:slot_ready));
        nrf_cs_step_t step;
        g_now=sim->rt.attempt_ready_ms-1U;nrf_cs_cycle_runtime_tick(&sim->rt);
        assert(!nrf_cs_cycle_runtime_take_start(&sim->rt,&step));
        ++g_now;nrf_cs_cycle_runtime_tick(&sim->rt);
        assert(nrf_cs_cycle_runtime_take_start(&sim->rt,&step));
        assert(sim->rt.window==1U && (sim->rt.closed_mask & 2U)==0U && step.pair_index==1U);
        assert(step.initiator==sim->id && step.reflector==sim->rt.steps[1].reflector);
    }
}

static void test_complete_matrix_survives_late_first_relay_release(void)
{
    for(size_t count=3U;count<=5U;++count){
        nrf_cs_scheduler_t planner;
        sim_node_t sims[MAX_SIM_NODES];relay_run_t run;
        static const nrf_cs_node_id_t ids[]={0U,1U,2U,3U,4U};
        const nrf_cs_policy_t policy={.pair_timeout_ms=2400U,.max_attempts=2U,.min_confidence=500U,
            .samples_per_pair=9U,.full_rotation=true,.relay_order=true,.require_both_directions=true};
        g_now=1000U;
        assert(nrf_cs_scheduler_init(&planner,&policy)==NRF_CS_OK);
        assert(nrf_cs_scheduler_start_cycle(&planner,ids,count)==NRF_CS_OK);
        for(size_t n=0;n<count;++n)init_sim(&sims[n],ids[n]);
        assert(send_plan(sims,count,&planner,10U)==planner.execution_count);
        run_relay_cycle(sims,count,&planner,true,-1,0,&run);
        unsigned records=0U;
        for(size_t n=0;n<count;++n){
            assert(sims[n].rt.state==NRF_CS_CYCLE_STATE_COMPLETE);
            assert(sims[n].rt.record_count==(count-1U)*9U);
            records+=sims[n].rt.record_count;
        }
        assert(run.overlaps==0U && run.releases_sent==planner.execution_count);
        for(size_t e=0;e<planner.execution_count;++e)
            assert(run.exec_first_start[e]!=0U && run.exec_last_end[e]>=run.exec_first_start[e]);
        static nrf_cs_cycle_record_t storage[MAX_SIM_NODES][NRF_CS_CYCLE_MAX_RECORDS];
        nrf_cs_cycle_node_records_t nodes[MAX_SIM_NODES];
        for(size_t n=0;n<count;++n){
            nodes[n].node=sims[n].id;
            nodes[n].records=storage[n];
            nodes[n].count=collect_records(&sims[n],storage[n],NRF_CS_CYCLE_MAX_RECORDS);
        }
        nrf_cs_scheduler_t replay;
        assert(nrf_cs_scheduler_init(&replay,&policy)==NRF_CS_OK);
        assert(nrf_cs_scheduler_start_cycle(&replay,ids,count)==NRF_CS_OK);
        assert(nrf_cs_cycle_replay(&replay,nodes,count)==0 && nrf_cs_scheduler_is_complete(&replay));
        for(size_t p=0;p<nrf_cs_scheduler_pair_count(&replay);++p){
            const nrf_cs_pair_result_t *pair=nrf_cs_scheduler_pair_at(&replay,p);
            assert(pair->state==NRF_CS_PAIR_VALID && pair->valid_samples==18U && !pair->single_direction);
        }
        printf("late full-cycle nodes=%u records=%u releases=%u overlaps=%u virtual_ms=%llu\n",
            (unsigned)count,records,run.releases_sent,run.overlaps,(unsigned long long)run.cycle_end);
    }
}

static void test_relay_hands_the_turn_on_without_waiting_for_the_slot(void)
{
    for (size_t count = 3U; count <= 5U; ++count) {
        nrf_cs_scheduler_t planner, replay;
        sim_node_t sims[MAX_SIM_NODES];
        relay_run_t run;

        relay_setup(sims, count, &planner);
        const uint32_t window = nrf_cs_cycle_window_ms(500U, 3U, 2U);
        const uint32_t run_ms = nrf_cs_cycle_run_ms((uint8_t)planner.execution_count, window);
        run_relay_cycle(sims, count, &planner, true, -1, -1, &run);
        for (size_t n = 0U; n < count; ++n) assert(sims[n].rt.relay);          /* the plan is a chain */

        /* Each execution is 3 attempts of 300 ms plus gaps: about 1.3 s instead of the 3.4 s slot. */
        assert(run.cycle_end < run_ms / 2U);
        assert(run.overlaps == 0U);
        assert(run.releases_sent == planner.execution_count && run.releases_dropped == 0U);
        for (size_t e = 1U; e < planner.execution_count; ++e) {
            /* The next execution starts after the previous one let go, one settle time later, and well before its slot. */
            assert(run.exec_first_start[e] >= run.exec_last_end[e - 1U] + NRF_CS_CYCLE_RELAY_SETTLE_MS);
            assert(run.exec_first_start[e] <= run.exec_last_end[e - 1U] + NRF_CS_CYCLE_RELAY_SETTLE_MS + 100U);
        }
        /* MAIN (node 0) is the last reflector: it completes after the last execution ended, and nobody completes before
         * the executions it takes part in are over. */
        const size_t last = planner.execution_count - 1U;
        assert(planner.executions[last].reflector == sims[0].id);
        assert(run.finished_at[0] >= run.exec_last_end[last]);
        for (size_t n = 0U; n < count; ++n) {
            assert(sims[n].rt.state == NRF_CS_CYCLE_STATE_COMPLETE);
            assert(run.finished_at[n] != 0U && run.finished_at[n] <= run.finished_at[0] + 100U);
            assert(sims[n].rt.record_count == 3U * (count - 1U));              /* 3 samples for each of its executions */
        }

        /* The ESP32 side: replay the records read back and get the same pairs as if it had driven every step itself. */
        static nrf_cs_cycle_record_t storage[MAX_SIM_NODES][NRF_CS_CYCLE_MAX_RECORDS];
        nrf_cs_cycle_node_records_t nodes[MAX_SIM_NODES];
        for (size_t n = 0U; n < count; ++n) {
            nodes[n].node = sims[n].id;
            nodes[n].records = storage[n];
            nodes[n].count = collect_records(&sims[n], storage[n], NRF_CS_CYCLE_MAX_RECORDS);
            assert(nodes[n].count == 3U * (count - 1U));
        }
        assert(nrf_cs_scheduler_init(&replay, &planner.policy) == NRF_CS_OK);
        assert(nrf_cs_scheduler_start_cycle(&replay, (const nrf_cs_node_id_t[]){0U, 1U, 2U, 3U, 4U}, count) == NRF_CS_OK);
        assert(nrf_cs_cycle_replay(&replay, nodes, count) == 0);
        assert(nrf_cs_scheduler_is_complete(&replay));
        for (size_t p = 0U; p < nrf_cs_scheduler_pair_count(&replay); ++p) {
            const nrf_cs_pair_result_t *pair = nrf_cs_scheduler_pair_at(&replay, p);
            assert(pair->state == NRF_CS_PAIR_VALID && pair->valid_samples == 6U && !pair->single_direction);
        }
    }
}

/* Without any release (a lost message, an old node) the cycle runs on the slots exactly as before. */
static void test_relay_without_releases_falls_back_to_the_time_slots(void)
{
    nrf_cs_scheduler_t planner;
    sim_node_t sims[MAX_SIM_NODES];
    relay_run_t run;

    relay_setup(sims, 4U, &planner);
    const uint32_t window = nrf_cs_cycle_window_ms(500U, 3U, 2U);
    const uint32_t run_ms = nrf_cs_cycle_run_ms((uint8_t)planner.execution_count, window);
    run_relay_cycle(sims, 4U, &planner, false, -1, -1, &run);

    assert(run.overlaps == 0U && run.releases_sent == 0U);
    assert(run.cycle_end >= run_ms);                                           /* nothing came early */
    for (size_t e = 0U; e < planner.execution_count; ++e) {
        const uint64_t slot = 1000U + (uint64_t)e * window;
        assert(run.exec_first_start[e] >= slot + NRF_CS_CYCLE_GO_SKEW_MS);     /* never ahead of its slot */
        assert(run.exec_first_start[e] <= slot + NRF_CS_CYCLE_GO_SKEW_MS + 200U + 20U * 4U);
    }
    for (size_t n = 0U; n < 4U; ++n) {
        assert(sims[n].rt.state == NRF_CS_CYCLE_STATE_COMPLETE && sims[n].rt.record_count == 9U);
    }
}

/* One lost release: the chain stalls until the slot of the next execution, then runs on early again. */
static void test_a_lost_release_costs_only_the_wait_for_one_slot(void)
{
    nrf_cs_scheduler_t planner;
    sim_node_t sims[MAX_SIM_NODES];
    relay_run_t run;
    const int lost = 3;

    relay_setup(sims, 4U, &planner);
    const uint32_t window = nrf_cs_cycle_window_ms(500U, 3U, 2U);
    const uint32_t run_ms = nrf_cs_cycle_run_ms((uint8_t)planner.execution_count, window);
    run_relay_cycle(sims, 4U, &planner, true, lost, -1, &run);

    assert(run.overlaps == 0U && run.releases_dropped == 1U);
    const uint64_t slot = 1000U + (uint64_t)(lost + 1) * window + NRF_CS_CYCLE_GO_SKEW_MS;
    assert(run.exec_first_start[lost + 1] >= slot);                            /* waited for its slot ... */
    assert(run.exec_first_start[lost + 1] <= slot + 200U);
    assert(run.exec_first_start[lost + 2] <= run.exec_last_end[lost + 1] + NRF_CS_CYCLE_RELAY_SETTLE_MS + 100U);   /* ... then early */
    assert(run.cycle_end < run_ms);                                            /* still faster than all slots */
    for (size_t n = 0U; n < 4U; ++n) assert(sims[n].rt.state == NRF_CS_CYCLE_STATE_COMPLETE && sims[n].rt.record_count == 9U);
}

static void production_relay_setup(sim_node_t *sims, size_t count, nrf_cs_scheduler_t *planner)
{
    static const nrf_cs_node_id_t ids[] = {0U, 1U, 2U, 3U, 4U};
    const nrf_cs_policy_t policy = {
        .pair_timeout_ms = 2400U, .max_attempts = 2U, .min_confidence = 500U, .samples_per_pair = 9U,
        .full_rotation = true, .relay_order = true, .require_both_directions = true,
    };

    g_now = 1000U;
    assert(nrf_cs_scheduler_init(planner, &policy) == NRF_CS_OK);
    assert(nrf_cs_scheduler_start_cycle(planner, ids, count) == NRF_CS_OK);
    for (size_t n = 0U; n < count; ++n) init_sim(&sims[n], ids[n]);
    assert(send_plan(sims, count, planner, 10U) == planner->execution_count);
}

/*
 * A failed last attempt (the peer dropped the link during pairing) cannot carry the release reason. Measured on a
 * 4-node cycle: each such execution cost the next node a full 25.8 s slot wait instead of ~0.5 s. The reflector now
 * infers the end from the silence of its incoming link.
 */
static void test_a_release_that_cannot_be_sent_is_inferred_from_silence(void)
{
    const int lost = 3;
    relay_run_t slot_run = {0}, silent_run = {0};
    uint32_t records[2][MAX_SIM_NODES] = {{0U}};

    for (unsigned infer = 0U; infer < 2U; ++infer) {
        nrf_cs_scheduler_t planner;
        sim_node_t sims[MAX_SIM_NODES];
        production_relay_setup(sims, 4U, &planner);
        g_infer_silence = infer != 0U;
        run_relay_cycle(sims, 4U, &planner, true, lost, -1, infer != 0U ? &silent_run : &slot_run);
        g_infer_silence = false;
        for (size_t n = 0U; n < 4U; ++n) {
            assert(sims[n].rt.state == NRF_CS_CYCLE_STATE_COMPLETE);
            records[infer][n] = sims[n].rt.record_count;
        }
    }
    const uint32_t window = nrf_cs_cycle_window_ms(2400U, 9U, 2U);
    const uint32_t limit = nrf_cs_cycle_silence_ms(2400U);
    printf("silence: slot start %llu, silent start %llu, last end %llu, limit %u, cycle %llu -> %llu\n",
        (unsigned long long)slot_run.exec_first_start[lost + 1], (unsigned long long)silent_run.exec_first_start[lost + 1],
        (unsigned long long)silent_run.exec_last_end[lost], limit,
        (unsigned long long)slot_run.cycle_end, (unsigned long long)silent_run.cycle_end);
    fflush(stdout);
    assert(slot_run.overlaps == 0U && silent_run.overlaps == 0U && silent_run.releases_dropped == 1U);
    /* control: without inference the next node waits for its slot */
    assert(slot_run.exec_first_start[lost + 1] >= 1000U + (uint64_t)(lost + 1) * window + NRF_CS_CYCLE_GO_SKEW_MS);
    /* with inference it starts once the link has been silent for the limit, not earlier and not much later */
    assert(silent_run.exec_first_start[lost + 1] >= silent_run.exec_last_end[lost] + limit);
    assert(silent_run.exec_first_start[lost + 1] <=
           silent_run.exec_last_end[lost] + limit + NRF_CS_CYCLE_RELAY_SETTLE_MS + 100U);
    assert(silent_run.cycle_end + window / 2U < slot_run.cycle_end);
    for (size_t n = 0U; n < 4U; ++n) assert(records[0][n] == records[1][n]);
}

/* Without any release the whole chain hands over by silence; healthy releases are not disturbed by the inference. */
static void test_silence_inference_never_starts_a_node_into_a_running_execution(void)
{
    for (unsigned mode = 0U; mode < 3U; ++mode) {      /* 0: all releases, 1: none, 2: one lost */
        for (size_t count = 3U; count <= 5U; ++count) {
            nrf_cs_scheduler_t planner;
            sim_node_t sims[MAX_SIM_NODES];
            relay_run_t plain = {0}, inferred = {0};
            for (unsigned infer = 0U; infer < 2U; ++infer) {
                production_relay_setup(sims, count, &planner);
                g_infer_silence = infer != 0U;
                run_relay_cycle(sims, count, &planner, mode != 1U, mode == 2U ? 2 : -1, -1, infer != 0U ? &inferred : &plain);
                g_infer_silence = false;
                for (size_t n = 0U; n < count; ++n) assert(sims[n].rt.state == NRF_CS_CYCLE_STATE_COMPLETE);
            }
            const uint32_t limit = nrf_cs_cycle_silence_ms(2400U);
            assert(inferred.overlaps == 0U);
            for (size_t e = 1U; e < planner.execution_count; ++e) {
                assert(inferred.exec_first_start[e] > inferred.exec_last_end[e - 1U]);   /* never into a running one */
                if (mode == 0U) assert(inferred.exec_first_start[e] == plain.exec_first_start[e]);
                if (mode == 1U) assert(inferred.exec_first_start[e] >= inferred.exec_last_end[e - 1U] + limit);
            }
            assert(inferred.cycle_end <= plain.cycle_end);
            if (mode == 1U) assert(inferred.cycle_end < plain.cycle_end);
        }
    }
}

static void test_single_expired_disconnect_never_advances_another_duty(void)
{
    for (nrf_cs_node_id_t node = 2; node <= 4; node += 2) {
        nrf_cs_scheduler_t planner;
        sim_node_t sims[MAX_SIM_NODES];
        production_relay_setup(sims, 5U, &planner);
        nrf_cs_cycle_runtime_t *rt = &sims[node_index_of(sims, 5U, node)].rt;
        const nrf_cs_cycle_go_t go = {.request_id=77, .cycle_id=planner.cycle_id, .total_timeout_ms=600000};
        assert(nrf_cs_cycle_runtime_go(rt, &go) == 0);
        const unsigned first = node == 2 ? 2 : 6;
        const unsigned next = node == 2 ? 8 : 12;
        assert(rt->steps[first].reflector == node && rt->steps[next].reflector == node);
        g_now = rt->t0_ms + first * rt->window_ms;
        nrf_cs_cycle_runtime_tick(rt);
        /* The disconnect worker is held while the slot for our reply expires. */
        g_now += 2U * rt->window_ms;
        nrf_cs_cycle_runtime_tick(rt);
        assert(rt->window == first + 2 && rt->released_mask == 0);
        nrf_cs_cycle_runtime_peer_released(rt);
        nrf_cs_cycle_runtime_tick(rt);
        g_now += NRF_CS_CYCLE_RELAY_SETTLE_MS;
        nrf_cs_cycle_runtime_tick(rt);
        assert(!(rt->released_mask & (1U << next)) && rt->window == first + 2);
        nrf_cs_step_t step;
        assert(!nrf_cs_cycle_runtime_take_start(rt, &step));
        g_now = rt->t0_ms + (next + 1) * rt->window_ms + NRF_CS_CYCLE_GO_SKEW_MS;
        nrf_cs_cycle_runtime_tick(rt);
        assert(nrf_cs_cycle_runtime_take_start(rt, &step) && rt->window == next + 1);
    }
}

static void test_silence_releases_only_a_duty_whose_link_was_seen_after_the_last_release(void)
{
    nrf_cs_scheduler_t planner;
    sim_node_t sims[MAX_SIM_NODES];
    production_relay_setup(sims, 3U, &planner);
    sim_node_t *sim = &sims[node_index_of(sims, 3U, planner.executions[0].reflector)];
    const nrf_cs_cycle_go_t go = {.request_id = 77U, .cycle_id = planner.cycle_id, .total_timeout_ms = 600000U};
    const uint32_t limit = nrf_cs_cycle_silence_ms(2400U);
    nrf_cs_cycle_runtime_t idle = sim->rt;

    nrf_cs_cycle_runtime_peer_silent(&idle, limit + 1000U);                 /* no cycle yet */
    assert(idle.released_mask == 0U);
    assert(nrf_cs_cycle_runtime_go(&sim->rt, &go) == 0);
    g_now = sim->rt.t0_ms + 10000U;
    nrf_cs_cycle_runtime_tick(&sim->rt);

    nrf_cs_cycle_runtime_t probe = sim->rt;
    nrf_cs_cycle_runtime_peer_silent(&probe, limit - 1U);                   /* one millisecond short */
    assert(probe.released_mask == 0U);
    probe = sim->rt;
    nrf_cs_cycle_runtime_peer_silent(&probe, 10000U);                       /* activity at GO: before any duty began */
    assert(probe.released_mask == 0U);
    probe = sim->rt;
    nrf_cs_cycle_runtime_peer_silent(&probe, 10001U + 1000000U);            /* idle longer than the cycle has run */
    assert(probe.released_mask == 0U);
    probe = sim->rt;
    nrf_cs_cycle_runtime_peer_silent(&probe, limit);                        /* exactly the limit */
    assert(probe.released_mask == 1U);

    nrf_cs_cycle_runtime_peer_silent(&sim->rt, 9999U);
    assert(sim->rt.released_mask == 1U);
    nrf_cs_cycle_runtime_peer_silent(&sim->rt, 9999U);                      /* the same old link must not release the next duty */
    assert(sim->rt.released_mask == 1U);
    nrf_cs_cycle_runtime_peer_silent(&sim->rt, 5000U);                      /* seen before the release: still no */
    assert(sim->rt.released_mask == 1U);
    g_now += 20000U;
    nrf_cs_cycle_runtime_peer_silent(&sim->rt, 5000U);                      /* a link seen after the release does */
    assert(sim->rt.released_mask != 1U && (sim->rt.released_mask & 1U) != 0U);
}

/* would_finish() must never promise an end that does not come: a released node would start into a running execution. */
static void test_would_finish_is_never_wrong_about_the_end(void)
{
    uint32_t seed = 12345U;
    for (unsigned trial = 0U; trial < 400U; ++trial) {
        nrf_cs_scheduler_t planner;
        sim_node_t sims[MAX_SIM_NODES];

        relay_setup(sims, 3U, &planner);
        for (size_t n = 0U; n < 3U; ++n) sims[n].latency_ms = 100U + (seed >> 24U) % 5U * 100U;
        const nrf_cs_cycle_go_t go = {.request_id = 7U, .cycle_id = planner.cycle_id,
            .total_timeout_ms = 600000U};
        for (size_t n = 0U; n < 3U; ++n) assert(nrf_cs_cycle_runtime_go(&sims[n].rt, &go) == 0);
        /* One node, attempt after attempt with random outcomes: whenever the prediction says "final", no further attempt
         * may be handed out for this window. */
        sim_node_t *sim = &sims[0];
        unsigned finals = 0U;
        for (unsigned step = 0U; step < 400U && sim->rt.state == NRF_CS_CYCLE_STATE_RUNNING; ++step) {
            nrf_cs_step_t s;
            g_now += 25U;
            nrf_cs_cycle_runtime_tick(&sim->rt);
            if (!nrf_cs_cycle_runtime_take_start(&sim->rt, &s)) continue;
            nrf_cs_cycle_runtime_start_result(&sim->rt, &s, 0);
            seed = seed * 1664525U + 1013904223U;
            nrf_cs_measurement_t m = {.outcome = NRF_CS_OUTCOME_SUCCESS, .distance_mm = 1000, .confidence = 900U};
            const unsigned roll = (seed >> 16U) % 10U;
            if (roll < 3U) m = (nrf_cs_measurement_t){.outcome = NRF_CS_OUTCOME_TRANSPORT_ERROR};
            else if (roll < 4U) m.confidence = 100U;                           /* below min_confidence: a failure */
            const uint8_t window = sim->rt.window;
            const bool final = nrf_cs_cycle_runtime_would_finish(&sim->rt, &m);
            g_now += 300U;
            assert(nrf_cs_cycle_runtime_step_done(&sim->rt, &s, &m) == 0);
            if (final) {
                ++finals;
                for (unsigned wait = 0U; wait < 200U; ++wait) {                 /* the rest of this window */
                    g_now += 25U;
                    nrf_cs_cycle_runtime_tick(&sim->rt);
                    if (sim->rt.window != window || sim->rt.state != NRF_CS_CYCLE_STATE_RUNNING) break;
                    assert(!nrf_cs_cycle_runtime_take_start(&sim->rt, &s));
                }
            }
        }
        (void)finals;
    }
}

static void test_release_is_ignored_when_it_means_nothing(void)
{
    nrf_cs_scheduler_t planner;
    sim_node_t sims[MAX_SIM_NODES];
    nrf_cs_policy_t pairwise = {.pair_timeout_ms = 500U, .max_attempts = 2U, .min_confidence = 500U, .samples_per_pair = 3U,
        .full_rotation = true};
    static const nrf_cs_node_id_t ids[] = {0U, 1U, 2U};

    relay_setup(sims, 3U, &planner);
    nrf_cs_cycle_runtime_peer_released(&sims[0].rt);                          /* no cycle is running yet */
    assert(sims[0].rt.released_mask == 0U);
    nrf_cs_cycle_runtime_peer_released(NULL);
    assert(!nrf_cs_cycle_runtime_would_finish(&sims[0].rt, &(nrf_cs_measurement_t){0}));  /* no attempt in progress */
    assert(!nrf_cs_cycle_runtime_would_finish(NULL, &(nrf_cs_measurement_t){0}));

    /* A pair-by-pair plan is not a chain: a release changes nothing and the cycle only ends with the last slot. */
    assert(nrf_cs_scheduler_init(&planner, &pairwise) == NRF_CS_OK);
    assert(nrf_cs_scheduler_start_cycle(&planner, ids, 3U) == NRF_CS_OK);
    g_now = 1000U;
    for (size_t n = 0U; n < 3U; ++n) init_sim(&sims[n], ids[n]);
    assert(send_plan(sims, 3U, &planner, 10U) == planner.execution_count);
    const nrf_cs_cycle_go_t go = {.request_id = 7U, .cycle_id = planner.cycle_id, .total_timeout_ms = 600000U};
    assert(nrf_cs_cycle_runtime_go(&sims[1].rt, &go) == 0);
    assert(!sims[1].rt.relay);
    nrf_cs_cycle_runtime_peer_released(&sims[1].rt);
    assert(sims[1].rt.released_mask == 0U);
}

/* Low-confidence PBR stays in the attempt record but cannot satisfy the 500 gate. */
static void test_unchecked_pbr_is_recorded_and_retried(void)
{
    sim_node_t sim;
    nrf_cs_cycle_plan_t plan = {
        .request_id = 1U, .cycle_id = 4U, .membership_generation = 1U, .pair_timeout_ms = 500U,
        .max_attempts = 2U, .samples_per_pair = 1U, .min_confidence = 500U, .full_rotation = true,
        .step_count = 2U, .node_count = 2U, .self_node = 0U,
    };
    nrf_cs_cycle_plan_steps_t chunk = {.request_id = 2U, .cycle_id = 4U, .first_step = 0U, .step_count = 2U};
    const uint32_t window = nrf_cs_cycle_window_ms(500U, 1U, 2U);
    const nrf_cs_cycle_go_t go = {.request_id = 3U, .cycle_id = 4U, .total_timeout_ms = window * 2U + NRF_CS_CYCLE_TOTAL_MARGIN_MS};
    g_now = 300000U;
    init_sim(&sim, 0U);
    chunk.steps[0] = (nrf_cs_cycle_step_t){.initiator = 0U, .reflector = 1U};
    chunk.steps[1] = (nrf_cs_cycle_step_t){.initiator = 1U, .reflector = 0U};
    assert(nrf_cs_cycle_runtime_accept_plan(&sim.rt, 0U, &plan) == 0);
    assert(nrf_cs_cycle_runtime_accept_steps(&sim.rt, &chunk) == 0);
    assert(nrf_cs_cycle_runtime_go(&sim.rt, &go) == 0);
    g_now += NRF_CS_CYCLE_GO_SKEW_MS;
    sim_tick(&sim);
    assert(sim.active);
    const nrf_cs_measurement_t unchecked = {.outcome = NRF_CS_OUTCOME_SUCCESS, .distance_mm = 9369, .confidence = 400};
    sim.active = false;
    assert(nrf_cs_cycle_runtime_step_done(&sim.rt, &sim.step, &unchecked) == 0);
    assert(sim.rt.successes == 0U && !sim.rt.execution_done && sim.rt.record_count == 1U);
    assert(sim.rt.records[0].distance_mm == 9369 && sim.rt.records[0].confidence == 400U);
    nrf_cs_cycle_result_t page = {.request_id = 8U, .cycle_id = 4U, .page = 0U, .page_count = 1U,
                                  .record_total = 1U, .record_count = 1U};
    nrf_cs_cycle_result_t decoded;
    uint8_t frame[NRF_CS_CYCLE_RESULT_LENGTH];
    page.records[0] = sim.rt.records[0];
    assert(nrf_cs_cycle_encode_result(&page, frame) == 0);
    assert(nrf_cs_cycle_decode_result(frame, sizeof(frame), &decoded) == 0);
    assert(decoded.records[0].distance_mm == 9369 && decoded.records[0].confidence == 400U);
}

static void test_foreign_completion_cannot_close_current_direction(void)
{
    const nrf_cs_node_id_t ids[] = {0U, 1U, 2U, 3U, 4U};
    const nrf_cs_policy_t policy = {.pair_timeout_ms=2400U, .max_attempts=2U, .min_confidence=500U,
        .samples_per_pair=9U, .full_rotation=true, .relay_order=true, .require_both_directions=true};
    nrf_cs_scheduler_t planner;
    sim_node_t sim;
    g_now = 100U;
    init_sim(&sim, 0U);
    assert(nrf_cs_scheduler_init(&planner, &policy) == NRF_CS_OK);
    assert(nrf_cs_scheduler_start_cycle(&planner, ids, 5U) == NRF_CS_OK);
    (void)send_plan(&sim, 1U, &planner, 1U);
    const nrf_cs_cycle_go_t go = {.request_id=900U, .cycle_id=planner.cycle_id, .total_timeout_ms=600000U};
    assert(nrf_cs_cycle_runtime_go(&sim.rt, &go) == 0);
    g_now += NRF_CS_CYCLE_GO_SKEW_MS;
    sim_tick(&sim);
    assert(sim.active);
    const nrf_cs_measurement_t good = {.outcome=NRF_CS_OUTCOME_SUCCESS, .distance_mm=1234, .confidence=900U};
    for (unsigned field = 0; field < 7; ++field) {
        nrf_cs_step_t other = sim.step;
        switch (field) {
        case 0: ++other.membership_generation; break;
        case 1: other.reflector = other.reflector == 4U ? 3U : 4U; break;
        case 2: other.initiator = other.reflector == 1U ? 2U : 1U; break;
        case 3: ++other.pair_index; break;
        case 4: ++other.attempt_number; break;
        case 5: ++other.cycle_id; break;
        case 6: ++other.attempt_id; break;
        }
        nrf_cs_cycle_runtime_start_result(&sim.rt, &other, -1);
        assert(sim.rt.attempt_active && !sim.rt.record_count);
        nrf_cs_cycle_runtime_start_result(&sim.rt, &other, 1);
        assert(sim.rt.attempt_active && !sim.rt.record_count);
        assert(nrf_cs_cycle_runtime_step_done(&sim.rt, &other, &good) == -1);
        assert(sim.rt.attempt_active && !sim.rt.record_count && !sim.rt.successes);
    }
    assert(nrf_cs_cycle_runtime_step_done(&sim.rt, &sim.step, &good) == 0);
    assert(nrf_cs_cycle_runtime_step_done(&sim.rt, &sim.step, &good) == -1);
    assert(sim.rt.record_count == 1U && sim.rt.successes == 1U);
}

static void test_terminal_records_survive_until_global_collection_deadline(void)
{
    const nrf_cs_node_id_t ids[] = {0U, 1U, 2U, 3U, 4U};
    const nrf_cs_policy_t policy = {.pair_timeout_ms=2400U,.max_attempts=2U,.min_confidence=500U,
        .samples_per_pair=9U,.full_rotation=true,.relay_order=true,.require_both_directions=true};
    for (unsigned late = 0U; late < 2U; ++late) {
        nrf_cs_scheduler_t planner;
        sim_node_t sim;
        g_now = (uint64_t)UINT32_MAX - 1000U;
        init_sim(&sim, 0U);
        assert(nrf_cs_scheduler_init(&planner, &policy) == NRF_CS_OK);
        assert(nrf_cs_scheduler_start_cycle(&planner, ids, 5U) == NRF_CS_OK);
        (void)send_plan(&sim, 1U, &planner, 1U);
        const nrf_cs_cycle_go_t go = {.request_id=900U,.cycle_id=planner.cycle_id,.total_timeout_ms=600000U};
        assert(nrf_cs_cycle_runtime_go(&sim.rt, &go) == 0);
        const uint64_t global_end = sim.rt.t0_ms + sim.rt.run_ms;
        g_now += NRF_CS_CYCLE_GO_SKEW_MS;
        sim_tick(&sim);
        assert(sim.active);
        sim.active = false;
        const nrf_cs_step_t old_step = sim.step;
        const nrf_cs_measurement_t measurement = {.outcome=NRF_CS_OUTCOME_SUCCESS,.distance_mm=1234,.confidence=900U};
        assert(nrf_cs_cycle_runtime_step_done(&sim.rt, &sim.step, &measurement) == 0);
        if (late) g_now = global_end + 100U;
        nrf_cs_cycle_runtime_abort(&sim.rt, NRF_CS_CYCLE_FAILURE_ABORTED);
        const uint64_t finished = sim.rt.finished_ms;
        const uint64_t hold_from = finished > global_end ? finished : global_end;
        if (!late) {
            g_now = finished + NRF_CS_CYCLE_REPLY_HOLD_MS;
            nrf_cs_cycle_runtime_tick(&sim.rt);
            assert(nrf_cs_cycle_runtime_reply_active(&sim.rt));
        }
        g_now = hold_from + NRF_CS_CYCLE_REPLY_HOLD_MS - 1U;
        nrf_cs_cycle_runtime_tick(&sim.rt);
        nrf_cs_cycle_result_t page;
        assert(nrf_cs_cycle_runtime_result_page(&sim.rt, 1000U, 0U, &page) == 0);
        assert(page.record_total == 1U && page.records[0].distance_mm == 1234);
        ++g_now;
        nrf_cs_cycle_runtime_tick(&sim.rt);
        assert(!nrf_cs_cycle_runtime_reply_active(&sim.rt) && sim.rt.record_count == 0U);
        assert(nrf_cs_cycle_runtime_result_page(&sim.rt, 1001U, 0U, &page) == -1);
        assert(nrf_cs_cycle_runtime_step_done(&sim.rt, &sim.step, &measurement) == -1);
        assert(nrf_cs_scheduler_abort_cycle(&planner, NRF_CS_FAILURE_TRANSPORT) == NRF_CS_OK);
        assert(nrf_cs_scheduler_start_cycle(&planner, ids, 5U) == NRF_CS_OK);
        (void)send_plan(&sim, 1U, &planner, 2000U);
        const nrf_cs_cycle_go_t next_go = {.request_id=2001U,.cycle_id=planner.cycle_id,.total_timeout_ms=600000U};
        assert(nrf_cs_cycle_runtime_go(&sim.rt, &next_go) == 0);
        g_now += NRF_CS_CYCLE_GO_SKEW_MS;
        sim_tick(&sim);
        assert(sim.active && sim.step.attempt_id > old_step.attempt_id);
        assert(nrf_cs_cycle_runtime_step_done(&sim.rt, &old_step, &measurement) == -1);
        assert(sim.rt.record_count == 0U);
        nrf_cs_cycle_runtime_release(&sim.rt);
        assert(!sim.active && !nrf_cs_cycle_runtime_reply_active(&sim.rt));
    }
}

/*
 * The converse of test_would_finish_is_never_wrong_about_the_end. The firmware asks would_finish() when the disconnect
 * starts (op_cleanup), but the attempt is only finished once the disconnect has completed. Whenever the prediction says
 * "more attempts follow" the initiator disconnects with an ordinary reason; if no further attempt then fits in the window,
 * the release (NRF_CS_CYCLE_RELEASE_REASON) is never sent and the reflector misses its turn.
 */
static void test_not_final_prediction_is_followed_by_another_attempt(bool production)
{
    static const unsigned cleanup_ms[] = {0U, 25U, 75U, 150U, 300U};
    unsigned missed = 0U, checked = 0U, missed_by[5] = {0U};
    for (size_t c = 0U; c < sizeof(cleanup_ms) / sizeof(cleanup_ms[0]); ++c) {
        uint32_t seed = 777U + (uint32_t)c;
        for (unsigned trial = 0U; trial < 200U; ++trial) {
            nrf_cs_scheduler_t planner;
            sim_node_t sims[MAX_SIM_NODES];
            if (production) production_relay_setup(sims, 3U, &planner); else relay_setup(sims, 3U, &planner);
            const nrf_cs_cycle_go_t go = {.request_id = 7U, .cycle_id = planner.cycle_id, .total_timeout_ms = 600000U};
            sim_node_t *sim = &sims[0];
            assert(nrf_cs_cycle_runtime_go(&sim->rt, &go) == 0);
            for (unsigned step = 0U; step < 6000U && sim->rt.state == NRF_CS_CYCLE_STATE_RUNNING; ++step) {
                nrf_cs_step_t s;
                g_now += 25U;
                nrf_cs_cycle_runtime_tick(&sim->rt);
                if (!nrf_cs_cycle_runtime_take_start(&sim->rt, &s)) continue;
                nrf_cs_cycle_runtime_start_result(&sim->rt, &s, 0);
                seed = seed * 1664525U + 1013904223U;
                nrf_cs_measurement_t m = {.outcome = NRF_CS_OUTCOME_SUCCESS, .distance_mm = 1000, .confidence = 900U};
                const unsigned roll = (seed >> 16U) % 10U;
                if (roll < 3U) m = (nrf_cs_measurement_t){.outcome = NRF_CS_OUTCOME_TRANSPORT_ERROR};
                else if (roll < 4U) m.confidence = 100U;
                /* attempt duration up to the full pair timeout */
                g_now += production ? 1500U + ((seed >> 8U) % 10U) * 100U : 100U + ((seed >> 8U) % 5U) * 100U;
                const uint8_t window = sim->rt.window;
                const bool final = nrf_cs_cycle_runtime_would_finish(&sim->rt, &m);   /* op_cleanup: disconnect starts */
                g_now += cleanup_ms[c];                                                /* LL terminate round trip */
                if (nrf_cs_cycle_runtime_step_done(&sim->rt, &s, &m) != 0 || final) continue;
                ++checked;
                const unsigned done_attempts = sim->rt.attempts, done_successes = sim->rt.successes;
                const uint64_t room = sim->rt.window_deadline_ms - g_now;
                bool another = false;
                for (unsigned wait = 0U; wait < 400U; ++wait) {
                    g_now += 25U;
                    nrf_cs_cycle_runtime_tick(&sim->rt);
                    if (sim->rt.window != window || sim->rt.state != NRF_CS_CYCLE_STATE_RUNNING) break;
                    if (sim->rt.attempt_active || sim->rt.start_pending) { another = true; break; }
                }
                if (!another) {
                    if (missed == 0U) {
                        printf("missed release: cleanup=%u ms window=%u attempts=%u successes=%u room_after_cleanup=%llu ms\n",
                            cleanup_ms[c], (unsigned)window, done_attempts, done_successes, (unsigned long long)room);
                    }
                    ++missed;
                    ++missed_by[c];
                }
            }
        }
    }
    printf("%s: not-final predictions checked=%u without a following attempt=%u (cleanup 0/25/75/150/300 ms: %u/%u/%u/%u/%u)\n",
        production ? "production policy 2400 ms/9 samples" : "test policy 500 ms/3 samples", checked, missed, missed_by[0], missed_by[1], missed_by[2], missed_by[3], missed_by[4]);
    fflush(stdout);
    g_red_failures += missed != 0U;
}

/*
 * A release that never came (the initiator's last attempt was cut at its window end, so the disconnect could not carry
 * the reason) leaves that reflector duty open. If this node's own execution then fails every attempt, the duty stays
 * open, and the next genuine release is credited to it instead of to the duty it belongs to: the next turn waits for
 * its slot.
 */
static void test_stale_duty_does_not_steal_a_later_release(void)
{
    nrf_cs_scheduler_t planner;
    sim_node_t sims[MAX_SIM_NODES];
    production_relay_setup(sims, 3U, &planner);
    const nrf_cs_node_id_t b_id = planner.executions[0].reflector;
    sim_node_t *b = &sims[node_index_of(sims, 3U, b_id)];
    const nrf_cs_cycle_go_t go = {.request_id = 5U, .cycle_id = planner.cycle_id, .total_timeout_ms = 600000U};
    assert(nrf_cs_cycle_runtime_go(&b->rt, &go) == 0);
    const uint32_t w = b->rt.window_ms;
    const uint64_t t0 = b->rt.t0_ms;
    /* e = the next duty of B whose following execution is B's own, after B's first own execution (1). */
    int duty = -1;
    for (uint8_t e = 2U; e + 1U < b->rt.step_count; ++e) {
        if (b->rt.steps[e].reflector == b_id && b->rt.steps[e + 1U].initiator == b_id) { duty = e; break; }
    }
    assert(b->rt.steps[1].initiator == b_id && duty > 0);
    unsigned own_attempts = 0U;
    /* No release for execution 0. B runs execution 1 from its slot; every attempt fails. Then B waits as reflector. */
    while (g_now < t0 + (uint64_t)duty * w + 1000U) {
        nrf_cs_step_t step;
        nrf_cs_cycle_runtime_tick(&b->rt);
        if (nrf_cs_cycle_runtime_take_start(&b->rt, &step)) {
            nrf_cs_cycle_runtime_start_result(&b->rt, &step, 0);
            g_now += 1500U;
            const nrf_cs_measurement_t failed = {.outcome = NRF_CS_OUTCOME_TRANSPORT_ERROR};
            assert(nrf_cs_cycle_runtime_step_done(&b->rt, &step, &failed) == 0);
            ++own_attempts;
        }
        g_now += 25U;
    }
    assert(own_attempts == 2U && b->rt.window == (uint8_t)duty);
    /* The initiator of `duty` finishes after a few seconds and releases B. */
    g_now = t0 + (uint64_t)duty * w + 5000U;
    nrf_cs_cycle_runtime_peer_released(&b->rt);
    const uint64_t released_at = g_now;
    uint64_t started = 0U;
    while (started == 0U && g_now < t0 + (uint64_t)(duty + 2) * w) {
        nrf_cs_step_t step;
        nrf_cs_cycle_runtime_tick(&b->rt);
        if (nrf_cs_cycle_runtime_take_start(&b->rt, &step)) started = g_now;
        g_now += 25U;
    }
    const uint64_t slot = t0 + (uint64_t)(duty + 1) * w + NRF_CS_CYCLE_GO_SKEW_MS;
    printf("stale duty: release at +%llu ms, own turn started at +%llu ms (its slot +%llu ms), released_mask=0x%x\n",
        (unsigned long long)(released_at - t0), (unsigned long long)(started - t0), (unsigned long long)(slot - t0),
        (unsigned)b->rt.released_mask);
    fflush(stdout);
    if (!(started != 0U && started <= released_at + NRF_CS_CYCLE_RELAY_SETTLE_MS + 50U)) ++g_red_failures;
}

int main(void)
{
    test_not_final_prediction_is_followed_by_another_attempt(false);
    test_not_final_prediction_is_followed_by_another_attempt(true);
    test_stale_duty_does_not_steal_a_later_release();
    test_foreign_completion_cannot_close_current_direction();
    test_terminal_records_survive_until_global_collection_deadline();
    test_unchecked_pbr_is_recorded_and_retried();
    test_relay_hands_the_turn_on_without_waiting_for_the_slot();
    test_single_expired_disconnect_never_advances_another_duty();
    test_late_release_before_first_own_attempt_does_not_credit_future_duty();
    test_complete_matrix_survives_late_first_relay_release();
    test_relay_without_releases_falls_back_to_the_time_slots();
    test_a_lost_release_costs_only_the_wait_for_one_slot();
    test_a_release_that_cannot_be_sent_is_inferred_from_silence();
    test_silence_inference_never_starts_a_node_into_a_running_execution();
    test_silence_releases_only_a_duty_whose_link_was_seen_after_the_last_release();
    test_would_finish_is_never_wrong_about_the_end();
    test_release_is_ignored_when_it_means_nothing();
    test_late_success_cannot_escape_window_deadline();
    test_autonomous_cycle_matches_live_scheduler(3U);
    test_autonomous_cycle_matches_live_scheduler(4U);
    test_autonomous_cycle_matches_live_scheduler(5U);
    test_attempt_that_never_finishes_is_aborted_at_window_end();
    test_refused_attempts_are_failures_not_stalls();
    test_no_attempt_starts_without_room_in_the_window();
    test_busy_ble_side_delays_but_does_not_fail_an_attempt();
    test_plan_intake_rules();
    test_status_progress_and_result_page_limits();
    assert(g_red_failures == 0U);
    puts("nRF CS cycle runtime: PASS");
    return 0;
}

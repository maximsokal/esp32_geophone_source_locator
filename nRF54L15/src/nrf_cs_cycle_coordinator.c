#include "nrf_cs_cycle_coordinator.h"

#include <string.h>

#include "nrf_cs_cycle_runtime.h"
#include "nrf_upstream_protocol.h"

typedef struct {
    const nrf_cs_cycle_coordinator_ops_t *ops;
    const nrf_cs_scheduler_t *scheduler;
    nrf_cs_cycle_report_t *report;
    uint32_t request_id;
    uint32_t go_request[NRF_CS_MAX_NODES];
    uint8_t turn_nodes;
    uint32_t turn_wanted; /* bit e: execution e ended without telling e + 1 */
    uint8_t turn_sends[NRF_CS_CYCLE_MAX_STEPS];
    uint8_t last_progress;
    uint64_t advanced_ms[NRF_CS_MAX_NODES];
    uint8_t high_water[NRF_CS_MAX_NODES];
} coord_t;

static uint8_t normalized_samples(const nrf_cs_policy_t *policy)
{
    return policy->samples_per_pair == 0U ? 1U : policy->samples_per_pair;
}

uint32_t nrf_cs_cycle_coordinator_budget_ms(const nrf_cs_policy_t *policy, size_t execution_count, size_t node_count)
{
    if (policy == NULL || policy->max_attempts == 0U || policy->pair_timeout_ms > UINT16_MAX) return 0U;
    const uint32_t window = nrf_cs_cycle_window_ms(
        (uint16_t)policy->pair_timeout_ms, normalized_samples(policy), policy->max_attempts);
    return nrf_cs_cycle_run_ms((uint8_t)execution_count, window) + NRF_CS_CYCLE_TOTAL_MARGIN_MS +
        NRF_CS_COORD_COLLECT_GRACE_MS + (uint32_t)node_count * NRF_CS_COORD_NODE_OVERHEAD_MS;
}

static uint32_t next_request_id(coord_t *coord)
{
    ++coord->request_id;
    if (coord->request_id == 0U) coord->request_id = 1U;
    return coord->request_id;
}

static bool should_abort(const coord_t *coord)
{
    return coord->ops->should_abort != NULL && coord->ops->should_abort(coord->ops->context);
}

static void pause_ms(const coord_t *coord, uint32_t ms)
{
    coord->ops->sleep_ms(coord->ops->context, ms);
}

static uint64_t now_ms(const coord_t *coord)
{
    return coord->ops->now_ms(coord->ops->context);
}

static int write_with_retries(coord_t *coord, nrf_cs_node_id_t node, const uint8_t *frame, size_t length, unsigned tries)
{
    for (unsigned i = 0U; i < tries; ++i) {
        if (should_abort(coord)) return NRF_CS_COORD_ERR_ABORTED;
        if (coord->ops->write_node(coord->ops->context, node, frame, length) == 0) return 0;
        if (i + 1U < tries) pause_ms(coord, 20U);
    }
    return -1;
}

static size_t node_index(const nrf_cs_scheduler_t *scheduler, nrf_cs_node_id_t node)
{
    for (size_t i = 0U; i < scheduler->node_count; ++i) {
        if (scheduler->nodes[i] == node) return i;
    }
    return SIZE_MAX;
}

static bool node_initiates(const nrf_cs_scheduler_t *scheduler, nrf_cs_node_id_t node)
{
    for (size_t e = 0U; e < scheduler->execution_count; ++e) {
        if (scheduler->executions[e].initiator == node) return true;
    }
    return false;
}

/* ---- 1. plan ---- */

static int send_plan(coord_t *coord, nrf_cs_node_id_t node)
{
    const nrf_cs_scheduler_t *scheduler = coord->scheduler;
    const nrf_cs_policy_t *policy = &scheduler->policy;
    uint8_t frame[NRF_CS_CYCLE_PLAN_STEPS_LENGTH];
    nrf_cs_cycle_plan_t plan = {
        .request_id = next_request_id(coord),
        .cycle_id = scheduler->cycle_id,
        .membership_generation = (uint16_t)scheduler->cycle_membership_generation,
        .pair_timeout_ms = (uint16_t)policy->pair_timeout_ms,
        .max_attempts = policy->max_attempts,
        .samples_per_pair = normalized_samples(policy),
        .min_confidence = policy->min_confidence,
        .full_rotation = policy->full_rotation,
        .step_count = (uint8_t)scheduler->execution_count,
        .node_count = (uint8_t)scheduler->node_count,
        .self_node = node,
    };
    int rc;

    if (nrf_cs_cycle_encode_plan(&plan, frame) != 0) return -1;
    rc = write_with_retries(coord, node, frame, NRF_CS_CYCLE_PLAN_LENGTH, NRF_CS_COORD_WRITE_TRIES);
    if (rc != 0) return rc;

    for (size_t first = 0U; first < scheduler->execution_count; first += NRF_CS_CYCLE_STEPS_PER_CHUNK) {
        nrf_cs_cycle_plan_steps_t chunk;
        size_t count = scheduler->execution_count - first;
        if (count > NRF_CS_CYCLE_STEPS_PER_CHUNK) count = NRF_CS_CYCLE_STEPS_PER_CHUNK;
        memset(&chunk, 0, sizeof(chunk));
        chunk.request_id = next_request_id(coord);
        chunk.cycle_id = scheduler->cycle_id;
        chunk.first_step = (uint8_t)first;
        chunk.step_count = (uint8_t)count;
        for (size_t i = 0U; i < count; ++i) {
            chunk.steps[i].initiator = scheduler->executions[first + i].initiator;
            chunk.steps[i].reflector = scheduler->executions[first + i].reflector;
        }
        if (nrf_cs_cycle_encode_plan_steps(&chunk, frame) != 0) return -1;
        rc = write_with_retries(coord, node, frame, NRF_CS_CYCLE_PLAN_STEPS_LENGTH, NRF_CS_COORD_WRITE_TRIES);
        if (rc != 0) return rc;
    }
    return 0;
}

/* ---- 2. GO ---- */

static int send_go(coord_t *coord, nrf_cs_node_id_t node, uint32_t total_timeout_ms)
{
    uint8_t frame[NRF_CS_CYCLE_GO_LENGTH];
    const nrf_cs_cycle_go_t go = {
        .request_id = coord->request_id,
        .cycle_id = coord->scheduler->cycle_id,
        .total_timeout_ms = total_timeout_ms,
    };
    if (nrf_cs_cycle_encode_go(&go, frame) != 0) return -1;
    return write_with_retries(coord, node, frame, sizeof(frame), NRF_CS_COORD_GO_TRIES);
}

/* ---- 3. wait ---- */

static bool read_status(coord_t *coord, nrf_cs_node_id_t node, nrf_cs_cycle_status_t *status)
{
    uint8_t frame[NRF_CS_CYCLE_STATUS_LENGTH];
    if (coord->ops->read_node(coord->ops->context, node, frame, sizeof(frame)) != 0) return false;
    if (nrf_cs_cycle_decode_status(frame, sizeof(frame), status) != 0) return false;
    if (status->cycle_id != coord->scheduler->cycle_id) return false;
    /* STATUS has no node id. A delayed frame from another TCA port can
     * have the right cycle, count and CRC. Match the echoed GO as well. */
    const size_t i = node_index(coord->scheduler, node);
    return i != SIZE_MAX && coord->go_request[i] != 0U && status->request_id == coord->go_request[i];
}

static void report_window(coord_t *coord, const nrf_cs_cycle_status_t *status)
{
    /* Relay participants can lag each other. Only collection can report 100%. */
    if (coord->ops->progress && status->state == NRF_CS_CYCLE_STATE_RUNNING &&
        status->pairs_total == coord->scheduler->execution_count &&
        status->pairs_done > coord->last_progress && status->pairs_done < status->pairs_total) {
        coord->last_progress = status->pairs_done;
        coord->ops->progress(coord->ops->context, status->pairs_done, status->pairs_total);
    }
}

static void poll_main(coord_t *coord, nrf_cs_node_id_t main_node)
{
    nrf_cs_cycle_status_t status;
    ++coord->report->polls;
    if (!read_status(coord, main_node, &status)) return;
    coord->report->main_status_seen = true;
    coord->report->main_state = status.state;
    coord->report->main_failure = status.failure;
    if (status.state == NRF_CS_CYCLE_STATE_COMPLETE || status.state == NRF_CS_CYCLE_STATE_FAILED) {
        coord->report->main_complete = true;
    }
    report_window(coord, &status);
}

/*
 * A relay plan: consecutive executions chain and the last one ends at MAIN.
 * MAIN completion permits the collection preflight, but another initiator might still be running.
 * Any other plan keeps the rule that nothing is believed before the slots are over.
 */
static bool main_ends_the_cycle(const nrf_cs_scheduler_t *scheduler, nrf_cs_node_id_t main_node)
{
    if (scheduler->execution_count < 2U) return false;
    for (size_t e = 1U; e < scheduler->execution_count; ++e) {
        if (scheduler->executions[e].initiator != scheduler->executions[e - 1U].reflector) return false;
    }
    return scheduler->executions[scheduler->execution_count - 1U].reflector == main_node;
}

/* After MAIN settles, track each participant independently. A relay node
 * can jump ahead of its wall-clock slot then lose the next release. Give it
 * one complete execution budget since its last observed advance. A missed
 * poll or a regressing counter must never extend the budget. */
static bool relay_results_ready(coord_t *coord, nrf_cs_node_id_t main_node)
{
    nrf_cs_cycle_report_t *r = coord->report;
    const nrf_cs_scheduler_t *s = coord->scheduler;
    r->waiting_mask = r->stalled_mask = 0U;
    uint32_t longest = 0U;
    uint8_t running_mask = 0U;
    for (size_t i = 0U; i < s->node_count; ++i) {
        const nrf_cs_node_id_t node = s->nodes[i];
        if (node == main_node || !(r->go_mask & (1U << i))) continue;
        nrf_cs_cycle_status_t status;
        if (should_abort(coord)) return false;
        const bool readable = read_status(coord, node, &status) && status.pairs_total == s->execution_count;
        if (readable && (status.state == NRF_CS_CYCLE_STATE_COMPLETE || status.state == NRF_CS_CYCLE_STATE_FAILED))
            continue;
        const bool running = readable && status.state == NRF_CS_CYCLE_STATE_RUNNING &&
                             status.pairs_done < s->execution_count;
        const uint64_t now = now_ms(coord);
        if (running) running_mask |= (uint8_t)(1U << i);
        if (running) report_window(coord, &status);
        if (!coord->advanced_ms[i] || (running && status.pairs_done > coord->high_water[i])) {
            coord->advanced_ms[i] = now;
            if (running) coord->high_water[i] = status.pairs_done;
        }
        const uint32_t elapsed = (uint32_t)(now - coord->advanced_ms[i]);
        if (elapsed >= r->window_ms + NRF_CS_COORD_RELAY_SETTLE_MS) r->stalled_mask |= (uint8_t)(1U << i);
        if (!r->waiting_mask || elapsed > longest) {
            longest = elapsed;
            r->waiting_node = node;
            r->waiting_state = running ? status.state : UINT8_MAX;
            r->waiting_window = running ? status.pairs_done : UINT8_MAX;
        }
        r->waiting_mask |= (uint8_t)(1U << i);
    }
    /* Losing a BLE handoff can park both endpoints far ahead of the
     * clock. A full window without progress does not expire their future
     * slots. Keep the original bounded schedule while such an edge exists. */
    if (r->stalled_mask && r->waiting_mask == r->stalled_mask) {
        for (size_t e = 0; e < s->execution_count; ++e) {
            const size_t a = node_index(s, s->executions[e].initiator);
            const size_t b = node_index(s, s->executions[e].reflector);
            if (a < s->node_count && b < s->node_count && (running_mask & (1U << a)) &&
                (running_mask & (1U << b)) && e > coord->high_water[a] && e >= coord->high_water[b]) {
                r->stalled_mask = 0U;
                break;
            }
        }
    }
    if (r->waiting_mask && coord->ops->waiting) {
        const nrf_cs_execution_t *e = r->waiting_window < s->execution_count ? &s->executions[r->waiting_window] : NULL;
        coord->ops->waiting(coord->ops->context, r->waiting_node, r->waiting_window,
            e ? e->initiator : UINT8_MAX, e ? e->reflector : UINT8_MAX, longest,
            r->waiting_mask == r->stalled_mask ? "stalled" : e ? "running" : "unreadable");
    }
    return r->waiting_mask == r->stalled_mask;
}

/* Keep the original slot deadline as the fallback for incomplete or absent status. */
/* STATUS already checks the source port with its GO request id.
 * Bind the grant to the destination GO too, even if TCA selection is stale. */
static void note_missing_turn(coord_t *coord, nrf_cs_node_id_t source, const nrf_cs_cycle_status_t *st)
{
    const nrf_cs_scheduler_t *s = coord->scheduler;
    if (!st->pending_turn || !st->turn_supported || st->pending_turn >= s->execution_count ||
        (st->state != NRF_CS_CYCLE_STATE_RUNNING && st->state != NRF_CS_CYCLE_STATE_COMPLETE)) return;
    const uint8_t e = (uint8_t)(st->pending_turn - 1U);
    if (s->executions[e].initiator != source || s->executions[e + 1U].initiator != s->executions[e].reflector) return;
    coord->turn_wanted |= UINT32_C(1) << e;
}

/* A bus ACK does not prove the node accepted the frame (bad CRC is dropped
 * silently), and a noise burst can outlast one write. Send again on a later
 * poll until the target is seen in its window; a repeated grant is ignored. */
static void send_missing_turns(coord_t *coord)
{
    const nrf_cs_scheduler_t *s = coord->scheduler;
    for (uint8_t e = 0U; e + 1U < s->execution_count; ++e) {
        const uint32_t bit = UINT32_C(1) << e;
        if (!(coord->turn_wanted & bit) || coord->turn_sends[e] >= NRF_CS_COORD_TURN_SENDS) continue;
        const nrf_cs_node_id_t target = s->executions[e].reflector;
        const size_t i = node_index(s, target);
        if (i == SIZE_MAX || !(coord->turn_nodes & (1U << i))) continue;
        if (coord->turn_sends[e] && coord->report->last_window[i] > e) continue;
        if (should_abort(coord)) return;
        const nrf_cs_cycle_turn_t turn = {coord->go_request[i], s->cycle_id, e, s->executions[e].initiator};
        uint8_t frame[NRF_CS_CYCLE_TURN_LENGTH];
        ++coord->turn_sends[e];
        if (nrf_cs_cycle_encode_turn(&turn, frame) == 0 &&
            write_with_retries(coord, target, frame, sizeof(frame), NRF_CS_COORD_WRITE_TRIES) == 0) {
            coord->report->turn_written_mask |= bit;
            coord->report->turn_failed_mask &= ~bit;
        } else if (!(coord->report->turn_written_mask & bit)) {
            coord->report->turn_failed_mask |= bit;
        }
    }
}

/* Monitor only STATUS. Selecting a result page changes the TWIS reply until
 * the next write, so fetch samples only when handing control back to ESP. */
static int wait_monitored(coord_t *coord, nrf_cs_node_id_t main_node, uint64_t start, uint32_t run_ms)
{
    const nrf_cs_scheduler_t *s = coord->scheduler;
    const uint32_t all = (1U << s->execution_count) - 1U;
    /* Two full failed attempts plus two status periods. Uninstrumented
     * nodes (old firmware) must be given a full sampling window. */
    uint32_t idle_limit = 2U * s->policy.pair_timeout_ms + 2000U;
    uint64_t advanced = start;
    uint8_t counts[NRF_CS_MAX_NODES] = {0};
    uint32_t accepted = 0U;
    uint8_t finished = 0U;
    /* Silence caused by the bus is not a stall: a poll that hears nobody does
     * not age the progress. Bounded, so a dead bus still ends the wait. */
    uint32_t noise_left = coord->report->window_ms;
    uint64_t polled = start;
    while (now_ms(coord) < start + run_ms) {
        for (unsigned tick = 0; tick < 10U && now_ms(coord) < start + run_ms; ++tick) {
            if (should_abort(coord)) return NRF_CS_COORD_ERR_ABORTED;
            pause_ms(coord, 100U);
        }
        uint32_t measuring = 0U;
        bool heard = false;
        ++coord->report->polls;
        for (size_t i = 0; i < s->node_count; ++i) {
            const nrf_cs_node_id_t node = s->nodes[i];
            if (!node_initiates(s, node) || (finished & (1U << i))) continue;
            nrf_cs_cycle_status_t st;
            if (!read_status(coord, node, &st) ||
                st.pairs_total != s->execution_count) continue;
            heard = true;
            note_missing_turn(coord, node, &st);
            coord->report->last_window[i] = st.pairs_done;
            if (st.tracking) {
                coord->report->tracking_mask |= (uint8_t)(1U << i);
                coord->report->last_records[i] = st.records;
            }
            if (node == main_node) {
                coord->report->main_status_seen = true;
                coord->report->main_state = st.state;
                coord->report->main_failure = st.failure;
                coord->report->main_complete = st.state == NRF_CS_CYCLE_STATE_COMPLETE || st.state == NRF_CS_CYCLE_STATE_FAILED;
            }
            if (st.state == NRF_CS_CYCLE_STATE_COMPLETE || st.state == NRF_CS_CYCLE_STATE_FAILED ||
                (s->execution_count == 1U && st.finished_step)) finished |= (uint8_t)(1U << i);
            if (!st.tracking && idle_limit < coord->report->window_ms)
                idle_limit = coord->report->window_ms;
            if (st.records > counts[i]) {
                counts[i] = st.records;
                advanced = now_ms(coord);
            }
            for (size_t e = 0; e < s->execution_count; ++e) {
                if (s->executions[e].initiator != node) continue;
                accepted |= st.accepted_mask & (1U << e);
                if (st.measuring && st.pairs_done == e) measuring |= 1U << e;
            }
        }
        const uint64_t now = now_ms(coord);
        if (!heard) {
            const uint32_t blind = now - polled < noise_left ? (uint32_t)(now - polled) : noise_left;
            noise_left -= blind;
            advanced += blind;
        }
        polled = now;
        send_missing_turns(coord);
        coord->report->accepted_mask = accepted;
        coord->ops->directions(coord->ops->context, accepted, measuring);
        uint8_t pending = 0U;
        for (size_t i = 0; i < s->node_count; ++i)
            if (node_initiates(s, s->nodes[i]) && !(finished & (1U << i))) pending |= (uint8_t)(1U << i);
        if (!pending || accepted == all) return 0;
        if (now_ms(coord) - advanced >= idle_limit) return NRF_CS_COORD_PARTIAL;
    }
    return 0;
}

static int wait_for_cycle(coord_t *coord, nrf_cs_node_id_t main_node, uint64_t go_done_ms, uint32_t run_ms)
{
    const uint64_t run_end = go_done_ms + run_ms;
    const uint64_t deadline = run_end + NRF_CS_CYCLE_TOTAL_MARGIN_MS;
    const bool relay = main_ends_the_cycle(coord->scheduler, main_node);
    const uint32_t poll_period = relay ? NRF_CS_COORD_RELAY_POLL_MS : NRF_CS_COORD_POLL_PERIOD_MS;
    uint64_t next_poll = go_done_ms + poll_period;
    uint64_t main_complete_ms = 0U;

    for (;;) {
        uint64_t now = now_ms(coord);
        if (should_abort(coord)) return NRF_CS_COORD_ERR_ABORTED;
        if (now >= deadline || (coord->report->main_complete && now >= run_end)) return 0;
        if (relay && coord->report->main_complete && main_complete_ms != 0U &&
            now >= main_complete_ms + NRF_CS_COORD_RELAY_SETTLE_MS) {
            if (relay_results_ready(coord, main_node)) {
                coord->report->relay_early = !coord->report->stalled_mask;
                return 0;
            }
            /* Do not request any result page or release a node yet. */
            main_complete_ms = 0U;
            next_poll = now_ms(coord) + poll_period;
            if (next_poll > run_end) next_poll = run_end;
            continue;
        }
        if (now >= next_poll) {
            poll_main(coord, main_node);
            now = now_ms(coord);
            if (relay && coord->report->main_complete && main_complete_ms == 0U) main_complete_ms = now;
            next_poll = coord->report->main_complete && now < run_end
                ? (relay ? now + NRF_CS_COORD_RELAY_SETTLE_MS : run_end)
                : now + (now >= run_end ? NRF_CS_COORD_POLL_FAST_MS : poll_period);
            continue;
        }
        uint64_t until = next_poll < deadline ? next_poll : deadline;
        uint64_t slice = until > now ? until - now : 0U;
        if (slice > NRF_CS_COORD_SLEEP_SLICE_MS) slice = NRF_CS_COORD_SLEEP_SLICE_MS;
        if (slice == 0U) slice = 1U;
        pause_ms(coord, (uint32_t)slice);
    }
}

/* ---- 4. collect ---- */

static bool read_page(
    coord_t *coord, nrf_cs_node_id_t node, uint8_t page, uint64_t give_up_ms, nrf_cs_cycle_result_t *result)
{
    uint8_t frame[NRF_CS_CYCLE_RESULT_LENGTH];
    uint8_t request_frame[NRF_CS_CYCLE_RESULT_REQUEST_LENGTH];

    for (unsigned tries = 0U; tries < NRF_CS_COORD_PAGE_TRIES; ++tries) {
        if (should_abort(coord)) return false;
        if (tries > 0U) {
            if (now_ms(coord) >= give_up_ms) return false;
            pause_ms(coord, NRF_CS_COORD_RETRY_PAUSE_MS);
        }
        const nrf_cs_cycle_result_request_t request = {
            .request_id = next_request_id(coord), .cycle_id = coord->scheduler->cycle_id, .page = page};
        if (nrf_cs_cycle_encode_result_request(&request, request_frame) != 0) return false;
        if (coord->ops->write_node(coord->ops->context, node, request_frame, sizeof(request_frame)) != 0) continue;
        if (coord->ops->read_node(coord->ops->context, node, frame, sizeof(frame)) != 0) continue;
        if (nrf_cs_cycle_decode_result(frame, sizeof(frame), result) != 0) continue;
        if (result->cycle_id != request.cycle_id || result->request_id != request.request_id ||
            result->page != page) {
            continue;
        }
        return true;
    }
    return false;
}

/* Reads all pages of one node; returns true when every record arrived. */
static bool collect_node(coord_t *coord, size_t index, uint64_t give_up_ms, nrf_cs_cycle_collected_t *out)
{
    const nrf_cs_scheduler_t *scheduler = coord->scheduler;
    const nrf_cs_node_id_t node = scheduler->nodes[index];
    nrf_cs_cycle_node_records_t *slot = &out->nodes[index];
    const size_t origin = out->record_count;
    unsigned restarts = 0;
restart:
    out->record_count = origin;
    uint8_t expected_total = 0U;
    uint8_t page_count = 1U;
    const bool stalled = (coord->report->stalled_mask & (1U << index)) != 0U;
    const uint8_t window = coord->high_water[index];
    /* STATUS advances only when another window opens. A relay can finish
     * every sample and then wait for the next release in the same window.
     * Hold that window aside until all pages and the stop rule agree. */
    nrf_cs_cycle_record_t pending[NRF_CS_CYCLE_MAX_ATTEMPTS];
    unsigned count = 0U, accepted = 0U;
    bool consistent = true;

    slot->node = node;
    slot->records = &out->records[out->record_count];
    slot->count = 0U;

    for (uint8_t page = 0U; page < page_count; ++page) {
        nrf_cs_cycle_result_t result;
        if (!read_page(coord, node, page, give_up_ms, &result)) return false;
        if (page == 0U) {
            expected_total = result.record_total;
            page_count = result.page_count;
        } else if (result.record_total != expected_total || result.page_count != page_count) {
            /* A running producer appended records. Re-read from page zero
             * without duplicating the prefix already copied for this node. */
            if (result.record_total > expected_total && ++restarts < NRF_CS_COORD_PAGE_TRIES &&
                now_ms(coord) < give_up_ms) goto restart;
            return false;
        }
        for (uint8_t i = 0U; i < result.record_count; ++i) {
            const nrf_cs_cycle_record_t *record = &result.records[i];
            /* Only attempts the node was planned to make count; anything else is noise. */
            if (record->execution >= scheduler->execution_count ||
                scheduler->executions[record->execution].initiator != node) {
                continue;
            }
            if (stalled && record->execution >= window) {
                if (record->execution != window) continue;
                if (count >= NRF_CS_CYCLE_MAX_ATTEMPTS || record->attempt != count + 1U ||
                    accepted >= normalized_samples(&scheduler->policy) ||
                    count - accepted >= scheduler->policy.max_attempts) {
                    consistent = false;
                    continue;
                }
                pending[count++] = *record;
                if (record->outcome == NRF_CS_OUTCOME_SUCCESS &&
                    record->confidence >= scheduler->policy.min_confidence) ++accepted;
                continue;
            }
            if (out->record_count >= NRF_CS_CYCLE_MAX_RECORDS) return false;
            out->records[out->record_count++] = *record;
            ++slot->count;
        }
    }
    if (consistent && count && (accepted == normalized_samples(&scheduler->policy) ||
                                count - accepted == scheduler->policy.max_attempts)) {
        if (out->record_count + count > NRF_CS_CYCLE_MAX_RECORDS) return false;
        for (unsigned i = 0; i < count; ++i) {
            out->records[out->record_count++] = pending[i];
            ++slot->count;
        }
    }
    return true;
}

static bool release_node(coord_t *coord, nrf_cs_node_id_t node)
{
    uint8_t frame[NRF_CS_CYCLE_RESULT_REQUEST_LENGTH];
    const nrf_cs_cycle_result_request_t release = {
        .request_id = next_request_id(coord),
        .cycle_id = coord->scheduler->cycle_id,
        .page = NRF_CS_CYCLE_RESULT_RELEASE_PAGE,
    };
    if (nrf_cs_cycle_encode_result_request(&release, frame) != 0) return false;
    return write_with_retries(coord, node, frame, sizeof(frame), NRF_CS_COORD_WRITE_TRIES) == 0;
}

/*
 * Release that is attempted even while an abort is pending. *sent is set once a release frame was
 * acknowledged on the bus. Only ordinary STATUS confirms release. Before a new plan, still_active
 * allows a retry against the cycle the node reports. Abort cleanup always targets its own cycle.
 */
static bool release_node_checked(coord_t *coord, nrf_cs_node_id_t node, bool *sent, bool *still_active)
{
    uint8_t frame[NRF_CS_CYCLE_RESULT_REQUEST_LENGTH];
    uint8_t status_frame[NRF_CS_CYCLE_STATUS_LENGTH];
    nrf_cs_cycle_result_request_t release = {
        .request_id = next_request_id(coord),
        .cycle_id = coord->scheduler->cycle_id,
        .page = NRF_CS_CYCLE_RESULT_RELEASE_PAGE,
    };
    unsigned tries = NRF_CS_COORD_RELEASE_TRIES;
    bool retargeted = false;
    for (unsigned i = 0U; i < tries; ++i) {
        if (nrf_cs_cycle_encode_result_request(&release, frame) != 0) return false;
        if (coord->ops->write_node(coord->ops->context, node, frame, sizeof(frame)) == 0) {
            *sent = true;
            if (coord->ops->read_node(coord->ops->context, node, status_frame, sizeof(status_frame)) == 0) {
                nrf_upstream_status_t ordinary;
                if (nrf_upstream_protocol_decode_status(status_frame, sizeof(status_frame), &ordinary) ==
                    NRF_UPSTREAM_RESULT_OK) {
                    return true;
                }
                if (still_active != NULL && status_frame[0] == (uint8_t)'G' &&
                    status_frame[1] == (uint8_t)'S' && status_frame[3] == NRF_CS_CYCLE_MESSAGE_STATUS) {
                    *still_active = true;
                    nrf_cs_cycle_status_t cycle;
                    if (!retargeted && nrf_cs_cycle_decode_status(status_frame, sizeof(status_frame), &cycle) == 0 &&
                        cycle.state != NRF_CS_CYCLE_STATE_IDLE && cycle.cycle_id != release.cycle_id) {
                        release.cycle_id = cycle.cycle_id;
                        release.request_id = next_request_id(coord);
                        retargeted = true;
                        /* A damaged first read must not consume the only try for the actual cycle ID. */
                        if (i + 1U == tries) ++tries;
                    }
                }
            }
        }
        if (i + 1U < tries) pause_ms(coord, 20U);
    }
    return false;
}

static int coordinate_cycle(
    const nrf_cs_cycle_coordinator_ops_t *ops,
    const nrf_cs_scheduler_t *scheduler,
    nrf_cs_node_id_t status_node,
    uint32_t request_seed,
    nrf_cs_cycle_collected_t *out,
    nrf_cs_cycle_report_t *report)
{
    coord_t coord = {.ops = ops, .scheduler = scheduler, .report = report, .request_id = request_seed};
    int result = NRF_CS_COORD_OK;

    if (ops == NULL || scheduler == NULL || out == NULL || report == NULL || ops->now_ms == NULL ||
        ops->sleep_ms == NULL || ops->write_node == NULL || ops->read_node == NULL) {
        return NRF_CS_COORD_ERR_ARGUMENT;
    }
    memset(out, 0, sizeof(*out));
    memset(report, 0, sizeof(*report));
    if (!scheduler->cycle_started || scheduler->node_count < 2U || scheduler->node_count > NRF_CS_MAX_NODES ||
        scheduler->execution_count == 0U || scheduler->execution_count > NRF_CS_CYCLE_MAX_STEPS ||
        scheduler->policy.max_attempts == 0U || scheduler->policy.pair_timeout_ms == 0U ||
        scheduler->policy.pair_timeout_ms > UINT16_MAX || node_index(scheduler, status_node) == SIZE_MAX) {
        return NRF_CS_COORD_ERR_ARGUMENT;
    }
    out->node_count = scheduler->node_count;
    for (size_t i = 0U; i < scheduler->node_count; ++i) {
        out->nodes[i].node = scheduler->nodes[i];
        out->nodes[i].records = out->records;
    }

    const uint32_t window_ms = nrf_cs_cycle_window_ms(
        (uint16_t)scheduler->policy.pair_timeout_ms, normalized_samples(&scheduler->policy),
        scheduler->policy.max_attempts);
    const uint32_t run_ms = nrf_cs_cycle_run_ms((uint8_t)scheduler->execution_count, window_ms);
    report->cycle_id = scheduler->cycle_id;
    report->window_ms = window_ms;
    report->run_ms = run_ms;

    /* 0. A node still running a cycle nobody collected refuses a new plan: free every node first. */
    bool cycle_still_active = false;
    for (size_t i = 0U; i < scheduler->node_count; ++i) {
        if (should_abort(&coord)) return NRF_CS_COORD_ERR_ABORTED;
        bool sent = false;
        bool still_active = false;
        const bool confirmed = release_node_checked(&coord, scheduler->nodes[i], &sent, &still_active);
        if (sent) report->prerelease_sent_mask |= (uint8_t)(1U << i);
        if (confirmed) {
            report->prerelease_mask |= (uint8_t)(1U << i);
        } else if (still_active) {
            cycle_still_active = true;
        }
    }
    if (cycle_still_active) return NRF_CS_COORD_ERR_PLAN;

    /* 1. Plans. The nodes do nothing until GO, so a failure here leaves everything idle. */
    for (size_t i = 0U; i < scheduler->node_count; ++i) {
        const int rc = send_plan(&coord, scheduler->nodes[i]);
        if (rc == NRF_CS_COORD_ERR_ABORTED) return rc;
        if (rc != 0) return NRF_CS_COORD_ERR_PLAN;
        report->plan_mask |= (uint8_t)(1U << i);
    }

    /* 2. GO with one request id per node. Late nodes would shift their windows, so a
     * failed GO is not retried later. A broken relay must stop before waiting for the chain. */
    for (size_t i = 0U; i < scheduler->node_count; ++i) {
        coord.go_request[i] = next_request_id(&coord);
        const int rc = send_go(&coord, scheduler->nodes[i], run_ms + NRF_CS_CYCLE_TOTAL_MARGIN_MS);
        if (rc == NRF_CS_COORD_ERR_ABORTED) return rc;
        if (rc == 0) report->go_mask |= (uint8_t)(1U << i);
    }
    if (report->go_mask == 0U) return NRF_CS_COORD_ERR_GO;
    /* A bus ACK is not acceptance. Finish the GO burst before checking
     * STATUS so slow reads cannot skew the start of the last node. */
    const uint64_t go_done_ms = now_ms(&coord);
    if (scheduler->policy.relay_order || main_ends_the_cycle(scheduler, status_node)) {
        for (size_t i = 0; i < scheduler->node_count; ++i) {
            if (!(report->go_mask & (1U << i))) continue;
            for (unsigned t = 0; t < NRF_CS_COORD_WRITE_TRIES; ++t) {
                if (should_abort(&coord)) return NRF_CS_COORD_ERR_ABORTED;
                if (t) pause_ms(&coord, NRF_CS_COORD_RETRY_PAUSE_MS);
                nrf_cs_cycle_status_t status;
                if (read_status(&coord, scheduler->nodes[i], &status) &&
                    status.pairs_total == scheduler->execution_count &&
                    (status.state == NRF_CS_CYCLE_STATE_RUNNING || status.state == NRF_CS_CYCLE_STATE_COMPLETE)) {
                    if (status.turn_supported) coord.turn_nodes |= (uint8_t)(1U << i);
                    report->started_mask |= (uint8_t)(1U << i);
                    report->last_window[i] = status.pairs_done;
                    if (status.tracking) {
                        report->tracking_mask |= (uint8_t)(1U << i);
                        report->last_records[i] = status.records;
                    }
                    break;
                }
            }
        }
        if (report->started_mask != (1U << scheduler->node_count) - 1U) return NRF_CS_COORD_ERR_GO;
    }

    /* 3. Silence, with an occasional look at MAIN. */
    result = ops->directions && scheduler->policy.relay_order
        ? wait_monitored(&coord, status_node, go_done_ms, run_ms)
        : wait_for_cycle(&coord, status_node, go_done_ms, run_ms);
    report->waited_ms = (uint32_t)(now_ms(&coord) - go_done_ms);
    if (result < 0) return result;

    /* 4. Results. A node that cannot be read costs only its own executions. */
    const uint64_t give_up_ms = go_done_ms + run_ms + NRF_CS_CYCLE_TOTAL_MARGIN_MS + NRF_CS_COORD_COLLECT_GRACE_MS;
    uint8_t unread = 0U;
    bool partial = result == NRF_CS_COORD_PARTIAL || report->stalled_mask != 0U;
    for (size_t i = 0U; i < scheduler->node_count; ++i) {
        const nrf_cs_node_id_t node = scheduler->nodes[i];
        if (!node_initiates(scheduler, node) || (report->go_mask & (1U << i)) == 0U) {
            out->nodes[i].records = &out->records[out->record_count];
            if (node_initiates(scheduler, node)) partial = true;
            continue;
        }
        const bool complete = collect_node(&coord, i, give_up_ms, out);
        if (!complete) unread |= (uint8_t)(1U << i);
        if (complete && !(report->stalled_mask & (1U << i))) {
            report->collected_mask |= (uint8_t)(1U << i);
        } else {
            partial = true;
        }
        if (should_abort(&coord)) return NRF_CS_COORD_ERR_ABORTED;
    }
    for (size_t i = 0U; i < scheduler->node_count; ++i) {
        /* Leave an unread buffer available until the next pre-release or hold expiry. */
        if (unread & (1U << i)) continue;
        if (release_node(&coord, scheduler->nodes[i])) report->release_mask |= (uint8_t)(1U << i);
    }
    if (!partial && ops->progress != NULL) {
        const uint8_t total = (uint8_t)scheduler->execution_count;
        ops->progress(ops->context, total, total);
    }
    return partial ? NRF_CS_COORD_PARTIAL : NRF_CS_COORD_OK;
}

int nrf_cs_cycle_coordinate(
    const nrf_cs_cycle_coordinator_ops_t *ops,
    const nrf_cs_scheduler_t *scheduler,
    nrf_cs_node_id_t status_node,
    uint32_t request_seed,
    nrf_cs_cycle_collected_t *out,
    nrf_cs_cycle_report_t *report)
{
    const int result = coordinate_cycle(ops, scheduler, status_node, request_seed, out, report);
    if (result == NRF_CS_COORD_ERR_ABORTED || result == NRF_CS_COORD_ERR_GO) {
        /* Aborted after validation: nodes may hold a plan or be ranging. Stop them all. */
        coord_t coord = {
            .ops = ops, .scheduler = scheduler, .report = report, .request_id = request_seed ^ 0x5A5A5A5AU};
        for (size_t i = 0U; i < scheduler->node_count; ++i) {
            bool sent = false;
            const bool confirmed = release_node_checked(&coord, scheduler->nodes[i], &sent, NULL);
            if (sent) report->abort_release_sent_mask |= (uint8_t)(1U << i);
            if (confirmed) report->abort_release_mask |= (uint8_t)(1U << i);
        }
    }
    return result;
}

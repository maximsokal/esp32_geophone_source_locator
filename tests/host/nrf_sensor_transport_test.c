#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "nrf_sensor_transport.h"
#include "nrf_node_link_status_policy.h"

typedef enum {
    M_OK,
    M_FOREIGN,
    M_FOREIGN_TWICE,
    M_PENDING,
    M_NACK,
    M_PROTOCOL,
    M_PARTIAL,
    M_NO_DATA,
    M_BUSY,
    M_ABORT_AFTER_PENDING,
    M_SNAPSHOT_IDENTITY_MISMATCH,
    M_STATUS_BOOTING,
} mode_t;

typedef enum {
    E_SELECT,
    E_MAIN_READ,
    E_REMOTE_READ,
    E_WRITE,
    E_SNAPSHOT,
    E_CLOSE,
} event_t;

typedef struct {
    int sel;
    uint8_t ch;
    uint64_t now;
    uint32_t req;
    uint32_t remote_epoch;
    uint8_t remote_hw;
    uint32_t snapshot_sequence;
    uint64_t source_uptime_ms;
    mode_t mode;
    uint8_t status_result;
    event_t events[512];
    unsigned event_count;
    unsigned select;
    unsigned close;
    unsigned main_reads;
    unsigned remote_reads;
    unsigned snaps;
    unsigned writes;
    unsigned height_writes;
    unsigned imu_writes;
    uint16_t wire_generation;
    bool fail_readback;
    bool wrong_generation;
    bool foreign_capture;
    bool previous_generation;
    unsigned scan_writes;
    unsigned discovery;
    unsigned sleeps;
    unsigned sleeps_with_bus_selected;
    unsigned fail_select_from;
    bool main_absent;
    /* Transport error returned by every read of the MAIN status (0 = healthy). */
    esp_err_t main_read_error;
    bool main_bad_epoch;
    bool fail_select;
    bool fail_close;
    bool mux_fault;
    bool abort;
} bus_t;

static void record_event(bus_t *bus, event_t event)
{
    assert(bus->event_count < sizeof(bus->events) / sizeof(bus->events[0]));
    bus->events[bus->event_count++] = event;
}

static void node(
    nrf_topology_node_snapshot_t *node_snapshot,
    uint8_t role,
    uint8_t channel,
    uint8_t hardware_seed,
    uint32_t epoch)
{
    memset(node_snapshot, 0, sizeof(*node_snapshot));
    node_snapshot->state = NRF_TOPOLOGY_NODE_ASSIGNED;
    node_snapshot->hardware_id_length = 4U;
    for (unsigned index = 0U; index < 4U; ++index) {
        node_snapshot->hardware_id[index] = (uint8_t)(hardware_seed + index);
    }
    node_snapshot->node_id = role == NRF_UPSTREAM_ROLE_MAIN ? 0U : (uint8_t)(channel + 1U);
    node_snapshot->mux_channel = role == NRF_UPSTREAM_ROLE_MAIN
        ? NRF_UPSTREAM_MUX_CHANNEL_NONE
        : channel;
    node_snapshot->current_address = role == NRF_UPSTREAM_ROLE_MAIN
        ? NRF_UPSTREAM_ADDRESS_MAIN
        : NRF_UPSTREAM_ADDRESS_REMOTE;
    node_snapshot->protocol_result = NRF_UPSTREAM_RESULT_OK;
    node_snapshot->assignment_request_id = epoch;
}

static void status(
    nrf_upstream_status_t *status_frame,
    const nrf_topology_node_snapshot_t *node_snapshot,
    uint8_t role)
{
    memset(status_frame, 0, sizeof(*status_frame));
    status_frame->request_id = node_snapshot->assignment_request_id;
    status_frame->hardware_id_length = node_snapshot->hardware_id_length;
    memcpy(status_frame->hardware_id, node_snapshot->hardware_id, sizeof(status_frame->hardware_id));
    status_frame->role = role;
    status_frame->node_id = node_snapshot->node_id;
    status_frame->mux_channel = node_snapshot->mux_channel;
    status_frame->target_address = node_snapshot->current_address;
    status_frame->lifecycle = NRF_UPSTREAM_LIFECYCLE_READY;
    status_frame->result = NRF_UPSTREAM_RESULT_OK;
    status_frame->flags =
        NRF_UPSTREAM_STATUS_FLAG_ASSIGNED | NRF_UPSTREAM_STATUS_FLAG_TARGET_REGISTERED;
}

static void topo(bus_t *bus, nrf_topology_snapshot_t *topology, uint8_t channel)
{
    memset(bus, 0, sizeof(*bus));
    memset(topology, 0, sizeof(*topology));
    bus->sel = -1;
    bus->ch = channel;
    bus->remote_epoch = (uint32_t)(0x2200U + channel);
    bus->remote_hw = (uint8_t)(0x30U + channel);
    bus->snapshot_sequence = 42U;
    bus->source_uptime_ms = 1234U;
    topology->generation = 1U;
    topology->tca_available = true;
    node(&topology->main, NRF_UPSTREAM_ROLE_MAIN, 0U, 0x10U, 0x1111U);
    for (unsigned index = 0U; index < NRF_TOPOLOGY_REMOTE_COUNT; ++index) {
        topology->remotes[index].state = NRF_TOPOLOGY_NODE_ABSENT;
    }
    node(
        &topology->remotes[channel],
        NRF_UPSTREAM_ROLE_REMOTE,
        channel,
        bus->remote_hw,
        bus->remote_epoch);
}

static esp_err_t select_mux(void *context, uint8_t channel)
{
    bus_t *bus = context;
    ++bus->select;
    record_event(bus, E_SELECT);
    assert(channel == bus->ch);
    if (bus->fail_select ||
        (bus->fail_select_from != 0U && bus->select >= bus->fail_select_from)) {
        return ESP_FAIL;
    }
    bus->sel = channel;
    return ESP_OK;
}

static esp_err_t close_mux(void *context)
{
    bus_t *bus = context;
    ++bus->close;
    record_event(bus, E_CLOSE);
    bus->sel = -1;
    return bus->fail_close ? ESP_FAIL : ESP_OK;
}

static bool mux_faulted(void *context)
{
    return ((bus_t *)context)->mux_fault;
}

static esp_err_t read_status(void *context, uint8_t address, nrf_upstream_status_t *status_frame)
{
    bus_t *bus = context;
    nrf_topology_node_snapshot_t node_snapshot;

    if (address == NRF_UPSTREAM_ADDRESS_DISCOVERY) {
        ++bus->discovery;
        return ESP_FAIL;
    }
    if (address == NRF_UPSTREAM_ADDRESS_MAIN) {
        ++bus->main_reads;
        record_event(bus, E_MAIN_READ);
        if (bus->main_absent) {
            return ESP_ERR_NOT_FOUND;
        }
        if (bus->main_read_error != ESP_OK) {
            return bus->main_read_error;
        }
        node(
            &node_snapshot,
            NRF_UPSTREAM_ROLE_MAIN,
            0U,
            0x10U,
            bus->main_bad_epoch ? 0x9999U : 0x1111U);
        status(status_frame, &node_snapshot, NRF_UPSTREAM_ROLE_MAIN);
        status_frame->result = bus->status_result;
        return ESP_OK;
    }
    if (address == NRF_UPSTREAM_ADDRESS_REMOTE) {
        ++bus->remote_reads;
        record_event(bus, E_REMOTE_READ);
        if (bus->mode == M_NACK) {
            return ESP_ERR_NOT_FOUND;
        }
        node(
            &node_snapshot,
            NRF_UPSTREAM_ROLE_REMOTE,
            bus->ch,
            bus->remote_hw,
            bus->remote_epoch);
        status(status_frame, &node_snapshot, NRF_UPSTREAM_ROLE_REMOTE);
        status_frame->result = bus->status_result;
        if (bus->mode == M_STATUS_BOOTING) {
            status_frame->lifecycle = NRF_UPSTREAM_LIFECYCLE_BOOTING;
        }
        return ESP_OK;
    }
    return ESP_ERR_INVALID_ARG;
}

static esp_err_t write_refresh(void *context, const nrf_upstream_sensor_refresh_t *request)
{
    bus_t *bus = context;
    ++bus->writes;
    record_event(bus, E_WRITE);
    bus->req = request->request_id;
    return ESP_OK;
}

static esp_err_t write_height(void *context, const nrf_upstream_height_reference_t *request)
{
    bus_t *bus = context;
    assert(request->action == NRF_UPSTREAM_HEIGHT_REFERENCE_CAPTURE);
    ++bus->height_writes;
    return ESP_OK;
}

static esp_err_t write_imu(void *context, const nrf_upstream_imu_calibrate_t *request)
{
    bus_t *bus = context;
    assert(request->action == NRF_UPSTREAM_IMU_CALIBRATE_CAPTURE);
    if (bus->imu_writes != 0U && bus->wire_generation == request->generation) {
        assert(bus->req == request->request_id);
    }
    bus->wire_generation = request->generation;
    bus->req = request->request_id;
    ++bus->imu_writes;
    return ESP_OK;
}

static esp_err_t write_scan(void *context, const nrf_upstream_sensor_refresh_t *request)
{
    bus_t *bus = context;
    assert(bus->sel == bus->ch);
    ++bus->scan_writes;
    bus->req = request->request_id;
    return ESP_OK;
}

static esp_err_t read_snapshot(
    void *context,
    nrf_upstream_status_t *status_frame,
    nrf_upstream_sensor_snapshot_t *snapshot)
{
    bus_t *bus = context;
    nrf_topology_node_snapshot_t node_snapshot;
    ++bus->snaps;
    if (bus->fail_readback) return ESP_ERR_TIMEOUT;
    record_event(bus, E_SNAPSHOT);

    if (bus->mode == M_PROTOCOL) {
        return ESP_ERR_INVALID_RESPONSE;
    }

    node(
        &node_snapshot,
        NRF_UPSTREAM_ROLE_REMOTE,
        bus->ch,
        bus->remote_hw,
        bus->remote_epoch);
    status(status_frame, &node_snapshot, NRF_UPSTREAM_ROLE_REMOTE);
    status_frame->result = bus->status_result;
    if (bus->mode == M_SNAPSHOT_IDENTITY_MISMATCH) {
        status_frame->hardware_id[0] ^= 0x5AU;
    }

    memset(snapshot, 0, sizeof(*snapshot));
    snapshot->sequence = bus->snapshot_sequence;
    snapshot->sample_complete_uptime_ms = bus->source_uptime_ms;

    if (bus->mode == M_FOREIGN || bus->mode == M_FOREIGN_TWICE) {
        if (bus->writes == 1U) {
            snapshot->request_id = 0U;
            snapshot->result = bus->snaps == 1U
                ? NRF_UPSTREAM_SENSOR_RESULT_PENDING
                : NRF_UPSTREAM_SENSOR_RESULT_OK;
            return ESP_OK;
        }
        if (bus->mode == M_FOREIGN_TWICE) {
            snapshot->request_id = 0U;
            snapshot->result = NRF_UPSTREAM_SENSOR_RESULT_OK;
            return ESP_OK;
        }
    }

    snapshot->request_id = bus->foreign_capture ? 1234U : bus->req;
    if (bus->imu_writes != 0U) {
        snapshot->imu_cal_generation = bus->previous_generation ? 6U :
            (bus->wrong_generation ? 7U : bus->wire_generation);
        snapshot->imu_cal_state = NRF_UPSTREAM_IMU_CALIBRATION_CALIBRATED;
    }
    switch (bus->mode) {
    case M_PENDING:
    case M_ABORT_AFTER_PENDING:
        snapshot->result = NRF_UPSTREAM_SENSOR_RESULT_PENDING;
        break;
    case M_PARTIAL:
        snapshot->result = NRF_UPSTREAM_SENSOR_RESULT_PARTIAL;
        snapshot->valid_mask = NRF_UPSTREAM_SENSOR_VALID_IMU;
        break;
    case M_NO_DATA:
        snapshot->result = NRF_UPSTREAM_SENSOR_RESULT_NO_DATA;
        break;
    case M_BUSY:
        snapshot->result = NRF_UPSTREAM_SENSOR_RESULT_BUSY;
        break;
    default:
        snapshot->result = NRF_UPSTREAM_SENSOR_RESULT_OK;
        snapshot->valid_mask = NRF_UPSTREAM_SENSOR_VALID_MASK;
        snapshot->pressure_pa = 101325U;
        break;
    }
    return ESP_OK;
}

static void sleep10(void *context, uint32_t delay_ms)
{
    bus_t *bus = context;
    assert(delay_ms == 10U);
    ++bus->sleeps;
    if (bus->sel >= 0) {
        ++bus->sleeps_with_bus_selected;
    }
    bus->now += delay_ms;
}

static uint64_t now_ms(void *context)
{
    return ((bus_t *)context)->now;
}

static bool aborted(void *context)
{
    const bus_t *bus = context;
    return bus->abort || (bus->mode == M_ABORT_AFTER_PENDING && bus->snaps >= 1U);
}

static nrf_sensor_transport_io_t make_io(bus_t *bus)
{
    return (nrf_sensor_transport_io_t){
        .context = bus,
        .mux_select = select_mux,
        .mux_close = close_mux,
        .mux_faulted = mux_faulted,
        .read_status = read_status,
        .write_sensor_refresh = write_refresh,
        .write_height_reference = write_height,
        .write_imu_calibration = write_imu,
        .write_sensor_scan = write_scan,
        .read_remote_snapshot = read_snapshot,
        .sleep_ms = sleep10,
        .now_ms = now_ms,
        .abort_requested = aborted,
    };
}

static nrf_sensor_transport_controller_t make_controller(void)
{
    nrf_sensor_transport_controller_t controller;
    const nrf_sensor_transport_config_t config = {
        .timeout_ms = 500U,
        .poll_interval_ms = 10U,
        .request_seed = 77U,
    };
    assert(nrf_sensor_transport_controller_init(&controller, &config) == ESP_OK);
    return controller;
}

static void init_cache(
    const nrf_topology_snapshot_t *topology,
    nrf_remote_sensor_cache_t cache[NRF_TOPOLOGY_REMOTE_COUNT],
    uint8_t channel)
{
    memset(cache, 0, sizeof(*cache) * NRF_TOPOLOGY_REMOTE_COUNT);
    assert(nrf_sensor_cache_reconcile_topology(topology, cache) == (uint8_t)(1U << channel));
}

static void assert_events(const bus_t *bus, const event_t *expected, unsigned count)
{
    assert(bus->event_count == count);
    for (unsigned index = 0U; index < count; ++index) {
        assert(bus->events[index] == expected[index]);
    }
}

static void test_cache_identity_lifecycle(void)
{
    bus_t bus;
    nrf_topology_snapshot_t topology;
    nrf_remote_sensor_cache_t cache[NRF_TOPOLOGY_REMOTE_COUNT] = {0};

    topo(&bus, &topology, 3U);
    assert(nrf_sensor_cache_reconcile_topology(&topology, cache) == 8U);
    cache[3].response_valid = true;
    cache[3].state = NRF_SENSOR_CACHE_OK;
    cache[3].last_attempt_state = NRF_SENSOR_CACHE_OK;
    cache[3].sensor.sequence = 100U;

    ++topology.generation;
    assert(nrf_sensor_cache_reconcile_topology(&topology, cache) == 0U);
    assert(cache[3].response_valid && cache[3].sensor.sequence == 100U);

    topology.remotes[3].state = NRF_TOPOLOGY_NODE_TRANSPORT_ERROR;
    assert(nrf_sensor_cache_reconcile_topology(&topology, cache) == 0U);
    assert(!cache[3].topology_current && cache[3].response_valid);

    topology.remotes[3].state = NRF_TOPOLOGY_NODE_ASSIGNED;
    assert(nrf_sensor_cache_reconcile_topology(&topology, cache) == 0U);
    assert(cache[3].topology_current && cache[3].state == NRF_SENSOR_CACHE_OK);

    topology.remotes[3].hardware_id[0] ^= 0x55U;
    ++topology.generation;
    assert(nrf_sensor_cache_reconcile_topology(&topology, cache) == 8U);
    assert(cache[3].identity_valid && !cache[3].response_valid);
    assert(cache[3].state == NRF_SENSOR_CACHE_EMPTY);

    topo(&bus, &topology, 3U);
    memset(cache, 0, sizeof(cache));
    assert(nrf_sensor_cache_reconcile_topology(&topology, cache) == 8U);
    cache[3].response_valid = true;
    cache[3].sensor.sequence = 50U;
    topology.remotes[3].mux_channel = 4U;
    ++topology.generation;
    assert(nrf_sensor_cache_reconcile_topology(&topology, cache) == 8U);
    assert(!cache[3].response_valid && cache[3].identity.mux_channel == 4U);

    cache[3].response_valid = true;
    topology.remotes[3].state = NRF_TOPOLOGY_NODE_ABSENT;
    assert(nrf_sensor_cache_reconcile_topology(&topology, cache) == 0U);
    assert(!cache[3].identity_valid && !cache[3].response_valid);
    assert(cache[3].state == NRF_SENSOR_CACHE_EMPTY);
}

static void test_success_order_and_no_discovery(void)
{
    const event_t expected[] = {
        E_MAIN_READ, E_SELECT, E_REMOTE_READ, E_WRITE, E_SNAPSHOT, E_CLOSE,
    };

    for (uint8_t channel = 0U; channel < NRF_TOPOLOGY_REMOTE_COUNT; ++channel) {
        bus_t bus;
        nrf_topology_snapshot_t topology;
        nrf_remote_sensor_cache_t cache[NRF_TOPOLOGY_REMOTE_COUNT];
        topo(&bus, &topology, channel);
        init_cache(&topology, cache, channel);
        nrf_sensor_transport_controller_t controller = make_controller();
        nrf_sensor_transport_io_t io = make_io(&bus);
        bool reconcile = false;

        assert(nrf_sensor_transport_refresh_channel(
                   &controller, &io, &topology, channel, &cache[channel], &reconcile) == ESP_OK);
        assert(cache[channel].state == NRF_SENSOR_CACHE_OK);
        assert(cache[channel].sensor.pressure_pa == 101325U);
        assert(cache[channel].esp_receipt_uptime_ms == bus.now);
        assert(!reconcile && bus.discovery == 0U);
        assert(bus.select == 1U && bus.close == 1U);
        assert(bus.main_reads == 1U && bus.remote_reads == 1U && bus.writes == 1U);
        assert_events(&bus, expected, sizeof(expected) / sizeof(expected[0]));
    }

    bus_t bus;
    nrf_topology_snapshot_t topology;
    nrf_remote_sensor_cache_t cache[NRF_TOPOLOGY_REMOTE_COUNT];
    topo(&bus, &topology, 2U);
    topology.main.state = NRF_TOPOLOGY_NODE_ABSENT;
    init_cache(&topology, cache, 2U);
    nrf_sensor_transport_controller_t controller = make_controller();
    nrf_sensor_transport_io_t io = make_io(&bus);
    bool reconcile = false;
    const event_t absent_main_expected[] = {
        E_SELECT, E_REMOTE_READ, E_WRITE, E_SNAPSHOT, E_CLOSE,
    };

    assert(nrf_sensor_transport_refresh_channel(
               &controller, &io, &topology, 2U, &cache[2], &reconcile) == ESP_OK);
    assert(bus.main_reads == 0U && bus.discovery == 0U);
    assert_events(
        &bus,
        absent_main_expected,
        sizeof(absent_main_expected) / sizeof(absent_main_expected[0]));
}

static void test_final_result_mapping_and_timestamps(void)
{
    bus_t bus;
    nrf_topology_snapshot_t topology;
    nrf_remote_sensor_cache_t cache[NRF_TOPOLOGY_REMOTE_COUNT];
    bool reconcile;
    nrf_sensor_transport_controller_t controller;
    nrf_sensor_transport_io_t io;

    topo(&bus, &topology, 1U);
    init_cache(&topology, cache, 1U);
    bus.mode = M_PARTIAL;
    controller = make_controller();
    io = make_io(&bus);
    reconcile = false;
    assert(nrf_sensor_transport_refresh_channel(
               &controller, &io, &topology, 1U, &cache[1], &reconcile) == ESP_OK);
    assert(cache[1].response_valid && cache[1].state == NRF_SENSOR_CACHE_PARTIAL);
    assert(cache[1].sensor.valid_mask == NRF_UPSTREAM_SENSOR_VALID_IMU);
    assert(bus.writes == 1U && bus.snaps == 1U && !reconcile);

    topo(&bus, &topology, 1U);
    init_cache(&topology, cache, 1U);
    bus.mode = M_NO_DATA;
    controller = make_controller();
    io = make_io(&bus);
    reconcile = false;
    assert(nrf_sensor_transport_refresh_channel(
               &controller, &io, &topology, 1U, &cache[1], &reconcile) == ESP_OK);
    assert(cache[1].response_valid && cache[1].state == NRF_SENSOR_CACHE_NO_DATA);
    assert(bus.writes == 1U && bus.snaps == 1U && !reconcile);

    topo(&bus, &topology, 1U);
    init_cache(&topology, cache, 1U);
    bus.mode = M_BUSY;
    controller = make_controller();
    io = make_io(&bus);
    reconcile = false;
    assert(nrf_sensor_transport_refresh_channel(
               &controller, &io, &topology, 1U, &cache[1], &reconcile) == ESP_OK);
    assert(cache[1].response_valid && cache[1].state == NRF_SENSOR_CACHE_SENSOR_BUSY);
    assert(bus.writes == 1U && bus.snaps == 1U && !reconcile);

    topo(&bus, &topology, 1U);
    init_cache(&topology, cache, 1U);
    bus.now = 777U;
    bus.source_uptime_ms = 999999U;
    bus.snapshot_sequence = 7U;
    controller = make_controller();
    io = make_io(&bus);
    reconcile = false;
    assert(nrf_sensor_transport_refresh_channel(
               &controller, &io, &topology, 1U, &cache[1], &reconcile) == ESP_OK);
    assert(cache[1].sensor.sample_complete_uptime_ms == 999999U);
    assert(cache[1].esp_receipt_uptime_ms == 777U);
    assert(cache[1].esp_receipt_uptime_ms != cache[1].sensor.sample_complete_uptime_ms);
}

static void test_status_cache_survives_busy_topology_refresh(void)
{
    bus_t bus;
    nrf_topology_snapshot_t topology;
    nrf_remote_sensor_cache_t cache[NRF_TOPOLOGY_REMOTE_COUNT];
    topo(&bus, &topology, 1U);
    init_cache(&topology, cache, 1U);
    nrf_sensor_transport_controller_t controller = make_controller();
    nrf_sensor_transport_io_t io = make_io(&bus);
    bool reconcile = false;
    assert(nrf_sensor_transport_refresh_channel(
               &controller, &io, &topology, 1U, &cache[1], &reconcile) == ESP_OK);
    assert(cache[1].upstream_status.valid);

    topology.bus_busy = true;
    topology.stale = true;
    assert(nrf_sensor_cache_reconcile_topology(&topology, cache) == 0U);
    assert(cache[1].identity_valid && !cache[1].topology_current);
    assert(cache[1].state == NRF_SENSOR_CACHE_TOPOLOGY_STALE);
    assert(cache[1].upstream_status.valid);
    assert(cache[1].upstream_status.identity_matches);
    assert(cache[1].upstream_status.lifecycle == NRF_UPSTREAM_LIFECYCLE_READY);
    assert(cache[1].upstream_status.result == NRF_UPSTREAM_RESULT_OK);
    assert(cache[1].upstream_status.flags == (
        NRF_UPSTREAM_STATUS_FLAG_ASSIGNED | NRF_UPSTREAM_STATUS_FLAG_TARGET_REGISTERED));
    nrf_node_link_status_input_t input = {
        .assigned = true,
        .status_valid = cache[1].upstream_status.valid,
        .status_identity_matches = cache[1].upstream_status.identity_matches,
        .lifecycle = cache[1].upstream_status.lifecycle,
        .result = cache[1].upstream_status.result,
        .flags = cache[1].upstream_status.flags,
        .status_receipt_uptime_ms = cache[1].upstream_status.esp_receipt_uptime_ms,
    };
    assert(nrf_node_link_status_evaluate(
               &input,
               input.status_receipt_uptime_ms + NRF_NODE_LINK_STATUS_STALE_LIMIT_MS - 1U,
               false) == NRF_NODE_LINK_STATUS_READY);
    assert(nrf_node_link_status_evaluate(
               &input,
               input.status_receipt_uptime_ms + NRF_NODE_LINK_STATUS_STALE_LIMIT_MS,
               false) == NRF_NODE_LINK_STATUS_STALE);
    topology.bus_busy = false;
    topology.stale = false;
    assert(nrf_sensor_cache_reconcile_topology(&topology, cache) == 0U);
    assert(cache[1].topology_current && cache[1].upstream_status.valid);
}

static void test_stale_topology_blocks_sensor_and_calibration_io(void)
{
    bus_t bus;
    nrf_topology_snapshot_t topology;
    nrf_remote_sensor_cache_t cache[NRF_TOPOLOGY_REMOTE_COUNT];
    topo(&bus, &topology, 3U);
    init_cache(&topology, cache, 3U);
    nrf_sensor_transport_controller_t controller = make_controller();
    nrf_sensor_transport_io_t io = make_io(&bus);
    bool reconcile = false;
    topology.stale = true;
    assert(nrf_sensor_transport_refresh_channel(
               &controller, &io, &topology, 3U, &cache[3], &reconcile) == ESP_ERR_INVALID_STATE);
    assert(nrf_sensor_transport_capture_height_reference(
               &controller, &io, &topology, 3U, 1U, &reconcile) == ESP_ERR_INVALID_STATE);
    assert(nrf_sensor_transport_request_imu_calibration(
               &controller, &io, &topology, 3U, 1U, &reconcile) == ESP_ERR_INVALID_STATE);
    assert(bus.event_count == 0U && bus.select == 0U);
}

static void test_remote_work_continues_while_topology_is_stale_only_because_main_failed(void)
{
    /* 2026-10-31: MAIN failing its status read marks the whole snapshot stale. Calibration (height
     * reference + IMU) and sensor refresh only talk to REMOTE nodes through the mux, so a MAIN-only
     * fault must not refuse them; the REMOTE caches must stay current for the same reason. */
    bus_t bus;
    nrf_topology_snapshot_t topology;
    nrf_remote_sensor_cache_t cache[NRF_TOPOLOGY_REMOTE_COUNT];
    topo(&bus, &topology, 2U);
    init_cache(&topology, cache, 2U);
    nrf_sensor_transport_controller_t controller = make_controller();
    nrf_sensor_transport_io_t io = make_io(&bus);
    bool reconcile = false;
    assert(nrf_sensor_transport_refresh_channel(
               &controller, &io, &topology, 2U, &cache[2], &reconcile) == ESP_OK);
    assert(cache[2].topology_current && cache[2].response_valid);

    topology.stale = true;
    topology.main.state = NRF_TOPOLOGY_NODE_TRANSPORT_ERROR;
    assert(nrf_sensor_cache_reconcile_topology(&topology, cache) == 0U);
    assert(cache[2].topology_current);
    assert(cache[2].state == NRF_SENSOR_CACHE_OK);

    bus.event_count = 0U;
    bus.now += 2000U;
    reconcile = false;
    assert(nrf_sensor_transport_refresh_channel(
               &controller, &io, &topology, 2U, &cache[2], &reconcile) == ESP_OK);
    assert(cache[2].state == NRF_SENSOR_CACHE_OK && cache[2].topology_current);
    assert(cache[2].esp_receipt_uptime_ms == bus.now);
    const event_t expected[] = {E_SELECT, E_REMOTE_READ, E_WRITE, E_SNAPSHOT, E_CLOSE};
    assert_events(&bus, expected, sizeof(expected) / sizeof(expected[0]));
    assert(bus.main_reads == 1U); /* only the first, healthy refresh read MAIN */

    reconcile = false;
    assert(nrf_sensor_transport_capture_height_reference(
               &controller, &io, &topology, 2U, 7U, &reconcile) == ESP_OK);
    assert(nrf_sensor_transport_request_imu_calibration(
               &controller, &io, &topology, 2U, 7U, &reconcile) == ESP_OK);
    assert(bus.sel == -1 && bus.close == bus.select);
}

static void test_other_stale_causes_still_block_remote_work(void)
{
    /* Only a MAIN transport fault is let through: a busy bus, a faulted mux, or a stale snapshot whose
     * MAIN is otherwise fine still refuse everything. */
    for (unsigned cause = 0U; cause < 3U; ++cause) {
        bus_t bus;
        nrf_topology_snapshot_t topology;
        nrf_remote_sensor_cache_t cache[NRF_TOPOLOGY_REMOTE_COUNT];
        topo(&bus, &topology, 1U);
        init_cache(&topology, cache, 1U);
        nrf_sensor_transport_controller_t controller = make_controller();
        nrf_sensor_transport_io_t io = make_io(&bus);
        bool reconcile = false;
        topology.stale = true;
        topology.main.state = NRF_TOPOLOGY_NODE_TRANSPORT_ERROR;
        if (cause == 0U) topology.bus_busy = true;
        if (cause == 1U) topology.tca_fault = true;
        if (cause == 2U) topology.main.state = NRF_TOPOLOGY_NODE_ASSIGNED;
        assert(nrf_sensor_transport_refresh_channel(
                   &controller, &io, &topology, 1U, &cache[1], &reconcile) == ESP_ERR_INVALID_STATE);
        assert(nrf_sensor_transport_capture_height_reference(
                   &controller, &io, &topology, 1U, 1U, &reconcile) == ESP_ERR_INVALID_STATE);
        assert(nrf_sensor_transport_request_imu_calibration(
                   &controller, &io, &topology, 1U, 1U, &reconcile) == ESP_ERR_INVALID_STATE);
        assert(nrf_sensor_cache_reconcile_topology(&topology, cache) == 0U);
        assert(!cache[1].topology_current);
        assert(bus.event_count == 0U && bus.select == 0U);
    }
}

static void test_status_cache_retains_lifecycle_result_flags(void)
{
    bus_t bus;
    nrf_topology_snapshot_t topology;
    nrf_remote_sensor_cache_t cache[NRF_TOPOLOGY_REMOTE_COUNT];
    topo(&bus, &topology, 2U);
    init_cache(&topology, cache, 2U);
    nrf_sensor_transport_controller_t controller = make_controller();
    nrf_sensor_transport_io_t io = make_io(&bus);
    bool reconcile = false;

    assert(nrf_sensor_transport_refresh_channel(
               &controller, &io, &topology, 2U, &cache[2], &reconcile) == ESP_OK);
    assert(controller.main_status_cache.valid);
    assert(controller.main_status_cache.identity_matches);
    assert(controller.main_status_cache.lifecycle == NRF_UPSTREAM_LIFECYCLE_READY);
    assert(controller.main_status_cache.result == NRF_UPSTREAM_RESULT_OK);
    assert(controller.main_status_cache.flags == (
        NRF_UPSTREAM_STATUS_FLAG_ASSIGNED | NRF_UPSTREAM_STATUS_FLAG_TARGET_REGISTERED));
    assert(cache[2].upstream_status.valid);
    assert(cache[2].upstream_status.identity_matches);
    assert(cache[2].upstream_status.lifecycle == NRF_UPSTREAM_LIFECYCLE_READY);
    assert(cache[2].upstream_status.result == NRF_UPSTREAM_RESULT_OK);
    assert(cache[2].upstream_status.flags == (
        NRF_UPSTREAM_STATUS_FLAG_ASSIGNED | NRF_UPSTREAM_STATUS_FLAG_TARGET_REGISTERED));
    assert(cache[2].upstream_status.esp_receipt_uptime_ms == bus.now);
}

static void test_fresh_booting_status_is_retained_without_reconcile(void)
{
    bus_t bus;
    nrf_topology_snapshot_t topology;
    nrf_remote_sensor_cache_t cache[NRF_TOPOLOGY_REMOTE_COUNT];
    topo(&bus, &topology, 3U);
    init_cache(&topology, cache, 3U);
    bus.mode = M_STATUS_BOOTING;
    nrf_sensor_transport_controller_t controller = make_controller();
    nrf_sensor_transport_io_t io = make_io(&bus);
    bool reconcile = false;

    assert(nrf_sensor_transport_refresh_channel(
               &controller, &io, &topology, 3U, &cache[3], &reconcile) ==
        ESP_ERR_INVALID_STATE);
    assert(cache[3].upstream_status.valid);
    assert(cache[3].upstream_status.identity_matches);
    assert(cache[3].upstream_status.lifecycle == NRF_UPSTREAM_LIFECYCLE_BOOTING);
    assert(!reconcile && bus.writes == 0U && bus.close == 1U);
}

static void test_foreign_retry_and_second_conflict(void)
{
    bus_t bus;
    nrf_topology_snapshot_t topology;
    nrf_remote_sensor_cache_t cache[NRF_TOPOLOGY_REMOTE_COUNT];
    bool reconcile;
    nrf_sensor_transport_controller_t controller;
    nrf_sensor_transport_io_t io;

    topo(&bus, &topology, 1U);
    init_cache(&topology, cache, 1U);
    bus.mode = M_FOREIGN;
    controller = make_controller();
    io = make_io(&bus);
    reconcile = false;
    assert(nrf_sensor_transport_refresh_channel(
               &controller, &io, &topology, 1U, &cache[1], &reconcile) == ESP_OK);
    assert(cache[1].state == NRF_SENSOR_CACHE_OK);
    assert(bus.writes == 2U && bus.snaps == 3U && !reconcile);

    topo(&bus, &topology, 1U);
    init_cache(&topology, cache, 1U);
    bus.mode = M_FOREIGN_TWICE;
    controller = make_controller();
    io = make_io(&bus);
    reconcile = false;
    assert(nrf_sensor_transport_refresh_channel(
               &controller, &io, &topology, 1U, &cache[1], &reconcile) == ESP_ERR_INVALID_STATE);
    assert(cache[1].state == NRF_SENSOR_CACHE_SENSOR_BUSY);
    /* One select/close per poll: the bus is released while the nRF samples. */
    assert(bus.writes == 2U && bus.snaps == 3U);
    assert(bus.select == 3U && bus.close == 3U);
    assert(!reconcile);
}

static void test_timeout_abort_and_faults(void)
{
    bus_t bus;
    nrf_topology_snapshot_t topology;
    nrf_remote_sensor_cache_t cache[NRF_TOPOLOGY_REMOTE_COUNT];
    bool reconcile;
    nrf_sensor_transport_controller_t controller;
    nrf_sensor_transport_io_t io;

    topo(&bus, &topology, 4U);
    init_cache(&topology, cache, 4U);
    bus.mode = M_PENDING;
    controller = make_controller();
    io = make_io(&bus);
    reconcile = false;
    assert(nrf_sensor_transport_refresh_channel(
               &controller, &io, &topology, 4U, &cache[4], &reconcile) == ESP_ERR_TIMEOUT);
    assert(cache[4].state == NRF_SENSOR_CACHE_TIMEOUT && bus.now == 500U);
    assert(bus.select == bus.snaps && bus.close == bus.select);

    topo(&bus, &topology, 4U);
    init_cache(&topology, cache, 4U);
    bus.mode = M_ABORT_AFTER_PENDING;
    controller = make_controller();
    io = make_io(&bus);
    reconcile = false;
    assert(nrf_sensor_transport_refresh_channel(
               &controller, &io, &topology, 4U, &cache[4], &reconcile) == ESP_ERR_INVALID_STATE);
    assert(cache[4].state == NRF_SENSOR_CACHE_ABORTED);
    assert(bus.snaps == 1U && bus.close == 1U && !reconcile);

    topo(&bus, &topology, 4U);
    init_cache(&topology, cache, 4U);
    bus.mode = M_PROTOCOL;
    controller = make_controller();
    io = make_io(&bus);
    reconcile = false;
    assert(nrf_sensor_transport_refresh_channel(
               &controller, &io, &topology, 4U, &cache[4], &reconcile) == ESP_ERR_INVALID_RESPONSE);
    assert(cache[4].state == NRF_SENSOR_CACHE_PROTOCOL_ERROR && reconcile && bus.close == 1U);

    topo(&bus, &topology, 4U);
    init_cache(&topology, cache, 4U);
    bus.mode = M_NACK;
    controller = make_controller();
    io = make_io(&bus);
    reconcile = false;
    assert(nrf_sensor_transport_refresh_channel(
               &controller, &io, &topology, 4U, &cache[4], &reconcile) == ESP_ERR_NOT_FOUND);
    assert(cache[4].state == NRF_SENSOR_CACHE_IDENTITY_STALE);
    assert(!cache[4].topology_current && reconcile && bus.close == 1U);

    topo(&bus, &topology, 4U);
    init_cache(&topology, cache, 4U);
    bus.main_bad_epoch = true;
    controller = make_controller();
    io = make_io(&bus);
    reconcile = false;
    assert(nrf_sensor_transport_refresh_channel(
               &controller, &io, &topology, 4U, &cache[4], &reconcile) == ESP_ERR_INVALID_RESPONSE);
    assert(cache[4].state == NRF_SENSOR_CACHE_IDENTITY_STALE);
    assert(bus.remote_reads == 0U && reconcile && bus.select == 0U && bus.close == 0U);

    topo(&bus, &topology, 4U);
    init_cache(&topology, cache, 4U);
    bus.mode = M_SNAPSHOT_IDENTITY_MISMATCH;
    controller = make_controller();
    io = make_io(&bus);
    reconcile = false;
    assert(nrf_sensor_transport_refresh_channel(
               &controller, &io, &topology, 4U, &cache[4], &reconcile) == ESP_ERR_INVALID_RESPONSE);
    assert(cache[4].state == NRF_SENSOR_CACHE_IDENTITY_STALE);
    assert(!cache[4].topology_current && reconcile && bus.close == 1U);

    topo(&bus, &topology, 4U);
    init_cache(&topology, cache, 4U);
    bus.fail_close = true;
    bus.mux_fault = true;
    controller = make_controller();
    io = make_io(&bus);
    reconcile = false;
    assert(nrf_sensor_transport_refresh_channel(
               &controller, &io, &topology, 4U, &cache[4], &reconcile) == ESP_FAIL);
    assert(cache[4].state == NRF_SENSOR_CACHE_MUX_FAULT && reconcile);

    topo(&bus, &topology, 7U);
    init_cache(&topology, cache, 7U);
    bus.fail_select = true;
    controller = make_controller();
    io = make_io(&bus);
    reconcile = false;
    assert(nrf_sensor_transport_refresh_channel(
               &controller, &io, &topology, 7U, &cache[7], &reconcile) == ESP_FAIL);
    assert(bus.close == 1U && bus.select == 1U && bus.main_reads == 1U);
    assert(bus.remote_reads == 0U && bus.discovery == 0U);
}

static void test_main_status_read_failure_does_not_poison_remote_cache(void)
{
    /* 2026-10-31 bench: MAIN's own 0x31 reads fail (INVALID_STATE / CRC) while every REMOTE answers.
     * The REMOTE refresh read MAIN first and, on any error, marked this REMOTE's cache stale. */
    const esp_err_t main_errors[] = {
        ESP_ERR_INVALID_STATE, ESP_ERR_TIMEOUT, ESP_ERR_NOT_FOUND, ESP_ERR_INVALID_RESPONSE,
    };
    const event_t expected[] = {
        E_MAIN_READ, E_SELECT, E_REMOTE_READ, E_WRITE, E_SNAPSHOT, E_CLOSE,
    };

    for (unsigned index = 0U; index < sizeof(main_errors) / sizeof(main_errors[0]); ++index) {
        bus_t bus;
        nrf_topology_snapshot_t topology;
        nrf_remote_sensor_cache_t cache[NRF_TOPOLOGY_REMOTE_COUNT];
        topo(&bus, &topology, 2U);
        init_cache(&topology, cache, 2U);
        nrf_sensor_transport_controller_t controller = make_controller();
        nrf_sensor_transport_io_t io = make_io(&bus);
        bool reconcile = false;

        /* A first healthy refresh gives MAIN a status cache entry and the REMOTE a fresh answer. */
        assert(nrf_sensor_transport_refresh_channel(
                   &controller, &io, &topology, 2U, &cache[2], &reconcile) == ESP_OK);
        assert(controller.main_status_cache.valid);
        const uint64_t main_receipt_ms = controller.main_status_cache.esp_receipt_uptime_ms;

        bus.now += 2000U;
        bus.event_count = 0U;
        bus.main_read_error = main_errors[index];
        reconcile = false;
        assert(nrf_sensor_transport_refresh_channel(
                   &controller, &io, &topology, 2U, &cache[2], &reconcile) == ESP_OK);
        /* The REMOTE answered, so its cache is fresh and current. A MAIN read fault must NOT request a
         * topology re-check: the service loop drops the remaining channels of the cycle while a re-check
         * is pending and a re-check takes ~2 s, so a flaky MAIN would starve every REMOTE refresh. The
         * periodic reconcile reads MAIN itself. */
        assert(cache[2].state == NRF_SENSOR_CACHE_OK);
        assert(cache[2].topology_current && cache[2].response_valid);
        assert(cache[2].esp_receipt_uptime_ms == bus.now);
        assert(!reconcile);
        assert_events(&bus, expected, sizeof(expected) / sizeof(expected[0]));
        /* The failed read stored nothing: MAIN's own link status keeps aging towards STALE. */
        assert(controller.main_status_cache.esp_receipt_uptime_ms == main_receipt_ms);
    }
}

static void test_real_remote_loss_still_invalidates_when_main_is_also_failing(void)
{
    bus_t bus;
    nrf_topology_snapshot_t topology;
    nrf_remote_sensor_cache_t cache[NRF_TOPOLOGY_REMOTE_COUNT];
    topo(&bus, &topology, 2U);
    init_cache(&topology, cache, 2U);
    nrf_sensor_transport_controller_t controller = make_controller();
    nrf_sensor_transport_io_t io = make_io(&bus);
    bool reconcile = false;
    assert(nrf_sensor_transport_refresh_channel(
               &controller, &io, &topology, 2U, &cache[2], &reconcile) == ESP_OK);

    /* The REMOTE itself stops answering: that must still stale its cache, MAIN failure or not. */
    bus.mode = M_NACK;
    bus.main_read_error = ESP_ERR_INVALID_STATE;
    reconcile = false;
    assert(nrf_sensor_transport_refresh_channel(
               &controller, &io, &topology, 2U, &cache[2], &reconcile) == ESP_ERR_NOT_FOUND);
    assert(cache[2].state == NRF_SENSOR_CACHE_IDENTITY_STALE);
    assert(!cache[2].topology_current && reconcile);
    assert(bus.close == bus.select);
}

static void test_flaky_main_never_costs_a_remote_its_cache_or_leaves_the_mux_open(void)
{
    bus_t bus;
    nrf_topology_snapshot_t topology;
    nrf_remote_sensor_cache_t cache[NRF_TOPOLOGY_REMOTE_COUNT];
    topo(&bus, &topology, 3U);
    init_cache(&topology, cache, 3U);
    nrf_sensor_transport_controller_t controller = make_controller();
    nrf_sensor_transport_io_t io = make_io(&bus);

    /* MAIN fails on every second refresh for a long stretch (the bench MAIN fails most of its 0x82 reads). */
    for (unsigned cycle = 0U; cycle < 200U; ++cycle) {
        bool reconcile = false;
        bus.event_count = 0U; /* the fake keeps a bounded event log */
        bus.now += 2000U;
        bus.main_read_error = (cycle % 2U) != 0U ? ESP_ERR_INVALID_STATE : ESP_OK;
        assert(nrf_sensor_transport_refresh_channel(
                   &controller, &io, &topology, 3U, &cache[3], &reconcile) == ESP_OK);
        assert(cache[3].state == NRF_SENSOR_CACHE_OK);
        assert(cache[3].topology_current && cache[3].response_valid);
        assert(cache[3].esp_receipt_uptime_ms == bus.now);
        assert(!reconcile);
        assert(bus.sel == -1 && bus.close == bus.select);
    }
}

static void test_failing_main_does_not_hide_a_remote_timeout_or_abort(void)
{
    /* A REMOTE that stays pending still times out, and an abort still releases the mux, while MAIN fails. */
    bus_t bus;
    nrf_topology_snapshot_t topology;
    nrf_remote_sensor_cache_t cache[NRF_TOPOLOGY_REMOTE_COUNT];
    bool reconcile;

    topo(&bus, &topology, 4U);
    init_cache(&topology, cache, 4U);
    bus.mode = M_PENDING;
    bus.main_read_error = ESP_ERR_INVALID_STATE;
    nrf_sensor_transport_controller_t controller = make_controller();
    nrf_sensor_transport_io_t io = make_io(&bus);
    reconcile = false;
    assert(nrf_sensor_transport_refresh_channel(
               &controller, &io, &topology, 4U, &cache[4], &reconcile) == ESP_ERR_TIMEOUT);
    assert(cache[4].state == NRF_SENSOR_CACHE_TIMEOUT);
    assert(bus.select == bus.close);

    topo(&bus, &topology, 4U);
    init_cache(&topology, cache, 4U);
    bus.mode = M_ABORT_AFTER_PENDING;
    bus.main_read_error = ESP_ERR_TIMEOUT;
    controller = make_controller();
    io = make_io(&bus);
    reconcile = false;
    assert(nrf_sensor_transport_refresh_channel(
               &controller, &io, &topology, 4U, &cache[4], &reconcile) == ESP_ERR_INVALID_STATE);
    assert(cache[4].state == NRF_SENSOR_CACHE_ABORTED);
    assert(bus.sel == -1 && bus.close == bus.select);
}

static void test_main_failure_with_an_unready_remote_reports_the_remote_not_main(void)
{
    bus_t bus;
    nrf_topology_snapshot_t topology;
    nrf_remote_sensor_cache_t cache[NRF_TOPOLOGY_REMOTE_COUNT];
    topo(&bus, &topology, 1U);
    init_cache(&topology, cache, 1U);
    bus.mode = M_STATUS_BOOTING;
    bus.main_read_error = ESP_ERR_INVALID_STATE;
    nrf_sensor_transport_controller_t controller = make_controller();
    nrf_sensor_transport_io_t io = make_io(&bus);
    bool reconcile = false;
    assert(nrf_sensor_transport_refresh_channel(
               &controller, &io, &topology, 1U, &cache[1], &reconcile) == ESP_ERR_INVALID_STATE);
    /* The REMOTE's own lifecycle decides; it is not a transport fault and not a stale topology. */
    assert(cache[1].state == NRF_SENSOR_CACHE_SENSOR_ERROR);
    assert(cache[1].topology_current);
    assert(bus.sel == -1 && bus.close == bus.select);
}

static void test_sequence_can_reset_after_new_assignment_epoch(void)
{
    bus_t bus;
    nrf_topology_snapshot_t topology;
    nrf_remote_sensor_cache_t cache[NRF_TOPOLOGY_REMOTE_COUNT];
    nrf_sensor_transport_controller_t controller;
    nrf_sensor_transport_io_t io;
    bool reconcile = false;

    topo(&bus, &topology, 5U);
    init_cache(&topology, cache, 5U);
    bus.snapshot_sequence = 100U;
    controller = make_controller();
    io = make_io(&bus);
    assert(nrf_sensor_transport_refresh_channel(
               &controller, &io, &topology, 5U, &cache[5], &reconcile) == ESP_OK);
    assert(cache[5].sensor.sequence == 100U);

    ++topology.generation;
    ++topology.remotes[5].assignment_request_id;
    bus.remote_epoch = topology.remotes[5].assignment_request_id;
    assert(nrf_sensor_cache_reconcile_topology(&topology, cache) == (uint8_t)(1U << 5U));
    assert(!cache[5].response_valid && cache[5].state == NRF_SENSOR_CACHE_EMPTY);

    bus.snapshot_sequence = 3U;
    reconcile = false;
    assert(nrf_sensor_transport_refresh_channel(
               &controller, &io, &topology, 5U, &cache[5], &reconcile) == ESP_OK);
    assert(cache[5].response_valid && cache[5].sensor.sequence == 3U);
    assert(cache[5].state == NRF_SENSOR_CACHE_OK);
}

/*
 * The nRF keeps the result of the last rejected request in STATUS until the
 * next ASSIGN, so a node can be fully ready and still report INVALID_FRAME.
 */
static void test_sticky_last_request_result_does_not_block_capture(void)
{
    static const uint8_t sticky[] = {
        NRF_UPSTREAM_RESULT_INVALID_FRAME,
        NRF_UPSTREAM_RESULT_UNSUPPORTED_TYPE,
        NRF_UPSTREAM_RESULT_BUSY,
    };

    for (unsigned index = 0U; index < sizeof(sticky) / sizeof(sticky[0]); ++index) {
        bus_t bus;
        nrf_topology_snapshot_t topology;
        nrf_remote_sensor_cache_t cache[NRF_TOPOLOGY_REMOTE_COUNT];
        nrf_sensor_transport_controller_t controller;
        nrf_sensor_transport_io_t io;
        bool reconcile = true;

        topo(&bus, &topology, 3U);
        init_cache(&topology, cache, 3U);
        bus.status_result = sticky[index];
        controller = make_controller();
        io = make_io(&bus);

        assert(nrf_sensor_transport_capture_height_reference(
                   &controller, &io, &topology, 3U, 1U, &reconcile) == ESP_OK);
        assert(!reconcile && bus.height_writes == 1U && bus.close == 1U);

        reconcile = true;
        assert(nrf_sensor_transport_request_imu_calibration(
                   &controller, &io, &topology, 3U, 1U, &reconcile) == ESP_OK);
        assert(!reconcile && bus.imu_writes == 1U && bus.close == 2U);

        reconcile = true;
        assert(nrf_sensor_transport_refresh_channel(
                   &controller, &io, &topology, 3U, &cache[3], &reconcile) == ESP_OK);
        assert(!reconcile && cache[3].state == NRF_SENSOR_CACHE_OK);
        assert(cache[3].upstream_status.result == sticky[index]);
    }
}

static void test_capture_still_requires_ready_assigned_identity(void)
{
    bus_t bus;
    nrf_topology_snapshot_t topology;
    nrf_sensor_transport_controller_t controller;
    nrf_sensor_transport_io_t io;
    bool reconcile = false;

    topo(&bus, &topology, 2U);
    bus.mode = M_STATUS_BOOTING;
    controller = make_controller();
    io = make_io(&bus);
    assert(nrf_sensor_transport_capture_height_reference(
               &controller, &io, &topology, 2U, 1U, &reconcile) == ESP_ERR_INVALID_RESPONSE);
    assert(reconcile && bus.height_writes == 0U && bus.close == 1U);

    reconcile = false;
    assert(nrf_sensor_transport_request_imu_calibration(
               &controller, &io, &topology, 2U, 1U, &reconcile) == ESP_ERR_INVALID_RESPONSE);
    assert(reconcile && bus.imu_writes == 0U && bus.close == 2U);

    topo(&bus, &topology, 2U);
    bus.remote_epoch ^= 0x40U;
    reconcile = false;
    assert(nrf_sensor_transport_capture_height_reference(
               &controller, &io, &topology, 2U, 1U, &reconcile) == ESP_ERR_INVALID_RESPONSE);
    assert(reconcile && bus.height_writes == 0U);
}

static void test_scan_checks_identity_and_releases_mux(void)
{
    bus_t bus;
    nrf_topology_snapshot_t topology;
    bool reconcile = false;
    topo(&bus, &topology, 2U);
    nrf_sensor_transport_io_t io = make_io(&bus);
    assert(nrf_sensor_transport_request_scan(&io, &topology, 2U, 0x12345678U, &reconcile) == ESP_OK);
    assert(!reconcile && bus.scan_writes == 1U && bus.req == 0x12345678U);
    assert(bus.main_reads == 1U && bus.remote_reads == 1U && bus.sel == -1 && bus.close == 1U);
    bus.remote_epoch++;
    assert(nrf_sensor_transport_request_scan(&io, &topology, 2U, 2U, &reconcile) == ESP_ERR_INVALID_RESPONSE);
    assert(reconcile && bus.scan_writes == 1U && bus.close == 2U && bus.sel == -1);
    bus.remote_epoch--;
    bus.fail_close = true;
    assert(nrf_sensor_transport_request_scan(&io, &topology, 2U, 3U, &reconcile) == ESP_FAIL);
    assert(reconcile && bus.scan_writes == 2U && bus.sel == -1);
    assert(nrf_sensor_transport_request_scan(&io, &topology, 2U, 0U, &reconcile) == ESP_ERR_INVALID_ARG);
}

/*
 * The nRF needs tens of milliseconds to sample. Waiting for it must not hold
 * the mux or the shared bus owner (INA3221 and the barometer starved for it).
 */
static void test_bus_is_released_while_waiting_for_the_nrf(void)
{
    bus_t bus;
    nrf_topology_snapshot_t topology;
    nrf_remote_sensor_cache_t cache[NRF_TOPOLOGY_REMOTE_COUNT];
    bool reconcile = false;

    topo(&bus, &topology, 2U);
    init_cache(&topology, cache, 2U);
    bus.mode = M_FOREIGN;
    nrf_sensor_transport_controller_t controller = make_controller();
    nrf_sensor_transport_io_t io = make_io(&bus);

    assert(nrf_sensor_transport_refresh_channel(
               &controller, &io, &topology, 2U, &cache[2], &reconcile) == ESP_OK);
    assert(cache[2].state == NRF_SENSOR_CACHE_OK);
    assert(bus.sleeps > 0U);
    assert(bus.sleeps_with_bus_selected == 0U);
    assert(bus.sel == -1 && bus.select == bus.close);
}

static void test_reselect_failure_after_wait_is_a_transport_error(void)
{
    bus_t bus;
    nrf_topology_snapshot_t topology;
    nrf_remote_sensor_cache_t cache[NRF_TOPOLOGY_REMOTE_COUNT];
    bool reconcile = false;

    topo(&bus, &topology, 3U);
    init_cache(&topology, cache, 3U);
    bus.mode = M_PENDING;
    bus.fail_select_from = 2U;
    nrf_sensor_transport_controller_t controller = make_controller();
    nrf_sensor_transport_io_t io = make_io(&bus);

    assert(nrf_sensor_transport_refresh_channel(
               &controller, &io, &topology, 3U, &cache[3], &reconcile) == ESP_FAIL);
    assert(cache[3].state == NRF_SENSOR_CACHE_TRANSPORT_ERROR);
    assert(reconcile && !cache[3].topology_current);
    assert(bus.sel == -1 && bus.close == 2U);
}

static void test_calibration_defers_during_other_request(mode_t reply)
{
    bus_t bus;
    nrf_topology_snapshot_t topology;
    topo(&bus, &topology, 2U);
    nrf_sensor_transport_controller_t controller = make_controller();
    nrf_sensor_transport_io_t io = make_io(&bus);
    bool reconcile = false;
    bus.mode = M_PENDING;
    assert(nrf_sensor_transport_request_imu_calibration(
        &controller, &io, &topology, 2U, 7U, &reconcile) == ESP_OK);
    assert(bus.imu_writes == 0U && bus.sel == -1);
    bus.mode = M_OK;
    assert(nrf_sensor_transport_request_imu_calibration(
        &controller, &io, &topology, 2U, 7U, &reconcile) == ESP_OK);
    assert(bus.imu_writes == 1U && controller.capture[2].request_id == bus.req);
    bus.mode = M_PENDING;
    assert(nrf_sensor_transport_request_imu_calibration(
        &controller, &io, &topology, 2U, 7U, &reconcile) == ESP_OK);
    assert(controller.capture[2].accepted && bus.imu_writes == 1U);
    /* COM6: terminal capture and an empty concurrent live sample. */
    bus.mode = reply;
    assert(nrf_sensor_transport_request_imu_calibration(
        &controller, &io, &topology, 2U, 7U, &reconcile) == ESP_OK);
    assert(controller.capture[2].confirmed && controller.capture[2].request_id == 0U && bus.imu_writes == 1U);
    /* Workflow can repeat while its display cache still has the old sample. */
    bus.now += 3000U;
    assert(nrf_sensor_transport_request_imu_calibration(
        &controller, &io, &topology, 2U, 7U, &reconcile) == ESP_OK);
    assert(controller.capture[2].request_id == 0U && bus.imu_writes == 1U);
    assert(bus.select == bus.close && !reconcile);
}

static void test_calibration_bounded_retry_and_confirmation(void)
{
    for (unsigned scenario = 0; scenario < 7; ++scenario) {
        bus_t bus;
        nrf_topology_snapshot_t topology;
        topo(&bus, &topology, 2U);
        nrf_sensor_transport_controller_t controller = make_controller();
        nrf_sensor_transport_io_t io = make_io(&bus);
        bool reconcile = false;
        bus.wrong_generation = scenario == 3U || scenario == 6U;
        const uint16_t generation = bus.wrong_generation ? 8U : 7U;
        assert(nrf_sensor_transport_request_imu_calibration(
            &controller, &io, &topology, 2U, generation, &reconcile) == ESP_OK);
        assert(bus.imu_writes == 1U);
        esp_err_t expected = ESP_ERR_INVALID_RESPONSE;
        if (scenario == 0U) {
            /* Only a foreign, older generation permits the bounded retry. */
            bus.previous_generation = true;
            bus.foreign_capture = true;
            assert(nrf_sensor_transport_request_imu_calibration(
                &controller, &io, &topology, 2U, generation, &reconcile) == ESP_OK);
            assert(bus.imu_writes == 2U);
        } else if (scenario == 1U) {
            bus.now += 6000U;
            expected = ESP_ERR_TIMEOUT;
        } else if (scenario == 2U) {
            ++topology.remotes[2].assignment_request_id;
            expected = ESP_ERR_INVALID_STATE;
        } else if (scenario == 4U) {
            bus.mode = M_PENDING;
            assert(nrf_sensor_transport_request_imu_calibration(
                &controller, &io, &topology, 2U, generation, &reconcile) == ESP_OK);
            bus.mode = M_OK;
            bus.foreign_capture = true;
        } else if (scenario == 5U || scenario == 6U) {
            /* Empty refresh alone cannot acknowledge a command. Even after
             * PENDING, a different generation must still be rejected. */
            if (scenario == 6U) {
                bus.mode = M_PENDING;
                assert(nrf_sensor_transport_request_imu_calibration(
                    &controller, &io, &topology, 2U, generation, &reconcile) == ESP_OK);
                assert(controller.capture[2].accepted);
            }
            bus.mode = M_NO_DATA;
        }
        assert(nrf_sensor_transport_request_imu_calibration(
            &controller, &io, &topology, 2U, generation, &reconcile) == expected);
        assert(controller.capture[2].request_id == 0U && bus.select == bus.close);
        assert(bus.imu_writes == (scenario == 0U ? 2U : 1U));
        const unsigned writes = bus.imu_writes;
        const unsigned selects = bus.select;
        bus.now += 3000U;
        assert(nrf_sensor_transport_request_imu_calibration(
            &controller, &io, &topology, 2U, generation, &reconcile) == expected);
        assert(bus.imu_writes == writes && bus.select == selects);
        if (scenario == 2U) bus.remote_epoch = topology.remotes[2].assignment_request_id;
        bus.foreign_capture = false;
        bus.previous_generation = false;
        bus.wrong_generation = false;
        bus.mode = M_OK;
        assert(nrf_sensor_transport_request_imu_calibration(
            &controller, &io, &topology, 2U, generation + 1U, &reconcile) == ESP_OK);
        assert(bus.imu_writes == writes + 1U && bus.wire_generation == generation + 1U);
        assert(nrf_sensor_transport_request_imu_calibration(
            &controller, &io, &topology, 2U, generation + 1U, &reconcile) == ESP_OK);
        assert(controller.capture[2].confirmed && bus.imu_writes == writes + 1U);
    }
}

static void test_capture_close_and_superseding_refresh(void)
{
    for (unsigned scenario = 0; scenario < 2; ++scenario) {
        bus_t bus;
        nrf_topology_snapshot_t topology;
        topo(&bus, &topology, 2U);
        nrf_sensor_transport_controller_t controller = make_controller();
        nrf_sensor_transport_io_t io = make_io(&bus);
        nrf_imu_capture_t *capture = &controller.capture[2];
        bool reconcile = false;
        assert(nrf_sensor_transport_request_imu_calibration(
            &controller, &io, &topology, 2U, 7U, &reconcile) == ESP_OK);
        bus.mode = M_PARTIAL; /* valid IMU, no barometer */
        bus.foreign_capture = scenario == 0;
        bus.fail_close = scenario == 1;
        const esp_err_t err = nrf_sensor_transport_request_imu_calibration(
            &controller, &io, &topology, 2U, 7U, &reconcile);
        assert(bus.imu_writes == 1U);
        if (bus.foreign_capture) {
            assert(err == ESP_ERR_INVALID_RESPONSE && !capture->confirmed);
            assert(!reconcile && capture->request_id == 0U);
            assert(capture->superseded && capture->sent_id == 77U && capture->received_id == 1234U);
        } else {
            assert(err == ESP_FAIL && reconcile && capture->confirmed);
            assert(capture->close_error == ESP_FAIL && capture->sent_id == capture->received_id);
        }
        bus.fail_close = false;
        assert(nrf_sensor_transport_request_imu_calibration(
            &controller, &io, &topology, 2U, 7U, &reconcile) ==
            (bus.foreign_capture ? ESP_ERR_INVALID_RESPONSE : ESP_OK));
        assert(bus.imu_writes == 1U);
    }
}

static void test_accepted_capture_survives_readback_loss(void)
{
    bus_t bus;
    nrf_topology_snapshot_t topology;
    topo(&bus, &topology, 2U);
    nrf_sensor_transport_controller_t controller = make_controller();
    nrf_sensor_transport_io_t io = make_io(&bus);
    nrf_imu_capture_t *capture = &controller.capture[2];
    bool reconcile = false;
    assert(nrf_sensor_transport_request_imu_calibration(
        &controller, &io, &topology, 2U, 7U, &reconcile) == ESP_OK);
    const uint64_t start = capture->started_ms;
    assert(bus.req == 77U && bus.imu_writes == 1U);
    bus.mode = M_PENDING;
    assert(nrf_sensor_transport_request_imu_calibration(
        &controller, &io, &topology, 2U, 7U, &reconcile) == ESP_OK);
    assert(capture->accepted);
    bus.fail_readback = true;
    bus.now += 100U;
    assert(nrf_sensor_transport_request_imu_calibration(
        &controller, &io, &topology, 2U, 7U, &reconcile) == ESP_ERR_TIMEOUT);
    assert(reconcile && bus.sel == -1);
    assert(capture->accepted && capture->request_id == 77U && capture->writes == 1U);
    assert(capture->started_ms == start);
    bus.mode = M_OK; /* Target completed while readback was unavailable. */
    bus.fail_readback = false;
    bus.now += 3000U;
    const unsigned reads = bus.snaps;
    assert(nrf_sensor_transport_request_imu_calibration(
        &controller, &io, &topology, 2U, 7U, &reconcile) == ESP_OK);
    assert(bus.snaps == reads + 1U && capture->confirmed && !reconcile);
    assert(bus.imu_writes == 1U && bus.req == 77U && bus.sel == -1);
}

static void test_readback_faults_preserve_budget_and_deadline(void)
{
    bus_t bus;
    nrf_topology_snapshot_t topology;
    topo(&bus, &topology, 2U);
    nrf_sensor_transport_controller_t controller = make_controller();
    nrf_sensor_transport_io_t io = make_io(&bus);
    bool reconcile = false;
    assert(nrf_sensor_transport_request_imu_calibration(
        &controller, &io, &topology, 2U, 7U, &reconcile) == ESP_OK);
    const uint64_t start = controller.capture[2].started_ms;
    bus.foreign_capture = true;
    bus.previous_generation = true; /* no indication of a completed CAPTURE */
    bus.fail_readback = true;
    bus.now = start + 100U;
    assert(nrf_sensor_transport_request_imu_calibration(
        &controller, &io, &topology, 2U, 7U, &reconcile) == ESP_ERR_TIMEOUT);
    assert(reconcile && controller.capture[2].writes == 1U);
    bus.fail_readback = false;
    bus.now = start + 3000U;
    assert(nrf_sensor_transport_request_imu_calibration(
        &controller, &io, &topology, 2U, 7U, &reconcile) == ESP_OK);
    assert(bus.imu_writes == 2U && bus.req == 77U);
    bus.fail_readback = true;
    bus.now = start + 5900U;
    assert(nrf_sensor_transport_request_imu_calibration(
        &controller, &io, &topology, 2U, 7U, &reconcile) == ESP_ERR_TIMEOUT);
    assert(reconcile && controller.capture[2].writes == 2U);
    topology.stale = true;
    bus.now = start + 6000U;
    assert(nrf_sensor_transport_request_imu_calibration(
        &controller, &io, &topology, 2U, 7U, &reconcile) == ESP_ERR_TIMEOUT);
    assert(controller.capture[2].request_id == 0U);
    topology.stale = false;
    bus.fail_readback = false;
    bus.now += 3000U;
    assert(nrf_sensor_transport_request_imu_calibration(
        &controller, &io, &topology, 2U, 7U, &reconcile) == ESP_ERR_TIMEOUT);
    assert(bus.imu_writes == 2U && bus.select == bus.close);
}

int main(void)
{
    test_readback_faults_preserve_budget_and_deadline();
    test_capture_close_and_superseding_refresh();
    test_accepted_capture_survives_readback_loss();
    test_calibration_bounded_retry_and_confirmation();
    test_calibration_defers_during_other_request(M_OK);
    test_calibration_defers_during_other_request(M_NO_DATA);
    test_cache_identity_lifecycle();
    test_status_cache_survives_busy_topology_refresh();
    test_stale_topology_blocks_sensor_and_calibration_io();
    test_remote_work_continues_while_topology_is_stale_only_because_main_failed();
    test_other_stale_causes_still_block_remote_work();
    test_success_order_and_no_discovery();
    test_final_result_mapping_and_timestamps();
    test_status_cache_retains_lifecycle_result_flags();
    test_fresh_booting_status_is_retained_without_reconcile();
    test_foreign_retry_and_second_conflict();
    test_timeout_abort_and_faults();
    test_main_status_read_failure_does_not_poison_remote_cache();
    test_real_remote_loss_still_invalidates_when_main_is_also_failing();
    test_flaky_main_never_costs_a_remote_its_cache_or_leaves_the_mux_open();
    test_failing_main_does_not_hide_a_remote_timeout_or_abort();
    test_main_failure_with_an_unready_remote_reports_the_remote_not_main();
    test_sequence_can_reset_after_new_assignment_epoch();
    test_sticky_last_request_result_does_not_block_capture();
    test_capture_still_requires_ready_assigned_identity();
    test_scan_checks_identity_and_releases_mux();
    test_bus_is_released_while_waiting_for_the_nrf();
    test_reselect_failure_after_wait_is_a_transport_error();
    return 0;
}

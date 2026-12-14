#include "nrf_sensor_transport.h"

#include <stddef.h>
#include <string.h>

static bool hardware_id_equal(
    const nrf_topology_node_snapshot_t *left,
    const nrf_topology_node_snapshot_t *right)
{
    return left->hardware_id_length == right->hardware_id_length &&
           left->hardware_id_length > 0U &&
           memcmp(left->hardware_id, right->hardware_id, left->hardware_id_length) == 0;
}

static bool node_identity_equal(
    const nrf_topology_node_snapshot_t *left,
    const nrf_topology_node_snapshot_t *right)
{
    return hardware_id_equal(left, right) &&
           left->node_id == right->node_id &&
           left->mux_channel == right->mux_channel &&
           left->current_address == right->current_address &&
           left->assignment_request_id == right->assignment_request_id;
}

static nrf_sensor_cache_state_t state_for_sensor_result(uint8_t result)
{
    switch (result) {
    case NRF_UPSTREAM_SENSOR_RESULT_OK:
        return NRF_SENSOR_CACHE_OK;
    case NRF_UPSTREAM_SENSOR_RESULT_PARTIAL:
        return NRF_SENSOR_CACHE_PARTIAL;
    case NRF_UPSTREAM_SENSOR_RESULT_NO_DATA:
        return NRF_SENSOR_CACHE_NO_DATA;
    case NRF_UPSTREAM_SENSOR_RESULT_BUSY:
        return NRF_SENSOR_CACHE_SENSOR_BUSY;
    case NRF_UPSTREAM_SENSOR_RESULT_NOT_READY:
    case NRF_UPSTREAM_SENSOR_RESULT_NOT_REMOTE:
    case NRF_UPSTREAM_SENSOR_RESULT_INTERNAL_ERROR:
    default:
        return NRF_SENSOR_CACHE_SENSOR_ERROR;
    }
}

static void cache_bind_identity(
    nrf_remote_sensor_cache_t *cache,
    const nrf_topology_node_snapshot_t *node,
    uint32_t generation)
{
    memset(cache, 0, sizeof(*cache));
    cache->identity_valid = true;
    cache->topology_current = true;
    cache->identity = *node;
    cache->topology_generation = generation;
    cache->state = NRF_SENSOR_CACHE_EMPTY;
    cache->last_attempt_state = NRF_SENSOR_CACHE_EMPTY;
}

static void cache_mark_topology_stale(nrf_remote_sensor_cache_t *cache)
{
    if (!cache->identity_valid) {
        return;
    }
    cache->topology_current = false;
    if (cache->state != NRF_SENSOR_CACHE_MUX_FAULT &&
        cache->state != NRF_SENSOR_CACHE_IDENTITY_STALE) {
        cache->state = NRF_SENSOR_CACHE_TOPOLOGY_STALE;
    }
}

esp_err_t nrf_sensor_transport_controller_init(
    nrf_sensor_transport_controller_t *controller,
    const nrf_sensor_transport_config_t *config)
{
    if (controller == NULL || config == NULL ||
        config->timeout_ms == 0U || config->poll_interval_ms == 0U ||
        config->poll_interval_ms > config->timeout_ms) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(controller, 0, sizeof(*controller));
    controller->config = *config;
    controller->next_request_id = config->request_seed == 0U ? 1U : config->request_seed;
    return ESP_OK;
}

uint8_t nrf_sensor_cache_reconcile_topology(
    const nrf_topology_snapshot_t *topology,
    nrf_remote_sensor_cache_t cache[NRF_TOPOLOGY_REMOTE_COUNT])
{
    uint8_t initial_mask = 0U;
    size_t channel;

    if (topology == NULL || cache == NULL) {
        return 0U;
    }
    if (nrf_topology_remote_data_stale(topology)) {
        for (channel = 0U; channel < NRF_TOPOLOGY_REMOTE_COUNT; ++channel) {
            cache_mark_topology_stale(&cache[channel]);
        }
        return 0U;
    }

    for (channel = 0U; channel < NRF_TOPOLOGY_REMOTE_COUNT; ++channel) {
        const nrf_topology_node_snapshot_t *node = &topology->remotes[channel];
        nrf_remote_sensor_cache_t *entry = &cache[channel];

        if (node->state == NRF_TOPOLOGY_NODE_ASSIGNED) {
            if (!entry->identity_valid || !node_identity_equal(&entry->identity, node)) {
                cache_bind_identity(entry, node, topology->generation);
            }
            else {
                entry->identity = *node;
                entry->topology_generation = topology->generation;
                entry->topology_current = true;
                if (entry->state == NRF_SENSOR_CACHE_TOPOLOGY_STALE) {
                    entry->state = entry->last_attempt_state;
                }
            }

            if (!entry->initial_refresh_issued) {
                entry->initial_refresh_issued = true;
                initial_mask |= (uint8_t)(1U << channel);
            }
            continue;
        }

        if (node->state == NRF_TOPOLOGY_NODE_ABSENT) {
            memset(entry, 0, sizeof(*entry));
            entry->state = NRF_SENSOR_CACHE_EMPTY;
            entry->last_attempt_state = NRF_SENSOR_CACHE_EMPTY;
            continue;
        }

        cache_mark_topology_stale(entry);
    }

    return initial_mask;
}

static uint32_t next_request_id(nrf_sensor_transport_controller_t *controller)
{
    uint32_t id = controller->next_request_id;
    if (id == 0U) {
        id = 1U;
    }
    controller->next_request_id = id + 1U;
    if (controller->next_request_id == 0U) {
        controller->next_request_id = 1U;
    }
    return id;
}

static bool status_identity_matches_node(
    const nrf_upstream_status_t *status,
    const nrf_topology_node_snapshot_t *node,
    uint8_t expected_role)
{
    if (status == NULL || node == NULL ||
        status->hardware_id_length > NRF_UPSTREAM_PROTOCOL_HW_ID_MAX ||
        status->hardware_id_length != node->hardware_id_length ||
        status->hardware_id_length == 0U ||
        memcmp(status->hardware_id, node->hardware_id, status->hardware_id_length) != 0 ||
        status->request_id != node->assignment_request_id ||
        status->role != expected_role ||
        status->node_id != node->node_id ||
        status->mux_channel != node->mux_channel ||
        status->target_address != node->current_address) {
        return false;
    }
    return true;
}

static void status_cache_store(
    nrf_upstream_status_cache_t *cache,
    const nrf_upstream_status_t *status,
    const nrf_topology_node_snapshot_t *node,
    uint8_t expected_role,
    uint64_t receipt_uptime_ms)
{
    if (cache == NULL || status == NULL || node == NULL) {
        return;
    }
    cache->valid = true;
    cache->identity_matches = status_identity_matches_node(status, node, expected_role);
    cache->identity = *node;
    cache->lifecycle = status->lifecycle;
    cache->result = status->result;
    cache->flags = status->flags;
    cache->esp_receipt_uptime_ms = receipt_uptime_ms;
}

/*
 * Readiness only. status->result is the outcome of the last request the node
 * saw and the nRF keeps a rejected request's result (e.g. INVALID_FRAME) until
 * the next ASSIGN completes, so requiring RESULT_OK here made every CAPTURE and
 * refresh fail with INVALID_RESPONSE after one stray frame. The result stays
 * visible in the status caches.
 */
static bool status_is_ready(const nrf_upstream_status_t *status)
{
    return status != NULL &&
        status->lifecycle == NRF_UPSTREAM_LIFECYCLE_READY &&
        (status->flags & NRF_UPSTREAM_STATUS_FLAG_ASSIGNED) != 0U &&
        (status->flags & NRF_UPSTREAM_STATUS_FLAG_TARGET_REGISTERED) != 0U;
}

static bool status_matches_node(
    const nrf_upstream_status_t *status,
    const nrf_topology_node_snapshot_t *node,
    uint8_t expected_role)
{
    return status_identity_matches_node(status, node, expected_role) &&
        status_is_ready(status);
}

static void mark_failure(
    nrf_remote_sensor_cache_t *cache,
    nrf_sensor_cache_state_t state,
    bool stale)
{
    cache->state = state;
    cache->last_attempt_state = state;
    if (stale) {
        cache->topology_current = false;
    }
}

static bool io_aborted(const nrf_sensor_transport_io_t *io)
{
    return io->abort_requested != NULL && io->abort_requested(io->context);
}

static esp_err_t close_with_dominance(
    const nrf_sensor_transport_io_t *io,
    nrf_remote_sensor_cache_t *cache,
    bool *request_topology_reconcile)
{
    const esp_err_t close_err = io->mux_close(io->context);
    if (close_err != ESP_OK) {
        const bool faulted = io->mux_faulted != NULL && io->mux_faulted(io->context);
        cache->state = faulted ? NRF_SENSOR_CACHE_MUX_FAULT : NRF_SENSOR_CACHE_TRANSPORT_ERROR;
        cache->last_attempt_state = cache->state;
        cache->topology_current = false;
        *request_topology_reconcile = true;
    }
    return close_err;
}

static void mark_read_failure(
    esp_err_t err,
    nrf_remote_sensor_cache_t *cache,
    bool *request_topology_reconcile)
{
    if (err == ESP_ERR_INVALID_RESPONSE) {
        mark_failure(cache, NRF_SENSOR_CACHE_PROTOCOL_ERROR, true);
    }
    else if (err == ESP_ERR_NOT_FOUND) {
        mark_failure(cache, NRF_SENSOR_CACHE_IDENTITY_STALE, true);
    }
    else {
        mark_failure(cache, NRF_SENSOR_CACHE_TRANSPORT_ERROR, true);
    }
    *request_topology_reconcile = true;
}

static bool deadline_reached(
    const nrf_sensor_transport_controller_t *controller,
    const nrf_sensor_transport_io_t *io,
    uint64_t started_ms)
{
    const uint64_t now = io->now_ms(io->context);
    return now - started_ms >= (uint64_t)controller->config.timeout_ms;
}

esp_err_t nrf_sensor_transport_refresh_channel(
    nrf_sensor_transport_controller_t *controller,
    const nrf_sensor_transport_io_t *io,
    const nrf_topology_snapshot_t *topology,
    uint8_t channel,
    nrf_remote_sensor_cache_t *cache,
    bool *request_topology_reconcile)
{
    nrf_upstream_status_t status;
    nrf_upstream_sensor_snapshot_t sensor;
    nrf_upstream_sensor_refresh_t request;
    const nrf_topology_node_snapshot_t *remote;
    uint64_t started_ms;
    bool resend_used = false;
    bool selected = false;
    esp_err_t err = ESP_OK;

    if (controller == NULL || io == NULL || topology == NULL || cache == NULL ||
        request_topology_reconcile == NULL || channel >= NRF_TOPOLOGY_REMOTE_COUNT ||
        io->mux_select == NULL || io->mux_close == NULL || io->read_status == NULL ||
        io->write_sensor_refresh == NULL || io->read_remote_snapshot == NULL ||
        io->sleep_ms == NULL || io->now_ms == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    *request_topology_reconcile = false;
    if (nrf_topology_remote_data_stale(topology)) {
        cache_mark_topology_stale(cache);
        *request_topology_reconcile = true;
        return ESP_ERR_INVALID_STATE;
    }
    remote = &topology->remotes[channel];
    if (!topology->tca_available || topology->tca_fault) {
        mark_failure(
            cache,
            topology->tca_fault ? NRF_SENSOR_CACHE_MUX_FAULT : NRF_SENSOR_CACHE_TOPOLOGY_STALE,
            true);
        *request_topology_reconcile = topology->tca_fault;
        return ESP_ERR_INVALID_STATE;
    }
    if (remote->state != NRF_TOPOLOGY_NODE_ASSIGNED || !cache->identity_valid ||
        !node_identity_equal(&cache->identity, remote)) {
        mark_failure(cache, NRF_SENSOR_CACHE_TOPOLOGY_STALE, true);
        *request_topology_reconcile = true;
        return ESP_ERR_INVALID_STATE;
    }
    if (!nrf_topology_main_state_allows_remote_work(topology)) {
        mark_failure(cache, NRF_SENSOR_CACHE_TOPOLOGY_STALE, true);
        *request_topology_reconcile = true;
        return ESP_ERR_INVALID_STATE;
    }

    request.request_id = next_request_id(controller);
    request.imu_only = io->imu_only;
    cache->sensor_request_id = request.request_id;
    cache->state = NRF_SENSOR_CACHE_PENDING;
    cache->last_attempt_state = NRF_SENSOR_CACHE_PENDING;
    started_ms = io->now_ms(io->context);

    if (io_aborted(io)) {
        mark_failure(cache, NRF_SENSOR_CACHE_ABORTED, false);
        return ESP_ERR_INVALID_STATE;
    }

    if (topology->main.state == NRF_TOPOLOGY_NODE_ASSIGNED) {
        memset(&status, 0, sizeof(status));
        err = io->read_status(io->context, NRF_UPSTREAM_ADDRESS_MAIN, &status);
        if (err != ESP_OK) {
            /*
             * MAIN is a different device on a different address: its own read fault says nothing about
             * this REMOTE (2026-10-31 bench: MAIN reads failed while every REMOTE answered, and each
             * failure turned all REMOTE caches stale and their values into '--'). Keep MAIN's last
             * status aging on its own and read the REMOTE as usual; a REMOTE that really is gone fails
             * its own read below. No topology re-check is requested here: while one is pending the
             * service loop drops the other channels of the cycle, and a re-check takes ~2 s, so a flaky
             * MAIN would starve all REMOTE refreshes. The periodic reconcile reads MAIN itself.
             */
            err = ESP_OK;
        }
        else {
            status_cache_store(
                &controller->main_status_cache,
                &status,
                &topology->main,
                NRF_UPSTREAM_ROLE_MAIN,
                io->now_ms(io->context));
            if (!controller->main_status_cache.identity_matches) {
                mark_failure(cache, NRF_SENSOR_CACHE_IDENTITY_STALE, true);
                *request_topology_reconcile = true;
                err = ESP_ERR_INVALID_RESPONSE;
                goto done;
            }
        }
    }

    err = io->mux_select(io->context, channel);
    if (err != ESP_OK) {
        mark_failure(cache, NRF_SENSOR_CACHE_TRANSPORT_ERROR, true);
        *request_topology_reconcile = true;
        {
            const esp_err_t close_err = close_with_dominance(io, cache, request_topology_reconcile);
            return close_err != ESP_OK ? close_err : err;
        }
    }
    selected = true;

    memset(&status, 0, sizeof(status));
    err = io->read_status(io->context, NRF_UPSTREAM_ADDRESS_REMOTE, &status);
    if (err != ESP_OK) {
        mark_read_failure(err, cache, request_topology_reconcile);
        goto done;
    }
    status_cache_store(
        &cache->upstream_status,
        &status,
        remote,
        NRF_UPSTREAM_ROLE_REMOTE,
        io->now_ms(io->context));
    if (!cache->upstream_status.identity_matches) {
        mark_failure(cache, NRF_SENSOR_CACHE_IDENTITY_STALE, true);
        *request_topology_reconcile = true;
        err = ESP_ERR_INVALID_RESPONSE;
        goto done;
    }
    if (!status_is_ready(&status)) {
        mark_failure(cache, NRF_SENSOR_CACHE_SENSOR_ERROR, false);
        err = ESP_ERR_INVALID_STATE;
        goto done;
    }

    err = io->write_sensor_refresh(io->context, &request);
    if (err != ESP_OK) {
        mark_read_failure(err, cache, request_topology_reconcile);
        goto done;
    }

    for (;;) {
        if (io_aborted(io)) {
            mark_failure(cache, NRF_SENSOR_CACHE_ABORTED, false);
            err = ESP_ERR_INVALID_STATE;
            goto done;
        }
        if (deadline_reached(controller, io, started_ms)) {
            mark_failure(cache, NRF_SENSOR_CACHE_TIMEOUT, false);
            err = ESP_ERR_TIMEOUT;
            goto done;
        }
        if (!selected) {
            /* Back from a wait with the bus released; every snapshot below is
             * re-verified against the node identity and request id. */
            err = io->mux_select(io->context, channel);
            if (err != ESP_OK) {
                mark_failure(cache, NRF_SENSOR_CACHE_TRANSPORT_ERROR, true);
                *request_topology_reconcile = true;
                {
                    const esp_err_t close_err =
                        close_with_dominance(io, cache, request_topology_reconcile);
                    return close_err != ESP_OK ? close_err : err;
                }
            }
            selected = true;
        }

        memset(&status, 0, sizeof(status));
        memset(&sensor, 0, sizeof(sensor));
        err = io->read_remote_snapshot(io->context, &status, &sensor);
        if (err != ESP_OK) {
            mark_read_failure(err, cache, request_topology_reconcile);
            goto done;
        }
        status_cache_store(
            &cache->upstream_status,
            &status,
            remote,
            NRF_UPSTREAM_ROLE_REMOTE,
            io->now_ms(io->context));
        if (!cache->upstream_status.identity_matches) {
            mark_failure(cache, NRF_SENSOR_CACHE_IDENTITY_STALE, true);
            *request_topology_reconcile = true;
            err = ESP_ERR_INVALID_RESPONSE;
            goto done;
        }
        if (!status_is_ready(&status)) {
            mark_failure(cache, NRF_SENSOR_CACHE_SENSOR_ERROR, false);
            err = ESP_ERR_INVALID_STATE;
            goto done;
        }

        if (sensor.request_id == request.request_id) {
            if (sensor.result == NRF_UPSTREAM_SENSOR_RESULT_PENDING) {
                /* Keep polling the accepted request. */
            }
            else {
                cache->sensor = sensor;
                cache->response_valid = true;
                cache->esp_receipt_uptime_ms = io->now_ms(io->context);
                cache->env_receipt_uptime_ms = (sensor.valid_mask & NRF_UPSTREAM_SENSOR_VALID_ENV) != 0U
                    ? cache->esp_receipt_uptime_ms : 0U;
                cache->state = state_for_sensor_result(sensor.result);
                cache->last_attempt_state = cache->state;
                if (sensor.result == NRF_UPSTREAM_SENSOR_RESULT_NOT_REMOTE) {
                    cache->topology_current = false;
                    *request_topology_reconcile = true;
                }
                err = ESP_OK;
                goto done;
            }
        }
        else if (sensor.result != NRF_UPSTREAM_SENSOR_RESULT_PENDING) {
            if (resend_used) {
                mark_failure(cache, NRF_SENSOR_CACHE_SENSOR_BUSY, false);
                err = ESP_ERR_INVALID_STATE;
                goto done;
            }
            err = io->write_sensor_refresh(io->context, &request);
            if (err != ESP_OK) {
                mark_read_failure(err, cache, request_topology_reconcile);
                goto done;
            }
            resend_used = true;
        }

        /*
         * The nRF needs tens of milliseconds to sample. Hold neither the mux
         * nor the shared bus owner while waiting, or INA3221 and the other bus
         * clients starve for the whole refresh.
         */
        selected = false;
        {
            const esp_err_t close_err =
                close_with_dominance(io, cache, request_topology_reconcile);
            if (close_err != ESP_OK) {
                return close_err;
            }
        }
        io->sleep_ms(io->context, controller->config.poll_interval_ms);
    }

done:
    if (selected) {
        const esp_err_t close_err = close_with_dominance(io, cache, request_topology_reconcile);
        if (close_err != ESP_OK) {
            return close_err;
        }
    }
    return err;
}

esp_err_t nrf_sensor_transport_capture_height_reference(
    nrf_sensor_transport_controller_t *controller,
    const nrf_sensor_transport_io_t *io,
    const nrf_topology_snapshot_t *topology,
    uint8_t channel,
    uint16_t generation,
    bool *request_topology_reconcile)
{
    nrf_upstream_status_t status;
    nrf_upstream_height_reference_t request;
    const nrf_topology_node_snapshot_t *remote;
    bool selected = false;
    esp_err_t err;

    if (controller == NULL || io == NULL || topology == NULL ||
        request_topology_reconcile == NULL || channel >= NRF_TOPOLOGY_REMOTE_COUNT ||
        generation == 0U || io->mux_select == NULL || io->mux_close == NULL ||
        io->read_status == NULL || io->write_height_reference == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    *request_topology_reconcile = false;
    remote = &topology->remotes[channel];
    if (nrf_topology_remote_data_stale(topology) || !topology->tca_available || topology->tca_fault ||
        remote->state != NRF_TOPOLOGY_NODE_ASSIGNED ||
        !nrf_topology_main_state_allows_remote_work(topology)) {
        *request_topology_reconcile = topology->tca_fault ||
            remote->state == NRF_TOPOLOGY_NODE_ASSIGNED;
        return ESP_ERR_INVALID_STATE;
    }
    if (io->abort_requested != NULL && io->abort_requested(io->context)) {
        return ESP_ERR_INVALID_STATE;
    }

    err = io->mux_select(io->context, channel);
    if (err != ESP_OK) {
        *request_topology_reconcile = true;
        const esp_err_t close_err = io->mux_close(io->context);
        return close_err != ESP_OK ? close_err : err;
    }
    selected = true;

    if (topology->main.state == NRF_TOPOLOGY_NODE_ASSIGNED) {
        memset(&status, 0, sizeof(status));
        err = io->read_status(io->context, NRF_UPSTREAM_ADDRESS_MAIN, &status);
        if (err != ESP_OK || !status_matches_node(&status, &topology->main, NRF_UPSTREAM_ROLE_MAIN)) {
            *request_topology_reconcile = true;
            err = err == ESP_OK ? ESP_ERR_INVALID_RESPONSE : err;
            goto done;
        }
    }

    memset(&status, 0, sizeof(status));
    err = io->read_status(io->context, NRF_UPSTREAM_ADDRESS_REMOTE, &status);
    if (err != ESP_OK || !status_matches_node(&status, remote, NRF_UPSTREAM_ROLE_REMOTE)) {
        *request_topology_reconcile = true;
        err = err == ESP_OK ? ESP_ERR_INVALID_RESPONSE : err;
        goto done;
    }

    request.action = io->cancel_height_reference ? NRF_UPSTREAM_HEIGHT_REFERENCE_CANCEL
        : NRF_UPSTREAM_HEIGHT_REFERENCE_CAPTURE;
    request.request_id = next_request_id(controller);
    request.generation = generation;
    err = io->write_height_reference(io->context, &request);
    if (err != ESP_OK) {
        *request_topology_reconcile = true;
    }

done:
    if (selected) {
        const esp_err_t close_err = io->mux_close(io->context);
        if (close_err != ESP_OK) {
            *request_topology_reconcile = true;
            return close_err;
        }
    }
    return err;
}

static esp_err_t capture_failed(nrf_imu_capture_t *capture, esp_err_t error)
{
    capture->request_id = 0U;
    capture->confirmed = false;
    capture->terminal_error = error;
    return error;
}

esp_err_t nrf_sensor_transport_request_imu_calibration(
    nrf_sensor_transport_controller_t *controller,
    const nrf_sensor_transport_io_t *io,
    const nrf_topology_snapshot_t *topology,
    uint8_t channel,
    uint16_t generation,
    bool *request_topology_reconcile)
{
    nrf_upstream_status_t status;
    nrf_upstream_imu_calibrate_t request;
    const nrf_topology_node_snapshot_t *remote;
    bool selected = false;
    esp_err_t err;

    if (controller == NULL || io == NULL || topology == NULL ||
        request_topology_reconcile == NULL || channel >= NRF_TOPOLOGY_REMOTE_COUNT ||
        io->mux_select == NULL || io->mux_close == NULL ||
        io->read_status == NULL || io->write_imu_calibration == NULL ||
        io->read_remote_snapshot == NULL || io->now_ms == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    *request_topology_reconcile = false;
    remote = &topology->remotes[channel];
    nrf_imu_capture_t *capture = &controller->capture[channel];
    const uint64_t now = io->now_ms(io->context);
    if (capture->generation == generation && capture->terminal_error != ESP_OK) {
        return capture->terminal_error;
    }
    if (capture->request_id != 0U) {
        if (capture->generation != generation) return ESP_ERR_INVALID_STATE;
        /* A transport timeout is retryable. Only elapsed time expires the
         * capture, including time spent waiting for topology recovery. */
        if (now - capture->started_ms >= 5000ULL + 2ULL * controller->config.timeout_ms) {
            return capture_failed(capture, ESP_ERR_TIMEOUT);
        }
    }
    if (nrf_topology_remote_data_stale(topology) || !topology->tca_available || topology->tca_fault ||
        remote->state != NRF_TOPOLOGY_NODE_ASSIGNED ||
        !nrf_topology_main_state_allows_remote_work(topology)) {
        *request_topology_reconcile = topology->tca_fault ||
            remote->state == NRF_TOPOLOGY_NODE_ASSIGNED;
        return ESP_ERR_INVALID_STATE;
    }
    if (io->abort_requested != NULL && io->abort_requested(io->context)) {
        return ESP_ERR_INVALID_STATE;
    }
    if ((capture->confirmed || capture->request_id != 0U) && capture->generation == generation) {
        if (!node_identity_equal(&capture->identity, remote)) {
            *request_topology_reconcile = true;
            return capture_failed(capture, ESP_ERR_INVALID_STATE);
        }
        if (capture->confirmed) return ESP_OK;
    } else {
        memset(capture, 0, sizeof(*capture));
        capture->identity = *remote;
        capture->generation = generation;
        capture->started_ms = now;
        capture->request_id = next_request_id(controller);
    }

    err = io->mux_select(io->context, channel);
    if (err != ESP_OK) {
        *request_topology_reconcile = true;
        const esp_err_t close_err = io->mux_close(io->context);
        return close_err != ESP_OK ? close_err : err;
    }
    selected = true;

    if (topology->main.state == NRF_TOPOLOGY_NODE_ASSIGNED) {
        memset(&status, 0, sizeof(status));
        err = io->read_status(io->context, NRF_UPSTREAM_ADDRESS_MAIN, &status);
        if (err != ESP_OK || !status_matches_node(&status, &topology->main, NRF_UPSTREAM_ROLE_MAIN)) {
            *request_topology_reconcile = true;
            err = err == ESP_OK ? ESP_ERR_INVALID_RESPONSE : err;
            goto done;
        }
    }

    memset(&status, 0, sizeof(status));
    err = io->read_status(io->context, NRF_UPSTREAM_ADDRESS_REMOTE, &status);
    if (err != ESP_OK || !status_matches_node(&status, remote, NRF_UPSTREAM_ROLE_REMOTE)) {
        *request_topology_reconcile = true;
        err = err == ESP_OK ? ESP_ERR_INVALID_RESPONSE : err;
        goto done;
    }
    nrf_upstream_sensor_snapshot_t sensor = {0};
    err = io->read_remote_snapshot(io->context, &status, &sensor);
    if (err != ESP_OK || !status_matches_node(&status, remote, NRF_UPSTREAM_ROLE_REMOTE)) {
        *request_topology_reconcile = true;
        err = err == ESP_OK ? ESP_ERR_INVALID_RESPONSE : err;
        goto done;
    }

    capture->received_id = sensor.request_id;
    capture->received_generation = sensor.imu_cal_generation;
    capture->received_state = sensor.imu_cal_state;
    capture->received_result = sensor.result;
    if (sensor.result == NRF_UPSTREAM_SENSOR_RESULT_PENDING) {
        if (sensor.request_id == capture->request_id && capture->writes != 0U) {
            capture->accepted = true;
        }
        goto done;
    }
    if (sensor.request_id == capture->request_id && capture->writes != 0U) {
        /* The nRF publishes the completed capture alongside an independent
         * refresh. An empty refresh after our PENDING is not a failed capture.
         * This acknowledges only the command, never a live sensor sample. */
        const bool empty_refresh = capture->accepted &&
            sensor.result == NRF_UPSTREAM_SENSOR_RESULT_NO_DATA && sensor.valid_mask == 0U;
        if (sensor.imu_cal_generation != generation ||
            sensor.imu_cal_state != NRF_UPSTREAM_IMU_CALIBRATION_CALIBRATED ||
            (sensor.result != NRF_UPSTREAM_SENSOR_RESULT_OK &&
             sensor.result != NRF_UPSTREAM_SENSOR_RESULT_PARTIAL && !empty_refresh)) {
            err = capture_failed(capture, ESP_ERR_INVALID_RESPONSE);
        } else {
            capture->confirmed = true;
            capture->request_id = 0U;
        }
        goto done;
    }
    /* Never restart an accepted capture if its result was superseded. */
    /* A newer refresh may replace a completed command before our first
     * read. Never issue a second capture for a terminal generation.
     * A matching generation alone is not a correlated acknowledgement. */
    capture->superseded = capture->writes != 0U && (capture->accepted ||
        (sensor.imu_cal_generation == generation &&
         (sensor.imu_cal_state == NRF_UPSTREAM_IMU_CALIBRATION_CALIBRATED ||
          sensor.imu_cal_state == NRF_UPSTREAM_IMU_CALIBRATION_REJECTED_MOVING ||
          sensor.imu_cal_state == NRF_UPSTREAM_IMU_CALIBRATION_REJECTED_GRAVITY ||
          sensor.imu_cal_state == NRF_UPSTREAM_IMU_CALIBRATION_SENSOR_INVALID)));
    if (capture->superseded || capture->writes >= 2U) {
        err = capture_failed(capture, ESP_ERR_INVALID_RESPONSE);
        goto done;
    }
    if (sensor.request_id == capture->request_id) {
        capture->request_id = next_request_id(controller);
    }
    capture->sent_id = capture->request_id;
    ++capture->writes;
    request.action = NRF_UPSTREAM_IMU_CALIBRATE_CAPTURE;
    request.request_id = capture->request_id;
    request.generation = generation;
    err = io->write_imu_calibration(io->context, &request);
    if (err != ESP_OK) {
        *request_topology_reconcile = true;
    }

done:
    if (selected) {
        const esp_err_t close_err = io->mux_close(io->context);
        capture->close_error = close_err;
        if (close_err != ESP_OK) {
            *request_topology_reconcile = true;
            return close_err;
        }
    }
    return err;
}

esp_err_t nrf_sensor_transport_request_scan(
    const nrf_sensor_transport_io_t *io, const nrf_topology_snapshot_t *topology,
    uint8_t channel, uint32_t request_id, bool *request_topology_reconcile)
{
    nrf_upstream_status_t status = {0};
    const nrf_topology_node_snapshot_t *remote;
    esp_err_t err;
    if (io == NULL || topology == NULL || request_topology_reconcile == NULL ||
        channel >= NRF_TOPOLOGY_REMOTE_COUNT || request_id == 0U ||
        io->mux_select == NULL || io->mux_close == NULL || io->read_status == NULL ||
        io->write_sensor_scan == NULL) return ESP_ERR_INVALID_ARG;
    *request_topology_reconcile = false;
    remote = &topology->remotes[channel];
    if (nrf_topology_remote_data_stale(topology) || !topology->tca_available || topology->tca_fault ||
        remote->state != NRF_TOPOLOGY_NODE_ASSIGNED ||
        !nrf_topology_main_state_allows_remote_work(topology)) {
        *request_topology_reconcile = topology->tca_fault || remote->state == NRF_TOPOLOGY_NODE_ASSIGNED;
        return ESP_ERR_INVALID_STATE;
    }
    if (io->abort_requested != NULL && io->abort_requested(io->context)) return ESP_ERR_INVALID_STATE;
    err = io->mux_select(io->context, channel);
    if (err == ESP_OK && topology->main.state == NRF_TOPOLOGY_NODE_ASSIGNED) {
        err = io->read_status(io->context, NRF_UPSTREAM_ADDRESS_MAIN, &status);
        if (err == ESP_OK && !status_matches_node(&status, &topology->main, NRF_UPSTREAM_ROLE_MAIN))
            err = ESP_ERR_INVALID_RESPONSE;
    }
    if (err == ESP_OK) {
        memset(&status, 0, sizeof(status));
        err = io->read_status(io->context, NRF_UPSTREAM_ADDRESS_REMOTE, &status);
        if (err == ESP_OK && !status_matches_node(&status, remote, NRF_UPSTREAM_ROLE_REMOTE))
            err = ESP_ERR_INVALID_RESPONSE;
    }
    if (err == ESP_OK) {
        const nrf_upstream_sensor_refresh_t request = {.request_id = request_id};
        err = io->write_sensor_scan(io->context, &request);
    }
    if (err != ESP_OK) *request_topology_reconcile = true;
    const esp_err_t close_err = io->mux_close(io->context);
    if (close_err != ESP_OK) {
        *request_topology_reconcile = true;
        return close_err;
    }
    return err;
}

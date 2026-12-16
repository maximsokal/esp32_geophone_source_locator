#include "pb2_bridge_policy.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

uint32_t pb2_bridge_derive_session_epoch(const char *session_id) {
    uint32_t h = 2166136261U;
    if (session_id == NULL) {
        return 2U;
    }
    while (*session_id != '\0') {
        h ^= (uint8_t)(*session_id++);
        h *= 16777619U;
    }
    return (h < 2U) ? 2U : h;
}

void pb2_bridge_build_geometry_update(
    uint32_t session_epoch,
    uint32_t geometry_revision,
    pb2_geometry_source_t source,
    const pb2_pod_geom_input_t pods[PB2_PROTO_CHANNEL_COUNT],
    float propagation_speed_mps,
    pb2_geometry_update_t *out_geom
) {
    if (out_geom == NULL) {
        return;
    }
    memset(out_geom, 0, sizeof(*out_geom));
    out_geom->session_epoch = session_epoch;
    out_geom->geometry_revision = (geometry_revision != 0U) ? geometry_revision : 1U;
    out_geom->geometry_source = (uint8_t)source;
    out_geom->sensor_count = PB2_PROTO_CHANNEL_COUNT;
    out_geom->propagation_speed_mps =
        (isfinite(propagation_speed_mps) && propagation_speed_mps > 0.0f)
            ? propagation_speed_mps
            : 0.0f;

    if (pods == NULL) {
        out_geom->valid = 0U;
        return;
    }

    size_t valid_count = 0U;
    for (size_t p = 0U; p < PB2_PROTO_CHANNEL_COUNT; ++p) {
        out_geom->channel_to_sensor[p] = (uint8_t)p;
        if (pods[p].computed) {
            out_geom->sensor_positions_m[p][0] = (float)pods[p].x_mm * 0.001f;
            out_geom->sensor_positions_m[p][1] = (float)pods[p].y_mm * 0.001f;
            out_geom->sensor_positions_m[p][2] = (float)pods[p].z_mm * 0.001f;
            ++valid_count;
        }
    }

    out_geom->valid = (valid_count == PB2_PROTO_CHANNEL_COUNT &&
                       out_geom->propagation_speed_mps > 0.0f)
                          ? 1U
                          : 0U;
}

bool pb2_bridge_validate_localization_result(
    const pb2_localization_result_t *res,
    uint32_t active_session_epoch,
    uint32_t active_geometry_revision
) {
    if (res == NULL || res->valid == 0U) {
        return false;
    }
    if (res->session_epoch == 0U || active_session_epoch == 0U ||
        res->session_epoch != active_session_epoch) {
        return false;
    }
    if (active_geometry_revision == 0U || res->geometry_revision == 0U ||
        res->geometry_revision != active_geometry_revision) {
        return false;
    }
    if (!isfinite(res->source_x_m) || !isfinite(res->source_y_m) ||
        !isfinite(res->source_z_m) || !isfinite(res->rms_residual_us)) {
        return false;
    }
    return true;
}

bool pb2_bridge_adapt_localization_result(
    const char *object_id,
    const char *session_id,
    uint32_t active_session_epoch,
    uint32_t active_geometry_revision,
    const pb2_localization_result_t *res,
    pb2_adapted_loc_record_t *out_rec
) {
    if (object_id == NULL || session_id == NULL || out_rec == NULL ||
        object_id[0] == '\0' || session_id[0] == '\0') {
        return false;
    }
    if (!pb2_bridge_validate_localization_result(res, active_session_epoch, active_geometry_revision)) {
        return false;
    }

    memset(out_rec, 0, sizeof(*out_rec));
    (void)snprintf(out_rec->object_id, sizeof(out_rec->object_id), "%s", object_id);
    (void)snprintf(out_rec->session_id, sizeof(out_rec->session_id), "%s", session_id);
    (void)snprintf(out_rec->method_name, sizeof(out_rec->method_name), "%s", "pb2_linux_tdoa");
    out_rec->geometry_revision = res->geometry_revision;
    out_rec->solved = true;
    out_rec->converged = true;
    out_rec->iterations = res->iterations;
    out_rec->rms_residual_us = (double)res->rms_residual_us;
    out_rec->source_x_m = (double)res->source_x_m;
    out_rec->source_y_m = (double)res->source_y_m;
    out_rec->source_z_m = (double)res->source_z_m;
    return true;
}

pb2_shutdown_decision_t pb2_bridge_eval_power_cut_safety_with_reason(
    bool beagle_mode,
    bool shutdown_ready_received,
    bool writer_fsync_ok,
    bool linux_halt_confirmed,
    bool timed_out,
    bool critical_battery
) {
    if (!beagle_mode) {
        return (pb2_shutdown_decision_t){
            .allow_power_cut = true,
            .reason = "standalone_esp32"
        };
    }
    if (!timed_out && writer_fsync_ok && shutdown_ready_received && linux_halt_confirmed) {
        return (pb2_shutdown_decision_t){
            .allow_power_cut = true,
            .reason = "pb2_safe_power_off_confirmed"
        };
    }
    if (critical_battery) {
        return (pb2_shutdown_decision_t){
            .allow_power_cut = true,
            .reason = "pb2_critical_battery_emergency_override"
        };
    }
    if (timed_out) {
        return (pb2_shutdown_decision_t){
            .allow_power_cut = false,
            .reason = "pb2_shutdown_timeout"
        };
    }
    if (!writer_fsync_ok) {
        return (pb2_shutdown_decision_t){
            .allow_power_cut = false,
            .reason = "pb2_writer_fsync_failed"
        };
    }
    if (!shutdown_ready_received) {
        return (pb2_shutdown_decision_t){
            .allow_power_cut = false,
            .reason = "pb2_shutdown_ready_missing"
        };
    }
    return (pb2_shutdown_decision_t){
        .allow_power_cut = false,
        .reason = "pb2_linux_halt_not_confirmed"
    };
}

pb2_shutdown_decision_t pb2_bridge_eval_power_cut_safety(
    bool beagle_mode,
    bool shutdown_ready_received,
    bool writer_fsync_ok,
    bool linux_halt_confirmed,
    bool timed_out
) {
    return pb2_bridge_eval_power_cut_safety_with_reason(
        beagle_mode,
        shutdown_ready_received,
        writer_fsync_ok,
        linux_halt_confirmed,
        timed_out,
        false
    );
}

bool pb2_bridge_should_publish_geometry(
    bool force_send,
    bool session_changed,
    bool geom_changed,
    bool geometry_acked,
    bool geometry_pending,
    uint64_t now_ms,
    uint64_t last_attempt_ms,
    uint64_t retry_cooldown_ms
) {
    if (force_send || session_changed || geom_changed) {
        return true;
    }
    if (geometry_acked || geometry_pending) {
        return false;
    }
    return (now_ms >= last_attempt_ms) && ((now_ms - last_attempt_ms) >= retry_cooldown_ms);
}

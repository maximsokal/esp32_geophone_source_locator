#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "pb2_protocol.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    bool computed;
    int32_t x_mm;
    int32_t y_mm;
    int32_t z_mm;
    uint64_t computed_at_ms;
} pb2_pod_geom_input_t;

typedef struct {
    char object_id[16];
    char session_id[16];
    char method_name[32];
    uint32_t geometry_revision;
    bool solved;
    bool converged;
    uint8_t iterations;
    double rms_residual_us;
    double source_x_m;
    double source_y_m;
    double source_z_m;
} pb2_adapted_loc_record_t;

typedef struct {
    bool allow_power_cut;
    const char *reason;
} pb2_shutdown_decision_t;

uint32_t pb2_bridge_derive_session_epoch(const char *session_id);

void pb2_bridge_build_geometry_update(
    uint32_t session_epoch,
    uint32_t geometry_revision,
    pb2_geometry_source_t source,
    const pb2_pod_geom_input_t pods[PB2_PROTO_CHANNEL_COUNT],
    float propagation_speed_mps,
    pb2_geometry_update_t *out_geom
);

bool pb2_bridge_validate_localization_result(
    const pb2_localization_result_t *res,
    uint32_t active_session_epoch,
    uint32_t active_geometry_revision
);

bool pb2_bridge_adapt_localization_result(
    const char *object_id,
    const char *session_id,
    uint32_t active_session_epoch,
    uint32_t active_geometry_revision,
    const pb2_localization_result_t *res,
    pb2_adapted_loc_record_t *out_rec
);

pb2_shutdown_decision_t pb2_bridge_eval_power_cut_safety(
    bool beagle_mode,
    bool shutdown_ready_received,
    bool writer_fsync_ok,
    bool linux_halt_confirmed,
    bool timed_out
);

pb2_shutdown_decision_t pb2_bridge_eval_power_cut_safety_with_reason(
    bool beagle_mode,
    bool shutdown_ready_received,
    bool writer_fsync_ok,
    bool linux_halt_confirmed,
    bool timed_out,
    bool critical_battery
);

bool pb2_bridge_should_publish_geometry(
    bool force_send,
    bool session_changed,
    bool geom_changed,
    bool geometry_acked,
    bool geometry_pending,
    uint64_t now_ms,
    uint64_t last_attempt_ms,
    uint64_t retry_cooldown_ms
);

#ifdef __cplusplus
}
#endif

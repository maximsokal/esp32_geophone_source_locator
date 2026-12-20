#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"
#include "pb2_bridge_policy.h"
#include "pb2_protocol.h"

#define PB2_HELLO_INTERVAL_MS 1000U

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    PB2_ADC_OWNER_NONE   = 0,
    PB2_ADC_OWNER_ESP32  = 1,
    PB2_ADC_OWNER_BEAGLE = 2
} pb2_adc_owner_t;

typedef struct {
    bool enabled;
    bool peer_connected;
    bool pb2_shutdown_ready;
    bool pb2_shutdown_writer_error;
    bool pb2_linux_halted;
    bool reconnect_pending_geometry;
    bool reconnect_pending_hello;
    bool geometry_acked;
    bool geometry_pending;
    pb2_adc_owner_t adc_owner;
    uint32_t baud_rate;
    uint32_t boot_epoch;
    uint32_t peer_boot_epoch;
    uint32_t session_epoch;
    uint32_t active_geometry_revision;
    uint32_t last_preview_rate_hz;
    uint8_t last_preview_channel_map[PB2_PROTO_CHANNEL_COUNT];
    uint64_t preview_blocks_tx;
    uint64_t preview_frames_tx;
    uint64_t preview_blocks_rx;
    uint64_t preview_frames_rx;
    uint64_t localization_results_rx;
    uint64_t geometry_updates_tx;
    uint64_t geometry_retries;
    uint64_t geometry_ack_timeouts;
    uint64_t tx_drops;
    uint64_t buffer_gaps;
    uint64_t buffer_rx_errors;
    uint64_t stale_session_drops;
    uint64_t stale_geometry_drops;
    uint64_t heartbeat_timeouts;
} pb2_uart_bridge_stats_t;

typedef void (*pb2_localization_rx_cb_t)(const pb2_localization_result_t *result, void *user_ctx);

esp_err_t pb2_uart_bridge_init(void);
void pb2_uart_bridge_deinit(void);
esp_err_t pb2_uart_bridge_poll_once(void);
esp_err_t pb2_uart_bridge_rpc(uint8_t request_type, uint8_t response_type,
                             const uint8_t *request, uint16_t req_len,
                             uint8_t *response, uint16_t resp_cap,
                             uint16_t *resp_len, uint32_t timeout_ms);
esp_err_t pb2_uart_bridge_rpc_at_generation(uint8_t request_type, uint8_t response_type,
                                           const uint8_t *request, uint16_t req_len,
                                           uint8_t *response, uint16_t resp_cap,
                                           uint16_t *resp_len, uint32_t timeout_ms,
                                           uint32_t generation);
uint32_t pb2_uart_bridge_rpc_generation(void);
void pb2_uart_bridge_service_rpc(void);
bool pb2_uart_bridge_archive_supported(void);
/* Single localization worker. Submit once then poll the same attempt. */
esp_err_t pb2_uart_bridge_archive_submit(const char *object_id, const char *session_id, uint64_t attempt);
esp_err_t pb2_uart_bridge_archive_poll_progress(const char *object_id, const char *session_id, uint64_t attempt,
                                                bool *done, uint8_t *percent);
esp_err_t pb2_uart_bridge_archive_poll(const char *object_id, const char *session_id, uint64_t attempt, bool *done);
/* Bridge task only. True once per confirmed LINK_OPEN. */
bool pb2_uart_bridge_service_hello(void);
void pb2_uart_bridge_tick(uint64_t now_ms);
/* Single consumer in the PB2 policy task, separate from USB polling. */
void pb2_uart_bridge_log_diagnostics(void);
/* NUL-terminated ADC window for the same policy task, independent of SUMMARY. */
bool pb2_uart_bridge_take_adc8(char out[PB2_PROTO_MAX_PAYLOAD + 1U], uint32_t *lost);
void pb2_uart_bridge_get_stats(pb2_uart_bridge_stats_t *out_stats);
void pb2_uart_bridge_clear_reconnect_flag(void);
void pb2_uart_bridge_clear_reconnect_hello_flag(void);

/* Explicit single-ADC-owner control (does not auto-grab on disconnect) */
void pb2_uart_bridge_set_adc_owner(pb2_adc_owner_t owner);
pb2_adc_owner_t pb2_uart_bridge_get_adc_owner(void);
bool pb2_uart_bridge_is_beagle_adc_owner(void);
bool pb2_uart_bridge_set_adc_config(uint8_t oversampling_ratio, uint32_t full_scale_mv);

/* Coordinated session/boot epochs & disconnect notification */
void pb2_uart_bridge_set_epochs(uint32_t boot_epoch, uint32_t session_epoch);
void pb2_uart_bridge_on_disconnect(void);

/* Non-blocking control & geometry TX */
esp_err_t pb2_uart_bridge_send_hello(void);
esp_err_t pb2_uart_bridge_send_heartbeat(uint64_t uptime_ms);
esp_err_t pb2_uart_bridge_send_geometry_update(const pb2_geometry_update_t *geom);
esp_err_t pb2_uart_bridge_send_shutdown_request(void);

/* Single-UART-owner shutdown signaling (used by app_shutdown without calling poll_once) */
void pb2_uart_bridge_notify_linux_halted(bool halted);
void pb2_uart_bridge_set_shutdown_active(bool active);

/* Remote storage only. begin_off asserts GPIO without waiting or calling back into the bridge. */
esp_err_t pb2_uart_bridge_commit_shutdown(esp_err_t (*begin_off)(void));

esp_err_t pb2_uart_bridge_request_shutdown_via_task(
    uint32_t timeout_ms,
    pb2_shutdown_decision_t *out_decision
);
bool pb2_uart_bridge_service_pending_shutdown_request(void);

/* Localization result state & callback registration */
void pb2_uart_bridge_set_localization_callback(pb2_localization_rx_cb_t cb, void *user_ctx);
bool pb2_uart_bridge_get_latest_localization(pb2_localization_result_t *out_result);

#ifdef __cplusplus
}
#endif

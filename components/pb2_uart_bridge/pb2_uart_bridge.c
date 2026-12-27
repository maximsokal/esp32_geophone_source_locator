#include "pb2_uart_bridge.h"

#include "pb2_protocol.h"
#include "pb2_storage_wire.h"
#include "seismic_buffer.h"

#include "sdkconfig.h"

#if defined(ESP_PLATFORM) && CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY
#include "esp_attr.h"
#define PB2_FRAME_STORAGE EXT_RAM_BSS_ATTR
#else
#define PB2_FRAME_STORAGE
#endif

#if CONFIG_PB2_REMOTE_STORAGE
#include <stdatomic.h>
#include "pb2_preview.h"
#include "esp_heap_caps.h"
#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#endif

#if defined(CONFIG_PB2_UART_BRIDGE_ENABLE) && CONFIG_PB2_UART_BRIDGE_ENABLE
#if CONFIG_PB2_BRIDGE_USB_SERIAL_JTAG
#include "driver/usb_serial_jtag.h"
#else
#include "driver/uart.h"
#endif
#include "esp_log.h"
#ifdef ESP_PLATFORM
#include "ad7606_driver.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "seismic_acquisition.h"
#endif
#endif

#include <inttypes.h>
#include <stdio.h>
#include <math.h>
#include <string.h>
#include <time.h>

#if defined(CONFIG_PB2_UART_BRIDGE_ENABLE) && CONFIG_PB2_UART_BRIDGE_ENABLE

#ifdef ESP_PLATFORM
#if CONFIG_PB2_BRIDGE_USB_SERIAL_JTAG
static const char *TAG = "PB2_BRIDGE";
#else
static const char *TAG = "PB2_UART";
#endif
#endif

#if CONFIG_PB2_BRIDGE_USB_SERIAL_JTAG
#define PB2_USB_RX_BUFFER_BYTES      2048U
#define PB2_USB_TX_BUFFER_BYTES      2048U
_Static_assert(PB2_USB_TX_BUFFER_BYTES >= PB2_PROTO_MAX_COBS_BYTES + 1U,
               "USB TX ring must hold the largest framed message");
#else
#define PB2_ESP_UART_PORT             UART_NUM_2
#define PB2_ESP_UART_TX_PIN           7
#if defined(CONFIG_PB2_UART_PROFILE_DEVKITC_V1_0) && CONFIG_PB2_UART_PROFILE_DEVKITC_V1_0
#define PB2_ESP_UART_RX_PIN           38
#else
#define PB2_ESP_UART_RX_PIN           48
#endif
#endif
#define PB2_HEARTBEAT_TIMEOUT_MS      3000ULL
#define PB2_GEOM_ACK_TIMEOUT_MS       500ULL
#define PB2_GEOM_MAX_RETRIES          3U

static bool s_initialized = false;
static uint64_t s_cursor = 0ULL;
/* Local preview decimation spans polls: a poll rarely ends on a multiple of
 * the factor, and the receiver expects index = previous + factor. */
static uint64_t s_preview_next_index = 0ULL;
static bool s_preview_gap_pending = false;
static uint32_t s_seq = 1U;
static uint32_t s_boot_epoch = 0U;
#if CONFIG_PB2_REMOTE_STORAGE
static _Atomic uint32_t s_session_epoch;
static _Atomic uint32_t s_session_generation;
#else
static uint32_t s_session_epoch;
#endif
static uint64_t s_last_rx_ms = 0ULL;
static uint64_t s_now_ms = 0ULL;
static uint32_t s_configured_preview_rate_hz = 0U;
static uint8_t s_adc_os_ratio =
#ifdef CONFIG_AD7606_OVERSAMPLING_RATIO
    CONFIG_AD7606_OVERSAMPLING_RATIO;
#else
    1U;
#endif
static uint32_t s_adc_full_scale_mv =
#ifdef AD7606_INPUT_RANGE_V
    (uint32_t)(AD7606_INPUT_RANGE_V * 1000.0f);
#else
    5000U;
#endif

static pb2_adc_owner_t s_adc_owner =
#if defined(CONFIG_PB2_ADC_OWNER_BEAGLE) && CONFIG_PB2_ADC_OWNER_BEAGLE
    PB2_ADC_OWNER_BEAGLE;
#else
    PB2_ADC_OWNER_ESP32;
#endif

static pb2_uart_bridge_stats_t s_stats = {0};
static pb2_stream_decoder_t s_rx_dec;
#if CONFIG_PB2_REMOTE_STORAGE
/* Only pb2_usb pumps this decoder. Separate RX and TX storage keeps a
 * borrowed payload intact while the callback sends a response. */
static PB2_FRAME_STORAGE uint8_t s_usb_raw[PB2_PROTO_MAX_FRAME_BYTES];
static PB2_FRAME_STORAGE pb2_preview_block_t s_usb_preview;
#endif
/* The bridge task serializes writes. USB/UART drivers copy the wire bytes into their TX rings. */
static PB2_FRAME_STORAGE uint8_t s_tx_raw[PB2_PROTO_MAX_FRAME_BYTES];
static PB2_FRAME_STORAGE uint8_t s_tx_wire[PB2_PROTO_MAX_COBS_BYTES + 1U];
static pb2_localization_result_t s_latest_loc = {0};
static bool s_has_latest_loc = false;
static pb2_localization_rx_cb_t s_loc_cb = NULL;
static void *s_loc_cb_ctx = NULL;

/* Pending geometry ACK/retry state */
static bool s_pending_geom_active = false;
static pb2_geometry_update_t s_pending_geom = {0};
static uint32_t s_pending_geom_seq = 0U;
static uint64_t s_pending_geom_sent_ms = 0ULL;
static uint8_t s_pending_geom_retries = 0U;

/* Single-UART-owner shutdown signaling */
static volatile bool s_shutdown_req_pending = false;
static bool s_shutdown_waiting = false;
static uint32_t s_shutdown_req_seq = 0U;
#if CONFIG_PB2_REMOTE_STORAGE
static uint32_t s_shutdown_peer_epoch;
static _Atomic uint32_t s_shutdown_session_epoch;
static _Atomic uint32_t s_shutdown_session_generation;
static uint64_t s_shutdown_last_send_ms;
static bool s_shutdown_submitted;
static atomic_bool s_shutdown_active = true;
static atomic_bool s_shutdown_retry;
static atomic_bool s_shutdown_safe_receipt;
static atomic_bool s_shutdown_failure;
static _Atomic uint32_t s_rpc_generation = 1;
static atomic_bool s_rpc_reset_peer;
static bool s_usb_connected;
typedef enum {
    LINK_OPEN_IDLE,
    LINK_OPEN_SEND_HELLO,
    LINK_OPEN_WAIT_ACK,
    LINK_OPEN_ACKNOWLEDGED,
} link_open_state_t;

/* The bridge task owns this state. An open announcement is not a handshake. */
static struct {
    link_open_state_t state;
    uint32_t boot_epoch;
    uint32_t previous_boot_epoch;
    uint32_t sequence;
    uint32_t capabilities_boot_epoch;
    uint32_t capabilities_sequence;
    uint32_t hello_sequence;
    uint32_t session_epoch;
    uint32_t generation;
    uint64_t sent_ms;
} s_link_open;
static uint64_t s_next_diagnostic_ms;
static uint64_t s_prior_crc_errors;
static uint64_t s_preview_gap_blocks;
static _Atomic uint32_t s_rpc_timeouts;
static portMUX_TYPE s_diagnostic_mux = portMUX_INITIALIZER_UNLOCKED;
static uint8_t s_diagnostic_status[PB2_PROTO_MAX_PAYLOAD];
static uint16_t s_diagnostic_len;
static PB2_FRAME_STORAGE char s_adc8[PB2_PROTO_MAX_PAYLOAD];
static uint16_t s_adc8_len;
static uint32_t s_adc8_lost;
typedef struct {
    pb2_uart_bridge_stats_t bridge;
    bool usb_connected;
    uint64_t crc_errors;
    uint64_t preview_gap_blocks;
    uint32_t rpc_timeouts;
    uint32_t stack_free;
    bool pending;
} pb2_link_diagnostic_t;
static pb2_link_diagnostic_t s_link_diagnostic;
static atomic_bool s_archive_supported;
static uint32_t s_archive_generation;
static uint32_t s_file_replay_epoch;
static uint32_t s_file_receipt_epoch;
#define PB2_FILE_REPLY_RETRY_MS 250U
#define PB2_FILE_RECEIPT_WAIT_MS 1500U
static SemaphoreHandle_t s_rpc_state_lock;
enum { RPC_RECORD, RPC_FILE, RPC_COUNT };
typedef struct {
    SemaphoreHandle_t caller;
    SemaphoreHandle_t done;
    bool pending;
    bool sent;
    bool complete;
    bool receipt_supported;
    bool receipt_only;
    uint8_t request_type;
    uint8_t response_type;
    uint16_t request_len;
    uint16_t response_len;
    uint8_t response_flags;
    uint32_t sequence;
    uint32_t generation;
    TickType_t last_send;
    uint8_t request[PB2_PROTO_MAX_PAYLOAD];
    uint8_t response[PB2_PROTO_MAX_PAYLOAD];
} pb2_rpc_t;
static pb2_rpc_t *s_rpc;
#endif
#ifdef ESP_PLATFORM
static SemaphoreHandle_t s_shutdown_done_sem = NULL;
static portMUX_TYPE s_shutdown_mux = portMUX_INITIALIZER_UNLOCKED;
#endif

static bool convert_raw_adc_to_uv(int16_t raw, uint8_t os_ratio, uint32_t full_scale_mv, float *out_uv) {
#ifdef ESP_PLATFORM
    return ad7606_raw_to_uv_for_config(raw, os_ratio, full_scale_mv, out_uv);
#else
    if (out_uv == NULL ||
        (os_ratio != 1U && os_ratio != 2U && os_ratio != 4U && os_ratio != 8U) ||
        (full_scale_mv != 5000U && full_scale_mv != 10000U)) {
        return false;
    }
    *out_uv = (float)raw * ((float)full_scale_mv * 1000.0f / 32768.0f);
    return true;
#endif
}

static uint32_t derive_non_one_epoch(uint32_t seed) {
#if CONFIG_PB2_REMOTE_STORAGE
    const uint32_t val = esp_random() ^ seed;
#else
    const time_t now = time(NULL);
    uint32_t val = (now > 0) ? (uint32_t)now : 0x45535032U;
    val ^= seed;
#endif
    return (val < 2U) ? 2U : val;
}

static esp_err_t send_frame_with_sequence(
    uint8_t msg_type,
    const uint8_t *payload,
    uint16_t plen,
    uint32_t seq,
    uint8_t flags,
    uint32_t session_epoch
) {
    const pb2_frame_header_t hdr = {
        .version = PB2_PROTO_VERSION,
        .msg_type = msg_type,
        .flags = flags,
        .sequence = seq,
        .boot_epoch = s_boot_epoch,
        .session_epoch = session_epoch,
        .payload_len = plen
    };

    size_t prefix_len = 0U;
#if CONFIG_PB2_BRIDGE_USB_SERIAL_JTAG
    /* Let a new reader discard a partial frame before the handshake. */
    if (msg_type == PB2_MSG_HELLO) {
        s_tx_wire[0] = 0U;
        prefix_len = 1U;
    }
#endif
    size_t wire_len = 0U;
    if (pb2_wire_encode_with_scratch(&hdr, payload, s_tx_raw, s_tx_wire + prefix_len,
                                     sizeof(s_tx_wire) - prefix_len, &wire_len) != PB2_PROTO_OK) {
        return ESP_FAIL;
    }
    wire_len += prefix_len;

#if CONFIG_PB2_BRIDGE_USB_SERIAL_JTAG
    if (!usb_serial_jtag_is_connected()) {
        return ESP_ERR_INVALID_STATE;
    }
    if (usb_serial_jtag_write_bytes(s_tx_wire, wire_len, 0) == (int)wire_len) {
        return ESP_OK;
    }
    ++s_stats.tx_drops;
    return ESP_ERR_NO_MEM;
#else
    size_t tx_free = 0U;
    if (uart_get_tx_buffer_free_size(PB2_ESP_UART_PORT, &tx_free) != ESP_OK || tx_free < wire_len) {
        ++s_stats.tx_drops;
        return ESP_ERR_NO_MEM;
    }

    if (uart_write_bytes(PB2_ESP_UART_PORT, s_tx_wire, wire_len) == (int)wire_len) {
        return ESP_OK;
    }
    ++s_stats.tx_drops;
    return ESP_FAIL;
#endif
}

static esp_err_t send_frame_nonblocking_seq(
    uint8_t msg_type, const uint8_t *payload, uint16_t plen, uint32_t *out_seq)
{
    const uint32_t seq = s_seq++;
    if (out_seq != NULL) *out_seq = seq;
    return send_frame_with_sequence(msg_type, payload, plen, seq, 0U, s_session_epoch);
}

static esp_err_t send_frame_nonblocking(uint8_t msg_type, const uint8_t *payload, uint16_t plen) {
    return send_frame_nonblocking_seq(msg_type, payload, plen, NULL);
}

#if CONFIG_PB2_REMOTE_STORAGE
static void rpc_cleanup(void)
{
    if (s_rpc) {
        for (size_t index = 0; index < RPC_COUNT; ++index) {
            if (s_rpc[index].caller) vSemaphoreDelete(s_rpc[index].caller);
            if (s_rpc[index].done) vSemaphoreDelete(s_rpc[index].done);
        }
        heap_caps_free(s_rpc);
    }
    if (s_rpc_state_lock) vSemaphoreDelete(s_rpc_state_lock);
    s_rpc = NULL;
    s_rpc_state_lock = NULL;
}

static esp_err_t rpc_init(void)
{
    if (s_rpc) return ESP_OK;
    s_rpc = heap_caps_calloc(RPC_COUNT, sizeof(*s_rpc), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_rpc_state_lock = xSemaphoreCreateMutex();
    if (!s_rpc || !s_rpc_state_lock) {
        rpc_cleanup();
        return ESP_ERR_NO_MEM;
    }
    for (size_t index = 0; index < RPC_COUNT; ++index) {
        s_rpc[index].caller = xSemaphoreCreateMutex();
        s_rpc[index].done = xSemaphoreCreateBinary();
        if (!s_rpc[index].caller || !s_rpc[index].done) {
            rpc_cleanup();
            return ESP_ERR_NO_MEM;
        }
    }
    return ESP_OK;
}

static void rpc_disconnected(void)
{
    atomic_store(&s_archive_supported, false);
    atomic_fetch_add(&s_rpc_generation, 1U);
    if (!s_rpc) return;
    xSemaphoreTake(s_rpc_state_lock, portMAX_DELAY);
    for (size_t index = 0; index < RPC_COUNT; ++index) {
        if (s_rpc[index].pending) {
            s_rpc[index].pending = false;
            xSemaphoreGive(s_rpc[index].done);
        }
    }
    xSemaphoreGive(s_rpc_state_lock);
}

static void rpc_on_reply(const pb2_frame_header_t *hdr, const uint8_t *payload)
{
    xSemaphoreTake(s_rpc_state_lock, portMAX_DELAY);
    pb2_rpc_t *rpc = &s_rpc[hdr->msg_type == PB2_MSG_FILE_RESPONSE ? RPC_FILE : RPC_RECORD];
    if (rpc->pending && rpc->sent && hdr->msg_type == rpc->response_type &&
        pb2_storage_reply_matches(hdr->msg_type, payload, hdr->payload_len, rpc->sequence)) {
        if (hdr->msg_type == PB2_MSG_FILE_RESPONSE && (hdr->flags & PB2_FILE_FLAG_PEER_EPOCH)) {
            s_file_replay_epoch = hdr->boot_epoch;
            s_file_receipt_epoch = (hdr->flags & PB2_FILE_FLAG_RECEIPT_ONLY) ? hdr->boot_epoch : 0U;
        }
        memcpy(rpc->response, payload, hdr->payload_len);
        rpc->response_len = hdr->payload_len;
        rpc->response_flags = hdr->flags;
        if ((hdr->flags & PB2_FILE_FLAG_VERIFY_INFO) && hdr->msg_type == PB2_MSG_FILE_RESPONSE &&
            !rpc->receipt_only && rpc->generation == atomic_load(&s_rpc_generation) &&
            hdr->boot_epoch == s_stats.peer_boot_epoch && hdr->session_epoch == s_session_epoch &&
            rpc->request_len == PB2_FS_HEADER_BYTES && rpc->request[0] == PB2_FS_INFO &&
            hdr->payload_len == PB2_FS_HEADER_BYTES + sizeof(uint64_t) &&
            pb2_storage_get_u32(payload + 4) == PB2_FS_OK) {
            const pb2_ack_payload_t ack = {
                .acked_sequence = hdr->sequence,
                .acked_msg_type = PB2_MSG_FILE_RESPONSE,
                .status_code = 0U,
            };
            uint8_t data[16];
            uint16_t size;
            if (pb2_encode_ack(&ack, data, sizeof(data), &size) == PB2_PROTO_OK) {
                (void)send_frame_nonblocking(PB2_MSG_ACK, data, size);
            }
        }
        rpc->pending = false;
        rpc->complete = true;
        xSemaphoreGive(rpc->done);
    }
    xSemaphoreGive(s_rpc_state_lock);
}

void pb2_uart_bridge_service_rpc(void)
{
    if (!s_initialized || xSemaphoreTake(s_rpc_state_lock, 0) != pdTRUE) return;
    const bool connected = usb_serial_jtag_is_connected();
    const TickType_t now = xTaskGetTickCount();
    /* The control slot goes first and can finish while Linux services a file. */
    for (size_t index = 0; index < RPC_COUNT; ++index) {
        pb2_rpc_t *rpc = &s_rpc[index];
        if (!rpc->pending) continue;
        if (rpc->generation != atomic_load(&s_rpc_generation)) {
            rpc->pending = false;
            xSemaphoreGive(rpc->done);
        } else if (connected && s_stats.peer_connected) {
            const bool replay = index == RPC_FILE && s_file_replay_epoch != 0U &&
                                s_file_replay_epoch == s_stats.peer_boot_epoch;
            if (rpc->sent && (!replay || now - rpc->last_send < pdMS_TO_TICKS(PB2_FILE_REPLY_RETRY_MS))) {
                continue;
            }
            if (!rpc->sent) {
                rpc->sequence = s_seq++;
                rpc->receipt_supported = replay && s_file_receipt_epoch == s_file_replay_epoch;
            }
            const uint8_t flags = (replay ? PB2_FILE_FLAG_PEER_EPOCH : 0U) |
                                  (rpc->receipt_only ? PB2_FILE_FLAG_RECEIPT_ONLY : 0U);
            const esp_err_t sent = send_frame_with_sequence(rpc->request_type, rpc->request,
                rpc->request_len, rpc->sequence, flags,
                replay ? s_file_replay_epoch : s_session_epoch);
            if (sent == ESP_OK) {
                rpc->sent = true;
                rpc->last_send = now;
            }
        }
    }
    xSemaphoreGive(s_rpc_state_lock);
}

uint32_t pb2_uart_bridge_rpc_generation(void)
{
    return atomic_load(&s_rpc_generation);
}

static esp_err_t rpc_with_flags(uint8_t request_type, uint8_t response_type,
                                           const uint8_t *request, uint16_t req_len,
                                           uint8_t *response, uint16_t resp_cap,
                                           uint16_t *resp_len, uint32_t timeout_ms,
                                           uint32_t generation, uint8_t *flags)
{
    if (!response || !resp_len || (req_len && !request) || req_len > PB2_PROTO_MAX_PAYLOAD) {
        return ESP_ERR_INVALID_ARG;
    }
    *resp_len = 0;
    if (!s_initialized || !usb_serial_jtag_is_connected()) return ESP_ERR_INVALID_STATE;
    pb2_rpc_t *rpc = &s_rpc[request_type == PB2_MSG_FILE_REQUEST ? RPC_FILE : RPC_RECORD];
    const TickType_t start = xTaskGetTickCount();
    const TickType_t wait = pdMS_TO_TICKS(timeout_ms);
    if (xSemaphoreTake(rpc->caller, wait) != pdTRUE) {
        atomic_fetch_add(&s_rpc_timeouts, 1U);
        return ESP_ERR_TIMEOUT;
    }
    (void)xSemaphoreTake(rpc->done, 0);
    xSemaphoreTake(s_rpc_state_lock, portMAX_DELAY);
    if (generation != atomic_load(&s_rpc_generation)) {
        xSemaphoreGive(s_rpc_state_lock);
        xSemaphoreGive(rpc->caller);
        return ESP_ERR_INVALID_STATE;
    }
    if (req_len) memcpy(rpc->request, request, req_len);
    rpc->request_type = request_type;
    rpc->response_type = response_type;
    rpc->request_len = req_len;
    rpc->generation = generation;
    rpc->sent = rpc->complete = false;
    rpc->receipt_supported = rpc->receipt_only = false;
    rpc->pending = true;
    xSemaphoreGive(s_rpc_state_lock);

    const TickType_t elapsed = xTaskGetTickCount() - start;
    const bool woke = xSemaphoreTake(rpc->done, elapsed < wait ? wait - elapsed : 0) == pdTRUE;
    xSemaphoreTake(s_rpc_state_lock, portMAX_DELAY);
    if (!woke && rpc->pending && rpc->sent && rpc->receipt_supported &&
        generation == atomic_load(&s_rpc_generation)) {
        /* The RPC deadline has passed. Keep the immutable request identity
         * only to look up its outcome, even if the USB TTY reconnects. */
        rpc->receipt_only = true;
        rpc->last_send = xTaskGetTickCount() - pdMS_TO_TICKS(PB2_FILE_REPLY_RETRY_MS);
        xSemaphoreGive(s_rpc_state_lock);
        (void)xSemaphoreTake(rpc->done, pdMS_TO_TICKS(PB2_FILE_RECEIPT_WAIT_MS));
        xSemaphoreTake(s_rpc_state_lock, portMAX_DELAY);
    }

    esp_err_t result = woke ? ESP_ERR_INVALID_STATE : ESP_ERR_TIMEOUT;
    const bool unknown = rpc->complete && rpc->receipt_only &&
                         pb2_storage_get_u32(rpc->response + 4) == PB2_FS_UNKNOWN_OUTCOME;
    if (rpc->complete && !unknown) {
        result = ESP_ERR_INVALID_SIZE;
        if (rpc->response_len <= resp_cap) {
            *resp_len = rpc->response_len;
            if (flags) *flags = rpc->response_flags;
            memcpy(response, rpc->response, *resp_len);
            result = ESP_OK;
        }
    } else if (request_type == PB2_MSG_FILE_REQUEST && rpc->sent &&
               generation == atomic_load(&s_rpc_generation)) {
        /* The peer may have created a handle or changed its position before
         * the reply was lost. Retire the whole handle generation. */
        atomic_store(&s_rpc_reset_peer, true);
        atomic_fetch_add(&s_rpc_generation, 1U);
    }
    rpc->pending = false;
    xSemaphoreGive(s_rpc_state_lock);
    xSemaphoreGive(rpc->caller);
    if (result == ESP_ERR_TIMEOUT) atomic_fetch_add(&s_rpc_timeouts, 1U);
    return result;
}

esp_err_t pb2_uart_bridge_rpc_at_generation(uint8_t request_type, uint8_t response_type,
                                           const uint8_t *request, uint16_t req_len,
                                           uint8_t *response, uint16_t resp_cap,
                                           uint16_t *resp_len, uint32_t timeout_ms,
                                           uint32_t generation)
{
    return rpc_with_flags(request_type, response_type, request, req_len, response, resp_cap,
                          resp_len, timeout_ms, generation, NULL);
}

esp_err_t pb2_uart_bridge_rpc(uint8_t request_type, uint8_t response_type,
                             const uint8_t *request, uint16_t req_len,
                             uint8_t *response, uint16_t resp_cap,
                             uint16_t *resp_len, uint32_t timeout_ms)
{
    return pb2_uart_bridge_rpc_at_generation(request_type, response_type, request, req_len,
                                             response, resp_cap, resp_len, timeout_ms,
                                             pb2_uart_bridge_rpc_generation());
}
#endif

static void signal_shutdown_waiter(void) {
#ifdef ESP_PLATFORM
    if (s_shutdown_done_sem != NULL) {
        xSemaphoreGive(s_shutdown_done_sem);
    }
#endif
}

#if CONFIG_PB2_REMOTE_STORAGE
/* Single producer (pb2_usb). Readers take only the published snapshot. */
static portMUX_TYPE s_preview_mux = portMUX_INITIALIZER_UNLOCKED;
static pb2_preview_status_t s_preview_status;
static pb2_correction_t s_correction;
static uint32_t s_correction_revision;
static uint32_t s_applied_correction_revision;

void pb2_preview_set_correction(const pb2_correction_t *correction)
{
    const pb2_correction_t next = correction ? *correction : (pb2_correction_t){0};
    portENTER_CRITICAL(&s_preview_mux);
    const bool changed = s_correction.valid != next.valid ||
        (next.valid && memcmp(&s_correction, &next, sizeof(next)) != 0);
    if (changed) {
        s_correction = next;
        ++s_correction_revision;
        if (s_preview_status.state == PB2_PREVIEW_LIVE) {
            s_preview_status.state = PB2_PREVIEW_WAITING;
            s_preview_status.samples = 0U;
        }
    }
    portEXIT_CRITICAL(&s_preview_mux);
}

void pb2_preview_get_correction(pb2_correction_t *out)
{
    portENTER_CRITICAL(&s_preview_mux);
    *out = s_correction;
    portEXIT_CRITICAL(&s_preview_mux);
}
static pb2_adc8_t s_adc8_window;
enum { ADC8_SOURCE_HZ = 500, ADC8_MAX_AGE_SECONDS = 2 };

void pb2_adc8_publish(const pb2_adc8_t *window)
{
    portENTER_CRITICAL(&s_preview_mux);
    if (window) s_adc8_window = *window;
    else s_adc8_window.generation = 0;
    portEXIT_CRITICAL(&s_preview_mux);
}

bool pb2_adc8_read(const pb2_preview_status_t *preview, pb2_adc8_t *out)
{
    if (preview->state != PB2_PREVIEW_LIVE || preview->invalid_map ||
        preview->source_rate_hz != ADC8_SOURCE_HZ || preview->source_stride != 1U) return false;
    portENTER_CRITICAL(&s_preview_mux);
    *out = s_adc8_window;
    portEXIT_CRITICAL(&s_preview_mux);
    /* ADC8 is emitted once per second. Never show a future or expired window. */
    return out->generation != 0 && out->generation == preview->generation &&
           out->last <= preview->last_source_index &&
           preview->last_source_index - out->last <= ADC8_MAX_AGE_SECONDS * preview->source_rate_hz;
}

static PB2_FRAME_STORAGE pb2_preview_status_t s_window;
static PB2_FRAME_STORAGE float s_values[500][PB2_PROTO_CHANNEL_COUNT];
static uint64_t s_next_index, s_block_ms;
static uint32_t s_write_pos;
static bool s_preview_link_ready;

void pb2_preview_get_status(pb2_preview_status_t *out)
{
    portENTER_CRITICAL(&s_preview_mux);
    *out = s_preview_status;
    portEXIT_CRITICAL(&s_preview_mux);
}

static void preview_reset_with_map(pb2_preview_state_t state, bool invalid_map)
{
    const uint32_t generation = s_window.generation + 1U;
    memset(&s_window, 0, sizeof(s_window));
    portENTER_CRITICAL(&s_diagnostic_mux);
    s_adc8_len = 0;
    portEXIT_CRITICAL(&s_diagnostic_mux);
    s_window.generation = generation;
    s_window.gaps = s_preview_gap_blocks;
    s_window.invalid_map = invalid_map;
    s_window.state = state;
    s_configured_preview_rate_hz = 0U;
    s_write_pos = 0U;
    portENTER_CRITICAL(&s_preview_mux);
    if (s_applied_correction_revision == s_correction_revision) {
        s_preview_status = s_window;
    }
    portEXIT_CRITICAL(&s_preview_mux);
}

static void preview_reset(pb2_preview_state_t state)
{
    if (state == PB2_PREVIEW_OFFLINE) {
        atomic_store(&s_archive_supported, false);
        s_preview_link_ready = false;
    }
    preview_reset_with_map(state, false);
}

static bool valid_map(const uint8_t *m)
{
    /* Keep the sender's declared inputs, including alternate PB2 builds.
     * Never reorder received samples based on nRF link status. */
    static const uint8_t maps[][PB2_PROTO_CHANNEL_COUNT] = {
        {1, 2, 3, 4}, {2, 1, 6, 5}, {1, 2, 5, 6},
    };
    for (size_t i = 0; i < sizeof(maps) / sizeof(maps[0]); ++i) {
        if (memcmp(m, maps[i], sizeof(maps[i])) == 0) return true;
    }
    return false;
}

static bool valid_preview(const pb2_preview_block_t *b, uint32_t rate)
{
    if (!b->frame_count || !b->decimation_factor || b->source_sample_rate_hz < b->decimation_factor ||
        b->first_sample_index > UINT64_MAX - (uint64_t)b->frame_count * b->decimation_factor ||
        rate > sizeof(s_values) / sizeof(s_values[0]) || b->sample_format != PB2_SAMPLE_FMT_INT16_ADC ||
        !valid_map(b->channel_map)) return false;
    for (size_t i = 0; i < b->frame_count; ++i) {
        for (size_t ch = 0; ch < PB2_PROTO_CHANNEL_COUNT; ++ch) {
            const float v = b->samples_uv[i][ch];
            if (!isfinite(v) || v < INT16_MIN || v > INT16_MAX || truncf(v) != v) return false;
        }
    }
    return true;
}

static void preview_publish(const pb2_preview_block_t *b)
{
    s_block_ms = s_now_ms;
    s_next_index = b->first_sample_index + (uint64_t)b->frame_count * b->decimation_factor;
    s_window.published_frames += b->frame_count;
    s_window.last_source_index = s_next_index - b->decimation_factor;
    s_window.source_stride = b->decimation_factor;
    s_window.state = PB2_PREVIEW_LIVE;
    s_window.rate_hz = s_configured_preview_rate_hz;
    s_window.source_rate_hz = b->source_sample_rate_hz;
    const uint32_t n = s_window.samples;
    for (size_t ch = 0; ch < PB2_PROTO_CHANNEL_COUNT; ++ch) {
        pb2_preview_channel_t *c = &s_window.channels[ch];
        c->input = b->channel_map[ch];
        c->min_uv = c->max_uv = s_values[0][ch];
        /* Centre first so a large constant offset does not mask small signals. */
        float sum = 0.0f;
        for (uint32_t i = 0; i < n; ++i) {
            const float v = s_values[i][ch];
            if (v < c->min_uv) c->min_uv = v;
            if (v > c->max_uv) c->max_uv = v;
            sum += v - s_values[0][ch];
        }
        const float mean = sum / n;
        float squares = 0.0f;
        for (uint32_t i = 0; i < n; ++i) {
            const float delta = (s_values[i][ch] - s_values[0][ch]) - mean;
            squares += delta * delta;
        }
        c->rms_uv = sqrtf(squares / n);
    }
    portENTER_CRITICAL(&s_preview_mux);
    if (s_applied_correction_revision == s_correction_revision) {
        s_preview_status = s_window;
    }
    portEXIT_CRITICAL(&s_preview_mux);
}
#endif

/* Keep the preview decode frame out of the control-response stack. */
static __attribute__((noinline)) void receive_preview(const pb2_frame_header_t *hdr, const uint8_t *payload) {
#if CONFIG_PB2_REMOTE_STORAGE
    pb2_preview_block_t *const block = &s_usb_preview;
#else
    pb2_preview_block_t local;
    pb2_preview_block_t *const block = &local;
#endif
    if (payload != NULL &&
        pb2_decode_preview_block(payload, hdr->payload_len, block) == PB2_PROTO_OK) {
        ++s_stats.preview_blocks_rx;
        s_stats.preview_frames_rx += block->frame_count;
#if CONFIG_PB2_REMOTE_STORAGE
        if (block->block_flags & PB2_PREVIEW_FLAG_GAP_BEFORE) ++s_preview_gap_blocks;
#endif
        const uint32_t dec = (block->decimation_factor > 0U) ? block->decimation_factor : 1U;
        const uint32_t eff_rate_hz = (block->source_sample_rate_hz >= dec && (block->source_sample_rate_hz / dec) > 0U)
            ? (block->source_sample_rate_hz / dec)
            : 100U;
#if CONFIG_PB2_REMOTE_STORAGE
        if (!valid_preview(block, eff_rate_hz)) {
            ++s_stats.buffer_rx_errors;
            preview_reset_with_map(PB2_PREVIEW_WAITING, !valid_map(block->channel_map));
            return;
        }
        portENTER_CRITICAL(&s_preview_mux);
        const uint32_t revision = s_correction_revision;
        const pb2_correction_t correction = s_correction;
        portEXIT_CRITICAL(&s_preview_mux);
        if (revision != s_applied_correction_revision) {
            /* Do not mix pre-test, injected, raw and corrected waveforms. */
            preview_reset(PB2_PREVIEW_WAITING);
            portENTER_CRITICAL(&s_preview_mux);
            s_applied_correction_revision = revision;
            portEXIT_CRITICAL(&s_preview_mux);
        }
        if (s_window.samples && s_next_index != block->first_sample_index &&
            !(block->block_flags & PB2_PREVIEW_FLAG_GAP_BEFORE)) ++s_preview_gap_blocks;
        if ((block->block_flags & PB2_PREVIEW_FLAG_GAP_BEFORE) ||
            s_configured_preview_rate_hz != eff_rate_hz || s_next_index != block->first_sample_index ||
            s_window.source_stride != dec || s_window.source_rate_hz != block->source_sample_rate_hz ||
            memcmp(s_stats.last_preview_channel_map, block->channel_map, PB2_PROTO_CHANNEL_COUNT)) {
            preview_reset(PB2_PREVIEW_WAITING);
        }
#endif
        s_stats.last_preview_rate_hz = eff_rate_hz;
        for (size_t ch = 0U; ch < PB2_PROTO_CHANNEL_COUNT; ++ch) {
            s_stats.last_preview_channel_map[ch] = block->channel_map[ch];
        }

        if (s_adc_owner == PB2_ADC_OWNER_BEAGLE) {
#ifdef ESP_PLATFORM
            seismic_acquisition_snapshot_t acq_snap;
            if (seismic_acquisition_get_snapshot(&acq_snap) == ESP_OK &&
                acq_snap.input_range_v > 0.0f) {
                const uint32_t mv = (uint32_t)(acq_snap.input_range_v * 1000.0f + 0.5f);
                const uint8_t os = (acq_snap.oversampling_ratio > 0U) ? acq_snap.oversampling_ratio : s_adc_os_ratio;
                (void)pb2_uart_bridge_set_adc_config(os, mv);
            }
#endif
            if (s_configured_preview_rate_hz != eff_rate_hz) {
                if (seismic_buffer_configure(SEISMIC_SOURCE_AD7606, eff_rate_hz) == ESP_OK) {
                    s_configured_preview_rate_hz = eff_rate_hz;
                } else {
                    ++s_stats.buffer_rx_errors;
                    return;
                }
            }
            const uint64_t dt_us = (eff_rate_hz > 0U) ? (1000000ULL / eff_rate_hz) : 10000ULL;
            for (uint16_t f = 0U; f < block->frame_count; ++f) {
                const uint64_t idx = block->first_sample_index + (uint64_t)f * dec;
                const int64_t ts_us = (int64_t)(block->first_timestamp_us + (uint64_t)f * dt_us);
                float ch_uv[PB2_PROTO_CHANNEL_COUNT];
                bool conv_ok = true;
                for (size_t ch = 0U; ch < PB2_PROTO_CHANNEL_COUNT; ++ch) {
                    if (block->sample_format == PB2_SAMPLE_FMT_INT16_ADC) {
                        const int16_t raw = (int16_t)lrintf(block->samples_uv[f][ch]);
#if CONFIG_PB2_REMOTE_STORAGE
                        if (correction.valid) {
                            const uint8_t input = block->channel_map[ch];
                            if (input == 1 || input == 2 || input == 5 || input == 6) {
                                const unsigned slot = input <= 2 ? input - 1U : input - 3U;
                                ch_uv[ch] = raw * correction.scale[slot] + correction.offset[slot];
                                continue;
                            }
                        }
#endif
                        if (!convert_raw_adc_to_uv(raw, s_adc_os_ratio, s_adc_full_scale_mv, &ch_uv[ch])) {
                            conv_ok = false;
                            break;
                        }
                    } else {
                        ch_uv[ch] = block->samples_uv[f][ch];
                    }
                }
                if (!conv_ok || seismic_buffer_push_indexed(ts_us, idx, ch_uv) != ESP_OK) {
                    ++s_stats.buffer_rx_errors;
#if CONFIG_PB2_REMOTE_STORAGE
                    preview_reset(PB2_PREVIEW_WAITING);
#endif
                    return;
                }
#if CONFIG_PB2_REMOTE_STORAGE
                memcpy(s_values[s_write_pos], ch_uv, sizeof(ch_uv));
                s_write_pos = (s_write_pos + 1U) % eff_rate_hz;
                if (s_window.samples < eff_rate_hz) ++s_window.samples;
#endif
            }
#if CONFIG_PB2_REMOTE_STORAGE
            preview_publish(block);
#endif
        }
    }
}

#if CONFIG_PB2_REMOTE_STORAGE
static bool shutdown_session_is_current(void)
{
    return s_shutdown_session_epoch == s_session_epoch &&
           s_shutdown_session_generation == s_session_generation;
}

static bool retire_shutdown_request(void)
{
    if (!s_shutdown_waiting && !atomic_load(&s_shutdown_failure) && !atomic_load(&s_shutdown_safe_receipt)) {
        return false;
    }
    portENTER_CRITICAL(&s_shutdown_mux);
    s_shutdown_waiting = false;
    s_stats.pb2_shutdown_ready = false;
    s_stats.pb2_linux_halted = false;
    atomic_store(&s_shutdown_failure, false);
    atomic_store(&s_shutdown_safe_receipt, false);
    s_shutdown_req_pending = true;
    portEXIT_CRITICAL(&s_shutdown_mux);
    return true;
}

static bool sequence_is_newer(uint32_t sequence, uint32_t previous)
{
    const uint32_t advance = sequence - previous;
    return advance != 0U && advance <= INT32_MAX;
}

static void on_link_open(const pb2_frame_header_t *hdr)
{
    if (hdr->boot_epoch == 0U || hdr->session_epoch != 0U ||
        hdr->boot_epoch == s_link_open.previous_boot_epoch) return;

    // A reply to a subsequent HELLO supersedes a delayed open announcement.
    if (hdr->boot_epoch == s_link_open.capabilities_boot_epoch &&
        !sequence_is_newer(hdr->sequence, s_link_open.capabilities_sequence)) return;
    if (hdr->boot_epoch == s_link_open.boot_epoch) {
        if (!sequence_is_newer(hdr->sequence, s_link_open.sequence)) return;
    } else {
        s_link_open.previous_boot_epoch = s_link_open.boot_epoch;
    }
    s_link_open.boot_epoch = hdr->boot_epoch;
    s_link_open.sequence = hdr->sequence;
    s_link_open.generation = atomic_load(&s_rpc_generation);
    s_link_open.session_epoch = s_session_epoch;
    atomic_store(&s_archive_supported, false);
    s_link_open.state = LINK_OPEN_SEND_HELLO;
    s_preview_link_ready = false;
    preview_reset(PB2_PREVIEW_WAITING);
    if (s_stats.peer_boot_epoch != 0U && hdr->boot_epoch != s_stats.peer_boot_epoch) {
        (void)retire_shutdown_request();
        s_stats.peer_connected = false;
    }
    s_stats.reconnect_pending_hello = true;
}
#endif

static void on_rx_frame(const pb2_frame_header_t *hdr, const uint8_t *payload, void *user_ctx) {
    (void)user_ctx;
    if (hdr == NULL) {
        return;
    }

#if CONFIG_PB2_REMOTE_STORAGE
    if (hdr->msg_type == PB2_MSG_ARCHIVE_STATUS &&
        (!atomic_load(&s_archive_supported) || !s_stats.peer_connected ||
         hdr->session_epoch != s_session_epoch || hdr->boot_epoch != s_stats.peer_boot_epoch ||
         hdr->payload_len != PB2_ARCHIVE_STATUS_BYTES)) return;
    if (hdr->msg_type == PB2_MSG_PREVIEW_BLOCK && (!s_preview_link_ready || !s_usb_connected || !s_stats.peer_connected ||
        !hdr->boot_epoch || hdr->boot_epoch != s_stats.peer_boot_epoch ||
        !hdr->session_epoch || hdr->session_epoch != s_session_epoch)) {
        ++s_stats.stale_session_drops;
        return;
    }
    if (hdr->msg_type == PB2_MSG_STORAGE_STATUS) {
        if (payload && hdr->flags == PB2_STORAGE_DIAGNOSTICS_V1 &&
            hdr->payload_len == sizeof(PB2_STORAGE_LINK_OPEN) - 1U &&
            memcmp(payload, PB2_STORAGE_LINK_OPEN, hdr->payload_len) == 0) {
            on_link_open(hdr);
            return;
        }
        if (!payload || hdr->flags != PB2_STORAGE_DIAGNOSTICS_V1 || hdr->payload_len == 0U ||
            !s_stats.peer_connected || hdr->boot_epoch != s_stats.peer_boot_epoch) return;
        for (uint16_t i = 0; i < hdr->payload_len; ++i) {
            if (payload[i] < 0x20U || payload[i] > 0x7eU) return;
        }
        if (hdr->payload_len >= 5U && memcmp(payload, "ADC8 ", 5U) == 0) {
            if (!s_preview_link_ready || !s_usb_connected || !hdr->session_epoch ||
                hdr->session_epoch != s_session_epoch) return;
            portENTER_CRITICAL(&s_diagnostic_mux);
            if (s_adc8_len) ++s_adc8_lost;
            memcpy(s_adc8, payload, hdr->payload_len);
            s_adc8_len = hdr->payload_len;
            portEXIT_CRITICAL(&s_diagnostic_mux);
            return;
        }
        portENTER_CRITICAL(&s_diagnostic_mux);
        memcpy(s_diagnostic_status, payload, hdr->payload_len);
        s_diagnostic_len = hdr->payload_len;
        portEXIT_CRITICAL(&s_diagnostic_mux);
        return;
    }
    /* A delayed receipt is not evidence of a peer reboot. Match the pending
     * request before accepting the frame's epoch as the current peer. */
    if (hdr->msg_type == PB2_MSG_ERROR) {
        pb2_error_payload_t error;
        if (s_shutdown_waiting && shutdown_session_is_current() && payload &&
            hdr->boot_epoch == s_shutdown_peer_epoch &&
            hdr->session_epoch == s_shutdown_session_epoch &&
            pb2_decode_error(payload, hdr->payload_len, &error) == PB2_PROTO_OK &&
            error.error_code == PB2_ERROR_SHUTDOWN_FAILED && error.related_sequence == s_shutdown_req_seq) {
            atomic_store(&s_shutdown_failure, true);
            s_shutdown_waiting = false;
            signal_shutdown_waiter();
        }
        return;
    }
    if (hdr->msg_type == PB2_MSG_SHUTDOWN_READY || hdr->msg_type == PB2_MSG_SHUTDOWN_SAFE) {
        if (!s_shutdown_waiting || !shutdown_session_is_current() || hdr->boot_epoch != s_shutdown_peer_epoch ||
            hdr->session_epoch != s_shutdown_session_epoch || !payload ||
            hdr->payload_len != 4U || pb2_storage_get_u32(payload) != s_shutdown_req_seq) return;
        if (hdr->msg_type == PB2_MSG_SHUTDOWN_SAFE) {
            if (s_stats.pb2_shutdown_ready) {
                s_last_rx_ms = s_now_ms;
                s_shutdown_waiting = false;
                atomic_store(&s_shutdown_safe_receipt, true);
                ESP_LOGI(TAG, "PB2_SHUTDOWN SAFE, Linux acknowledged read-only storage");
                pb2_uart_bridge_notify_linux_halted(true);
            }
            return;
        }
    }
#endif

    s_last_rx_ms = s_now_ms;
    if (hdr->boot_epoch != 0U) {
        if (s_stats.peer_boot_epoch != 0U && hdr->boot_epoch != s_stats.peer_boot_epoch) {
#if CONFIG_PB2_REMOTE_STORAGE
            preview_reset(PB2_PREVIEW_OFFLINE);
            s_stats.peer_connected = false;
            if (hdr->boot_epoch != s_shutdown_peer_epoch) (void)retire_shutdown_request();
            s_file_replay_epoch = 0U;
            s_file_receipt_epoch = 0U;
            const uint32_t previous_generation = atomic_load(&s_rpc_generation);
            rpc_disconnected();
            if (s_link_open.state == LINK_OPEN_WAIT_ACK && s_link_open.boot_epoch == hdr->boot_epoch &&
                s_link_open.session_epoch == s_session_epoch && s_link_open.generation == previous_generation) {
                s_link_open.generation = previous_generation + 1U;
            } else {
                s_link_open.state = LINK_OPEN_IDLE;
            }
#endif
            /* Peer rebooted: invalidate stale localization and request HELLO + geometry re-sync */
            s_has_latest_loc = false;
            s_stats.geometry_acked = false;
            s_stats.active_geometry_revision = 0U;
#if CONFIG_PB2_REMOTE_STORAGE
            if (s_link_open.state != LINK_OPEN_WAIT_ACK)
#endif
                s_stats.reconnect_pending_hello = true;
            s_stats.reconnect_pending_geometry = true;
        }
        s_stats.peer_boot_epoch = hdr->boot_epoch;
    }

#if CONFIG_PB2_REMOTE_STORAGE
    if (hdr->msg_type == PB2_MSG_ARCHIVE_STATUS || hdr->msg_type == PB2_MSG_FILE_RESPONSE || hdr->msg_type == PB2_MSG_RECORD_RESULT) {
        rpc_on_reply(hdr, payload);
        return;
    }
#endif

    /* Reject frames from any session other than the ESP32-controlled active session (except handshake/error) */
    if (hdr->session_epoch != 0U && hdr->session_epoch != s_session_epoch &&
        hdr->msg_type != PB2_MSG_CAPABILITIES && hdr->msg_type != PB2_MSG_ERROR &&
        hdr->msg_type != PB2_MSG_ACK) {
        ++s_stats.stale_session_drops;
        return;
    }

    switch (hdr->msg_type) {
        case PB2_MSG_CAPABILITIES:
#if CONFIG_PB2_REMOTE_STORAGE
            if (hdr->boot_epoch != 0U && hdr->session_epoch == s_session_epoch) {
                pb2_capabilities_payload_t capabilities;
                if (pb2_decode_capabilities(payload, hdr->payload_len, &capabilities) == PB2_PROTO_OK &&
                    (hdr->boot_epoch != s_link_open.capabilities_boot_epoch ||
                     sequence_is_newer(hdr->sequence, s_link_open.capabilities_sequence))) {
                    /* CAPABILITIES is PB2's response to HELLO. A same-boot
                     * reconnect also needs a new response before live data. */
                    if (s_link_open.state != LINK_OPEN_SEND_HELLO &&
                        (hdr->boot_epoch != s_link_open.boot_epoch ||
                         sequence_is_newer(hdr->sequence, s_link_open.sequence))) {
                        atomic_store(&s_archive_supported, (hdr->flags & PB2_CAP_ARCHIVE_V1) != 0U);
                        s_preview_link_ready = true;
                    }
                    s_link_open.capabilities_boot_epoch = hdr->boot_epoch;
                    s_link_open.capabilities_sequence = hdr->sequence;
                }
            }
#endif
            /* fall through */
        case PB2_MSG_HEARTBEAT:
        case PB2_MSG_PONG:
            if (!s_stats.peer_connected) {
                s_stats.peer_connected = true;
#if CONFIG_PB2_REMOTE_STORAGE
                preview_reset(PB2_PREVIEW_WAITING);
#endif
#if CONFIG_PB2_REMOTE_STORAGE
                if ((s_link_open.state != LINK_OPEN_WAIT_ACK && s_link_open.state != LINK_OPEN_ACKNOWLEDGED) ||
                    s_link_open.boot_epoch != hdr->boot_epoch)
#endif
                    s_stats.reconnect_pending_hello = true;
                s_stats.reconnect_pending_geometry = true;
            }
            break;

        case PB2_MSG_ACK: {
            pb2_ack_payload_t ack;
            if (payload != NULL && pb2_decode_ack(payload, hdr->payload_len, &ack) == PB2_PROTO_OK) {
#if CONFIG_PB2_REMOTE_STORAGE
                if (s_link_open.state == LINK_OPEN_WAIT_ACK && s_link_open.boot_epoch == hdr->boot_epoch &&
                    s_link_open.session_epoch == hdr->session_epoch && hdr->session_epoch == s_session_epoch &&
                    s_link_open.generation == atomic_load(&s_rpc_generation) &&
                    ack.acked_msg_type == PB2_MSG_HELLO && ack.acked_sequence == s_link_open.hello_sequence &&
                    ack.status_code == 0U) {
                    /* CAPABILITIES may have been lost on an otherwise valid link. */
                    s_preview_link_ready = true;
                    s_link_open.state = LINK_OPEN_ACKNOWLEDGED;
                }
#endif
                if (ack.acked_msg_type == PB2_MSG_GEOMETRY_UPDATE &&
                    s_pending_geom_active &&
                    ack.acked_sequence == s_pending_geom_seq) {
                    s_pending_geom_active = false;
                    s_stats.geometry_pending = false;
                    if (s_pending_geom.valid != 0U && ack.status_code == 0U) {
                        s_stats.geometry_acked = true;
                        s_stats.active_geometry_revision = s_pending_geom.geometry_revision;
                    } else if (s_pending_geom.valid == 0U) {
                        /* Invalidation acknowledged */
                        s_stats.geometry_acked = true;
                        s_stats.active_geometry_revision = 0U;
                        s_has_latest_loc = false;
                    }
                }
            }
            break;
        }

        case PB2_MSG_ERROR: {
#if !CONFIG_PB2_REMOTE_STORAGE
            pb2_error_payload_t errp;
            if (payload != NULL && pb2_decode_error(payload, hdr->payload_len, &errp) == PB2_PROTO_OK) {
                if (s_shutdown_waiting) {
                    s_stats.pb2_shutdown_writer_error = true;
                    s_shutdown_waiting = false;
                    signal_shutdown_waiter();
                }
            }
#endif
            break;
        }

        case PB2_MSG_LOCALIZATION_RESULT: {
            pb2_localization_result_t loc;
            if (payload != NULL &&
                pb2_decode_localization_result(payload, hdr->payload_len, &loc) == PB2_PROTO_OK) {
                if (loc.session_epoch != s_session_epoch || hdr->session_epoch != s_session_epoch || loc.valid == 0U) {
                    ++s_stats.stale_session_drops;
                    return;
                }
                if (!s_stats.geometry_acked || s_stats.active_geometry_revision == 0U ||
                    loc.geometry_revision == 0U ||
                    loc.geometry_revision != s_stats.active_geometry_revision) {
                    ++s_stats.stale_geometry_drops;
                    return;
                }
                if (!pb2_bridge_validate_localization_result(
                        &loc, s_session_epoch, s_stats.active_geometry_revision)) {
                    ++s_stats.stale_geometry_drops;
                    return;
                }
                s_latest_loc = loc;
                s_has_latest_loc = true;
                ++s_stats.localization_results_rx;
                if (s_loc_cb != NULL) {
                    s_loc_cb(&s_latest_loc, s_loc_cb_ctx);
                }
            }
            break;
        }

        case PB2_MSG_PREVIEW_BLOCK:
            receive_preview(hdr, payload);
            break;

        case PB2_MSG_SHUTDOWN_READY: {
#if CONFIG_PB2_REMOTE_STORAGE
            if (!s_stats.pb2_shutdown_ready) ESP_LOGI(TAG, "PB2_SHUTDOWN READY, awaiting Linux SAFE");
#else
            s_shutdown_waiting = false;
#endif
            s_stats.pb2_shutdown_ready = true;
            /* Acknowledge receipt; NEVER authorize Pololu power cut from SHUTDOWN_READY alone */
            pb2_ack_payload_t ack = {
                .acked_sequence = hdr->sequence,
                .acked_msg_type = hdr->msg_type,
                .status_code = 0U
            };
            uint8_t abuf[16];
            uint16_t alen = 0U;
            if (pb2_encode_ack(&ack, abuf, sizeof(abuf), &alen) == PB2_PROTO_OK) {
                (void)send_frame_nonblocking(PB2_MSG_ACK, abuf, alen);
            }
#if !CONFIG_PB2_REMOTE_STORAGE
            signal_shutdown_waiter();
#endif
            break;
        }

        default:
            break;
    }
}

esp_err_t pb2_uart_bridge_init(void) {
    if (s_initialized) {
        return ESP_OK;
    }

#if CONFIG_PB2_BRIDGE_USB_SERIAL_JTAG
    usb_serial_jtag_driver_config_t cfg = {
        .rx_buffer_size = PB2_USB_RX_BUFFER_BYTES,
        .tx_buffer_size = PB2_USB_TX_BUFFER_BYTES,
    };
    esp_err_t err = usb_serial_jtag_driver_install(&cfg);
#else
    const uart_config_t cfg = {
        .baud_rate = CONFIG_PB2_UART_BAUD_RATE,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };

    esp_err_t err = uart_param_config(PB2_ESP_UART_PORT, &cfg);
    if (err != ESP_OK) return err;

    err = uart_set_pin(PB2_ESP_UART_PORT, PB2_ESP_UART_TX_PIN, PB2_ESP_UART_RX_PIN,
                       UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
    if (err != ESP_OK) return err;

    err = uart_driver_install(PB2_ESP_UART_PORT, 2048, 2048, 0, NULL, 0);
#endif
    if (err != ESP_OK) return err;

#if CONFIG_PB2_REMOTE_STORAGE
    err = rpc_init();
    if (err != ESP_OK) {
        (void)usb_serial_jtag_driver_uninstall();
        return err;
    }
#endif

#ifdef ESP_PLATFORM
    if (s_shutdown_done_sem == NULL) {
        s_shutdown_done_sem = xSemaphoreCreateBinary();
        if (s_shutdown_done_sem == NULL) {
#if CONFIG_PB2_BRIDGE_USB_SERIAL_JTAG
#if CONFIG_PB2_REMOTE_STORAGE
            rpc_cleanup();
#endif
            (void)usb_serial_jtag_driver_uninstall();
#else
            (void)uart_driver_delete(PB2_ESP_UART_PORT);
#endif
            return ESP_ERR_NO_MEM;
        }
    }
#endif

    if (s_boot_epoch == 0U) {
        s_boot_epoch = derive_non_one_epoch(0xB007U);
    }
    if (s_session_epoch == 0U) {
        s_session_epoch = derive_non_one_epoch(0x5E55U);
    }
    pb2_stream_decoder_init(&s_rx_dec);
    memset(&s_stats, 0, sizeof(s_stats));
    s_stats.enabled = true;
    s_stats.adc_owner = s_adc_owner;
#if !CONFIG_PB2_BRIDGE_USB_SERIAL_JTAG
    s_stats.baud_rate = CONFIG_PB2_UART_BAUD_RATE;
#endif
    s_stats.boot_epoch = s_boot_epoch;
    s_stats.session_epoch = s_session_epoch;
    s_has_latest_loc = false;
    s_configured_preview_rate_hz = 0U;
    s_last_rx_ms = 0ULL;
    s_now_ms = 0ULL;
    s_pending_geom_active = false;
    s_pending_geom_retries = 0U;
    s_shutdown_req_pending = false;
    s_shutdown_waiting = false;
#if CONFIG_PB2_REMOTE_STORAGE
    memset(&s_link_open, 0, sizeof(s_link_open));
    s_usb_connected = false;
    s_shutdown_submitted = false;
    atomic_store(&s_shutdown_active, true);
    atomic_store(&s_shutdown_safe_receipt, false);
    atomic_store(&s_shutdown_retry, false);
    atomic_store(&s_shutdown_failure, false);
    s_next_diagnostic_ms = 0U;
    s_prior_crc_errors = 0U;
    s_preview_gap_blocks = 0U;
    preview_reset(PB2_PREVIEW_OFFLINE);
    atomic_store(&s_rpc_timeouts, 0U);
    portENTER_CRITICAL(&s_diagnostic_mux);
    s_diagnostic_len = 0U;
    s_link_diagnostic.pending = false;
    portEXIT_CRITICAL(&s_diagnostic_mux);
#endif
    s_initialized = true;
#if CONFIG_PB2_BRIDGE_USB_SERIAL_JTAG
    ESP_LOGI(TAG, "Native USB data bridge ready (ADC owner=%d)", (int)s_adc_owner);
#else
    ESP_LOGI(TAG, "UART2 bridge ready: TX=%d RX=%d baud=%d owner=%d",
             PB2_ESP_UART_TX_PIN, PB2_ESP_UART_RX_PIN, CONFIG_PB2_UART_BAUD_RATE, (int)s_adc_owner);
#endif
    return ESP_OK;
}

void pb2_uart_bridge_deinit(void) {
#if CONFIG_PB2_BRIDGE_USB_SERIAL_JTAG
    if (s_initialized) {
        (void)usb_serial_jtag_driver_uninstall();
    }
#endif
    s_initialized = false;
#if CONFIG_PB2_REMOTE_STORAGE
    portENTER_CRITICAL(&s_preview_mux);
    s_correction = (pb2_correction_t){0};
    s_correction_revision = 0U;
    s_applied_correction_revision = 0U;
    portEXIT_CRITICAL(&s_preview_mux);
    preview_reset(PB2_PREVIEW_OFFLINE);
    rpc_cleanup();
#endif
    s_has_latest_loc = false;
    s_configured_preview_rate_hz = 0U;
    s_loc_cb = NULL;
    s_loc_cb_ctx = NULL;
    s_pending_geom_active = false;
    s_stats.geometry_pending = false;
    s_shutdown_req_pending = false;
    s_shutdown_waiting = false;
    s_stats.peer_connected = false;
    s_stats.pb2_shutdown_ready = false;
    s_stats.pb2_shutdown_writer_error = false;
    s_stats.pb2_linux_halted = false;
    s_stats.geometry_acked = false;
    s_stats.active_geometry_revision = 0U;
}

void pb2_uart_bridge_set_adc_owner(pb2_adc_owner_t owner) {
    s_adc_owner = owner;
    s_stats.adc_owner = owner;
}

pb2_adc_owner_t pb2_uart_bridge_get_adc_owner(void) {
    return s_adc_owner;
}

bool pb2_uart_bridge_is_beagle_adc_owner(void) {
    return s_adc_owner == PB2_ADC_OWNER_BEAGLE;
}

bool pb2_uart_bridge_set_adc_config(uint8_t oversampling_ratio, uint32_t full_scale_mv) {
    float dummy = 0.0f;
    if (!convert_raw_adc_to_uv(0, oversampling_ratio, full_scale_mv, &dummy)) {
        return false;
    }
    s_adc_os_ratio = oversampling_ratio;
    s_adc_full_scale_mv = full_scale_mv;
    return true;
}

static void set_session_epoch(uint32_t session_epoch)
{
#if CONFIG_PB2_REMOTE_STORAGE
    portENTER_CRITICAL(&s_shutdown_mux);
    /* An epoch may be reused. Its generation still retires the old SAFE. */
    ++s_session_generation;
#endif
    s_session_epoch = session_epoch;
    s_preview_next_index = 0ULL;
    s_preview_gap_pending = false;
#if CONFIG_PB2_REMOTE_STORAGE
    portEXIT_CRITICAL(&s_shutdown_mux);
#endif
#if CONFIG_PB2_REMOTE_STORAGE
    preview_reset(s_stats.peer_connected ? PB2_PREVIEW_WAITING : PB2_PREVIEW_OFFLINE);
#endif
    s_stats.session_epoch = session_epoch;
}

void pb2_uart_bridge_set_epochs(uint32_t boot_epoch, uint32_t session_epoch) {
    if (boot_epoch >= 2U) {
        s_boot_epoch = boot_epoch;
        s_stats.boot_epoch = boot_epoch;
    }
    if (session_epoch >= 2U && session_epoch != s_session_epoch) {
        set_session_epoch(session_epoch);
        s_stats.active_geometry_revision = 0U;
        s_stats.geometry_acked = false;
        s_pending_geom_active = false;
        s_stats.geometry_pending = false;
        s_cursor = 0ULL;
        s_configured_preview_rate_hz = 0U;
        s_has_latest_loc = false;
    }
}

void pb2_uart_bridge_on_disconnect(void) {
#if CONFIG_PB2_REMOTE_STORAGE
    preview_reset(PB2_PREVIEW_OFFLINE);
    s_link_open.state = LINK_OPEN_IDLE;
#endif
    s_stats.peer_connected = false;
    s_stats.geometry_acked = false;
    s_stats.active_geometry_revision = 0U;
    s_has_latest_loc = false;
    /* Do NOT auto-switch adc_owner back to ESP32 on disconnect without explicit confirmation */
}

void pb2_uart_bridge_tick(uint64_t now_ms) {
    s_now_ms = now_ms;
    if (s_stats.peer_connected && s_last_rx_ms > 0ULL &&
        now_ms > s_last_rx_ms && (now_ms - s_last_rx_ms) > PB2_HEARTBEAT_TIMEOUT_MS) {
        s_stats.peer_connected = false;
        s_stats.geometry_acked = false;
        s_stats.active_geometry_revision = 0U;
        s_has_latest_loc = false;
        ++s_stats.heartbeat_timeouts;
#if CONFIG_PB2_REMOTE_STORAGE
        atomic_store(&s_archive_supported, false);
#endif
    }

#if CONFIG_PB2_REMOTE_STORAGE
    if (!s_stats.peer_connected && s_window.state != PB2_PREVIEW_OFFLINE) {
        preview_reset(PB2_PREVIEW_OFFLINE);
    } else if (s_window.samples) {
        const uint64_t age = now_ms - s_block_ms;
        const uint32_t limit = (3000U * PB2_PROTO_PREVIEW_MAX_FRAMES + s_window.rate_hz - 1U) / s_window.rate_hz;
        portENTER_CRITICAL(&s_preview_mux);
        s_preview_status.age_ms = age > UINT32_MAX ? UINT32_MAX : (uint32_t)age;
        if (age > (limit > 1000U ? limit : 1000U)) {
            s_preview_status.state = PB2_PREVIEW_STALE;
            s_preview_status.samples = 0;
            s_configured_preview_rate_hz = 0U;
        }
        portEXIT_CRITICAL(&s_preview_mux);
    }
    if (s_initialized && now_ms >= s_next_diagnostic_ms) {
        s_next_diagnostic_ms = now_ms + 5000U;
        /* The task can fall outside the CPU ranking. Sample the USB task
         * here, before handing the diagnostic to a different logging task. */
#if INCLUDE_uxTaskGetStackHighWaterMark
        const uint32_t stack_free = uxTaskGetStackHighWaterMark(NULL);
#else
        const uint32_t stack_free = 0U;
#endif
        portENTER_CRITICAL(&s_diagnostic_mux);
        s_link_diagnostic = (pb2_link_diagnostic_t){
            .bridge = s_stats, .usb_connected = s_usb_connected, .stack_free = stack_free,
            .crc_errors = s_prior_crc_errors + s_rx_dec.crc_errors,
            .preview_gap_blocks = s_preview_gap_blocks, .rpc_timeouts = atomic_load(&s_rpc_timeouts), .pending = true,
        };
        portEXIT_CRITICAL(&s_diagnostic_mux);
    }
#endif

    if (s_initialized && s_pending_geom_active &&
        now_ms >= s_pending_geom_sent_ms &&
        (now_ms - s_pending_geom_sent_ms) >= PB2_GEOM_ACK_TIMEOUT_MS) {
        if (s_pending_geom_retries < PB2_GEOM_MAX_RETRIES) {
            uint8_t buf[68];
            uint16_t len = 0U;
            if (pb2_encode_geometry_update(&s_pending_geom, buf, sizeof(buf), &len) == PB2_PROTO_OK) {
                uint32_t retry_seq = 0U;
                if (send_frame_nonblocking_seq(PB2_MSG_GEOMETRY_UPDATE, buf, len, &retry_seq) == ESP_OK) {
                    s_pending_geom_seq = retry_seq;
                    ++s_stats.geometry_updates_tx;
                }
            }
            ++s_pending_geom_retries;
            s_pending_geom_sent_ms = now_ms;
            ++s_stats.geometry_retries;
        } else {
            s_pending_geom_active = false;
            s_stats.geometry_pending = false;
            ++s_stats.geometry_ack_timeouts;
        }
    }
}

#if CONFIG_PB2_REMOTE_STORAGE
bool pb2_uart_bridge_take_adc8(char out[PB2_PROTO_MAX_PAYLOAD + 1U], uint32_t *lost)
{
    portENTER_CRITICAL(&s_diagnostic_mux);
    const uint16_t len = s_adc8_len;
    if (len) memcpy(out, s_adc8, len);
    *lost = s_adc8_lost;
    s_adc8_len = 0;
    portEXIT_CRITICAL(&s_diagnostic_mux);
    out[len] = 0;
    return len != 0U;
}

void pb2_uart_bridge_log_diagnostics(void) {
    static uint8_t status[PB2_PROTO_MAX_PAYLOAD];
    portENTER_CRITICAL(&s_diagnostic_mux);
    const uint16_t length = s_diagnostic_len;
    if (length != 0U) memcpy(status, s_diagnostic_status, length);
    s_diagnostic_len = 0U;
    const pb2_link_diagnostic_t link = s_link_diagnostic;
    s_link_diagnostic.pending = false;
    portEXIT_CRITICAL(&s_diagnostic_mux);

    if (length != 0U) ESP_LOGI(TAG, "PB2_STATUS %.*s", (int)length, (const char*)status);
    if (link.pending) {
        ESP_LOGI(TAG, "PB2_LINK usb=%d peer=%d esp_crc=%" PRIu64 " esp_tx_drop=%" PRIu64
                 " heartbeat_timeout=%" PRIu64 " rpc_timeout=%" PRIu32 " geom_timeout=%" PRIu64
                 " preview_rx=%" PRIu64 " preview_gap_blocks=%" PRIu64 " preview_buffer_errors=%" PRIu64
                 " pb2_usb_stack_free=%" PRIu32,
                 link.usb_connected, link.bridge.peer_connected, link.crc_errors, link.bridge.tx_drops,
                 link.bridge.heartbeat_timeouts, link.rpc_timeouts, link.bridge.geometry_ack_timeouts,
                 link.bridge.preview_frames_rx, link.preview_gap_blocks, link.bridge.buffer_rx_errors, link.stack_free);
    }
}
#endif

void pb2_uart_bridge_clear_reconnect_flag(void) {
    s_stats.reconnect_pending_geometry = false;
}

void pb2_uart_bridge_clear_reconnect_hello_flag(void) {
    s_stats.reconnect_pending_hello = false;
}

static esp_err_t send_hello(uint32_t *sequence) {
    if (!s_initialized) return ESP_ERR_INVALID_STATE;
    const pb2_hello_payload_t hello = {
        .node_role = 1U,
        .hw_rev = 1U,
        .proto_max_payload = PB2_PROTO_MAX_PAYLOAD,
        .features_mask = 0x0FU
#if CONFIG_PB2_REMOTE_STORAGE
                         | PB2_FEATURE_STORAGE_DIAGNOSTICS
#endif
    };
    uint8_t buf[32];
    uint16_t len = 0U;
    if (pb2_encode_hello(&hello, buf, sizeof(buf), &len) != PB2_PROTO_OK) return ESP_FAIL;
    return send_frame_nonblocking_seq(PB2_MSG_HELLO, buf, len, sequence);
}

esp_err_t pb2_uart_bridge_send_hello(void) {
    return send_hello(NULL);
}

#if CONFIG_PB2_REMOTE_STORAGE
bool pb2_uart_bridge_service_hello(void)
{
    if (s_link_open.state != LINK_OPEN_IDLE &&
        (s_link_open.generation != atomic_load(&s_rpc_generation) ||
         s_link_open.session_epoch != s_session_epoch ||
         (s_link_open.state != LINK_OPEN_SEND_HELLO && s_now_ms - s_link_open.sent_ms >= PB2_HELLO_INTERVAL_MS))) {
        s_link_open.state = LINK_OPEN_IDLE;
    }
    if (s_link_open.state == LINK_OPEN_ACKNOWLEDGED && s_stats.peer_connected &&
        s_stats.peer_boot_epoch == s_link_open.boot_epoch) {
        s_link_open.state = LINK_OPEN_IDLE;
        return true;
    }
    const bool announcing = s_link_open.state == LINK_OPEN_SEND_HELLO;
    if (s_stats.reconnect_pending_hello && send_hello(announcing ? &s_link_open.hello_sequence : NULL) == ESP_OK) {
        s_stats.reconnect_pending_hello = false;
        if (announcing) {
            s_link_open.state = LINK_OPEN_WAIT_ACK;
            s_link_open.sent_ms = s_now_ms;
        }
    }
    return false;
}
#endif

esp_err_t pb2_uart_bridge_send_heartbeat(uint64_t uptime_ms) {
    if (!s_initialized) return ESP_ERR_INVALID_STATE;
#if CONFIG_PB2_BRIDGE_USB_SERIAL_JTAG
    /* The host application can open the USB interface after ESP32 startup. */
    if (!s_stats.peer_connected) {
#if CONFIG_PB2_REMOTE_STORAGE
        if (s_link_open.state == LINK_OPEN_WAIT_ACK || s_link_open.state == LINK_OPEN_ACKNOWLEDGED) return ESP_OK;
#endif
        return pb2_uart_bridge_send_hello();
    }
#endif
    const pb2_heartbeat_payload_t hb = {
        .uptime_ms = uptime_ms,
        .rx_frames = (uint32_t)(s_stats.preview_frames_rx + s_stats.localization_results_rx),
        .dropped_frames = (uint32_t)(s_stats.tx_drops + s_stats.stale_session_drops + s_stats.stale_geometry_drops)
    };
    uint8_t buf[32];
    uint16_t len = 0U;
    if (pb2_encode_heartbeat(&hb, buf, sizeof(buf), &len) != PB2_PROTO_OK) return ESP_FAIL;
    return send_frame_nonblocking(PB2_MSG_HEARTBEAT, buf, len);
}

esp_err_t pb2_uart_bridge_send_geometry_update(const pb2_geometry_update_t *geom) {
    if (!s_initialized || geom == NULL) return ESP_ERR_INVALID_STATE;
    pb2_geometry_update_t g = *geom;
    if (g.session_epoch == 0U) {
        g.session_epoch = s_session_epoch;
    }
    uint8_t buf[68];
    uint16_t len = 0U;
    if (pb2_encode_geometry_update(&g, buf, sizeof(buf), &len) != PB2_PROTO_OK) return ESP_FAIL;

    s_pending_geom = g;
    s_pending_geom_retries = 0U;
    s_pending_geom_sent_ms = s_now_ms;
    s_pending_geom_active = true;
    s_stats.geometry_pending = true;
    s_stats.geometry_acked = false;
    if (g.valid == 0U) {
        s_stats.active_geometry_revision = 0U;
        s_has_latest_loc = false;
    }

    uint32_t sent_seq = 0U;
    const esp_err_t err = send_frame_nonblocking_seq(PB2_MSG_GEOMETRY_UPDATE, buf, len, &sent_seq);
    if (err == ESP_OK) {
        s_pending_geom_seq = sent_seq;
        ++s_stats.geometry_updates_tx;
    } else {
        s_pending_geom_seq = 0U;
    }
    return err;
}

esp_err_t pb2_uart_bridge_send_shutdown_request(void) {
    if (!s_initialized) return ESP_ERR_INVALID_STATE;
    s_stats.pb2_shutdown_ready = false;
    s_stats.pb2_shutdown_writer_error = false;
    s_shutdown_waiting = true;
#if CONFIG_PB2_REMOTE_STORAGE
    s_shutdown_peer_epoch = s_stats.peer_boot_epoch;
    portENTER_CRITICAL(&s_shutdown_mux);
    atomic_store(&s_shutdown_safe_receipt, false);
    atomic_store(&s_shutdown_failure, false);
    s_shutdown_session_epoch = s_session_epoch;
    s_shutdown_session_generation = s_session_generation;
    portEXIT_CRITICAL(&s_shutdown_mux);
    s_shutdown_last_send_ms = s_now_ms;
    s_stats.pb2_linux_halted = false;
    s_shutdown_req_seq = s_seq++;
    return send_frame_with_sequence(PB2_MSG_SHUTDOWN_REQUEST, NULL, 0U, s_shutdown_req_seq,
                                    0U, s_shutdown_session_epoch);
#else
    return send_frame_nonblocking_seq(PB2_MSG_SHUTDOWN_REQUEST, NULL, 0U, &s_shutdown_req_seq);
#endif
}

void pb2_uart_bridge_notify_linux_halted(bool halted) {
    s_stats.pb2_linux_halted = halted;
    if (halted) {
        signal_shutdown_waiter();
    }
}

void pb2_uart_bridge_set_shutdown_active(bool active)
{
#if CONFIG_PB2_REMOTE_STORAGE
    if (active && !atomic_exchange(&s_shutdown_active, true)) {
        atomic_store(&s_shutdown_failure, false);
        atomic_store(&s_shutdown_retry, true);
    } else if (!active) {
        atomic_store(&s_shutdown_active, false);
    }
#else
    (void)active;
#endif
}

esp_err_t pb2_uart_bridge_commit_shutdown(esp_err_t (*begin_off)(void))
{
#if CONFIG_PB2_REMOTE_STORAGE
    if (begin_off == NULL) return ESP_ERR_INVALID_ARG;
    portENTER_CRITICAL(&s_shutdown_mux);
    esp_err_t result = ESP_ERR_INVALID_STATE;
    if (shutdown_session_is_current() && atomic_load(&s_shutdown_safe_receipt)) {
        result = begin_off();
    }
    portEXIT_CRITICAL(&s_shutdown_mux);
    return result;
#else
    (void)begin_off;
    return ESP_ERR_INVALID_STATE;
#endif
}

bool pb2_uart_bridge_service_pending_shutdown_request(void) {
#if CONFIG_PB2_REMOTE_STORAGE
    if (!shutdown_session_is_current() && retire_shutdown_request()) {
        s_stats.reconnect_pending_hello = true;
        return false;
    }
    if (!atomic_load(&s_shutdown_active)) return false;
    if (atomic_exchange(&s_shutdown_retry, false) && !s_shutdown_waiting &&
        !atomic_load(&s_shutdown_safe_receipt)) {
        portENTER_CRITICAL(&s_shutdown_mux);
        s_shutdown_req_pending = true;
        portEXIT_CRITICAL(&s_shutdown_mux);
    }
    if (s_shutdown_waiting && !s_stats.pb2_shutdown_ready && !atomic_load(&s_shutdown_failure) &&
        s_stats.peer_connected && s_stats.peer_boot_epoch == s_shutdown_peer_epoch &&
        s_now_ms - s_shutdown_last_send_ms >= 1000U) {
        s_shutdown_last_send_ms = s_now_ms;
        (void)send_frame_with_sequence(PB2_MSG_SHUTDOWN_REQUEST, NULL, 0U, s_shutdown_req_seq,
                                       0U, s_shutdown_session_epoch);
        return true;
    }
#endif
    bool do_send = false;
#ifdef ESP_PLATFORM
    portENTER_CRITICAL(&s_shutdown_mux);
    if (s_shutdown_req_pending) {
#if CONFIG_PB2_REMOTE_STORAGE
        do_send = s_stats.peer_connected && s_stats.peer_boot_epoch != 0U;
        s_shutdown_req_pending = !do_send;
#else
        s_shutdown_req_pending = false;
        do_send = true;
#endif
    }
    portEXIT_CRITICAL(&s_shutdown_mux);
#else
    if (s_shutdown_req_pending) {
        s_shutdown_req_pending = false;
        do_send = true;
    }
#endif
    if (do_send) {
        if (pb2_uart_bridge_send_shutdown_request() != ESP_OK) {
            s_shutdown_waiting = false;
#if CONFIG_PB2_REMOTE_STORAGE
            portENTER_CRITICAL(&s_shutdown_mux);
            s_shutdown_req_pending = true;
            portEXIT_CRITICAL(&s_shutdown_mux);
#else
            signal_shutdown_waiter();
#endif
        }
    }
    return do_send;
}

esp_err_t pb2_uart_bridge_request_shutdown_via_task(
    uint32_t timeout_ms,
    pb2_shutdown_decision_t *out_decision
) {
    if (out_decision == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    const bool beagle_mode = pb2_uart_bridge_is_beagle_adc_owner();
    if (!beagle_mode) {
        *out_decision = pb2_bridge_eval_power_cut_safety(false, false, true, false, false);
        return ESP_OK;
    }
    if (!s_initialized) {
        *out_decision = pb2_bridge_eval_power_cut_safety(true, false, true, false, true);
        return ESP_ERR_INVALID_STATE;
    }

#ifdef ESP_PLATFORM
#if CONFIG_PB2_REMOTE_STORAGE
    portENTER_CRITICAL(&s_shutdown_mux);
    if (!s_shutdown_submitted) {
        s_shutdown_submitted = true;
        s_shutdown_req_pending = true;
    }
    portEXIT_CRITICAL(&s_shutdown_mux);
#else
    if (s_shutdown_done_sem != NULL) {
        (void)xSemaphoreTake(s_shutdown_done_sem, 0);
    }
    portENTER_CRITICAL(&s_shutdown_mux);
    s_shutdown_req_pending = true;
    portEXIT_CRITICAL(&s_shutdown_mux);
#endif

    bool timed_out = false;
    if (s_shutdown_done_sem != NULL) {
        if (xSemaphoreTake(s_shutdown_done_sem, pdMS_TO_TICKS(timeout_ms)) != pdTRUE) {
            timed_out = true;
        }
    } else {
        timed_out = true;
    }
#else
    (void)timeout_ms;
    const bool timed_out = !s_stats.pb2_shutdown_ready && !s_stats.pb2_shutdown_writer_error;
#endif

#if CONFIG_PB2_REMOTE_STORAGE
    portENTER_CRITICAL(&s_shutdown_mux);
    const bool session_current = shutdown_session_is_current();
    const bool safe = session_current && atomic_load(&s_shutdown_safe_receipt);
    const bool ready = session_current && s_stats.pb2_shutdown_ready;
    const bool writer_ok = !session_current || !atomic_load(&s_shutdown_failure);
    portEXIT_CRITICAL(&s_shutdown_mux);
    *out_decision = pb2_bridge_eval_power_cut_safety(
        true, ready, writer_ok, safe, timed_out && !safe);
#else
    *out_decision = pb2_bridge_eval_power_cut_safety(
        true, s_stats.pb2_shutdown_ready, !s_stats.pb2_shutdown_writer_error,
        s_stats.pb2_linux_halted, timed_out);
#endif
    return ESP_OK;
}

void pb2_uart_bridge_set_localization_callback(pb2_localization_rx_cb_t cb, void *user_ctx) {
    s_loc_cb = cb;
    s_loc_cb_ctx = user_ctx;
}

bool pb2_uart_bridge_get_latest_localization(pb2_localization_result_t *out_result) {
    if (!s_has_latest_loc) {
        return false;
    }
    if (!pb2_bridge_validate_localization_result(
            &s_latest_loc, s_session_epoch, s_stats.active_geometry_revision)) {
        return false;
    }
    if (out_result != NULL) {
        *out_result = s_latest_loc;
    }
    return true;
}

/* Reserving these frames only for local preview leaves room for nested RX callbacks. */
static __attribute__((noinline)) esp_err_t send_local_preview(void) {
    seismic_frame_t frames[PB2_PROTO_PREVIEW_MAX_FRAMES];
    uint64_t indices[PB2_PROTO_PREVIEW_MAX_FRAMES];
    size_t count = 0U;
    uint64_t dropped = 0ULL;
    seismic_buffer_info_t info = {0};

    const esp_err_t err = seismic_buffer_copy_since_with_source_indices(
        &s_cursor, frames, indices, PB2_PROTO_PREVIEW_MAX_FRAMES, &count, &dropped, &info
    );

    if (err == ESP_ERR_INVALID_STATE) {
        /* Nothing was streamed yet: the ring is not ready, not rebuilt. */
        if (s_cursor == 0ULL) return ESP_OK;
        s_cursor = 0ULL;
        set_session_epoch(s_session_epoch + 1U);
        s_stats.active_geometry_revision = 0U;
        s_stats.geometry_acked = false;
        s_has_latest_loc = false;
        return ESP_OK;
    }
    if (err != ESP_OK || count == 0U) {
        return err;
    }

    if (dropped > 0ULL) {
        s_stats.buffer_gaps += dropped;
        s_preview_gap_pending = true;
    }

    const uint32_t decimation = (info.sample_rate_hz > CONFIG_PB2_UART_PREVIEW_TARGET_HZ)
        ? (info.sample_rate_hz / CONFIG_PB2_UART_PREVIEW_TARGET_HZ)
        : 1U;

    pb2_preview_block_t blk;
    memset(&blk, 0, sizeof(blk));
    blk.source_sample_rate_hz = info.sample_rate_hz;
    blk.decimation_factor = (uint16_t)decimation;
    blk.block_flags = s_preview_gap_pending ? PB2_PREVIEW_FLAG_GAP_BEFORE : 0U;
    blk.clock_domain = PB2_CLOCK_ESP32_US;
    blk.sample_format = PB2_SAMPLE_FMT_FLOAT32_UV;
    blk.channel_count = PB2_PROTO_CHANNEL_COUNT;
    for (size_t ch = 0U; ch < PB2_PROTO_CHANNEL_COUNT; ++ch) {
        blk.channel_map[ch] = (uint8_t)(ch + 1U);
    }

    uint16_t out_frames = 0U;
    for (size_t i = 0U; i < count; ++i) {
        /* A step back larger than the factor means the source restarted. */
        if (indices[i] < s_preview_next_index && indices[i] + decimation >= s_preview_next_index) {
            continue;
        }
        if (out_frames == 0U) {
            blk.first_sample_index = indices[i];
            blk.first_timestamp_us = (uint64_t)frames[i].timestamp_us;
        }
        s_preview_next_index = indices[i] + decimation;
        for (size_t ch = 0U; ch < PB2_PROTO_CHANNEL_COUNT; ++ch) {
            blk.samples_uv[out_frames][ch] = frames[i].channel_uv[ch];
        }
        ++out_frames;
    }
    blk.frame_count = out_frames;
    if (out_frames == 0U) {
        return ESP_OK;
    }

    uint8_t payload[PB2_PROTO_MAX_PAYLOAD];
    uint16_t plen = 0U;
    if (pb2_encode_preview_block(&blk, payload, sizeof(payload), &plen) != PB2_PROTO_OK) {
        return ESP_FAIL;
    }

    s_preview_gap_pending = false;
    const esp_err_t tx_err = send_frame_nonblocking(PB2_MSG_PREVIEW_BLOCK, payload, plen);
    if (tx_err == ESP_OK) {
        ++s_stats.preview_blocks_tx;
        s_stats.preview_frames_tx += out_frames;
    }
    return ESP_OK;
}

esp_err_t pb2_uart_bridge_poll_once(void) {
    if (!s_initialized) {
        return ESP_ERR_INVALID_STATE;
    }

    /* 1. Non-blocking RX pump */
    uint8_t rx_buf[256];
#if CONFIG_PB2_BRIDGE_USB_SERIAL_JTAG
#if CONFIG_PB2_REMOTE_STORAGE
    const bool connected = usb_serial_jtag_is_connected();
    if (atomic_exchange(&s_rpc_reset_peer, false)) {
        s_boot_epoch = derive_non_one_epoch(0x4653U);
        s_stats.boot_epoch = s_boot_epoch;
        pb2_uart_bridge_on_disconnect();
    }
    if (s_usb_connected && !connected) {
        /* Preserve an in-flight retry and its handles while the same Linux
         * service owns the session. A peer reboot or final timeout retires it. */
        s_prior_crc_errors += s_rx_dec.crc_errors;
        pb2_stream_decoder_init(&s_rx_dec);
        pb2_uart_bridge_on_disconnect();
    }
    if (!s_usb_connected && connected) s_stats.reconnect_pending_hello = true;
    s_usb_connected = connected;
#endif
    for (size_t drained = 0U; drained < PB2_USB_RX_BUFFER_BYTES;) {
        const int received = usb_serial_jtag_read_bytes(rx_buf, sizeof(rx_buf), 0);
        if (received <= 0) {
            break;
        }
        drained += (size_t)received;
#if CONFIG_PB2_REMOTE_STORAGE
        pb2_stream_decoder_feed_with_storage(&s_rx_dec, rx_buf, (size_t)received, on_rx_frame, NULL, s_usb_raw);
#else
        pb2_stream_decoder_feed(&s_rx_dec, rx_buf, (size_t)received, on_rx_frame, NULL);
#endif
    }
#else
    const int rx_n = uart_read_bytes(PB2_ESP_UART_PORT, rx_buf, sizeof(rx_buf), 0);
    if (rx_n > 0) {
        pb2_stream_decoder_feed(&s_rx_dec, rx_buf, (size_t)rx_n, on_rx_frame, NULL);
    }
#endif

    /* 2. Preview TX only when ESP32 owns local AD7606 */
    if (s_adc_owner == PB2_ADC_OWNER_BEAGLE) {
        return ESP_OK;
    }

    return send_local_preview();
}

void pb2_uart_bridge_get_stats(pb2_uart_bridge_stats_t *out_stats) {
    if (out_stats != NULL) {
        *out_stats = s_stats;
#if CONFIG_PB2_REMOTE_STORAGE
        out_stats->pb2_shutdown_writer_error = atomic_load(&s_shutdown_failure);
#endif
    }
}

#else

esp_err_t pb2_uart_bridge_init(void) { return ESP_OK; }
void pb2_uart_bridge_deinit(void) {}
void pb2_uart_bridge_set_shutdown_active(bool active) { (void)active; }
esp_err_t pb2_uart_bridge_commit_shutdown(esp_err_t (*begin_off)(void)) {
    (void)begin_off;
    return ESP_ERR_INVALID_STATE;
}
esp_err_t pb2_uart_bridge_poll_once(void) { return ESP_OK; }
void pb2_uart_bridge_tick(uint64_t now_ms) { (void)now_ms; }
void pb2_uart_bridge_get_stats(pb2_uart_bridge_stats_t *out_stats) {
    if (out_stats != NULL) memset(out_stats, 0, sizeof(*out_stats));
}
void pb2_uart_bridge_clear_reconnect_flag(void) {}
void pb2_uart_bridge_clear_reconnect_hello_flag(void) {}
void pb2_uart_bridge_set_adc_owner(pb2_adc_owner_t owner) { (void)owner; }
pb2_adc_owner_t pb2_uart_bridge_get_adc_owner(void) { return PB2_ADC_OWNER_ESP32; }
bool pb2_uart_bridge_is_beagle_adc_owner(void) { return false; }
bool pb2_uart_bridge_set_adc_config(uint8_t oversampling_ratio, uint32_t full_scale_mv) {
    (void)oversampling_ratio; (void)full_scale_mv; return false;
}
void pb2_uart_bridge_set_epochs(uint32_t boot_epoch, uint32_t session_epoch) {
    (void)boot_epoch; (void)session_epoch;
}
void pb2_uart_bridge_on_disconnect(void) {}
esp_err_t pb2_uart_bridge_send_hello(void) { return ESP_OK; }
esp_err_t pb2_uart_bridge_send_heartbeat(uint64_t uptime_ms) { (void)uptime_ms; return ESP_OK; }
esp_err_t pb2_uart_bridge_send_geometry_update(const pb2_geometry_update_t *geom) { (void)geom; return ESP_OK; }
esp_err_t pb2_uart_bridge_send_shutdown_request(void) { return ESP_OK; }
void pb2_uart_bridge_notify_linux_halted(bool halted) { (void)halted; }
esp_err_t pb2_uart_bridge_request_shutdown_via_task(
    uint32_t timeout_ms,
    pb2_shutdown_decision_t *out_decision
) {
    (void)timeout_ms;
    if (out_decision != NULL) {
        *out_decision = pb2_bridge_eval_power_cut_safety(false, false, true, false, false);
    }
    return ESP_OK;
}
bool pb2_uart_bridge_service_pending_shutdown_request(void) { return false; }
void pb2_uart_bridge_set_localization_callback(pb2_localization_rx_cb_t cb, void *user_ctx) {
    (void)cb; (void)user_ctx;
}
bool pb2_uart_bridge_get_latest_localization(pb2_localization_result_t *out_result) {
    (void)out_result; return false;
}

#endif

bool pb2_uart_bridge_archive_supported(void)
{
#if CONFIG_PB2_REMOTE_STORAGE && CONFIG_PB2_UART_BRIDGE_ENABLE
    return atomic_load(&s_archive_supported);
#else
    return false;
#endif
}

static esp_err_t archive_rpc(uint8_t type, const char *object, const char *session, uint64_t attempt, bool *done, uint8_t *percent)
{
    if (percent) *percent = 0;
    if (!done || !attempt || !object || !session) return ESP_ERR_INVALID_ARG;
    *done = false;
#if CONFIG_PB2_REMOTE_STORAGE && CONFIG_PB2_UART_BRIDGE_ENABLE
    if (!pb2_uart_bridge_archive_supported()) return ESP_ERR_INVALID_STATE;
    uint8_t request[80], reply[PB2_ARCHIVE_STATUS_BYTES];
    pb2_storage_put_u64(request, attempt);
    const int n = snprintf((char *)request + 8, sizeof(request) - 8, "/geolocator/objects/%s/sessions/%s", object, session);
    if (n < 0 || (size_t)n >= sizeof(request) - 8U) return ESP_ERR_INVALID_ARG;
    uint16_t length = 0;
    if (type == PB2_MSG_ARCHIVE_SUBMIT) s_archive_generation = pb2_uart_bridge_rpc_generation();
    uint8_t flags = 0;
    esp_err_t err = rpc_with_flags(type, PB2_MSG_ARCHIVE_STATUS, request, (uint16_t)(n + 9),
        reply, sizeof(reply), &length, 2000U, s_archive_generation, &flags);
    if (err != ESP_OK) return err;
    if (pb2_uart_bridge_rpc_generation() != s_archive_generation ||
        length != sizeof(reply) || pb2_storage_get_u64(reply + 8) != attempt) return ESP_ERR_INVALID_STATE;
    const uint32_t status = pb2_storage_get_u32(reply + 4);
    *done = status == PB2_ARCHIVE_DONE;
    if (percent && (*done || status == PB2_ARCHIVE_RUNNING) && flags <= 90U) *percent = flags;
    return *done || status == PB2_ARCHIVE_RUNNING ? ESP_OK : ESP_FAIL;
#else
    (void)type;
    return ESP_ERR_INVALID_STATE;
#endif
}

esp_err_t pb2_uart_bridge_archive_submit(const char *object, const char *session, uint64_t attempt)
{
    bool done;
    return archive_rpc(PB2_MSG_ARCHIVE_SUBMIT, object, session, attempt, &done, NULL);
}

esp_err_t pb2_uart_bridge_archive_poll(const char *object, const char *session, uint64_t attempt, bool *done)
{
    return archive_rpc(PB2_MSG_ARCHIVE_POLL, object, session, attempt, done, NULL);
}

esp_err_t pb2_uart_bridge_archive_poll_progress(const char *object, const char *session, uint64_t attempt,
                                                bool *done, uint8_t *percent)
{
    return archive_rpc(PB2_MSG_ARCHIVE_POLL, object, session, attempt, done, percent);
}

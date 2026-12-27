/* Host tests for the remote-storage build of the bridge (the shipped configuration):
 * link handshake, RPC, shutdown receipts and the live preview from PocketBeagle. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ad7606_driver.h"
#include "driver/usb_serial_jtag.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "pb2_preview.h"
#include "pb2_storage_wire.h"
#include "pb2_uart_bridge.h"
#include "seismic_acquisition.h"
#include "seismic_buffer.h"

/* --- fake RTOS: a blocked take lets the test act as the other tasks and the peer --- */
struct fake_semaphore { int count; };
static TickType_t s_tick;
static void (*s_while_blocked)(void);

static SemaphoreHandle_t make(int count) { SemaphoreHandle_t s = calloc(1, sizeof(*s)); assert(s); s->count = count; return s; }
SemaphoreHandle_t xSemaphoreCreateMutex(void) { return make(1); }
SemaphoreHandle_t xSemaphoreCreateBinary(void) { return make(0); }
void vSemaphoreDelete(SemaphoreHandle_t s) { free(s); }
int xSemaphoreGive(SemaphoreHandle_t s) { s->count = 1; return pdTRUE; }
int xSemaphoreTake(SemaphoreHandle_t s, TickType_t ticks)
{
    if (!s->count && ticks && s_while_blocked) {
        void (*act)(void) = s_while_blocked;
        s_while_blocked = NULL;
        act();
    }
    if (s->count) { s->count = 0; return pdTRUE; }
    assert(ticks != portMAX_DELAY);
    s_tick += ticks;
    return pdFALSE;
}
TickType_t xTaskGetTickCount(void) { return s_tick; }
uint32_t esp_random(void) { return 0x1234567U; }

/* --- fake USB --- */
typedef struct { pb2_frame_header_t hdr; uint8_t payload[PB2_PROTO_MAX_PAYLOAD]; } frame_t;
static uint8_t s_rx[8192];
static size_t s_rx_len, s_rx_pos;
static bool s_connected, s_tx_full;
static pb2_stream_decoder_t s_tx_dec;
static frame_t s_last[256];
static unsigned s_count[256];

esp_err_t usb_serial_jtag_driver_install(usb_serial_jtag_driver_config_t *c) { (void)c; return ESP_OK; }
esp_err_t usb_serial_jtag_driver_uninstall(void) { return ESP_OK; }
bool usb_serial_jtag_is_connected(void) { return s_connected; }
static void on_tx(const pb2_frame_header_t *hdr, const uint8_t *payload, void *ctx)
{
    (void)ctx;
    s_last[hdr->msg_type].hdr = *hdr;
    if (hdr->payload_len) memcpy(s_last[hdr->msg_type].payload, payload, hdr->payload_len);
    ++s_count[hdr->msg_type];
}
int usb_serial_jtag_write_bytes(const void *src, size_t size, uint32_t ticks)
{
    (void)ticks;
    if (s_tx_full) return 0;
    pb2_stream_decoder_feed(&s_tx_dec, src, size, on_tx, NULL);
    return (int)size;
}
int usb_serial_jtag_read_bytes(void *dst, uint32_t length, uint32_t ticks)
{
    (void)ticks;
    size_t n = s_rx_len - s_rx_pos;
    if (n > length) n = length;
    memcpy(dst, s_rx + s_rx_pos, n);
    s_rx_pos += n;
    return (int)n;
}

/* --- fake acquisition and ring --- */
static unsigned s_pushed;
static void (*s_on_push)(void);
bool ad7606_raw_to_uv_for_config(int16_t raw, uint8_t os, uint32_t mv, float *uv)
{
    if (!uv || !os || !mv) return false;
    *uv = (float)raw;
    return true;
}
esp_err_t seismic_acquisition_get_snapshot(seismic_acquisition_snapshot_t *out) { (void)out; return ESP_FAIL; }
esp_err_t seismic_buffer_configure(seismic_source_t source, uint32_t rate) { (void)source; (void)rate; return ESP_OK; }
esp_err_t seismic_buffer_push_indexed(int64_t ts, uint64_t idx, const float uv[SEISMIC_CHANNEL_COUNT])
{
    (void)ts; (void)idx; (void)uv;
    ++s_pushed;
    if (s_on_push) {
        void (*fn)(void) = s_on_push;
        s_on_push = NULL;
        fn();
    }
    return ESP_OK;
}
esp_err_t seismic_buffer_copy_since_with_source_indices(uint64_t *cursor, seismic_frame_t *frames,
    uint64_t *indices, size_t max_frames, size_t *count, uint64_t *dropped, seismic_buffer_info_t *info)
{
    (void)cursor; (void)frames; (void)indices; (void)max_frames; (void)info;
    assert(!"the ESP32 must not stream its own ring when PocketBeagle owns the ADC");
    *count = 0U; *dropped = 0U;
    return ESP_FAIL;
}

/* --- peer --- */
#define PEER_BOOT 7000U
static uint32_t s_peer_boot, s_peer_seq;

static uint32_t session(void)
{
    pb2_uart_bridge_stats_t st;
    pb2_uart_bridge_get_stats(&st);
    return st.session_epoch;
}

static pb2_uart_bridge_stats_t stats(void)
{
    pb2_uart_bridge_stats_t st;
    pb2_uart_bridge_get_stats(&st);
    return st;
}

static void peer_send(uint8_t type, uint8_t flags, uint32_t boot, uint32_t sess, const void *payload, uint16_t len)
{
    const pb2_frame_header_t hdr = {.version = PB2_PROTO_VERSION, .msg_type = type, .flags = flags,
        .sequence = ++s_peer_seq, .boot_epoch = boot, .session_epoch = sess, .payload_len = len};
    size_t wire = 0U;
    assert(pb2_wire_encode(&hdr, payload, s_rx + s_rx_len, sizeof(s_rx) - s_rx_len, &wire) == PB2_PROTO_OK);
    s_rx_len += wire;
}

static void pump(void)
{
    assert(pb2_uart_bridge_poll_once() == ESP_OK);
    s_rx_len = s_rx_pos = 0U;
}

static void restart(void)
{
    pb2_uart_bridge_deinit();
    memset(s_count, 0, sizeof(s_count));
    s_rx_len = s_rx_pos = 0U;
    s_connected = true;
    s_tx_full = false;
    s_while_blocked = NULL;
    s_pushed = 0U;
    s_on_push = NULL;
    s_peer_boot = PEER_BOOT;
    pb2_stream_decoder_init(&s_tx_dec);
    assert(pb2_uart_bridge_init() == ESP_OK);
}

static void send_capabilities(uint8_t flags)
{
    const pb2_capabilities_payload_t caps = {.adc_owner = 2U, .channel_count = 4U};
    uint8_t buf[32];
    uint16_t len = 0U;
    assert(pb2_encode_capabilities(&caps, buf, sizeof(buf), &len) == PB2_PROTO_OK);
    peer_send(PB2_MSG_CAPABILITIES, flags, s_peer_boot, session(), buf, len);
}

static void connect_link(void)
{
    peer_send(PB2_MSG_STORAGE_STATUS, PB2_STORAGE_DIAGNOSTICS_V1, s_peer_boot, 0U,
              PB2_STORAGE_LINK_OPEN, sizeof(PB2_STORAGE_LINK_OPEN) - 1U);
    pump();
    assert(!pb2_uart_bridge_service_hello());
    assert(s_count[PB2_MSG_HELLO] == 1U);
    send_capabilities(PB2_CAP_ARCHIVE_V1);
    const pb2_ack_payload_t ack = {.acked_sequence = s_last[PB2_MSG_HELLO].hdr.sequence,
                                   .acked_msg_type = PB2_MSG_HELLO};
    uint8_t buf[16];
    uint16_t len = 0U;
    assert(pb2_encode_ack(&ack, buf, sizeof(buf), &len) == PB2_PROTO_OK);
    peer_send(PB2_MSG_ACK, 0U, s_peer_boot, session(), buf, len);
    pump();
    assert(stats().peer_connected);
}

/* --- link handshake --- */
static void link_open_is_confirmed_exactly_once(void)
{
    restart();
    pb2_uart_bridge_tick(10U);
    connect_link();
    assert(pb2_uart_bridge_service_hello());
    assert(!pb2_uart_bridge_service_hello());
    assert(pb2_uart_bridge_archive_supported());
}

static void heartbeat_silence_disconnects_the_peer(void)
{
    restart();
    pb2_uart_bridge_tick(100U);
    connect_link();
    pb2_uart_bridge_tick(3100U);
    assert(stats().peer_connected);
    pb2_uart_bridge_tick(3101U);
    assert(!stats().peer_connected && !pb2_uart_bridge_archive_supported());
    assert(stats().heartbeat_timeouts == 1U);
}

/* --- RPC --- */
static void reply_to_record_query(void)
{
    pb2_uart_bridge_service_rpc();
    assert(s_count[PB2_MSG_RECORD_QUERY] == 1U);
    uint8_t reply[PB2_RECORD_RESULT_BYTES] = {0};
    pb2_storage_put_u32(reply, s_last[PB2_MSG_RECORD_QUERY].hdr.sequence);
    reply[4] = 0x5aU;
    peer_send(PB2_MSG_RECORD_RESULT, 0U, s_peer_boot, session(), reply, sizeof(reply));
    pump();
}

static void rpc_returns_the_matching_reply(void)
{
    restart();
    pb2_uart_bridge_tick(10U);
    connect_link();
    const uint8_t request[4] = {1, 2, 3, 4};
    uint8_t response[64];
    uint16_t length = 0U;
    s_while_blocked = reply_to_record_query;
    assert(pb2_uart_bridge_rpc(PB2_MSG_RECORD_QUERY, PB2_MSG_RECORD_RESULT, request, sizeof(request),
                               response, sizeof(response), &length, 100U) == ESP_OK);
    assert(length == PB2_RECORD_RESULT_BYTES && response[4] == 0x5aU);
}

static void rpc_rejects_a_reply_larger_than_the_caller_buffer(void)
{
    restart();
    pb2_uart_bridge_tick(10U);
    connect_link();
    uint8_t response[8];
    uint16_t length = 99U;
    s_while_blocked = reply_to_record_query;
    assert(pb2_uart_bridge_rpc(PB2_MSG_RECORD_QUERY, PB2_MSG_RECORD_RESULT, NULL, 0U,
                               response, sizeof(response), &length, 100U) == ESP_ERR_INVALID_SIZE);
    assert(length == 0U);
}

static void service_only(void) { pb2_uart_bridge_service_rpc(); }

static void lost_file_reply_retires_the_handle_generation(void)
{
    restart();
    pb2_uart_bridge_tick(10U);
    connect_link();
    uint8_t response[64];
    uint16_t length = 0U;
    const uint32_t generation = pb2_uart_bridge_rpc_generation();
    s_while_blocked = service_only;
    assert(pb2_uart_bridge_rpc(PB2_MSG_FILE_REQUEST, PB2_MSG_FILE_RESPONSE, NULL, 0U,
                               response, sizeof(response), &length, 100U) == ESP_ERR_TIMEOUT);
    assert(pb2_uart_bridge_rpc_generation() != generation);
    pump();
    assert(!stats().peer_connected);
}

static void rpc_from_an_old_generation_is_refused(void)
{
    restart();
    pb2_uart_bridge_tick(10U);
    connect_link();
    uint8_t response[8];
    uint16_t length = 0U;
    assert(pb2_uart_bridge_rpc_at_generation(PB2_MSG_RECORD_QUERY, PB2_MSG_RECORD_RESULT, NULL, 0U,
        response, sizeof(response), &length, 10U, pb2_uart_bridge_rpc_generation() + 1U) == ESP_ERR_INVALID_STATE);
    assert(s_count[PB2_MSG_RECORD_QUERY] == 0U);
}

/* --- shutdown --- */
static unsigned s_off_calls;
static esp_err_t begin_off(void) { ++s_off_calls; return ESP_OK; }

static void peer_shutdown(uint8_t type)
{
    uint8_t payload[4];
    pb2_storage_put_u32(payload, s_last[PB2_MSG_SHUTDOWN_REQUEST].hdr.sequence);
    peer_send(type, 0U, s_peer_boot, s_last[PB2_MSG_SHUTDOWN_REQUEST].hdr.session_epoch, payload, sizeof(payload));
    pump();
}

static void start_shutdown(void)
{
    pb2_shutdown_decision_t decision;
    s_off_calls = 0U;
    assert(pb2_uart_bridge_request_shutdown_via_task(1U, &decision) == ESP_OK);
    assert(!decision.allow_power_cut);
    assert(pb2_uart_bridge_service_pending_shutdown_request());
    assert(s_count[PB2_MSG_SHUTDOWN_REQUEST] == 1U);
}

static void power_cut_needs_ready_then_safe(void)
{
    restart();
    pb2_uart_bridge_tick(10U);
    connect_link();
    start_shutdown();
    peer_shutdown(PB2_MSG_SHUTDOWN_SAFE);          /* SAFE before READY is ignored */
    assert(pb2_uart_bridge_commit_shutdown(begin_off) == ESP_ERR_INVALID_STATE);
    peer_shutdown(PB2_MSG_SHUTDOWN_READY);
    assert(s_count[PB2_MSG_ACK] == 1U);
    assert(pb2_uart_bridge_commit_shutdown(begin_off) == ESP_ERR_INVALID_STATE);
    peer_shutdown(PB2_MSG_SHUTDOWN_SAFE);
    pb2_shutdown_decision_t decision;
    assert(pb2_uart_bridge_request_shutdown_via_task(1U, &decision) == ESP_OK);
    assert(decision.allow_power_cut);
    assert(pb2_uart_bridge_commit_shutdown(begin_off) == ESP_OK && s_off_calls == 1U);
}

static void new_session_revokes_the_safe_receipt(void)
{
    restart();
    pb2_uart_bridge_tick(10U);
    connect_link();
    start_shutdown();
    peer_shutdown(PB2_MSG_SHUTDOWN_READY);
    peer_shutdown(PB2_MSG_SHUTDOWN_SAFE);
    pb2_uart_bridge_set_epochs(0U, session() + 1U);
    assert(pb2_uart_bridge_commit_shutdown(begin_off) == ESP_ERR_INVALID_STATE);
    assert(s_off_calls == 0U);
}

static void shutdown_request_is_repeated_until_ready(void)
{
    restart();
    pb2_uart_bridge_tick(10U);
    connect_link();
    start_shutdown();
    pb2_uart_bridge_tick(1009U);
    assert(!pb2_uart_bridge_service_pending_shutdown_request());
    pb2_uart_bridge_tick(1010U);
    assert(pb2_uart_bridge_service_pending_shutdown_request());
    assert(s_count[PB2_MSG_SHUTDOWN_REQUEST] == 2U);
}

static void shutdown_request_survives_a_full_tx_ring(void)
{
    restart();
    pb2_uart_bridge_tick(10U);
    connect_link();
    pb2_shutdown_decision_t decision;
    assert(pb2_uart_bridge_request_shutdown_via_task(1U, &decision) == ESP_OK);
    s_tx_full = true;
    (void)pb2_uart_bridge_service_pending_shutdown_request();
    s_tx_full = false;
    (void)pb2_uart_bridge_service_pending_shutdown_request();
    assert(s_count[PB2_MSG_SHUTDOWN_REQUEST] == 1U);
}

/* --- live preview from PocketBeagle --- */
static void send_preview(uint64_t first, uint16_t frames, uint16_t flags, uint32_t source_rate, uint16_t dec)
{
    static pb2_preview_block_t blk;
    memset(&blk, 0, sizeof(blk));
    blk.first_sample_index = first;
    blk.first_timestamp_us = first * 2000U;
    blk.source_sample_rate_hz = source_rate;
    blk.decimation_factor = dec;
    blk.frame_count = frames;
    blk.block_flags = flags;
    blk.clock_domain = PB2_CLOCK_PB2_PRU_US;
    blk.sample_format = PB2_SAMPLE_FMT_INT16_ADC;
    blk.channel_count = 4U;
    for (unsigned ch = 0; ch < 4U; ++ch) blk.channel_map[ch] = (uint8_t)(ch + 1U);
    for (unsigned i = 0; i < frames; ++i) blk.samples_uv[i][0] = (float)((i & 1U) ? 100 : -100);
    uint8_t payload[PB2_PROTO_MAX_PAYLOAD];
    uint16_t len = 0U;
    assert(pb2_encode_preview_block(&blk, payload, sizeof(payload), &len) == PB2_PROTO_OK);
    peer_send(PB2_MSG_PREVIEW_BLOCK, 0U, s_peer_boot, session(), payload, len);
    pump();
}

static void preview_reports_statistics_and_counts_gaps(void)
{
    restart();
    pb2_uart_bridge_tick(10U);
    connect_link();
    send_preview(0U, 8U, 0U, 500U, 4U);
    pb2_preview_status_t st;
    pb2_preview_get_status(&st);
    assert(st.state == PB2_PREVIEW_LIVE && st.samples == 8U && st.rate_hz == 125U);
    assert(st.channels[0].min_uv == -100.0f && st.channels[0].max_uv == 100.0f);
    assert(st.channels[0].rms_uv > 99.9f && st.channels[0].rms_uv < 100.1f);
    send_preview(32U, 8U, 0U, 500U, 4U);
    pb2_preview_get_status(&st);
    assert(st.samples == 16U && st.gaps == 0U && s_pushed == 16U);
    send_preview(100U, 8U, 0U, 500U, 4U);           /* 36 frames are missing */
    pb2_preview_get_status(&st);
    assert(st.samples == 8U && st.gaps == 1U);
}

static void preview_changes_correction_without_mixing_history(void)
{
    restart();
    pb2_uart_bridge_tick(10U);
    connect_link();
    send_preview(0U, 8U, 0U, 500U, 1U);
    pb2_preview_status_t st;
    pb2_preview_get_status(&st);
    const uint32_t before = st.generation;
    const pb2_correction_t correction = {true, {2, 3, 4, 5}, {50, 10, 20, 30}};
    pb2_preview_set_correction(&correction);
    pb2_preview_get_status(&st);
    assert(st.state == PB2_PREVIEW_WAITING && st.samples == 0U);
    send_preview(8U, 8U, 0U, 500U, 1U);
    pb2_preview_get_status(&st);
    assert(st.generation != before && st.samples == 8);
    assert(st.channels[0].min_uv == -150 && st.channels[0].max_uv == 250);
    assert(st.channels[1].min_uv == 10);
    assert(st.channels[2].min_uv == 0); /* V3 is a spare ADC input on this alternate map */
    pb2_preview_set_correction(NULL);
    pb2_preview_get_status(&st);
    assert(st.state == PB2_PREVIEW_WAITING && st.samples == 0U);
    send_preview(16U, 8U, 0U, 500U, 1U);
    pb2_preview_get_status(&st);
    assert(st.state == PB2_PREVIEW_LIVE && st.samples == 8 && st.channels[0].max_uv == 100);
    const uint32_t raw_gen = st.generation;
    pb2_preview_set_correction(NULL); /* idempotent when already cleared */
    pb2_preview_get_status(&st);
    assert(st.state == PB2_PREVIEW_LIVE && st.generation == raw_gen);
    send_preview(24U, 8U, 0U, 500U, 1U);
    pb2_preview_get_status(&st);
    assert(st.state == PB2_PREVIEW_LIVE && st.generation == raw_gen && st.samples == 16);
}

static void preview_goes_stale_when_blocks_stop(void)
{
    restart();
    pb2_uart_bridge_tick(10U);
    connect_link();
    send_preview(0U, 8U, 0U, 500U, 4U);
    pb2_uart_bridge_tick(1010U);
    pb2_preview_status_t st;
    pb2_preview_get_status(&st);
    assert(st.state == PB2_PREVIEW_LIVE && st.age_ms == 1000U);
    pb2_uart_bridge_tick(1011U);
    pb2_preview_get_status(&st);
    assert(st.state == PB2_PREVIEW_STALE && st.samples == 0U);
}

static void preview_before_the_handshake_is_dropped(void)
{
    restart();
    send_preview(0U, 8U, 0U, 500U, 4U);
    assert(s_pushed == 0U && stats().stale_session_drops == 1U);
}

static void preview_needs_the_handshake_even_from_a_live_peer(void)
{
    restart();
    peer_send(PB2_MSG_HEARTBEAT, 0U, s_peer_boot, session(), NULL, 0U);
    pump();
    assert(stats().peer_connected);
    send_preview(0U, 8U, 0U, 500U, 4U);
    assert(s_pushed == 0U && stats().stale_session_drops == 1U);
}

static void preview_offline_overrides_pending_correction_wait(void)
{
    restart();
    pb2_uart_bridge_tick(10U);
    connect_link();
    send_preview(0U, 8U, 0U, 500U, 4U);
    pb2_preview_status_t st;
    pb2_preview_get_status(&st);
    assert(st.state == PB2_PREVIEW_LIVE);

    pb2_correction_t corr = {.valid = true, .scale = {1.0f, 1.0f, 1.0f, 1.0f}};
    pb2_preview_set_correction(&corr);
    pb2_preview_get_status(&st);
    assert(st.state == PB2_PREVIEW_WAITING);

    pb2_uart_bridge_on_disconnect();
    pb2_preview_get_status(&st);
    assert(st.state == PB2_PREVIEW_OFFLINE);

    restart();
    pb2_uart_bridge_tick(10U);
    connect_link();
    send_preview(0U, 8U, 0U, 500U, 4U);
    pb2_preview_set_correction(&corr);
    pb2_preview_get_status(&st);
    assert(st.state == PB2_PREVIEW_WAITING);

    pb2_uart_bridge_tick(100000U);
    pb2_preview_get_status(&st);
    assert(st.state == PB2_PREVIEW_OFFLINE);
}

static void set_corr_mid_block(void)
{
    const pb2_correction_t corr = {.valid = true, .scale = {2.0f, 2.0f, 2.0f, 2.0f}};
    pb2_preview_set_correction(&corr);
}

static void preview_publish_drops_stale_live_when_correction_changes_mid_block(void)
{
    restart();
    connect_link();
    send_preview(0U, 8U, 0U, 500U, 4U);
    pb2_preview_status_t st;
    pb2_preview_get_status(&st);
    assert(st.state == PB2_PREVIEW_LIVE);
    const uint32_t gen1 = st.generation;

    s_on_push = set_corr_mid_block;
    send_preview(8U, 8U, 0U, 500U, 4U);
    pb2_preview_get_status(&st);
    assert(st.state == PB2_PREVIEW_WAITING);

    send_preview(16U, 8U, 0U, 500U, 4U);
    pb2_preview_get_status(&st);
    assert(st.state == PB2_PREVIEW_LIVE && st.generation > gen1);
}

#define RUN(test) do { test(); puts("PASS " #test); fflush(stdout); } while (0)

int main(void)
{
    RUN(link_open_is_confirmed_exactly_once);
    RUN(heartbeat_silence_disconnects_the_peer);
    RUN(rpc_returns_the_matching_reply);
    RUN(rpc_rejects_a_reply_larger_than_the_caller_buffer);
    RUN(lost_file_reply_retires_the_handle_generation);
    RUN(rpc_from_an_old_generation_is_refused);
    RUN(power_cut_needs_ready_then_safe);
    RUN(new_session_revokes_the_safe_receipt);
    RUN(shutdown_request_is_repeated_until_ready);
    RUN(shutdown_request_survives_a_full_tx_ring);
    RUN(preview_reports_statistics_and_counts_gaps);
    RUN(preview_changes_correction_without_mixing_history);
    RUN(preview_goes_stale_when_blocks_stop);
    RUN(preview_before_the_handshake_is_dropped);
    RUN(preview_needs_the_handshake_even_from_a_live_peer);
    RUN(preview_offline_overrides_pending_correction_wait);
    RUN(preview_publish_drops_stale_live_when_correction_changes_mid_block);
    return 0;
}

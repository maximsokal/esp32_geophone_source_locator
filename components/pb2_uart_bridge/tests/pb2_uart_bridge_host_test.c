/* Host tests for the ESP32 side of the PocketBeagle bridge (UART/USB owner = bridge task).
 * The protocol codec and bridge policy are the production ones; USB and the seismic ring are fakes. */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "driver/usb_serial_jtag.h"
#include "pb2_uart_bridge.h"
#include "seismic_buffer.h"

/* --- fake USB --- */
static uint8_t s_rx[4096];
static size_t s_rx_len, s_rx_pos;
static pb2_stream_decoder_t s_tx_dec;

static pb2_preview_block_t s_blocks[512];
static size_t s_block_count;
static uint32_t s_last_seq[256];

esp_err_t usb_serial_jtag_driver_install(usb_serial_jtag_driver_config_t *c) { (void)c; return ESP_OK; }
esp_err_t usb_serial_jtag_driver_uninstall(void) { return ESP_OK; }
bool usb_serial_jtag_is_connected(void) { return true; }

static void on_tx(const pb2_frame_header_t *hdr, const uint8_t *payload, void *ctx)
{
    (void)ctx;
    s_last_seq[hdr->msg_type] = hdr->sequence;
    if (hdr->msg_type == PB2_MSG_PREVIEW_BLOCK) {
        assert(s_block_count < 512U);
        assert(pb2_decode_preview_block(payload, hdr->payload_len, &s_blocks[s_block_count]) == PB2_PROTO_OK);
        ++s_block_count;
    }
}

int usb_serial_jtag_write_bytes(const void *src, size_t size, uint32_t ticks)
{
    (void)ticks;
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

/* --- fake seismic ring: frame N (1-based) has source index N-1 and value N-1 --- */
static uint32_t s_rate_hz = 500U;
static uint64_t s_total, s_oldest_dropped;
static bool s_buffer_ready = true;

esp_err_t seismic_buffer_copy_since_with_source_indices(uint64_t *cursor, seismic_frame_t *frames,
    uint64_t *indices, size_t max_frames, size_t *count, uint64_t *dropped, seismic_buffer_info_t *info)
{
    *count = 0U;
    *dropped = 0U;
    if (!s_buffer_ready) return ESP_ERR_INVALID_STATE;
    memset(info, 0, sizeof(*info));
    info->sample_rate_hz = s_rate_hz;
    if (*cursor > s_total) return ESP_ERR_INVALID_STATE;
    uint64_t first = *cursor + 1U;
    if (first <= s_oldest_dropped) {
        *dropped = s_oldest_dropped + 1U - first;
        first = s_oldest_dropped + 1U;
    }
    size_t n = 0U;
    for (uint64_t number = first; number <= s_total && n < max_frames; ++number, ++n) {
        memset(&frames[n], 0, sizeof(frames[n]));
        frames[n].timestamp_us = (int64_t)((number - 1U) * 2000U);
        frames[n].channel_uv[0] = (float)(number - 1U);
        indices[n] = number - 1U;
    }
    *count = n;
    *cursor = first + n - 1U;
    return ESP_OK;
}

esp_err_t seismic_buffer_configure(seismic_source_t source, uint32_t rate) { (void)source; (void)rate; return ESP_OK; }
esp_err_t seismic_buffer_push_indexed(int64_t ts, uint64_t idx, const float uv[SEISMIC_CHANNEL_COUNT])
{
    (void)ts; (void)idx; (void)uv;
    return ESP_OK;
}

/* --- helpers --- */
static void restart(void)
{
    pb2_uart_bridge_deinit();
    pb2_uart_bridge_set_adc_owner(PB2_ADC_OWNER_ESP32);
    s_rx_len = s_rx_pos = 0U;
    s_block_count = 0U;
    s_total = s_oldest_dropped = 0U;
    s_rate_hz = 500U;
    s_buffer_ready = true;
    pb2_stream_decoder_init(&s_tx_dec);
    assert(pb2_uart_bridge_init() == ESP_OK);
    /* The cursor is owned by the bridge: a new epoch rewinds it. */
    static uint32_t epoch = 1000U;
    pb2_uart_bridge_set_epochs(0U, ++epoch);
}

static void produce_and_poll(unsigned frames)
{
    s_total += frames;
    assert(pb2_uart_bridge_poll_once() == ESP_OK);
}

/* The receiver reconstructs index = first + i * decimation and treats any other step as a gap. */
static uint64_t check_contiguous_stream(uint32_t decimation)
{
    uint64_t next = 0U;
    for (size_t b = 0U; b < s_block_count; ++b) {
        const pb2_preview_block_t *blk = &s_blocks[b];
        assert(blk->decimation_factor == decimation);
        for (uint16_t i = 0U; i < blk->frame_count; ++i) {
            const uint64_t index = blk->first_sample_index + (uint64_t)i * decimation;
            assert(index == next);
            assert(blk->samples_uv[i][0] == (float)index);
            next += decimation;
        }
    }
    return next;
}

/* --- preview decimation --- */
static void preview_decimation_is_continuous_across_polls(void)
{
    static const unsigned chunks[] = {5, 1, 1, 1, 7, 3, 32, 6, 2, 2, 9, 4};
    restart();
    uint64_t produced = 0U;
    for (size_t i = 0U; i < sizeof(chunks) / sizeof(chunks[0]); ++i) {
        produce_and_poll(chunks[i]);
        produced += chunks[i];
    }
    assert(check_contiguous_stream(4U) == ((produced + 3U) / 4U) * 4U);
}

static void gap_flag_survives_a_poll_that_selects_no_frame(void)
{
    restart();
    produce_and_poll(1U);                 /* index 0 is sent, index 4 is next */
    assert(s_block_count == 1U);
    s_total = 3U;
    s_oldest_dropped = 2U;                /* index 1 is lost; index 2 is not a preview frame */
    assert(pb2_uart_bridge_poll_once() == ESP_OK);
    assert(s_block_count == 1U);
    produce_and_poll(2U);                 /* indices 3, 4 */
    assert(s_block_count == 2U);
    assert(s_blocks[1].first_sample_index == 4U);
    assert((s_blocks[1].block_flags & PB2_PREVIEW_FLAG_GAP_BEFORE) != 0U);
}

static void preview_restarts_at_the_first_frame_after_a_session_change(void)
{
    restart();
    produce_and_poll(10U);
    s_block_count = 0U;
    pb2_uart_bridge_set_epochs(0U, 99999U);
    s_total = 3U;                         /* the ring was rebuilt for the new session */
    assert(pb2_uart_bridge_poll_once() == ESP_OK);
    assert(s_block_count == 1U && s_blocks[0].first_sample_index == 0U);
}

static void unready_buffer_does_not_churn_the_session_epoch(void)
{
    restart();
    pb2_uart_bridge_stats_t before, after;
    pb2_uart_bridge_get_stats(&before);
    s_buffer_ready = false;
    for (int i = 0; i < 20; ++i) (void)pb2_uart_bridge_poll_once();
    pb2_uart_bridge_get_stats(&after);
    assert(after.session_epoch == before.session_epoch);
}

static void rebuilt_ring_opens_exactly_one_new_session(void)
{
    restart();
    produce_and_poll(10U);
    pb2_uart_bridge_stats_t before, after;
    pb2_uart_bridge_get_stats(&before);
    s_total = 0U;                         /* cursor is now ahead of the ring */
    assert(pb2_uart_bridge_poll_once() == ESP_OK);
    assert(pb2_uart_bridge_poll_once() == ESP_OK);
    pb2_uart_bridge_get_stats(&after);
    assert(after.session_epoch == before.session_epoch + 1U);
}

#define RUN(test) do { test(); puts("PASS " #test); fflush(stdout); } while (0)

int main(void)
{
    RUN(unready_buffer_does_not_churn_the_session_epoch);
    RUN(preview_decimation_is_continuous_across_polls);
    RUN(gap_flag_survives_a_poll_that_selects_no_frame);
    RUN(preview_restarts_at_the_first_frame_after_a_session_change);
    RUN(rebuilt_ring_opens_exactly_one_new_session);
    return 0;
}

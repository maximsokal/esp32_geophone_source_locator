#include "pb2_uart_bridge.h"

#include "pb2_protocol.h"
#include "seismic_buffer.h"

#include "sdkconfig.h"

#if defined(CONFIG_PB2_UART_BRIDGE_ENABLE) && CONFIG_PB2_UART_BRIDGE_ENABLE
#include "driver/uart.h"
#include "esp_log.h"
#endif

#include <string.h>
#include <time.h>

#if defined(CONFIG_PB2_UART_BRIDGE_ENABLE) && CONFIG_PB2_UART_BRIDGE_ENABLE

static const char *TAG = "PB2_UART";

#define PB2_ESP_UART_PORT             UART_NUM_2
#define PB2_ESP_UART_TX_PIN           7
#if defined(CONFIG_PB2_UART_PROFILE_DEVKITC_V1_0) && CONFIG_PB2_UART_PROFILE_DEVKITC_V1_0
#define PB2_ESP_UART_RX_PIN           38
#else
#define PB2_ESP_UART_RX_PIN           48
#endif
#define PB2_HEARTBEAT_TIMEOUT_MS      3000ULL
/* AD7606 +/-5 V range: 5,000,000 uV / 32768 LSB (matches ad7606_raw_to_uv) */
#define PB2_AD7606_UV_PER_LSB         (5000000.0f / 32768.0f)

static bool s_initialized = false;
static uint64_t s_cursor = 0ULL;
static uint32_t s_seq = 1U;
static uint32_t s_boot_epoch = 0U;
static uint32_t s_session_epoch = 0U;
static uint64_t s_last_rx_ms = 0ULL;
static uint64_t s_now_ms = 0ULL;
static uint32_t s_configured_preview_rate_hz = 0U;
static pb2_adc_owner_t s_adc_owner =
#if defined(CONFIG_PB2_ADC_OWNER_BEAGLE) && CONFIG_PB2_ADC_OWNER_BEAGLE
    PB2_ADC_OWNER_BEAGLE;
#else
    PB2_ADC_OWNER_ESP32;
#endif

static pb2_uart_bridge_stats_t s_stats = {0};
static pb2_stream_decoder_t s_rx_dec;
static pb2_localization_result_t s_latest_loc = {0};
static bool s_has_latest_loc = false;
static pb2_localization_rx_cb_t s_loc_cb = NULL;
static void *s_loc_cb_ctx = NULL;

static uint32_t derive_non_one_epoch(uint32_t seed) {
    const time_t now = time(NULL);
    uint32_t val = (now > 0) ? (uint32_t)now : 0x45535032U;
    val ^= seed;
    return (val < 2U) ? 2U : val;
}

static esp_err_t send_frame_nonblocking(uint8_t msg_type, const uint8_t *payload, uint16_t plen) {
    const pb2_frame_header_t hdr = {
        .version = PB2_PROTO_VERSION,
        .msg_type = msg_type,
        .flags = 0U,
        .sequence = s_seq++,
        .boot_epoch = s_boot_epoch,
        .session_epoch = s_session_epoch,
        .payload_len = plen
    };

    uint8_t wire[PB2_PROTO_MAX_COBS_BYTES];
    size_t wire_len = 0U;
    if (pb2_wire_encode(&hdr, payload, wire, sizeof(wire), &wire_len) != PB2_PROTO_OK) {
        return ESP_FAIL;
    }

    size_t tx_free = 0U;
    if (uart_get_tx_buffer_free_size(PB2_ESP_UART_PORT, &tx_free) != ESP_OK || tx_free < wire_len) {
        ++s_stats.tx_drops;
        return ESP_ERR_NO_MEM;
    }

    if (uart_write_bytes(PB2_ESP_UART_PORT, wire, wire_len) == (int)wire_len) {
        return ESP_OK;
    }
    ++s_stats.tx_drops;
    return ESP_FAIL;
}

static void on_rx_frame(const pb2_frame_header_t *hdr, const uint8_t *payload, void *user_ctx) {
    (void)user_ctx;
    if (hdr == NULL) {
        return;
    }

    s_last_rx_ms = s_now_ms;
    if (hdr->boot_epoch != 0U) {
        if (s_stats.peer_boot_epoch != 0U && hdr->boot_epoch != s_stats.peer_boot_epoch) {
            /* Peer rebooted: invalidate stale localization and request geometry re-sync */
            s_has_latest_loc = false;
            s_stats.reconnect_pending_geometry = true;
        }
        s_stats.peer_boot_epoch = hdr->boot_epoch;
    }

    /* Reject frames from any session other than the ESP32-controlled active session (except handshake/error) */
    if (hdr->session_epoch != 0U && hdr->session_epoch != s_session_epoch &&
        hdr->msg_type != PB2_MSG_CAPABILITIES && hdr->msg_type != PB2_MSG_ERROR &&
        hdr->msg_type != PB2_MSG_ACK) {
        ++s_stats.stale_session_drops;
        return;
    }

    switch (hdr->msg_type) {
        case PB2_MSG_CAPABILITIES:
        case PB2_MSG_HEARTBEAT:
        case PB2_MSG_PONG:
            if (!s_stats.peer_connected) {
                s_stats.peer_connected = true;
                s_stats.reconnect_pending_geometry = true;
            }
            break;

        case PB2_MSG_LOCALIZATION_RESULT: {
            pb2_localization_result_t loc;
            if (payload != NULL &&
                pb2_decode_localization_result(payload, hdr->payload_len, &loc) == PB2_PROTO_OK) {
                if (loc.session_epoch != s_session_epoch || hdr->session_epoch != s_session_epoch || loc.valid == 0U) {
                    ++s_stats.stale_session_drops;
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

        case PB2_MSG_PREVIEW_BLOCK: {
            pb2_preview_block_t blk;
            if (payload != NULL &&
                pb2_decode_preview_block(payload, hdr->payload_len, &blk) == PB2_PROTO_OK) {
                ++s_stats.preview_blocks_rx;
                s_stats.preview_frames_rx += blk.frame_count;
                const uint32_t dec = (blk.decimation_factor > 0U) ? blk.decimation_factor : 1U;
                const uint32_t eff_rate_hz = (blk.source_sample_rate_hz >= dec && (blk.source_sample_rate_hz / dec) > 0U)
                    ? (blk.source_sample_rate_hz / dec)
                    : 100U;
                s_stats.last_preview_rate_hz = eff_rate_hz;
                for (size_t ch = 0U; ch < PB2_PROTO_CHANNEL_COUNT; ++ch) {
                    s_stats.last_preview_channel_map[ch] = blk.channel_map[ch];
                }

                if (s_adc_owner == PB2_ADC_OWNER_BEAGLE) {
                    if (s_configured_preview_rate_hz != eff_rate_hz) {
                        if (seismic_buffer_configure(SEISMIC_SOURCE_AD7606, eff_rate_hz) == ESP_OK) {
                            s_configured_preview_rate_hz = eff_rate_hz;
                        }
                    }
                    const uint64_t dt_us = (eff_rate_hz > 0U) ? (1000000ULL / eff_rate_hz) : 10000ULL;
                    for (uint16_t f = 0U; f < blk.frame_count; ++f) {
                        const uint64_t idx = blk.first_sample_index + (uint64_t)f * dec;
                        const int64_t ts_us = (int64_t)(blk.first_timestamp_us + (uint64_t)f * dt_us);
                        float ch_uv[PB2_PROTO_CHANNEL_COUNT];
                        for (size_t ch = 0U; ch < PB2_PROTO_CHANNEL_COUNT; ++ch) {
                            if (blk.sample_format == PB2_SAMPLE_FMT_INT16_ADC) {
                                ch_uv[ch] = blk.samples_uv[f][ch] * PB2_AD7606_UV_PER_LSB;
                            } else {
                                ch_uv[ch] = blk.samples_uv[f][ch];
                            }
                        }
                        if (seismic_buffer_push_indexed(ts_us, idx, ch_uv) != ESP_OK) {
                            ++s_stats.buffer_rx_errors;
                        }
                    }
                }
            }
            break;
        }

        case PB2_MSG_SHUTDOWN_READY: {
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
    if (err != ESP_OK) return err;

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
    s_stats.baud_rate = CONFIG_PB2_UART_BAUD_RATE;
    s_stats.boot_epoch = s_boot_epoch;
    s_stats.session_epoch = s_session_epoch;
    s_has_latest_loc = false;
    s_configured_preview_rate_hz = 0U;
    s_last_rx_ms = 0ULL;
    s_now_ms = 0ULL;
    s_initialized = true;
    ESP_LOGI(TAG, "UART2 bridge ready: TX=%d RX=%d baud=%d owner=%d",
             PB2_ESP_UART_TX_PIN, PB2_ESP_UART_RX_PIN, CONFIG_PB2_UART_BAUD_RATE, (int)s_adc_owner);
    return ESP_OK;
}

void pb2_uart_bridge_deinit(void) {
    s_initialized = false;
    s_has_latest_loc = false;
    s_configured_preview_rate_hz = 0U;
    s_loc_cb = NULL;
    s_loc_cb_ctx = NULL;
    s_stats.peer_connected = false;
    s_stats.pb2_shutdown_ready = false;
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

void pb2_uart_bridge_set_epochs(uint32_t boot_epoch, uint32_t session_epoch) {
    if (boot_epoch >= 2U) {
        s_boot_epoch = boot_epoch;
        s_stats.boot_epoch = boot_epoch;
    }
    if (session_epoch >= 2U && session_epoch != s_session_epoch) {
        s_session_epoch = session_epoch;
        s_stats.session_epoch = session_epoch;
        s_has_latest_loc = false;
    }
}

void pb2_uart_bridge_on_disconnect(void) {
    s_stats.peer_connected = false;
    /* Do NOT auto-switch adc_owner back to ESP32 on disconnect without explicit confirmation */
}

void pb2_uart_bridge_tick(uint64_t now_ms) {
    s_now_ms = now_ms;
    if (s_stats.peer_connected && s_last_rx_ms > 0ULL &&
        now_ms > s_last_rx_ms && (now_ms - s_last_rx_ms) > PB2_HEARTBEAT_TIMEOUT_MS) {
        s_stats.peer_connected = false;
        s_has_latest_loc = false;
        ++s_stats.heartbeat_timeouts;
    }
}

void pb2_uart_bridge_clear_reconnect_flag(void) {
    s_stats.reconnect_pending_geometry = false;
}

esp_err_t pb2_uart_bridge_send_hello(void) {
    if (!s_initialized) return ESP_ERR_INVALID_STATE;
    const pb2_hello_payload_t hello = {
        .node_role = 1U,
        .hw_rev = 1U,
        .proto_max_payload = PB2_PROTO_MAX_PAYLOAD,
        .features_mask = 0x0FU
    };
    uint8_t buf[32];
    uint16_t len = 0U;
    if (pb2_encode_hello(&hello, buf, sizeof(buf), &len) != PB2_PROTO_OK) return ESP_FAIL;
    return send_frame_nonblocking(PB2_MSG_HELLO, buf, len);
}

esp_err_t pb2_uart_bridge_send_heartbeat(uint64_t uptime_ms) {
    if (!s_initialized) return ESP_ERR_INVALID_STATE;
    const pb2_heartbeat_payload_t hb = {
        .uptime_ms = uptime_ms,
        .rx_frames = (uint32_t)(s_stats.preview_frames_rx + s_stats.localization_results_rx),
        .dropped_frames = (uint32_t)(s_stats.tx_drops + s_stats.stale_session_drops)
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
    const esp_err_t err = send_frame_nonblocking(PB2_MSG_GEOMETRY_UPDATE, buf, len);
    if (err == ESP_OK) {
        ++s_stats.geometry_updates_tx;
    }
    return err;
}

esp_err_t pb2_uart_bridge_send_shutdown_request(void) {
    if (!s_initialized) return ESP_ERR_INVALID_STATE;
    s_stats.pb2_shutdown_ready = false;
    return send_frame_nonblocking(PB2_MSG_SHUTDOWN_REQUEST, NULL, 0U);
}

void pb2_uart_bridge_set_localization_callback(pb2_localization_rx_cb_t cb, void *user_ctx) {
    s_loc_cb = cb;
    s_loc_cb_ctx = user_ctx;
}

bool pb2_uart_bridge_get_latest_localization(pb2_localization_result_t *out_result) {
    if (!s_has_latest_loc || s_latest_loc.session_epoch != s_session_epoch || s_latest_loc.valid == 0U) {
        return false;
    }
    if (out_result != NULL) {
        *out_result = s_latest_loc;
    }
    return true;
}

esp_err_t pb2_uart_bridge_poll_once(void) {
    if (!s_initialized) {
        return ESP_ERR_INVALID_STATE;
    }

    /* 1. Non-blocking RX pump */
    uint8_t rx_buf[256];
    const int rx_n = uart_read_bytes(PB2_ESP_UART_PORT, rx_buf, sizeof(rx_buf), 0);
    if (rx_n > 0) {
        pb2_stream_decoder_feed(&s_rx_dec, rx_buf, (size_t)rx_n, on_rx_frame, NULL);
    }

    /* 2. Preview TX only when ESP32 owns local AD7606 */
    if (s_adc_owner == PB2_ADC_OWNER_BEAGLE) {
        return ESP_OK;
    }

    seismic_frame_t frames[PB2_PROTO_PREVIEW_MAX_FRAMES];
    uint64_t indices[PB2_PROTO_PREVIEW_MAX_FRAMES];
    size_t count = 0U;
    uint64_t dropped = 0ULL;
    seismic_buffer_info_t info = {0};

    const esp_err_t err = seismic_buffer_copy_since_with_source_indices(
        &s_cursor, frames, indices, PB2_PROTO_PREVIEW_MAX_FRAMES, &count, &dropped, &info
    );

    if (err == ESP_ERR_INVALID_STATE) {
        s_cursor = 0ULL;
        ++s_session_epoch;
        s_stats.session_epoch = s_session_epoch;
        s_has_latest_loc = false;
        return ESP_OK;
    }
    if (err != ESP_OK || count == 0U) {
        return err;
    }

    if (dropped > 0ULL) {
        s_stats.buffer_gaps += dropped;
    }

    const uint32_t decimation = (info.sample_rate_hz > CONFIG_PB2_UART_PREVIEW_TARGET_HZ)
        ? (info.sample_rate_hz / CONFIG_PB2_UART_PREVIEW_TARGET_HZ)
        : 1U;

    pb2_preview_block_t blk;
    memset(&blk, 0, sizeof(blk));
    blk.first_sample_index = indices[0];
    blk.first_timestamp_us = (uint64_t)frames[0].timestamp_us;
    blk.source_sample_rate_hz = info.sample_rate_hz;
    blk.decimation_factor = (uint16_t)decimation;
    blk.block_flags = (dropped > 0ULL) ? PB2_PREVIEW_FLAG_GAP_BEFORE : 0U;
    blk.clock_domain = PB2_CLOCK_ESP32_US;
    blk.sample_format = PB2_SAMPLE_FMT_FLOAT32_UV;
    blk.channel_count = PB2_PROTO_CHANNEL_COUNT;
    for (size_t ch = 0U; ch < PB2_PROTO_CHANNEL_COUNT; ++ch) {
        blk.channel_map[ch] = (uint8_t)(ch + 1U);
    }

    uint16_t out_frames = 0U;
    for (size_t i = 0U; i < count; i += decimation) {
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

    const esp_err_t tx_err = send_frame_nonblocking(PB2_MSG_PREVIEW_BLOCK, payload, plen);
    if (tx_err == ESP_OK) {
        ++s_stats.preview_blocks_tx;
        s_stats.preview_frames_tx += out_frames;
    }
    return ESP_OK;
}

void pb2_uart_bridge_get_stats(pb2_uart_bridge_stats_t *out_stats) {
    if (out_stats != NULL) {
        *out_stats = s_stats;
    }
}

#else

esp_err_t pb2_uart_bridge_init(void) { return ESP_OK; }
void pb2_uart_bridge_deinit(void) {}
esp_err_t pb2_uart_bridge_poll_once(void) { return ESP_OK; }
void pb2_uart_bridge_tick(uint64_t now_ms) { (void)now_ms; }
void pb2_uart_bridge_get_stats(pb2_uart_bridge_stats_t *out_stats) {
    if (out_stats != NULL) memset(out_stats, 0, sizeof(*out_stats));
}
void pb2_uart_bridge_clear_reconnect_flag(void) {}
void pb2_uart_bridge_set_adc_owner(pb2_adc_owner_t owner) { (void)owner; }
pb2_adc_owner_t pb2_uart_bridge_get_adc_owner(void) { return PB2_ADC_OWNER_ESP32; }
bool pb2_uart_bridge_is_beagle_adc_owner(void) { return false; }
void pb2_uart_bridge_set_epochs(uint32_t boot_epoch, uint32_t session_epoch) {
    (void)boot_epoch; (void)session_epoch;
}
void pb2_uart_bridge_on_disconnect(void) {}
esp_err_t pb2_uart_bridge_send_hello(void) { return ESP_OK; }
esp_err_t pb2_uart_bridge_send_heartbeat(uint64_t uptime_ms) { (void)uptime_ms; return ESP_OK; }
esp_err_t pb2_uart_bridge_send_geometry_update(const pb2_geometry_update_t *geom) { (void)geom; return ESP_OK; }
esp_err_t pb2_uart_bridge_send_shutdown_request(void) { return ESP_OK; }
void pb2_uart_bridge_set_localization_callback(pb2_localization_rx_cb_t cb, void *user_ctx) {
    (void)cb; (void)user_ctx;
}
bool pb2_uart_bridge_get_latest_localization(pb2_localization_result_t *out_result) {
    (void)out_result; return false;
}

#endif

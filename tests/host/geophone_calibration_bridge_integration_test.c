/* Real integration test: geo_cal_{engine,service,timing}.c + real pb2_uart_bridge.c
 * + real pb2_protocol + real seismic_buffer.c. */
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ad7606_driver.h"
#include "board_config.h"
#include "driver/usb_serial_jtag.h"
#include "esp_timer.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "geo_cal_service.h"
#include "pb2_preview.h"
#include "pb2_protocol.h"
#include "pb2_storage_wire.h"
#include "pb2_uart_bridge.h"
#include "power_control.h"
#include "seismic_acquisition.h"
#include "seismic_buffer.h"
#include "seismic_recorder.h"
#include "sensor_bus.h"

/* --- RTOS & USB stubs --- */
struct fake_semaphore { int count; };
static TickType_t s_tick;
static SemaphoreHandle_t make_sem(int count) { SemaphoreHandle_t s = calloc(1, sizeof(*s)); assert(s); s->count = count; return s; }
SemaphoreHandle_t xSemaphoreCreateMutex(void) { return make_sem(1); }
SemaphoreHandle_t xSemaphoreCreateBinary(void) { return make_sem(0); }
void vSemaphoreDelete(SemaphoreHandle_t s) { free(s); }
int xSemaphoreGive(SemaphoreHandle_t s) { s->count = 1; return pdTRUE; }
int xSemaphoreTake(SemaphoreHandle_t s, TickType_t ticks)
{
    if (s->count) { s->count = 0; return pdTRUE; }
    s_tick += ticks;
    return pdFALSE;
}
TickType_t xTaskGetTickCount(void) { return s_tick; }
uint32_t esp_random(void) { return 0x1234567U; }

static uint8_t s_rx[16384];
static size_t s_rx_len, s_rx_pos;
static bool s_connected;
static pb2_stream_decoder_t s_tx_dec;
static unsigned s_count[256];
static pb2_frame_header_t s_last[256];

esp_err_t usb_serial_jtag_driver_install(usb_serial_jtag_driver_config_t *c) { (void)c; return ESP_OK; }
esp_err_t usb_serial_jtag_driver_uninstall(void) { return ESP_OK; }
bool usb_serial_jtag_is_connected(void) { return s_connected; }
static void on_tx(const pb2_frame_header_t *hdr, const uint8_t *payload, void *ctx)
{
    (void)payload;
    (void)ctx;
    ++s_count[hdr->msg_type];
    s_last[hdr->msg_type] = *hdr;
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

bool ad7606_raw_to_uv_for_config(int16_t raw, uint8_t os, uint32_t mv, float *uv)
{
    if (!uv || !os || !mv) return false;
    *uv = (float)raw * (5000000.0f / 32768.0f);
    return true;
}
esp_err_t seismic_acquisition_get_snapshot(seismic_acquisition_snapshot_t *out) { (void)out; return ESP_FAIL; }

/* --- Hardware stubs for geo_cal_service --- */
static int64_t s_now_us;
static uint64_t s_now_ms = 100U;
static unsigned s_pins[47], s_dac_code;
static bool s_reserved;
static void (*s_watchdog)(void *);

int64_t esp_timer_get_time(void) { return s_now_us; }
int esp_timer_create(const esp_timer_create_args_t *args, void **timer) { s_watchdog = args->callback; *timer = &s_now_us; return 0; }
int esp_timer_start_periodic(void *timer, uint64_t interval) { assert(timer && interval <= 100000); return 0; }
int esp_timer_stop(void *timer) { assert(timer); return 0; }
int esp_timer_delete(void *timer) { assert(timer); s_watchdog = NULL; return 0; }
bool power_control_is_shutdown_requested(void) { return false; }
bool seismic_recorder_calibration_reserve(void) { assert(!s_reserved); s_reserved = true; return true; }
void seismic_recorder_calibration_release(void) { assert(s_reserved); s_reserved = false; }
int gpio_set_level(int pin, unsigned value) { assert(pin == 3 || pin == 38 || pin == 46); s_pins[pin] = value; return 0; }
int gpio_config(const gpio_config_t *cfg) { assert(cfg); return 0; }
int local_sensor_bus_get_handles(sensor_bus_handles_t *h) { h->bus = &s_now_us; return 0; }
int local_sensor_bus_probe_address(uint8_t addr) { assert(addr == 0x60); return 0; }
int local_sensor_bus_device_create(void *bus, uint8_t addr, unsigned hz, void **device)
{
    assert(bus && addr == 0x60 && hz == 100000);
    *device = &s_dac_code;
    return 0;
}
int local_sensor_bus_device_delete(void **device) { assert(*device); *device = NULL; return 0; }
int local_sensor_bus_write_bytes(void *device, uint8_t reg, size_t count, const uint8_t *bytes)
{
    assert(device == &s_dac_code && count == 2 && reg == 255);
    s_dac_code = bytes[0] * 256U + bytes[1];
    return 0;
}

/* --- Peer helpers --- */
static uint32_t s_peer_seq = 1U;
static void peer_send(uint8_t type, uint8_t flags, uint32_t sess, const void *payload, uint16_t len)
{
    pb2_frame_header_t hdr = {
        .version = PB2_PROTO_VERSION,
        .msg_type = type,
        .flags = flags,
        .sequence = s_peer_seq++,
        .boot_epoch = 7000U,
        .session_epoch = sess,
        .payload_len = len,
    };
    size_t wire = 0U;
    assert(pb2_wire_encode(&hdr, (const uint8_t *)payload, s_rx + s_rx_len, sizeof(s_rx) - s_rx_len, &wire) == PB2_PROTO_OK);
    s_rx_len += wire;
}

static void pump(void)
{
    assert(pb2_uart_bridge_poll_once() == ESP_OK);
    s_rx_len = s_rx_pos = 0U;
}

static void connect_link(void)
{
    pb2_stream_decoder_init(&s_tx_dec);
    assert(pb2_uart_bridge_init() == ESP_OK);
    s_connected = true;
    peer_send(PB2_MSG_STORAGE_STATUS, PB2_STORAGE_DIAGNOSTICS_V1, 0U,
              PB2_STORAGE_LINK_OPEN, (uint16_t)(sizeof(PB2_STORAGE_LINK_OPEN) - 1U));
    pump();
    assert(!pb2_uart_bridge_service_hello());
    assert(s_count[PB2_MSG_HELLO] == 1U);

    pb2_uart_bridge_stats_t st;
    pb2_uart_bridge_get_stats(&st);
    const pb2_capabilities_payload_t caps = {.adc_owner = 2U, .channel_count = 4U};
    uint8_t cbuf[32];
    uint16_t clen = 0U;
    assert(pb2_encode_capabilities(&caps, cbuf, sizeof(cbuf), &clen) == PB2_PROTO_OK);
    peer_send(PB2_MSG_CAPABILITIES, PB2_CAP_ARCHIVE_V1, st.session_epoch, cbuf, clen);

    const pb2_ack_payload_t ack = {
        .acked_sequence = s_last[PB2_MSG_HELLO].sequence,
        .acked_msg_type = PB2_MSG_HELLO,
    };
    uint8_t abuf[16];
    uint16_t alen = 0U;
    assert(pb2_encode_ack(&ack, abuf, sizeof(abuf), &alen) == PB2_PROTO_OK);
    peer_send(PB2_MSG_ACK, 0U, st.session_epoch, abuf, alen);
    pump();
    pb2_uart_bridge_get_stats(&st);
    assert(st.peer_connected);
}

static int16_t counts(double mv) { return (int16_t)lround(mv * 6.5536); }

static void feed_window(uint64_t first_idx, unsigned phase, bool transition)
{
    const double gains[] = {910, 960, 1010, 1060};
    const double zero[] = {-36, 12, 70, -21};
    const unsigned amps[] = {0, 1, 4, 5}, coils[] = {2, 3, 6, 7};
    const double dac = s_dac_code == 4096 ? 0.0 : s_dac_code * 3300.0 / 4096.0;
    int16_t lo[8] = {0}, latest[8] = {0}, hi[8] = {0};
    for (unsigned i = 0; i < 4U; ++i) {
        const unsigned a = amps[i], g = coils[i];
        double v = s_pins[38] ? dac * 0.026284 : dac * 1000000.0 / 1010000.0;
        double input = s_pins[46] ? dac * 3400.0 / 343400.0 - s_pins[3] * 4.53 : s_pins[38] ? v : 0.0;
        double y = fmin(3400.0, fmax(-3400.0, input * gains[i] + zero[i]));
        double peak = (phase == 13U && transition) ? 87.0 : v;
        lo[g] = latest[g] = counts(v);
        hi[g] = counts(peak);
        latest[a] = counts(y);
        hi[a] = counts(y + 1.0);
        lo[a] = counts(y - 1.0);
    }

    /* Stream 500 preview frames in 50 blocks of 10 frames */
    for (uint64_t off = 0; off < 500U; off += 10U) {
        pb2_preview_block_t blk = {
            .first_sample_index = first_idx + off,
            .first_timestamp_us = (first_idx + off) * 2000ULL,
            .source_sample_rate_hz = 500U,
            .decimation_factor = 1U,
            .frame_count = 10U,
            .sample_format = PB2_SAMPLE_FMT_INT16_ADC,
            .channel_count = 4U,
            .channel_map = {1, 2, 5, 6},
        };
        for (uint16_t f = 0; f < 10U; ++f) {
            for (unsigned ch = 0; ch < 4U; ++ch) blk.samples_uv[f][ch] = (float)latest[amps[ch]];
        }
        pb2_uart_bridge_stats_t st;
        pb2_uart_bridge_get_stats(&st);
        uint8_t payload[PB2_PROTO_MAX_PAYLOAD];
        uint16_t plen = 0U;
        assert(pb2_encode_preview_block(&blk, payload, sizeof(payload), &plen) == PB2_PROTO_OK);
        peer_send(PB2_MSG_PREVIEW_BLOCK, 0U, st.session_epoch, payload, plen);
        pump();
    }

    /* Publish matching ADC8 window (as pb2_policy does on the device) */
    pb2_preview_status_t cur;
    pb2_preview_get_status(&cur);
    pb2_adc8_t adc = {
        .generation = cur.generation,
        .first = first_idx,
        .last = first_idx + 499U,
    };
    memcpy(adc.low, lo, sizeof(lo));
    memcpy(adc.latest, latest, sizeof(latest));
    memcpy(adc.high, hi, sizeof(hi));
    pb2_adc8_publish(&adc);
    s_now_us += 1000000LL;
    s_now_ms += 100U;
}

int main(void)
{
    assert(seismic_buffer_init() == ESP_OK);
    connect_link();

    uint64_t idx = 0U;
    feed_window(idx, 0U, false);
    idx += 500U;
    pb2_preview_status_t init_pst;
    pb2_preview_get_status(&init_pst);
    assert(init_pst.state == PB2_PREVIEW_LIVE);

    geo_cal_init();
    /* Run #1: full 18-phase calibration */
    geo_cal_start();
    assert(geo_cal_running());
    for (unsigned phase = 0; phase < 18U; ++phase) {
        feed_window(idx, phase, true);
        idx += 500U;
        assert(!geo_cal_poll());
        feed_window(idx, phase, false);
        idx += 500U;
        assert(geo_cal_poll() == (phase == 17U));
    }
    geo_cal_result_t r1;
    geo_cal_snapshot(&r1);
    assert(r1.state == GEO_CAL_CALIBRATED && !s_reserved);

    /* Bridge must be in PB2_PREVIEW_WAITING immediately after calibration sets correction. */
    pb2_preview_status_t pst;
    pb2_preview_get_status(&pst);
    assert(pst.state == PB2_PREVIEW_WAITING);

    /* Run #2: immediately restart calibration WITHOUT an intermediate preview block! */
    geo_cal_start();
    assert(geo_cal_running() && s_reserved && !s_pins[46] && !s_pins[38] && !s_pins[3] && s_dac_code == 4096U);

    /* Next preview block transitions bridge to PB2_PREVIEW_LIVE on a new raw generation;
     * geo_cal_poll() must enter GC_REF without aborting on generation change. */
    feed_window(idx, 0U, false);
    idx += 500U;
    assert(!geo_cal_poll() && s_pins[46] == 0U && geo_cal_running());

    for (unsigned phase = 0; phase < 18U; ++phase) {
        feed_window(idx, phase, true);
        idx += 500U;
        assert(!geo_cal_poll());
        feed_window(idx, phase, false);
        idx += 500U;
        assert(geo_cal_poll() == (phase == 17U));
    }
    geo_cal_result_t r2;
    geo_cal_snapshot(&r2);
    assert(r2.state == GEO_CAL_CALIBRATED && !s_reserved);
    for (unsigned i = 0; i < 4U; ++i) {
        assert(r2.channels[i].fault == GEO_OK && fabs(r2.channels[i].resistance_ohm - 270.0) < 1.0);
    }

    pb2_preview_get_status(&pst);
    assert(pst.state == PB2_PREVIEW_WAITING);

    /* Run #3: disconnect while awaiting_preview must immediately publish PB2_PREVIEW_OFFLINE and fail safely. */
    geo_cal_start();
    assert(geo_cal_running());
    pb2_uart_bridge_on_disconnect();
    pb2_preview_get_status(&pst);
    assert(pst.state == PB2_PREVIEW_OFFLINE);
    assert(geo_cal_poll());
    geo_cal_result_t r_disc;
    geo_cal_snapshot(&r_disc);
    assert(r_disc.state == GEO_CAL_FAILED && !s_reserved && !s_pins[46] && !s_pins[38] && !s_pins[3] && s_dac_code == 4096U);

    pb2_uart_bridge_deinit();
    puts("PASS geophone calibration + real pb2_uart_bridge integration");
    return 0;
}

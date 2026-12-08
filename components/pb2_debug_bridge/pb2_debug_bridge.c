#include "pb2_debug_bridge.h"
#include "sdkconfig.h"

#if CONFIG_PB2_DEBUG_BRIDGE

#include <inttypes.h>
#include <string.h>

#include "driver/gpio.h"
#include "driver/uart.h"
#include "driver/usb_serial_jtag.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "pb2_debug_stream.h"
#include "pb2_debug_bench_gate.h"

#if CONFIG_PB2_DEBUG_BRIDGE_DIRECT_WIRE
#include "esp_rom_gpio.h"
#include "soc/gpio_sig_map.h"
#endif

#define DEBUG_UART UART_NUM_1
#define DEBUG_TX GPIO_NUM_40
#define DEBUG_RX GPIO_NUM_39
#define BACKLOG_BYTES (64 * 1024)

static const char *TAG = "pb2_debug_bridge";
static QueueHandle_t s_uart_events;

#if CONFIG_PB2_DEBUG_BRIDGE_DIRECT_WIRE
static esp_err_t bench_float_pins(uint64_t pins)
{
    const gpio_config_t passive = {
        .pin_bit_mask = pins,
        .mode = GPIO_MODE_DISABLE,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    return gpio_config(&passive);
}

static void bench_release_tx(bool *driving)
{
    if (*driving) {
        (void)bench_float_pins(1ULL << DEBUG_TX);
        *driving = false;
    }
}

static void bench_service_tx(bool connected, bool linux_ready, bool *discard_usb,
                             bool *driving, uint8_t *data, size_t capacity, size_t *pending)
{
    if (!connected || !linux_ready || *discard_usb) {
        bench_release_tx(driving);
        *pending = 0;
        const int discarded = usb_serial_jtag_read_bytes(data, capacity, 0);
        *discard_usb = !connected || !linux_ready || discarded != 0;
        return;
    }

    if (*pending == 0) {
        const int received = usb_serial_jtag_read_bytes(data, capacity, 0);
        if (received > 0) {
            *pending = (size_t)received;
        }
    }
    if (*pending == 0) {
        if (*driving && uart_wait_tx_done(DEBUG_UART, 0) == ESP_OK) {
            bench_release_tx(driving);
        }
        return;
    }

    if (!*driving) {
        // A disconnected USB host can leave bytes in the FIFO. Let them
        // drain with TX floating before attaching the UART again.
        if (uart_wait_tx_done(DEBUG_UART, 0) != ESP_OK) {
            return;
        }
        // Same matrix attach used by the ESP32-S3 UART driver. GPIO40 is
        // already in GPIO function, and repeated uart_set_pin() would
        // reserve it again on every burst.
        esp_rom_gpio_connect_out_signal(DEBUG_TX, U1TXD_OUT_IDX, false, false);
        *driving = true;
    }
    const int written = uart_tx_chars(DEBUG_UART, (const char *)data, *pending);
    if (written > 0) {
        *pending -= (size_t)written;
        memmove(data, data + written, *pending);
    } else if (written < 0) {
        bench_release_tx(driving);
        *discard_usb = true;
    }
}
#endif

static void bridge_task(void *arg)
{
    pb2_debug_stream_t backlog = {.data = arg, .capacity = BACKLOG_BYTES};
    uint8_t block[512];
    uint8_t to_uart[256];
    size_t pending = 0;
    uint64_t fifo_overflows = 0;
    uint64_t driver_full = 0;
    uint64_t reported_loss = 0;
    uint64_t reported_overflows = 0;
    uint64_t reported_full = 0;
    TickType_t last_report = xTaskGetTickCount();

#if CONFIG_PB2_DEBUG_BRIDGE_DIRECT_WIRE
    pb2_debug_bench_gate_t gate = {0};
    bool discard_usb = true;
    bool discard_rx = false;
    bool driving = false;
#endif
    for (;;) {
        uart_event_t event;
        while (xQueueReceive(s_uart_events, &event, 0) == pdTRUE) {
            fifo_overflows += event.type == UART_FIFO_OVF;
            driver_full += event.type == UART_BUFFER_FULL;
#if CONFIG_PB2_DEBUG_BRIDGE_DIRECT_WIRE
            if (event.type == UART_FIFO_OVF || event.type == UART_BUFFER_FULL) {
                pb2_debug_bench_lose_sync(&gate);
                discard_rx = true;
            }
#endif
        }
        int received = uart_read_bytes(DEBUG_UART, block, sizeof(block), 0);
        if (received > 0) {
            pb2_debug_stream_push(&backlog, block, (size_t)received);
        }

        const bool connected = usb_serial_jtag_is_connected();
#if CONFIG_PB2_DEBUG_BRIDGE_DIRECT_WIRE
        if (discard_rx) {
            discard_rx = received != 0;
        } else if (received > 0 && pb2_debug_bench_receive(&gate, block, (size_t)received)) {
            discard_usb = true;
        }
        bench_service_tx(connected, gate.linux_ready, &discard_usb, &driving,
                         to_uart, sizeof(to_uart), &pending);
#endif
        if (connected) {
            const size_t available = pb2_debug_stream_copy(&backlog, block, sizeof(block));
            if (available != 0) {
                const int written = usb_serial_jtag_write_bytes(block, available, 0);
                if (written > 0) {
                    pb2_debug_stream_consume(&backlog, (size_t)written);
                }
            }
        }

#if !CONFIG_PB2_DEBUG_BRIDGE_DIRECT_WIRE
        if (connected) {
            if (pending == 0) {
                received = usb_serial_jtag_read_bytes(to_uart, sizeof(to_uart), 0);
                if (received > 0) {
                    pending = (size_t)received;
                }
            }
            size_t free;
            if (pending && uart_get_tx_buffer_free_size(DEBUG_UART, &free) == ESP_OK &&
                free >= pending && uart_write_bytes(DEBUG_UART, to_uart, pending) == (int)pending) {
                pending = 0;
            }
        } else {
            pending = 0;
            (void)usb_serial_jtag_read_bytes(to_uart, sizeof(to_uart), 0);
        }
#endif

        const TickType_t now = xTaskGetTickCount();
        if ((now - last_report >= pdMS_TO_TICKS(1000)) &&
            (backlog.evicted != reported_loss || fifo_overflows != reported_overflows ||
             driver_full != reported_full)) {
            ESP_LOGW(TAG, "evicted bytes=%" PRIu64 ", UART FIFO overruns=%" PRIu64
                          ", UART driver full events=%" PRIu64,
                     backlog.evicted, fifo_overflows, driver_full);
            last_report = now;
            reported_loss = backlog.evicted;
            reported_overflows = fifo_overflows;
            reported_full = driver_full;
        }
        vTaskDelay(1);
    }
}

esp_err_t pb2_debug_bridge_start(void)
{
#if CONFIG_PB2_DEBUG_BRIDGE_DIRECT_WIRE
    const uint64_t pins = (1ULL << DEBUG_TX) | (1ULL << DEBUG_RX);
    const esp_err_t passive_err = bench_float_pins(pins);
    if (passive_err != ESP_OK) {
        return passive_err;
    }
    const int tx_gpio = UART_PIN_NO_CHANGE;
    const int tx_buffer = 0;
#else
    const int tx_gpio = DEBUG_TX;
    const int tx_buffer = 2048;
#endif
    const uart_config_t uart = {
        .baud_rate = 115200,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    usb_serial_jtag_driver_config_t usb = {
        .rx_buffer_size = 2048,
        .tx_buffer_size = 2048,
    };

    void *backlog = heap_caps_malloc(BACKLOG_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (backlog == NULL) {
        return ESP_ERR_NO_MEM;
    }
    esp_err_t err = uart_driver_install(DEBUG_UART, 4096, tx_buffer, 32, &s_uart_events, 0);
    if (err != ESP_OK) {
        heap_caps_free(backlog);
        return err;
    }
    err = uart_param_config(DEBUG_UART, &uart);
    if (err == ESP_OK) {
        err = uart_set_pin(DEBUG_UART, tx_gpio, DEBUG_RX, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
    }
    if (err == ESP_OK) {
        err = gpio_set_pull_mode(DEBUG_RX, GPIO_FLOATING);
    }
    if (err == ESP_OK) {
        err = usb_serial_jtag_driver_install(&usb);
        if (err == ESP_OK) {
            if (xTaskCreate(bridge_task, "pb2_debug", 4096, backlog, 5, NULL) == pdPASS) {
#if CONFIG_PB2_DEBUG_BRIDGE_DIRECT_WIRE
                ESP_LOGI(TAG, "direct-wire bench ready: GPIO39 RX passive, GPIO40 TX gated by Linux getty");
#else
                ESP_LOGI(TAG, "ready: UART1 GPIO40 TX / GPIO39 RX at 115200 8N1");
#endif
                return ESP_OK;
            }
            (void)usb_serial_jtag_driver_uninstall();
            err = ESP_ERR_NO_MEM;
        }
    }
    (void)uart_driver_delete(DEBUG_UART);
#if CONFIG_PB2_DEBUG_BRIDGE_DIRECT_WIRE
    (void)bench_float_pins(pins);
#else
    (void)gpio_reset_pin(DEBUG_TX);
    (void)gpio_reset_pin(DEBUG_RX);
    (void)gpio_set_pull_mode(DEBUG_RX, GPIO_FLOATING);
#endif
    heap_caps_free(backlog);
    return err;
}

#endif

#include "pb2_debug_bridge.h"
#include "sdkconfig.h"

#if CONFIG_PB2_DEBUG_BRIDGE

#include <inttypes.h>

#include "driver/gpio.h"
#include "driver/uart.h"
#include "driver/usb_serial_jtag.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "pb2_debug_stream.h"

#define DEBUG_UART UART_NUM_1
#define DEBUG_TX GPIO_NUM_40
#define DEBUG_RX GPIO_NUM_39
#define BACKLOG_BYTES (64 * 1024)

static const char *TAG = "pb2_debug_bridge";
static QueueHandle_t s_uart_events;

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

    for (;;) {
        uart_event_t event;
        while (xQueueReceive(s_uart_events, &event, 0) == pdTRUE) {
            fifo_overflows += event.type == UART_FIFO_OVF;
            driver_full += event.type == UART_BUFFER_FULL;
        }
        int received = uart_read_bytes(DEBUG_UART, block, sizeof(block), 0);
        if (received > 0) {
            pb2_debug_stream_push(&backlog, block, (size_t)received);
        }

        if (usb_serial_jtag_is_connected()) {
            const size_t available = pb2_debug_stream_copy(&backlog, block, sizeof(block));
            if (available != 0) {
                const int written = usb_serial_jtag_write_bytes(block, available, 0);
                if (written > 0) {
                    pb2_debug_stream_consume(&backlog, (size_t)written);
                }
            }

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
    esp_err_t err = uart_driver_install(DEBUG_UART, 4096, 2048, 32, &s_uart_events, 0);
    if (err != ESP_OK) {
        heap_caps_free(backlog);
        return err;
    }
    err = uart_param_config(DEBUG_UART, &uart);
    if (err == ESP_OK) {
        err = uart_set_pin(DEBUG_UART, DEBUG_TX, DEBUG_RX, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
    }
    if (err == ESP_OK) {
        err = gpio_pullup_en(DEBUG_RX);
    }
    if (err == ESP_OK) {
        err = usb_serial_jtag_driver_install(&usb);
        if (err == ESP_OK) {
            if (xTaskCreate(bridge_task, "pb2_debug", 4096, backlog, 5, NULL) == pdPASS) {
                ESP_LOGI(TAG, "ready: UART1 GPIO40 TX / GPIO39 RX at 115200 8N1");
                return ESP_OK;
            }
            (void)usb_serial_jtag_driver_uninstall();
            err = ESP_ERR_NO_MEM;
        }
    }
    (void)uart_driver_delete(DEBUG_UART);
    (void)gpio_reset_pin(DEBUG_TX);
    (void)gpio_reset_pin(DEBUG_RX);
    heap_caps_free(backlog);
    return err;
}

#endif

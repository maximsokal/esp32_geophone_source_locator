// Emulator only. A real ESP32-S3 USB bridge task and recorder RPCs, no board peripherals.
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "pb2_uart_bridge.h"
#include "pb2_remote_fs.h"
#include "../../components/seismic_recorder/seismic_recorder_remote.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#if !CONFIG_PB2_REMOTE_STORAGE || !CONFIG_PB2_BRIDGE_USB_SERIAL_JTAG
#error This test needs PB2 remote storage on USB Serial/JTAG
#endif

static void bridge(void *arg)
{
    (void)arg;
    (void)pb2_uart_bridge_send_hello();
    uint64_t heartbeat = 0;
    for (;;) {
        const uint64_t now = (uint64_t)xTaskGetTickCount() * portTICK_PERIOD_MS;
        pb2_uart_bridge_tick(now);
        (void)pb2_uart_bridge_poll_once();
        (void)pb2_uart_bridge_service_hello();
        if (now - heartbeat >= PB2_HELLO_INTERVAL_MS) {
            heartbeat = now;
            (void)pb2_uart_bridge_send_heartbeat(now);
        }
        pb2_uart_bridge_service_rpc();
        vTaskDelay(1);
    }
}

static void record_one(const char *id, uint32_t rate)
{
    seismic_recorder_snapshot_t target = {0};
    strcpy(target.object_id, "OBJ_0001");
    strcpy(target.session_id, id);
    const pb2_record_start_settings_t settings = {.rate = rate, .oversampling = 1, .full_scale_mv = 5000};
    pb2_record_result_t result;
    ESP_ERROR_CHECK(pb2_record_command(PB2_MSG_START_ACQUISITION, &target, &settings, &result));
    if (result.status || result.rate != rate || result.state != PB2_RECORD_ACTIVE) abort();
    // The writer publishes durable counts only. The final partial block commits on STOP.
    vTaskDelay(pdMS_TO_TICKS(2500));
    ESP_ERROR_CHECK(pb2_record_command(PB2_MSG_RECORD_QUERY, &target, NULL, &result));
    if (result.status || result.state != PB2_RECORD_ACTIVE || !result.frames ||
        result.frames > rate || result.rate != rate || result.dropped) abort();
    ESP_ERROR_CHECK(pb2_record_command(PB2_MSG_STOP_ACQUISITION, &target, NULL, &result));
    if (result.status || result.rate != rate || result.state != PB2_RECORD_COMPLETED ||
        result.frames != rate || result.dropped) abort();
    char path[128];
    snprintf(path, sizeof(path), "/sdcard/geolocator/objects/OBJ_0001/sessions/%s/verified.txt", id);
    FILE *proof = fopen(path, "w");
    if (!proof || fprintf(proof, "%lu %llu", (unsigned long)rate, (unsigned long long)result.frames) < 0 ||
        fclose(proof) != 0) abort();
}

static void scenario(void *arg)
{
    (void)arg;
    while (pb2_remote_fs_refresh(NULL, NULL) != ESP_OK) vTaskDelay(pdMS_TO_TICKS(100));
    record_one("S000001", 500);
    record_one("S000002", 200000);
    vTaskDelete(NULL);
}

void app_main(void)
{
    ESP_ERROR_CHECK(pb2_uart_bridge_init());
    ESP_ERROR_CHECK(pb2_remote_fs_register());
    if (xTaskCreate(bridge, "pb2_usb", 6144, NULL, 3, NULL) != pdPASS ||
        xTaskCreate(scenario, "record_test", 12288, NULL, 2, NULL) != pdPASS) abort();
}

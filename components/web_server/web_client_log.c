#include "web_client_log.h"
#include "web_server_internal.h"

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "app_task_config.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/queue.h"
#include "freertos/task.h"

#define WEB_CLIENT_LOG_MAX_BODY_BYTES 4096U
#define WEB_CLIENT_LOG_MAX_LINES      32U
/* batches waiting for the UART: 16 KiB of PSRAM at most; a full queue answers 503 and the phone sends the batch again later */
#define WEB_CLIENT_LOG_QUEUE_BATCHES  4U

static const char *TAG = "WEB_CLIENT_LOG";

/*
 * The console UART is polled: writing a batch busy-waits for as long as 115200 baud takes (about 0.45 s for a full one) while holding the lock every
 * other task's print needs. The HTTP server runs on the acquisition core, so it does not print the phone's lines: it hands the batch to a task of the
 * lowest priority on the service core.
 */
static QueueHandle_t s_batches;     /* char *: a NUL-terminated body in PSRAM, owned by the printer once queued */

static void sanitize_line(char *line)
{
    if (line == NULL) {
        return;
    }

    for (char *cursor = line; *cursor != '\0'; ++cursor) {
        const unsigned char value = (unsigned char)*cursor;
        if (value < 0x20U || value == 0x7fU) {
            *cursor = ' ';
        }
    }
}

static void print_batch(char *body)
{
    unsigned line_count = 0U;
    char *save = NULL;
    for (
        char *line = strtok_r(body, "\n", &save);
        line != NULL && line_count < WEB_CLIENT_LOG_MAX_LINES;
        line = strtok_r(NULL, "\n", &save)
    ) {
        sanitize_line(line);
        if (line[0] != '\0') {
            ESP_LOGI(TAG, "PHONE %s", line);
            ++line_count;
            vTaskDelay(1);      /* between two lines the idle task and every equal-priority task get the core */
        }
    }

    if (line_count >= WEB_CLIENT_LOG_MAX_LINES && save != NULL && *save != '\0') {
        ESP_LOGW(TAG, "PHONE log batch truncated at %u lines", line_count);
    }
}

static void web_client_log_printer(void *argument)
{
    (void)argument;
    for (;;) {
        char *body = NULL;
        if (xQueueReceive(s_batches, &body, portMAX_DELAY) == pdTRUE) {
            print_batch(body);
            heap_caps_free(body);
        }
    }
}

/* Once per boot: the server may be stopped and started again, the printer stays. */
static void web_client_log_printer_start(void)
{
    if (s_batches != NULL) {
        return;
    }
    s_batches = xQueueCreate(WEB_CLIENT_LOG_QUEUE_BATCHES, sizeof(char *));
    if (s_batches != NULL && xTaskCreatePinnedToCoreWithCaps(
            web_client_log_printer, "phone_log", APP_TASK_STACK_CLIENT_LOG, NULL,
            APP_TASK_PRIORITY_CLIENT_LOG, NULL, APP_TASK_CORE_SERVICES,
            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) == pdPASS) {
        return;
    }
    if (s_batches != NULL) {
        vQueueDelete(s_batches);
        s_batches = NULL;
    }
    ESP_LOGE(TAG, "PHONE log printer not started: phone batches are refused");
}

static esp_err_t web_client_log_handler(httpd_req_t *request)
{
    if (request == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    const size_t content_length = request->content_len;
    if (content_length == 0U || content_length > WEB_CLIENT_LOG_MAX_BODY_BYTES) {
        ESP_LOGW(TAG, "PHONE log batch rejected: bytes=%u", (unsigned)content_length);
        httpd_resp_set_status(request, "413 Payload Too Large");
        return httpd_resp_send(request, NULL, 0);
    }

    char *body = (char *)heap_caps_malloc(
        content_length + 1U,
        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT
    );
    if (body == NULL) {
        ESP_LOGW(TAG, "PHONE log batch dropped: PSRAM allocation failed bytes=%u", (unsigned)content_length);
        httpd_resp_set_status(request, "503 Service Unavailable");
        return httpd_resp_send(request, NULL, 0);
    }

    size_t offset = 0U;
    while (offset < content_length) {
        const int received = httpd_req_recv(
            request,
            body + offset,
            content_length - offset
        );
        if (received <= 0) {
            heap_caps_free(body);
            ESP_LOGW(TAG, "PHONE log receive failed after %u/%u bytes", (unsigned)offset, (unsigned)content_length);
            return received == HTTPD_SOCK_ERR_TIMEOUT
                ? ESP_ERR_TIMEOUT
                : ESP_FAIL;
        }
        offset += (size_t)received;
    }
    body[content_length] = '\0';

    if (s_batches == NULL || xQueueSend(s_batches, &body, 0) != pdTRUE) {
        /* not logged here, on purpose: the phone counts refused batches and reports what its own queue had to drop */
        heap_caps_free(body);
        httpd_resp_set_status(request, "503 Service Unavailable");
        return httpd_resp_send(request, NULL, 0);
    }
    httpd_resp_set_status(request, "204 No Content");
    httpd_resp_set_hdr(request, "Cache-Control", "no-store");
    return httpd_resp_send(request, NULL, 0);
}

esp_err_t web_client_log_register(httpd_handle_t server)
{
    if (server == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    web_client_log_printer_start();

    const httpd_uri_t route = {
        .uri = "/api/client-log",
        .method = HTTP_POST,
        .handler = web_client_log_handler,
        .user_ctx = NULL,
    };

    const esp_err_t err = web_server_register_uri_handler(server, &route);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "Registered POST /api/client-log (max %u bytes)", WEB_CLIENT_LOG_MAX_BODY_BYTES);
    }
    return err;
}

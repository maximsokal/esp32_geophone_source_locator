/*
 * POST /api/client-log: the HTTP task (on the acquisition core) must not print the phone's lines to the polled UART. It queues the batch for the printer
 * task on the service core, refuses (503) when the queue is full, and the printer prints the lines in order. Every ESP-IDF call here is a stand-in.
 */
#include <assert.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "app_task_config.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "web_client_log.h"

/* ---- recorded behaviour ------------------------------------------------- */
static char s_printed[256][520];
static size_t s_printed_count;
static unsigned s_delays;
static const char *s_status;
static const char *s_body;
static size_t s_body_offset;
static esp_err_t (*s_handler)(httpd_req_t *);
static void (*s_printer)(void *);
static unsigned s_printer_priority;
static int s_printer_core = -1;
static unsigned s_tasks_created;
static int s_allocations;

static char *s_queue[16];
static unsigned s_queue_capacity;
static unsigned s_queue_used;
static jmp_buf s_printer_idle;

void test_esp_log(const char *tag, const char *format, ...)
{
    (void)tag;
    va_list arguments;
    va_start(arguments, format);
    assert(s_printed_count < 256U);
    vsnprintf(s_printed[s_printed_count++], sizeof(s_printed[0]), format, arguments);
    va_end(arguments);
}

static size_t phone_lines(void)
{
    size_t found = 0U;
    for (size_t i = 0U; i < s_printed_count; ++i) {
        found += strncmp(s_printed[i], "PHONE ", 6) == 0 && strstr(s_printed[i], "line-") != NULL ? 1U : 0U;
    }
    return found;
}

void *heap_caps_malloc(size_t size, unsigned caps)
{
    (void)caps;
    ++s_allocations;
    return malloc(size);
}

void heap_caps_free(void *pointer)
{
    if (pointer != NULL) {
        --s_allocations;
    }
    free(pointer);
}

int httpd_req_recv(httpd_req_t *request, char *buffer, size_t length)
{
    (void)request;
    memcpy(buffer, s_body + s_body_offset, length);
    s_body_offset += length;
    return (int)length;
}

esp_err_t httpd_resp_set_status(httpd_req_t *request, const char *status)
{
    (void)request;
    s_status = status;
    return ESP_OK;
}

esp_err_t httpd_resp_set_hdr(httpd_req_t *request, const char *field, const char *value)
{
    (void)request;
    (void)field;
    (void)value;
    return ESP_OK;
}

esp_err_t httpd_resp_send(httpd_req_t *request, const char *buffer, int length)
{
    (void)request;
    (void)buffer;
    (void)length;
    return ESP_OK;
}

esp_err_t httpd_register_uri_handler(httpd_handle_t server, const httpd_uri_t *route)
{
    (void)server;
    s_handler = route->handler;
    return ESP_OK;
}

esp_err_t web_server_route_tracking_register(const char *uri, int method)
{
    assert(strcmp(uri, "/api/client-log") == 0);
    assert(method == HTTP_POST);
    return ESP_OK;
}

QueueHandle_t xQueueCreate(unsigned length, unsigned item_size)
{
    assert(item_size == sizeof(char *));
    assert(length <= 16U);
    s_queue_capacity = length;
    return (QueueHandle_t)s_queue;
}

void vQueueDelete(QueueHandle_t queue)
{
    (void)queue;
}

BaseType_t xQueueSend(QueueHandle_t queue, const void *item, TickType_t wait)
{
    (void)queue;
    assert(wait == 0); /* the HTTP task never waits for the UART */
    if (s_queue_used == s_queue_capacity) {
        return pdFALSE;
    }
    memcpy(&s_queue[s_queue_used++], item, sizeof(char *));
    return pdTRUE;
}

BaseType_t xQueueReceive(QueueHandle_t queue, void *item, TickType_t wait)
{
    (void)queue;
    (void)wait;
    if (s_queue_used == 0U) {
        longjmp(s_printer_idle, 1); /* the printer would block here */
    }
    memcpy(item, &s_queue[0], sizeof(char *));
    memmove(&s_queue[0], &s_queue[1], (--s_queue_used) * sizeof(char *));
    return pdTRUE;
}

void vTaskDelay(TickType_t ticks)
{
    assert(ticks >= 1);
    ++s_delays;
}

BaseType_t xTaskCreatePinnedToCoreWithCaps(
    TaskFunction_t entry, const char *name, uint32_t stack, void *argument,
    UBaseType_t priority, TaskHandle_t *task, BaseType_t core, UBaseType_t caps)
{
    (void)name;
    (void)stack;
    (void)argument;
    (void)task;
    (void)caps;
    ++s_tasks_created;
    s_printer = entry;
    s_printer_priority = priority;
    s_printer_core = core;
    return pdPASS;
}

/* ---- the test ----------------------------------------------------------- */
static void post(const char *body)
{
    httpd_req_t request = {.content_len = strlen(body)};
    s_body = body;
    s_body_offset = 0U;
    s_status = NULL;
    assert(s_handler(&request) == ESP_OK);
}

static void run_printer(void)
{
    if (setjmp(s_printer_idle) == 0) {
        s_printer(NULL);
    }
}

int main(void)
{
    assert(web_client_log_register((httpd_handle_t)&s_queue) == ESP_OK);
    assert(web_client_log_register((httpd_handle_t)&s_queue) == ESP_OK); /* a server restart */
    assert(s_tasks_created == 1U);
    assert(s_printer_core == APP_TASK_CORE_SERVICES);
    assert(s_printer_core != APP_TASK_CORE_WEB_SERVER);
    assert(s_printer_priority == APP_TASK_PRIORITY_CLIENT_LOG);
    assert(s_printer_priority < APP_TASK_PRIORITY_WEB_SERVER);
    assert(s_printer_priority < APP_TASK_PRIORITY_AD7606);

    /* four batches wait; the handler prints none of them */
    for (int batch = 0; batch < 4; ++batch) {
        char body[64];
        snprintf(body, sizeof(body), "line-%d-a\nline-%d-b\n", batch, batch);
        post(body);
        assert(strncmp(s_status, "204", 3) == 0);
    }
    assert(phone_lines() == 0U);

    /* the fifth does not fit: refused, so that the phone keeps it and sends it again; nothing is leaked or printed */
    const size_t printed_before = s_printed_count;
    post("line-lost\n");
    assert(strncmp(s_status, "503", 3) == 0);
    assert(s_printed_count == printed_before);
    assert(s_allocations == 4);

    run_printer();
    assert(phone_lines() == 8U);
    size_t at = printed_before;
    for (int batch = 0; batch < 4; ++batch) {
        for (const char *half = "ab"; *half != '\0'; ++half) {
            char expected[32];
            snprintf(expected, sizeof(expected), "PHONE line-%d-%c", batch, *half);
            assert(strcmp(s_printed[at++], expected) == 0);
        }
    }
    assert(s_delays == 8U); /* the core is given up between lines */
    assert(s_allocations == 0);

    post("line-after\n");
    assert(strncmp(s_status, "204", 3) == 0);
    run_printer();
    assert(phone_lines() == 9U);
    assert(s_allocations == 0);

    puts("web_client_log_test: PASS");
    return 0;
}

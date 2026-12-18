#include "ranging_radio_pause.h"

#include <stdatomic.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "wifi_manager.h"

#define RADIO_PAUSE_GRACE_MS 3000U       /* the screen and the web page say "Wi-Fi turns off" this long before it does */
#define RADIO_PAUSE_RETRY_MS 5000U
#define RADIO_PAUSE_START_TRIES 12U      /* a minute of trying to bring the radio back */
#define RADIO_PAUSE_POLL_MS 100U
#define RADIO_PAUSE_STACK_BYTES 6144U    /* wifi_manager_stop() runs the web server's stop hooks in this task */
#define RADIO_PAUSE_PRIORITY 3U

static const char *TAG = "RADIO_PAUSE";

static ranging_radio_core_t s_core;
/* Odd generations request OFF. A fast BACK/retry must never reuse a previous acknowledgement. */
static atomic_uint s_request;
static atomic_uint s_ack;
static _Atomic ranging_radio_state_t s_state;
static atomic_bool s_stop_failed;
static atomic_bool s_resume_failed;
static atomic_bool s_running;

static bool op_running(void *context)
{
    (void)context;
    return wifi_manager_is_running() || wifi_manager_is_radio_state_uncertain();
}

static int op_stop(void *context)
{
    (void)context;
    if (wifi_manager_is_radio_state_uncertain()) return -1;
    const esp_err_t err = wifi_manager_stop();
    ESP_LOGW(TAG, "RADIO_PAUSE_STOP wifi_manager_stop=%s", esp_err_to_name(err));
    return err == ESP_OK ? 0 : -1;
}

static int op_start(void *context)
{
    (void)context;
    const esp_err_t err = wifi_manager_start();
    ESP_LOGW(TAG, "RADIO_PAUSE_START wifi_manager_start=%s", esp_err_to_name(err));
    return err == ESP_OK ? 0 : -1;
}

static uint64_t op_now_ms(void *context)
{
    (void)context;
    return (uint64_t)(esp_timer_get_time() / 1000);
}

static void radio_pause_task(void *argument)
{
    (void)argument;
    for (;;) {
        const unsigned request = s_request;
        if (request != s_ack) {
            ranging_radio_core_request_on(&s_core);
            if (request & 1U) ranging_radio_core_request_off(&s_core);
        }
        const ranging_radio_state_t before = s_core.state;
        ranging_radio_core_step(&s_core);
        s_state = s_core.state;
        s_stop_failed = s_core.stop_failed;
        s_resume_failed = s_core.resume_failed;
        s_ack = request;
        if (s_core.state != before) {
            ESP_LOGI(TAG, "RADIO_PAUSE state=%s we_stopped=%u stop_failed=%u resume_failed=%u",
                ranging_radio_state_name(s_core.state), s_core.we_stopped ? 1U : 0U, s_core.stop_failed ? 1U : 0U,
                s_core.resume_failed ? 1U : 0U);
        }
        vTaskDelay(pdMS_TO_TICKS(RADIO_PAUSE_POLL_MS));
    }
}

esp_err_t ranging_radio_pause_init(void)
{
    if (s_running) return ESP_OK;
    const ranging_radio_ops_t ops = {op_running, op_stop, op_start, op_now_ms, NULL};
    ranging_radio_core_init(&s_core, &ops, RADIO_PAUSE_GRACE_MS, RADIO_PAUSE_RETRY_MS, RADIO_PAUSE_START_TRIES);
    s_ack = 0U;
    s_request = 0U;
    s_state = RANGING_RADIO_IDLE;
    if (xTaskCreate(radio_pause_task, "radio_pause", RADIO_PAUSE_STACK_BYTES, NULL, RADIO_PAUSE_PRIORITY, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    s_running = true;
    return ESP_OK;
}

void ranging_radio_pause_request_off(void)
{
    unsigned request = s_request;
    while (!(request & 1U) && !atomic_compare_exchange_weak(&s_request, &request, request + 1U)) {}
}

void ranging_radio_pause_request_on(void)
{
    unsigned request = s_request;
    while ((request & 1U) && !atomic_compare_exchange_weak(&s_request, &request, request + 1U)) {}
}

bool ranging_radio_pause_ready(void)
{
    const unsigned request = s_request;
    return s_running && (request & 1U) && s_ack == request && s_state == RANGING_RADIO_OFF &&
        !op_running(NULL) && s_request == request;
}

ranging_radio_state_t ranging_radio_pause_state(void)
{
    if (!s_running) return RANGING_RADIO_IDLE;
    if ((s_request & 1U) && s_ack != s_request) return RANGING_RADIO_PENDING;
    if (s_state == RANGING_RADIO_OFF && op_running(NULL)) return RANGING_RADIO_IDLE;
    return s_state;
}

bool ranging_radio_pause_stop_failed(void)
{
    if (!s_running) return (s_request & 1U) != 0U;
    if ((s_request & 1U) && s_ack != s_request) return false;
    return s_stop_failed || (s_state == RANGING_RADIO_OFF && op_running(NULL));
}

bool ranging_radio_pause_resume_failed(void)
{
    return s_running && s_resume_failed;
}

#include <assert.h>
#include <setjmp.h>
#include "freertos/task.h"
#include "wifi_manager.h"

static jmp_buf tick;
static int64_t now;
static bool running = true, uncertain, refused;
static unsigned starts, stops;
static void (*task)(void *);

int64_t esp_timer_get_time(void) { return now; }
bool wifi_manager_is_running(void) { return running; }
bool wifi_manager_is_radio_state_uncertain(void) { return uncertain; }
esp_err_t wifi_manager_start(void) { ++starts; running = true; return ESP_OK; }
esp_err_t wifi_manager_stop(void)
{
    ++stops;
    if (refused) return ESP_FAIL;
    running = false;
    return ESP_OK;
}
static void vTaskDelay(TickType_t ticks) { assert(ticks > 0); longjmp(tick, 1); }
static int xTaskCreate(void (*fn)(void *), const char *name, unsigned size,
    void *arg, unsigned priority, TaskHandle_t *handle)
{
    assert(name && size && !arg && priority && !handle);
    task = fn;
    return pdPASS;
}

/* Advance the production worker exactly once, stopping at its RTOS sleep. */
#include "../../components/ranging_radio_pause/ranging_radio_pause.c"
static void poll_after(unsigned ms)
{
    now += (int64_t)ms * 1000;
    if (!setjmp(tick)) task(NULL);
}

int main(void)
{
    ranging_radio_pause_request_off();
    assert(!ranging_radio_pause_ready() && ranging_radio_pause_stop_failed());
    assert(ranging_radio_pause_init() == ESP_OK);
    running = false;
    uncertain = true;
    ranging_radio_pause_request_off();
    poll_after(0);
    poll_after(3000);
    assert(!ranging_radio_pause_ready() && ranging_radio_pause_stop_failed() && !stops);
    ranging_radio_pause_request_on();
    running = true;
    uncertain = false;
    refused = true;
    ranging_radio_pause_request_off();
    assert(!ranging_radio_pause_stop_failed());
    poll_after(0);
    poll_after(3000);
    assert(stops == 1 && running && !ranging_radio_pause_ready() && ranging_radio_pause_stop_failed());
    ranging_radio_pause_request_on();
    refused = false;
    ranging_radio_pause_request_off();
    poll_after(0);
    poll_after(3000);
    assert(stops == 2 && !running && ranging_radio_pause_ready());
    ranging_radio_pause_request_on();
    ranging_radio_pause_request_off();
    assert(!ranging_radio_pause_ready());
    poll_after(0);
    assert(starts == 1 && running && !ranging_radio_pause_ready());
    poll_after(3000);
    assert(stops == 3 && !running && ranging_radio_pause_ready());
    ranging_radio_pause_request_on();
    poll_after(0);
    assert(starts == 2 && running && !ranging_radio_pause_ready());
    return 0;
}

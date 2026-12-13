#include "web_server.h"

#include <stdatomic.h>

#include "esp_err.h"
#include "esp_log.h"
#include "localization_job.h"

#include "web_server_internal.h"
#include "web_status_cache_arbitration.h"


static const char *TAG =
    "WEB_PREPARE";

static atomic_bool s_mutation_gate_closed;
static atomic_uint s_mutations_active;

bool web_server_try_begin_mutation(void)
{
    /* Reserve before checking the gate. Shutdown either sees the reservation
     * or the handler sees the closed gate and releases without writing. */
    atomic_fetch_add(&s_mutations_active, 1U);
    if (atomic_load(&s_mutation_gate_closed) || web_server_shutdown_requested()) {
        web_server_end_mutation();
        return false;
    }
    return true;
}

void web_server_end_mutation(void)
{
    atomic_fetch_sub(&s_mutations_active, 1U);
}

void web_server_close_mutation_gate(void)
{
    atomic_store(&s_mutation_gate_closed, true);
    localization_job_close_admission();
}

bool web_server_mutations_pending(void)
{
    return atomic_load(&s_mutations_active) != 0U || localization_job_is_busy();
}


void web_server_defer_status_cache_refresh(void)
{
    web_status_cache_arbitration_set_refresh_enabled(false);
    web_status_json_objects_invalidate();
    ESP_LOGI(TAG, "Status object/session cache refresh deferred until recovery completes");
}


esp_err_t web_server_enable_status_cache_refresh(void)
{
    web_status_cache_arbitration_set_refresh_enabled(true);

    const esp_err_t err =
        web_status_json_objects_request_refresh();
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "Status object/session cache refresh enabled and queued");
    }
    return err;
}


esp_err_t web_server_prepare_webui(void)
{
#if WEB_SERVER_WEBUI_SEED_EMBEDDED
    /*
     * The production React routes are served directly from the firmware image
     * by web_webui_flash_register()/web_webui_flash_send_index(). Mirroring the
     * exact same bundle to SD before Wi-Fi starts adds seconds of boot time,
     * extra FAT traffic and card wear without participating in runtime serving.
     */
    ESP_LOGI(
        TAG,
        "React Web UI is flash-authoritative; SD mirror seed skipped"
    );

    return ESP_OK;
#else
    /*
     * Keep the legacy preparation path available for unusual builds that do
     * not embed the WebUI seed. Normal firmware builds fail closed in CMake if
     * the generated embedded bundle is incomplete.
     */
    ESP_LOGW(
        TAG,
        "Embedded React Web UI unavailable; using legacy SD preparation"
    );

    return web_webui_prepare();
#endif
}

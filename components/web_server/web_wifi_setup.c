#include "web_server_internal.h"

#include "app_config.h"
#include "app_events.h"
#include "wifi_manager.h"

#include "esp_log.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"


static const char *TAG =
    "WEB_WIFI_SETUP";


#define WIFI_SETUP_BODY_SIZE        WEB_WIFI_SETUP_BODY_MAX
#define WIFI_SETUP_SSID_SIZE        33
#define WIFI_SETUP_PASSWORD_SIZE    64
#define WIFI_SETUP_STA_SWITCH_MS    750


static esp_err_t web_wifi_setup_send_shutdown_conflict(
    httpd_req_t *request
)
{
    static const char response[] =
        "Shutdown is in progress; Wi-Fi settings are not being changed.";

    httpd_resp_set_status(
        request,
        "409 Conflict"
    );
    httpd_resp_set_type(
        request,
        "text/plain; charset=utf-8"
    );
    httpd_resp_set_hdr(
        request,
        "Cache-Control",
        "no-store"
    );
    return httpd_resp_send(
        request,
        response,
        HTTPD_RESP_USE_STRLEN
    );
}


esp_err_t web_wifi_setup_send_page(
    httpd_req_t *request
)
{
    if (
        !web_https_onboarding_ca_install_confirmed()
    ) {
        static const char response[] =
            "Install and confirm the GeoLocator Root CA before Wi-Fi setup.";

        httpd_resp_set_status(
            request,
            "302 Found"
        );

        httpd_resp_set_hdr(
            request,
            "Location",
            APP_WIFI_CA_URL
        );

        httpd_resp_set_type(
            request,
            "text/plain; charset=utf-8"
        );

        return httpd_resp_send(
            request,
            response,
            HTTPD_RESP_USE_STRLEN
        );
    }

    return web_wifi_setup_page_send_form(request);
}


static esp_err_t web_wifi_setup_post_handler(
    httpd_req_t *request
)
{
    if (web_server_shutdown_requested()) {
        return web_wifi_setup_send_shutdown_conflict(request);
    }

    if (!web_request_is_same_origin(request)) {
        httpd_resp_send_err(request, HTTPD_403_FORBIDDEN, "Request from another origin");
        return ESP_ERR_INVALID_STATE;
    }

    if (
        !wifi_manager_is_setup_mode()
    ) {
        httpd_resp_send_err(
            request,
            HTTPD_403_FORBIDDEN,
            "Wi-Fi setup is only available in setup mode"
        );

        return ESP_ERR_INVALID_STATE;
    }

    if (
        !web_https_onboarding_ca_install_confirmed()
    ) {
        httpd_resp_send_err(
            request,
            HTTPD_403_FORBIDDEN,
            "Confirm GeoLocator Root CA installation before saving Wi-Fi settings"
        );

        return ESP_ERR_INVALID_STATE;
    }

    char body[WIFI_SETUP_BODY_SIZE];

    esp_err_t err =
        web_wifi_setup_request_read_body(
            request,
            body,
            sizeof(body)
        );

    if (err != ESP_OK) {
        httpd_resp_send_err(
            request,
            HTTPD_400_BAD_REQUEST,
            "Invalid form body"
        );

        return err;
    }

    char ssid[WIFI_SETUP_SSID_SIZE];
    char password[WIFI_SETUP_PASSWORD_SIZE];

    err =
        web_wifi_setup_form_parse(
            body,
            ssid,
            sizeof(ssid),
            password,
            sizeof(password)
        );

    if (err != ESP_OK) {
        httpd_resp_send_err(
            request,
            HTTPD_400_BAD_REQUEST,
            "Invalid Wi-Fi settings"
        );

        return err;
    }

    /* The request may have entered before shutdown and blocked while receiving
     * its body. Credential persistence is authoritative, so re-check the latch
     * immediately before the mutation rather than relying only on entry. */
    if (web_server_shutdown_requested()) {
        return web_wifi_setup_send_shutdown_conflict(request);
    }

    err =
        wifi_manager_save_sta_credentials(
            ssid,
            password
        );

    if (err != ESP_OK) {
        ESP_LOGE(
            TAG,
            "Failed to save Wi-Fi credentials: %s",
            esp_err_to_name(err)
        );

        httpd_resp_send_err(
            request,
            HTTPD_500_INTERNAL_SERVER_ERROR,
            "Failed to save Wi-Fi settings"
        );

        return err;
    }

    err = web_wifi_setup_page_send_saved(request);

    if (err != ESP_OK) {
        return err;
    }

    ESP_LOGI(TAG, "Wi-Fi setup saved");

    (void)app_events_post(
        APP_EVENT_WIFI_CREDENTIALS_SAVED,
        0
    );

    /*
     * httpd_resp_send() has already sent the confirmation page. Keep the
     * SoftAP alive briefly so the phone can render it, then perform the
     * promised APSTA -> STA transition. Credential persistence above belongs
     * to the request admitted before shutdown, but starting a new radio-mode
     * mutation does not. Observe the latch on both sides of the bounded delay.
     */
    if (web_server_shutdown_requested()) {
        ESP_LOGI(TAG, "Skipping saved Wi-Fi transition: shutdown requested");
        return ESP_OK;
    }

    vTaskDelay(
        pdMS_TO_TICKS(WIFI_SETUP_STA_SWITCH_MS)
    );

    if (web_server_shutdown_requested()) {
        ESP_LOGI(TAG, "Skipping saved Wi-Fi transition after delay: shutdown requested");
        return ESP_OK;
    }

    err =
        wifi_manager_connect_saved();

    if (err != ESP_OK) {
        ESP_LOGE(
            TAG,
            "Failed to switch from setup AP to saved STA: %s",
            esp_err_to_name(err)
        );

        /* A failed switch leaves the radio off and the phone with nothing to connect to. Bring the setup access
         * point back; its form says what happened. */
        web_wifi_setup_page_note_switch_failed(true);
        const esp_err_t setup_err = wifi_manager_enter_setup_mode();
        if (setup_err != ESP_OK) {
            ESP_LOGE(TAG, "Failed to return to setup AP: %s", esp_err_to_name(setup_err));
        }

        return ESP_OK;
    }

    web_wifi_setup_page_note_switch_failed(false);

    ESP_LOGI(
        TAG,
        "Setup complete; switched to saved Wi-Fi STA"
    );

    return ESP_OK;
}


esp_err_t web_wifi_setup_register(
    httpd_handle_t server
)
{
    if (server == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    const httpd_uri_t open_uri = {
        .uri = "/setup",
        .method = HTTP_GET,
        .handler = web_wifi_setup_page_open_handler,
        .user_ctx = NULL,
    };

    esp_err_t err =
        web_server_register_uri_handler(
            server,
            &open_uri
        );

    if (err != ESP_OK) {
        return err;
    }

    const httpd_uri_t save_uri = {
        .uri = "/api/wifi/setup",
        .method = HTTP_POST,
        .handler = web_wifi_setup_post_handler,
        .user_ctx = NULL,
    };

    return web_server_register_uri_handler(
        server,
        &save_uri
    );
}

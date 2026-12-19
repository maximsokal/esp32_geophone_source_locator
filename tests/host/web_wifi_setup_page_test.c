/* The setup form says that the last switch to the hotspot failed. */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "web_server_internal.h"
#include "app_events.h"

static const char *s_sent;
esp_err_t httpd_resp_set_type(httpd_req_t *r, const char *t) { (void)r; (void)t; return ESP_OK; }
esp_err_t httpd_resp_set_hdr(httpd_req_t *r, const char *f, const char *v) { (void)r; (void)f; (void)v; return ESP_OK; }
esp_err_t httpd_resp_set_status(httpd_req_t *r, const char *s) { (void)r; (void)s; return ESP_OK; }
esp_err_t httpd_resp_send(httpd_req_t *r, const char *b, ssize_t n) { (void)r; (void)n; s_sent = b; return ESP_OK; }
bool wifi_manager_is_setup_mode(void) { return true; }
bool web_https_onboarding_ca_install_confirmed(void) { return true; }
esp_err_t web_wifi_setup_send_page(httpd_req_t *r) { (void)r; return ESP_OK; }
esp_err_t app_events_post(app_event_type_t id, int32_t value) { (void)id; (void)value; return ESP_OK; }

#include "../../components/web_server/web_wifi_setup_page.c"

int main(void)
{
    httpd_req_t request = {0};
    assert(web_wifi_setup_page_send_form(&request) == ESP_OK);
    assert(strstr(s_sent, "action='/api/wifi/setup'") != NULL && strstr(s_sent, "role=alert") == NULL);
    web_wifi_setup_page_note_switch_failed(true);
    assert(web_wifi_setup_page_send_form(&request) == ESP_OK);
    assert(strstr(s_sent, "action='/api/wifi/setup'") != NULL && strstr(s_sent, "role=alert") != NULL);
    assert(strstr(s_sent, "could not switch") != NULL && strstr(s_sent, "Не вдалося") != NULL);
    assert(strstr(s_sent, "charset=utf-8") != NULL);
    web_wifi_setup_page_note_switch_failed(false);
    assert(web_wifi_setup_page_send_form(&request) == ESP_OK);
    assert(strstr(s_sent, "role=alert") == NULL);
    puts("web wifi setup page tests passed");
    return 0;
}

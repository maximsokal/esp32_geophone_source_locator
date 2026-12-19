/* The CA wizard and the browser verifier: production handlers, fake HTTP server. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "web_server_internal.h"
#include "app_events.h"

/* The embedded certificate: as in the firmware image, "start" and "end" bound one NUL-terminated blob. */
#if defined(_MSC_VER)
#pragma section("ca$a", read)
#pragma section("ca$b", read)
__declspec(allocate("ca$a")) const unsigned char root_ca_crt_start[8] = "CERTIFY";
__declspec(allocate("ca$b")) const unsigned char root_ca_crt_end[8] = "";
#else
__asm__(".section .rodata\n.globl root_ca_crt_start\nroot_ca_crt_start:\n.asciz \"CERTIFY\"\n"
        ".globl root_ca_crt_end\nroot_ca_crt_end:\n.previous\n");
#endif

typedef struct { char uri[32]; int method; esp_err_t (*handler)(httpd_req_t *); } route_t;
static route_t s_routes[16];
static size_t s_route_count;
static const char *s_query, *s_origin, *s_body, *s_sent;
static esp_err_t s_send_result;
static unsigned s_confirm_events, s_forbidden, s_result_events;
static int s_nonce;

esp_err_t web_server_route_tracking_register(const char *uri, int method) { (void)uri; (void)method; return ESP_OK; }
bool power_control_is_shutdown_requested(void) { return false; }
esp_err_t httpd_register_uri_handler(httpd_handle_t server, const httpd_uri_t *uri)
{
    (void)server;
    assert(s_route_count < 16U);
    snprintf(s_routes[s_route_count].uri, sizeof(s_routes[0].uri), "%s", uri->uri);
    s_routes[s_route_count].method = uri->method;
    s_routes[s_route_count++].handler = uri->handler;
    return ESP_OK;
}
esp_err_t app_events_post(app_event_type_t id, int32_t value)
{
    if (id == APP_EVENT_TLS_CA_INSTALL_CONFIRMED) ++s_confirm_events;
    if (id == APP_EVENT_TLS_VERIFY_READY) s_nonce = value;
    if (id == APP_EVENT_TLS_VERIFY_RESULT) ++s_result_events;
    return ESP_OK;
}
uint32_t esp_random(void) { return 0x1234U; }
size_t httpd_req_get_url_query_len(httpd_req_t *r) { (void)r; return s_query == NULL ? 0U : strlen(s_query); }
esp_err_t httpd_req_get_url_query_str(httpd_req_t *r, char *b, size_t n)
{ (void)r; snprintf(b, n, "%s", s_query); return ESP_OK; }
esp_err_t httpd_query_key_value(const char *query, const char *key, char *value, size_t size)
{
    const size_t k = strlen(key);
    if (strncmp(query, key, k) != 0 || query[k] != '=') return ESP_FAIL;
    snprintf(value, size, "%s", query + k + 1U);
    return ESP_OK;
}
static const char *header_value(const char *field)
{ return strcmp(field, "Origin") == 0 ? s_origin : (strcmp(field, "Host") == 0 ? "geolocator.local:443" : NULL); }
size_t httpd_req_get_hdr_value_len(httpd_req_t *r, const char *f)
{ (void)r; return header_value(f) == NULL ? 0U : strlen(header_value(f)); }
esp_err_t httpd_req_get_hdr_value_str(httpd_req_t *r, const char *f, char *v, size_t n)
{
    (void)r;
    if (header_value(f) == NULL || strlen(header_value(f)) >= n) return ESP_FAIL;
    memcpy(v, header_value(f), strlen(header_value(f)) + 1U);
    return ESP_OK;
}
int httpd_req_recv(httpd_req_t *r, char *b, size_t n)
{ (void)r; const size_t len = strlen(s_body); assert(len <= n); memcpy(b, s_body, len); return (int)len; }
esp_err_t httpd_resp_set_type(httpd_req_t *r, const char *t) { (void)r; (void)t; return ESP_OK; }
esp_err_t httpd_resp_set_hdr(httpd_req_t *r, const char *f, const char *v) { (void)r; (void)f; (void)v; return ESP_OK; }
esp_err_t httpd_resp_send(httpd_req_t *r, const char *b, ssize_t n) { (void)r; (void)n; s_sent = b; return s_send_result; }
esp_err_t httpd_resp_send_err(httpd_req_t *r, int status, const char *m)
{ (void)r; (void)m; if (status == HTTPD_403_FORBIDDEN) ++s_forbidden; return ESP_OK; }

static esp_err_t get(const char *uri, int method, const char *query)
{
    httpd_req_t request = {0};
    request.content_len = s_body == NULL ? 0U : strlen(s_body);
    s_query = query;
    for (size_t i = 0U; i < s_route_count; ++i) {
        if (s_routes[i].method == method && strcmp(s_routes[i].uri, uri) == 0) return s_routes[i].handler(&request);
    }
    assert(!"route not registered");
    return ESP_FAIL;
}

static void test_ca_confirmation_needs_a_download(const char *download_uri)
{
    s_route_count = 0U;
    assert(web_https_onboarding_bootstrap_register((httpd_handle_t)1) == ESP_OK);
    assert(web_https_onboarding_ui_bootstrap_register((httpd_handle_t)1) == ESP_OK);
    s_confirm_events = 0U;

    assert(get("/setup/ca", HTTP_GET, "installed=1") == ESP_OK);
    assert(!web_https_onboarding_ca_install_confirmed() && s_confirm_events == 0U);
    assert(strstr(s_sent, "href='/setup/ca-download'") != NULL);   /* the page offers a route that exists */
    assert(strstr(s_sent, "href='/setup/ca.crt'") == NULL);

    s_send_result = ESP_FAIL;                                       /* a broken download does not count */
    (void)get(download_uri, HTTP_GET, NULL);
    s_send_result = ESP_OK;
    assert(get("/setup/ca", HTTP_GET, "installed=1") == ESP_OK);
    assert(!web_https_onboarding_ca_install_confirmed());

    assert(get(download_uri, HTTP_GET, NULL) == ESP_OK);
    assert(get("/setup/ca", HTTP_GET, "installed=1") == ESP_OK);
    assert(web_https_onboarding_ca_install_confirmed() && s_confirm_events == 1U);
}

static void test_verify_report_needs_the_same_origin(void)
{
    s_route_count = 0U;
    assert(web_https_onboarding_secure_register((httpd_handle_t)1) == ESP_OK);
    char query[24];
    snprintf(query, sizeof(query), "t=%08x", (unsigned)s_nonce);
    s_body = "{}";
    s_forbidden = s_result_events = 0U;
    s_origin = "https://evil.example";
    (void)get("/api/setup/verify", HTTP_POST, query);
    assert(s_forbidden == 1U && s_result_events == 0U);
    s_origin = "https://GeoLocator.local:443";
    assert(get("/api/setup/verify", HTTP_POST, query) == ESP_OK);
    assert(s_forbidden == 1U && s_result_events == 1U);
    s_body = NULL;
    s_origin = NULL;
}

int main(void)
{
    test_ca_confirmation_needs_a_download("/setup/ca-download");
    test_ca_confirmation_needs_a_download("/setup/ca.crt");
    test_verify_report_needs_the_same_origin();
    puts("web https onboarding tests passed");
    return 0;
}

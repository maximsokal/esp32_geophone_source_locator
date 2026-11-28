#pragma once

#include <stddef.h>

#include "esp_err.h"

typedef void *httpd_handle_t;
typedef struct {
    size_t content_len;
} httpd_req_t;

typedef enum {
    HTTP_GET = 0,
    HTTP_POST = 1,
} httpd_method_t;

typedef struct {
    const char *uri;
    httpd_method_t method;
    esp_err_t (*handler)(httpd_req_t *request);
    void *user_ctx;
} httpd_uri_t;

#define HTTPD_SOCK_ERR_TIMEOUT (-3)

/* only named by an inline function of web_server_internal.h that this test never calls */
esp_err_t httpd_register_uri_handler(httpd_handle_t server, const httpd_uri_t *uri);

int httpd_req_recv(httpd_req_t *request, char *buffer, size_t length);
esp_err_t httpd_resp_set_status(httpd_req_t *request, const char *status);
esp_err_t httpd_resp_set_hdr(httpd_req_t *request, const char *field, const char *value);
esp_err_t httpd_resp_send(httpd_req_t *request, const char *buffer, int length);

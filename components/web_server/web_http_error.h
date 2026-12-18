#pragma once

#include "esp_http_server.h"

/* httpd_resp_send_err() takes an httpd_err_code_t, not a status number: every number it is given
 * answers 500. Handlers that decide on a number answer through this. */
static inline esp_err_t web_send_error(httpd_req_t *request, int status, const char *message)
{
    const char *line = "500 Internal Server Error";
    switch (status) {
        case 400: line = "400 Bad Request"; break;
        case 404: line = "404 Not Found"; break;
        case 409: line = "409 Conflict"; break;
        case 413: line = "413 Payload Too Large"; break;
        case 422: line = "422 Unprocessable Entity"; break;
        case 503: line = "503 Service Unavailable"; break;
        default: break;
    }
    return httpd_resp_send_custom_err(request, line, message);
}

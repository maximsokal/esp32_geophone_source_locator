#include "web_server_internal.h"

#include <ctype.h>
#include <string.h>

/* Browsers put the page's origin on every cross-site POST, so comparing it with Host stops another site from using
 * the phone to change the device. */
bool web_request_is_same_origin(httpd_req_t *request)
{
    if (httpd_req_get_hdr_value_len(request, "Origin") == 0U) return true;

    char origin[96];
    char host[80];
    if (httpd_req_get_hdr_value_str(request, "Origin", origin, sizeof(origin)) != ESP_OK ||
        httpd_req_get_hdr_value_str(request, "Host", host, sizeof(host)) != ESP_OK) {
        return false;
    }

    const char *authority = strncmp(origin, "http://", 7U) == 0 ? origin + 7
        : strncmp(origin, "https://", 8U) == 0 ? origin + 8 : NULL;
    if (authority == NULL) return false;

    size_t i = 0U;
    while (host[i] != '\0' && tolower((unsigned char)authority[i]) == tolower((unsigned char)host[i])) ++i;
    return host[i] == '\0' && authority[i] == '\0';
}

#pragma once

typedef struct {
    void *host;
    esp_err_t result;
} spi_irq_request_t;

/* Blocking IPC borrows the host until the callback returns. A dispatch
 * failure means the callback did not supply an interrupt allocation result. */
static inline esp_err_t spi_irq_dispatch(uint32_t cpu, esp_ipc_func_t callback, void *host)
{
    spi_irq_request_t request = { .host = host, .result = ESP_FAIL };
    const esp_err_t dispatched = esp_ipc_call_blocking(cpu, callback, &request);
    return dispatched == ESP_OK ? request.result : dispatched;
}

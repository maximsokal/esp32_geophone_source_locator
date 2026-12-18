#include <assert.h>
#include <stdint.h>

typedef int esp_err_t;
typedef void (*esp_ipc_func_t)(void *);
enum { ESP_OK = 0, ESP_FAIL = -1, IPC_ERROR = 11, ALLOC_ERROR = 12 };
static int test_host, dispatch_error, allocation_error, callbacks;

static int esp_ipc_call_blocking(uint32_t cpu, esp_ipc_func_t callback, void *arg)
{
    assert(cpu == 1);
    if (dispatch_error) return dispatch_error;
    callback(arg);
    return ESP_OK;
}

#include "spi_irq_dispatch.h"

static void allocate(void *arg)
{
    spi_irq_request_t *request = arg;
    assert(request->host == &test_host);
    ++callbacks;
    request->result = allocation_error;
}

int main(void)
{
    dispatch_error = IPC_ERROR;
    assert(spi_irq_dispatch(1, allocate, &test_host) == IPC_ERROR);
    assert(callbacks == 0);
    dispatch_error = ESP_OK;
    allocation_error = ALLOC_ERROR;
    assert(spi_irq_dispatch(1, allocate, &test_host) == ALLOC_ERROR);
    assert(callbacks == 1);
    allocation_error = ESP_OK;
    assert(spi_irq_dispatch(1, allocate, &test_host) == ESP_OK);
    assert(callbacks == 2);
    return 0;
}

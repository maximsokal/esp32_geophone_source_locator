/* Emulator-only TLS observations. All server handshakes run on the one
 * HTTPS server task. Allocation callbacks can also run on unrelated tasks. */
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_memory_utils.h"
#include "esp_timer.h"
#include "esp_tls.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <stdatomic.h>

int __real_esp_tls_server_session_create(esp_tls_cfg_server_t *, int, esp_tls_t *);
void __real_esp_tls_server_session_delete(esp_tls_t *);
void *__real_esp_mbedtls_mem_calloc(size_t, size_t);

typedef struct {
    unsigned free, largest, dma, block;
} reading_t;

static struct { esp_tls_t *tls; unsigned id; } sessions[3];
static unsigned sequence, lost, calls, largest_internal, largest_external;
static _Atomic(TaskHandle_t) observing;
static atomic_uint failures, failed_size, failed_caps;
static reading_t low;

static void failed(size_t size, uint32_t caps, const char *function)
{
    (void)function;
    atomic_store(&failed_size, size);
    atomic_store(&failed_caps, caps);
    atomic_fetch_add(&failures, 1U);
}

static reading_t read_heap(void)
{
    const uint32_t ram = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
    const uint32_t dma = MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA;
    return (reading_t){heap_caps_get_free_size(ram), heap_caps_get_largest_free_block(ram),
                       heap_caps_get_free_size(dma), heap_caps_get_largest_free_block(dma)};
}

static void sample(reading_t r)
{
    if (r.free < low.free) low.free = r.free;
    if (r.largest < low.largest) low.largest = r.largest;
    if (r.dma < low.dma) low.dma = r.dma;
    if (r.block < low.block) low.block = r.block;
}

void *__wrap_esp_mbedtls_mem_calloc(size_t n, size_t size)
{
    const TaskHandle_t task = atomic_load(&observing);
    void *p = NULL;
#ifdef WEB_TLS_TRIAL
    /* Compare the measured large internal crypto allocations only. Use
     * ordinary calloc on failure, leaving DMA and small MPI objects alone. */
    if (task && task == xTaskGetCurrentTaskHandle() && size && n <= 2048U / size &&
        n * size >= 1024U) {
        p = heap_caps_calloc(n, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
#endif
    if (!p) p = __real_esp_mbedtls_mem_calloc(n, size);
    if (task && task == xTaskGetCurrentTaskHandle()) {
        ++calls;
        if (p) {
            unsigned *max = esp_ptr_internal(p) ? &largest_internal : &largest_external;
            if (n * size > *max) *max = n * size;
        }
        if (!p || n * size >= 512U || (calls % 32U) == 0U) sample(read_heap());
    }
    return p;
}

int __wrap_esp_tls_server_session_create(esp_tls_cfg_server_t *cfg, int fd, esp_tls_t *tls)
{
    if (!sequence) ESP_ERROR_CHECK(heap_caps_register_failed_alloc_callback(failed));
    const unsigned id = ++sequence;
    unsigned live = 0;
    for (unsigned i = 0; i < 3; ++i) live += sessions[i].tls != NULL;
    for (unsigned i = 0; i < 3; ++i) {
        if (!sessions[i].tls) {
            sessions[i].tls = tls;
            sessions[i].id = id;
            break;
        }
    }
    const bool emit = id <= 32U || (id & (id - 1U)) == 0U;
    if (live == 3U || !emit) ++lost;
    const unsigned start_failures = atomic_load(&failures);
    calls = largest_internal = largest_external = 0U;
    const reading_t before = read_heap();
    low = before;
    const int64_t begin = esp_timer_get_time();
    atomic_store(&observing, xTaskGetCurrentTaskHandle());
    const int rc = __real_esp_tls_server_session_create(cfg, fd, tls);
    atomic_store(&observing, NULL);
    const int64_t elapsed = esp_timer_get_time() - begin;
    const reading_t after = read_heap();
    sample(after);
    const unsigned count = atomic_load(&failures) - start_failures;
    if (emit) {
        ESP_LOGI("TLS_PROBE", "id=%u active=%u rc=%d us=%lld before=%u/%u/%u/%u sampled=%u/%u/%u/%u after=%u/%u/%u/%u alloc=%u max=%u/%u oom=%u last=%u/%x lost=%u",
                 id, live, rc, (long long)elapsed, before.free, before.largest, before.dma, before.block,
                 low.free, low.largest, low.dma, low.block, after.free, after.largest, after.dma, after.block,
                 calls, largest_internal, largest_external, count, count ? atomic_load(&failed_size) : 0U,
                 count ? atomic_load(&failed_caps) : 0U, lost);
    }
    return rc;
}

void __wrap_esp_tls_server_session_delete(esp_tls_t *tls)
{
    unsigned id = 0;
    for (unsigned i = 0; i < 3; ++i) {
        if (sessions[i].tls == tls) {
            id = sessions[i].id;
            sessions[i].tls = NULL;
            break;
        }
    }
    __real_esp_tls_server_session_delete(tls);
    if (id && (id <= 32U || (id & (id - 1U)) == 0U)) {
        const reading_t end = read_heap();
        ESP_LOGI("TLS_PROBE", "id=%u closed=%u/%u/%u/%u", id, end.free, end.largest, end.dma, end.block);
    }
}

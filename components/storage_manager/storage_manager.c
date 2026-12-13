#include "storage_manager.h"

#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <sys/stat.h>

#ifdef ESP_PLATFORM
#include "sdkconfig.h"
#endif
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "spi_bus.h"
#include "spi_bus_timing_log.h"
#include "storage_manager_internal.h"
#include "storage_manager_slow_op_policy.h"
#if CONFIG_PB2_REMOTE_STORAGE
#include <stdatomic.h>
#include "pb2_remote_fs.h"
#endif


#ifndef S_ISDIR
#define S_ISDIR(mode) (((mode) & _S_IFMT) == _S_IFDIR)
#endif


static const char *TAG =
    "STORAGE_MANAGER";


/*
 * FatFs/SDSPI sometimes has to allocate a temporary 512-byte DMA-capable
 * sector buffer when its destination is not DMA-capable. Runtime TLS, Wi-Fi
 * and LVGL can otherwise fragment the internal DMA heap until that tiny
 * allocation fails with sdmmc_read_sectors: not enough mem.
 *
 * Keep one small contiguous DMA block parked while SD is idle. The outermost
 * storage operation releases it only after TFT/LVGL has been quiesced, giving
 * SDSPI a deterministic contiguous block to use. It is reacquired before the
 * display is allowed to resume.
 */
#define STORAGE_MANAGER_DMA_RESERVE_BYTES  1536U
#define STORAGE_MANAGER_DMA_REQUIRED_BYTES  512U

/*
 * Longest wait for another task's storage operation before this one fails
 * with ESP_ERR_TIMEOUT. Legitimate operations are bounded (bulk work is
 * admitted in windows), so a holder stuck for this long is a fault; the
 * caller gets an error it already handles instead of blocking for ever.
 */
#define STORAGE_MANAGER_OPERATION_WAIT_MS  30000U

/*
 * Attempts to quiesce the display for an outermost operation, with the mutex released between attempts. Each attempt
 * waits up to the display guard's own bound (250 ms), so a display that never lets go fails the operation after about
 * two seconds instead of freezing every task that needs storage.
 */
#define STORAGE_MANAGER_QUIESCE_ATTEMPTS  8U
#define STORAGE_MANAGER_QUIESCE_BACKOFF_MS  25U


static SemaphoreHandle_t s_operation_mutex =
    NULL;


#if CONFIG_PB2_REMOTE_STORAGE
static atomic_bool s_ready;
static atomic_uint s_remote_generation;
static _Atomic(TaskHandle_t) s_remote_restore_task;
#else
static bool s_ready;
#endif

static unsigned s_operation_depth =
    0U;

#if !CONFIG_PB2_REMOTE_STORAGE
static void *s_dma_reserve =
    NULL;

static int64_t s_outer_operation_started_us =
    0;

static int64_t s_outer_mutex_wait_us =
    0;

static int64_t s_outer_tft_quiesce_us =
    0;

/* Concurrent callers may occasionally duplicate or suppress a diagnostic;
 * each fixed-size scalar slot remains valid without a lock or heap storage. */
static storage_manager_slow_op_state_t s_slow_op_state;

/* Same policy as STORAGE_SPI_TIMING (spi_bus_timing_log.h); guarded by s_operation_mutex. */
static app_spi_bus_timing_log_t s_timing_log;
/* True while the outermost operation in progress prints its begin/end lines. */
static bool s_outer_operation_logged;


enum
{
    STORAGE_MANAGER_SLOW_OP_SOURCE_BEGIN_FAILED = 0U,
    STORAGE_MANAGER_SLOW_OP_SOURCE_END = 1U
};


static void storage_manager_log_slow_op(
    size_t source_id,
    const char *operation,
    int64_t elapsed_us
)
{
    const uint32_t elapsed_ms =
        storage_manager_slow_op_elapsed_ms(elapsed_us);
    const int64_t now_us = esp_timer_get_time();
    const uint32_t now_ms = now_us > 0
        ? (uint32_t)(now_us / 1000LL)
        : 0U;

    if (
        storage_manager_slow_op_should_warn(
            &s_slow_op_state,
            source_id,
            now_ms,
            elapsed_ms
        )
    ) {
        ESP_LOGW(
            TAG,
            "STORAGE_SLOW op=%s elapsed_ms=%u",
            operation,
            (unsigned)elapsed_ms
        );
    }
}


static void storage_manager_log_dma_headroom(
    const char *stage,
    bool force
)
{
    const size_t free_dma =
        heap_caps_get_free_size(MALLOC_CAP_DMA);

    const size_t largest_dma =
        heap_caps_get_largest_free_block(MALLOC_CAP_DMA);

    /* Below two sector buffers the next SD command may fail: always say so.
     * Merely tight headroom is reported with the operations that are printed
     * anyway, not on every operation. */
    if (
        !force &&
        (largest_dma >= 2048U ||
         (largest_dma >= 2U * STORAGE_MANAGER_DMA_REQUIRED_BYTES &&
          !s_outer_operation_logged))
    ) {
        return;
    }

    ESP_LOGI(
        TAG,
        "DMA_HEADROOM %s free=%u largest=%u reserve=%s depth=%u",
        stage,
        (unsigned)free_dma,
        (unsigned)largest_dma,
        s_dma_reserve != NULL ? "held" : "released",
        s_operation_depth
    );
}


static void storage_manager_dma_reserve_acquire(void)
{
    if (s_dma_reserve != NULL) {
        return;
    }

    s_dma_reserve =
        heap_caps_malloc(
            STORAGE_MANAGER_DMA_RESERVE_BYTES,
            MALLOC_CAP_DMA
        );

    if (s_dma_reserve == NULL) {
        storage_manager_log_dma_headroom(
            "reserve-allocation-failed",
            true
        );
    }
}


static void storage_manager_dma_reserve_release(void)
{
    if (s_dma_reserve == NULL) {
        return;
    }

    heap_caps_free(s_dma_reserve);
    s_dma_reserve = NULL;
}
#endif


static void storage_manager_log_boot_timing(
    const char *stage,
    uint32_t started_ms
)
{
    ESP_LOGI(
        TAG,
        "BOOT_TIMING: %s=%u ms",
        stage,
        (unsigned)(
            esp_log_timestamp() -
            started_ms
        )
    );
}


static esp_err_t storage_manager_create_mutex(void)
{
    if (s_operation_mutex != NULL) {
        return ESP_OK;
    }

    s_operation_mutex =
        xSemaphoreCreateRecursiveMutex();

    if (s_operation_mutex == NULL) {
        ESP_LOGE(
            TAG,
            "Failed to create storage operation mutex"
        );

        return ESP_ERR_NO_MEM;
    }

    return ESP_OK;
}


esp_err_t storage_manager_init(void)
{
    esp_err_t err =
        storage_bulk_admission_initialize();

    if (err != ESP_OK) {
        return err;
    }

    err =
        storage_manager_create_mutex();

    if (err != ESP_OK) {
        return err;
    }

    xSemaphoreTakeRecursive(
        s_operation_mutex,
        portMAX_DELAY
    );

    if (s_ready) {
        xSemaphoreGiveRecursive(
            s_operation_mutex
        );

        return ESP_OK;
    }

#if CONFIG_PB2_REMOTE_STORAGE
    if (!pb2_remote_fs_available()) {
        xSemaphoreGiveRecursive(s_operation_mutex);
        return ESP_ERR_INVALID_STATE;
    }
#else
    err =
        app_spi_bus_sd_operation_begin();

    if (err != ESP_OK) {
        xSemaphoreGiveRecursive(
            s_operation_mutex
        );

        return err;
    }
#endif

    struct stat mount_info;

    uint32_t stage_started_ms =
        esp_log_timestamp();

    const bool mount_available =
        stat(
            STORAGE_MANAGER_MOUNT_POINT,
            &mount_info
        ) == 0 &&
        S_ISDIR(
            mount_info.st_mode
        );

    storage_manager_log_boot_timing(
        "mount_point_stat",
        stage_started_ms
    );

    if (!mount_available) {
#if !CONFIG_PB2_REMOTE_STORAGE
        app_spi_bus_sd_operation_end();
#endif

        xSemaphoreGiveRecursive(
            s_operation_mutex
        );

        ESP_LOGE(
            TAG,
            "SD mount point is not available"
        );

        return ESP_ERR_INVALID_STATE;
    }

    stage_started_ms =
        esp_log_timestamp();

    err =
        storage_manager_ensure_directory_locked(
            STORAGE_MANAGER_ROOT_PATH
        );

    storage_manager_log_boot_timing(
        "ensure_root_directory",
        stage_started_ms
    );

    if (err == ESP_OK) {
        stage_started_ms =
            esp_log_timestamp();

        err =
            storage_manager_ensure_directory_locked(
                STORAGE_MANAGER_OBJECTS_PATH
            );

        storage_manager_log_boot_timing(
            "ensure_objects_directory",
            stage_started_ms
        );
    }

    s_ready =
        err == ESP_OK;

#if !CONFIG_PB2_REMOTE_STORAGE
    if (s_ready) {
        storage_manager_dma_reserve_acquire();
        storage_manager_log_dma_headroom(
            "initialized",
            false
        );
    }

    app_spi_bus_sd_operation_end();
#endif

    xSemaphoreGiveRecursive(
        s_operation_mutex
    );

    if (err != ESP_OK) {
        ESP_LOGE(
            TAG,
            "Failed to initialize storage layout"
        );

        return err;
    }

    ESP_LOGI(
        TAG,
        "Storage ready: %s",
        STORAGE_MANAGER_ROOT_PATH
    );

    return ESP_OK;
}


esp_err_t storage_manager_shutdown(void)
{
#if CONFIG_PB2_REMOTE_STORAGE
    atomic_store(&s_remote_generation, 0U);
#endif
    if (s_operation_mutex == NULL) {
        return ESP_OK;
    }

    /*
     * The same recursive mutex is the high-level operation guard.
     * Shutdown therefore waits for any active storage operation.
     */
    xSemaphoreTakeRecursive(
        s_operation_mutex,
        portMAX_DELAY
    );

    s_ready =
        false;

    s_operation_depth =
        0U;

#if !CONFIG_PB2_REMOTE_STORAGE
    storage_manager_dma_reserve_release();
#endif

    xSemaphoreGiveRecursive(
        s_operation_mutex
    );

    ESP_LOGI(
        TAG,
        "Storage manager stopped"
    );

    return ESP_OK;
}


#if CONFIG_PB2_REMOTE_STORAGE
void storage_manager_begin_remote_restore(void)
{
    atomic_store(&s_remote_generation, 0U);
    atomic_store(&s_remote_restore_task, xTaskGetCurrentTaskHandle());
}

void storage_manager_end_remote_restore(void)
{
    atomic_store(&s_remote_restore_task, NULL);
}

void storage_manager_publish_remote(uint32_t generation)
{
    atomic_store(&s_remote_generation, generation);
}
#endif

bool storage_manager_is_ready(void)
{
#if CONFIG_PB2_REMOTE_STORAGE
    const uint32_t generation = atomic_load(&s_remote_generation);
    return atomic_load(&s_ready) && generation != 0U && generation == pb2_remote_fs_generation();
#else
    if (s_operation_mutex == NULL) {
        return false;
    }

    xSemaphoreTakeRecursive(
        s_operation_mutex,
        portMAX_DELAY
    );

    bool ready =
        s_ready;

    xSemaphoreGiveRecursive(
        s_operation_mutex
    );

    return ready;
#endif
}


esp_err_t storage_manager_operation_begin(void)
{
    if (s_operation_mutex == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

#if CONFIG_PB2_REMOTE_STORAGE
    if (xSemaphoreTakeRecursive(s_operation_mutex, pdMS_TO_TICKS(STORAGE_MANAGER_OPERATION_WAIT_MS)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    const bool restore_task = atomic_load(&s_remote_restore_task) == xTaskGetCurrentTaskHandle();
    if (!s_ready || !pb2_remote_fs_available() || (!restore_task && !storage_manager_is_ready())) {
        xSemaphoreGiveRecursive(s_operation_mutex);
        return ESP_ERR_INVALID_STATE;
    }
    ++s_operation_depth;
    return ESP_OK;
#else
    const int64_t operation_started_us =
        esp_timer_get_time();

    bool outermost = false;
    esp_err_t err = ESP_OK;
    int64_t mutex_wait_us = 0;

    /*
     * The display quiesce waits for the LVGL lock, and the LVGL side can in turn wait for a task that is itself waiting
     * for this mutex. Holding the mutex through an unbounded wait for the LVGL lock turns that into a deadlock (board
     * log 2026-11-15 19:28: calculation frozen at 0 %). The wait is bounded; on a timeout the mutex is released so the
     * other side can finish, and the operation tries again.
     */
    for (unsigned attempt = 1U;; ++attempt) {
    /* A holder that never finishes must fail this operation, not hang its task for good. */
    if (xSemaphoreTakeRecursive(
            s_operation_mutex,
            pdMS_TO_TICKS(STORAGE_MANAGER_OPERATION_WAIT_MS)
        ) != pdTRUE) {
        ESP_LOGE(
            TAG,
            "STORAGE_OP_TIMING stage=begin-failed mutex_wait_us=%lld tft_quiesce_us=0 depth=0 result=%d elapsed_us=%lld",
            (long long)(esp_timer_get_time() - operation_started_us),
            (int)ESP_ERR_TIMEOUT,
            (long long)(esp_timer_get_time() - operation_started_us)
        );
        return ESP_ERR_TIMEOUT;
    }

    mutex_wait_us =
        esp_timer_get_time() - operation_started_us;
    outermost = s_operation_depth == 0U;

    if (outermost) {
        s_outer_operation_started_us = operation_started_us;
        s_outer_mutex_wait_us = mutex_wait_us;
    }

    if (!s_ready) {
        s_outer_operation_started_us = 0;
        s_outer_mutex_wait_us = 0;
        s_outer_tft_quiesce_us = 0;
        xSemaphoreGiveRecursive(
            s_operation_mutex
        );

        return ESP_ERR_INVALID_STATE;
    }

    err = ESP_OK;
    if (outermost) {
        const int64_t quiesce_started_us =
            esp_timer_get_time();
        err = app_spi_bus_sd_operation_begin();
        s_outer_tft_quiesce_us =
            esp_timer_get_time() - quiesce_started_us;

        if (err == ESP_ERR_TIMEOUT && attempt < STORAGE_MANAGER_QUIESCE_ATTEMPTS) {
            s_outer_operation_started_us = 0;
            xSemaphoreGiveRecursive(s_operation_mutex);
            vTaskDelay(pdMS_TO_TICKS(STORAGE_MANAGER_QUIESCE_BACKOFF_MS));
            continue;
        }

        if (err != ESP_OK) {
            const int64_t elapsed_us =
                esp_timer_get_time() - operation_started_us;
            const int64_t logged_mutex_wait_us =
                s_outer_mutex_wait_us;
            const int64_t logged_tft_quiesce_us =
                s_outer_tft_quiesce_us;
            const unsigned logged_depth =
                s_operation_depth;
            s_outer_operation_started_us = 0;
            (void)app_spi_bus_timing_begin(
                &s_timing_log, esp_timer_get_time(),
                logged_mutex_wait_us, logged_tft_quiesce_us, true);
            xSemaphoreGiveRecursive(
                s_operation_mutex
            );

            storage_manager_log_slow_op(
                STORAGE_MANAGER_SLOW_OP_SOURCE_BEGIN_FAILED,
                "begin-failed",
                elapsed_us
            );
            ESP_LOGI(
                TAG,
                "STORAGE_OP_TIMING stage=begin-failed mutex_wait_us=%lld tft_quiesce_us=%lld depth=%u result=%d elapsed_us=%lld",
                (long long)logged_mutex_wait_us,
                (long long)logged_tft_quiesce_us,
                logged_depth,
                (int)err,
                (long long)elapsed_us
            );
            return err;
        }
    }
    break;
    }

    if (outermost) {
        storage_manager_dma_reserve_release();

        const size_t largest_dma =
            heap_caps_get_largest_free_block(
                MALLOC_CAP_DMA
            );

        if (largest_dma < STORAGE_MANAGER_DMA_REQUIRED_BYTES) {
            storage_manager_log_dma_headroom(
                "sd-operation-no-sector-buffer",
                true
            );

            storage_manager_dma_reserve_acquire();
            app_spi_bus_sd_operation_end();
            const int64_t elapsed_us =
                esp_timer_get_time() - operation_started_us;
            const int64_t logged_mutex_wait_us =
                s_outer_mutex_wait_us;
            const int64_t logged_tft_quiesce_us =
                s_outer_tft_quiesce_us;
            const unsigned logged_depth =
                s_operation_depth;
            s_outer_operation_started_us = 0;
            (void)app_spi_bus_timing_begin(
                &s_timing_log, esp_timer_get_time(),
                logged_mutex_wait_us, logged_tft_quiesce_us, true);
            xSemaphoreGiveRecursive(s_operation_mutex);
            storage_manager_log_slow_op(
                STORAGE_MANAGER_SLOW_OP_SOURCE_BEGIN_FAILED,
                "begin-failed",
                elapsed_us
            );
            ESP_LOGI(
                TAG,
                "STORAGE_OP_TIMING stage=begin-failed mutex_wait_us=%lld tft_quiesce_us=%lld depth=%u result=%d elapsed_us=%lld",
                (long long)logged_mutex_wait_us,
                (long long)logged_tft_quiesce_us,
                logged_depth,
                (int)ESP_ERR_NO_MEM,
                (long long)elapsed_us
            );
            return ESP_ERR_NO_MEM;
        }

        s_outer_operation_logged = app_spi_bus_timing_begin(
            &s_timing_log, esp_timer_get_time(),
            s_outer_mutex_wait_us, s_outer_tft_quiesce_us, false);

        storage_manager_log_dma_headroom(
            "sd-operation-begin",
            false
        );
    }

    s_operation_depth++;

    if (outermost && s_outer_operation_logged) {
        ESP_LOGI(
            TAG,
            "STORAGE_OP_TIMING stage=begin mutex_wait_us=%lld tft_quiesce_us=%lld depth=%u elapsed_us=%lld",
            (long long)s_outer_mutex_wait_us,
            (long long)s_outer_tft_quiesce_us,
            s_operation_depth,
            (long long)(esp_timer_get_time() - operation_started_us)
        );
    }

    return ESP_OK;
#endif
}


#if !CONFIG_PB2_REMOTE_STORAGE
static bool storage_manager_is_web_status_cache_task(const char *name)
{
    static const char web_status_prefix[] = "web_status_cach";

    if (name == NULL) {
        return false;
    }

    return strncmp(
        name,
        web_status_prefix,
        sizeof(web_status_prefix) - 1U
    ) == 0;
}


static void storage_manager_log_owner_priority_before_release(
    int64_t elapsed_us
)
{
#if configUSE_TRACE_FACILITY == 1
    TaskStatus_t status = {0};
    vTaskGetInfo(
        NULL,
        &status,
        pdFALSE,
        eInvalid
    );

    const bool inherited =
        status.uxCurrentPriority > status.uxBasePriority;
    const bool web_status_cache =
        storage_manager_is_web_status_cache_task(status.pcTaskName);

    if (!inherited && !web_status_cache) {
        return;
    }

    ESP_LOGI(
        TAG,
        "STORAGE_PRIORITY stage=pre-release owner=%s priority_current=%u priority_base=%u inherited=%u elapsed_us=%lld",
        status.pcTaskName != NULL ? status.pcTaskName : "?",
        (unsigned)status.uxCurrentPriority,
        (unsigned)status.uxBasePriority,
        inherited ? 1U : 0U,
        (long long)elapsed_us
    );
#else
    (void)elapsed_us;
#endif
}
#endif


void storage_manager_operation_end(void)
{
    if (s_operation_mutex == NULL) {
        return;
    }

    /* An unmatched end cannot release an SPI operation it never acquired. */
    if (s_operation_depth == 0U) {
        return;
    }

#if CONFIG_PB2_REMOTE_STORAGE
    s_operation_depth--;
    xSemaphoreGiveRecursive(s_operation_mutex);
#else
    const bool outermost = s_operation_depth == 1U;
    s_operation_depth--;

    if (outermost) {
        storage_manager_dma_reserve_acquire();
        storage_manager_log_dma_headroom(
            "sd-operation-end",
            false
        );

        const int64_t resume_started_us =
            esp_timer_get_time();
        app_spi_bus_sd_operation_end();
        const int64_t resume_us =
            esp_timer_get_time() - resume_started_us;
        const int64_t elapsed_us =
            esp_timer_get_time() - s_outer_operation_started_us;
        const int64_t logged_mutex_wait_us =
            s_outer_mutex_wait_us;
        const unsigned logged_depth =
            s_operation_depth;
        bool summary_due = false;
        app_spi_bus_timing_summary_t summary = {0};
        const bool log_end = app_spi_bus_timing_end(
            &s_timing_log, esp_timer_get_time(), resume_us, elapsed_us,
            &summary_due, &summary);
        s_outer_operation_logged = false;

        storage_manager_log_owner_priority_before_release(
            elapsed_us
        );

        s_outer_operation_started_us = 0;
        xSemaphoreGiveRecursive(
            s_operation_mutex
        );

        storage_manager_log_slow_op(
            STORAGE_MANAGER_SLOW_OP_SOURCE_END,
            "end",
            elapsed_us
        );
        if (log_end) {
            ESP_LOGI(
                TAG,
                "STORAGE_OP_TIMING stage=end mutex_wait_us=%lld tft_resume_us=%lld depth=%u elapsed_us=%lld",
                (long long)logged_mutex_wait_us,
                (long long)resume_us,
                logged_depth,
                (long long)elapsed_us
            );
        }
        if (summary_due) {
            ESP_LOGI(
                TAG,
                "STORAGE_OP_SUMMARY ops=%u failed=%u window_ms=%lld max_mutex_wait_us=%lld max_tft_quiesce_us=%lld max_tft_resume_us=%lld max_elapsed_us=%lld",
                (unsigned)summary.operations,
                (unsigned)summary.failures,
                (long long)(summary.window_us / 1000LL),
                (long long)summary.max_mutex_wait_us,
                (long long)summary.max_quiesce_us,
                (long long)summary.max_resume_us,
                (long long)summary.max_elapsed_us
            );
        }
        return;
    }

    xSemaphoreGiveRecursive(
        s_operation_mutex
    );
#endif
}

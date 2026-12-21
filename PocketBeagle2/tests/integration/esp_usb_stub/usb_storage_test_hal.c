#include "usb_storage_test_hal.h"

#include <stdio.h>
#include <errno.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "ad7606_driver.h"
#include "pb2_protocol.h"
#include "pb2_storage_wire.h"
#include "driver/usb_serial_jtag.h"
#include "esp_heap_caps.h"
#include "esp_random.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "seismic_acquisition.h"
#include "seismic_buffer.h"

// Initialization and clock reads must also run in NDEBUG test builds.
#define HAL_CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #expr); \
    abort(); \
} } while (0)

struct host_sem {
    pthread_mutex_t lock;
    pthread_cond_t changed;
    bool available;
};

static SemaphoreHandle_t create_sem(bool available)
{
    SemaphoreHandle_t sem = calloc(1U, sizeof(*sem));
    HAL_CHECK(sem != NULL);
    HAL_CHECK(pthread_mutex_init(&sem->lock, NULL) == 0);
    HAL_CHECK(pthread_cond_init(&sem->changed, NULL) == 0);
    sem->available = available;
    return sem;
}

SemaphoreHandle_t xSemaphoreCreateMutex(void) { return create_sem(true); }
SemaphoreHandle_t xSemaphoreCreateBinary(void) { return create_sem(false); }

BaseType_t xSemaphoreTake(SemaphoreHandle_t sem, TickType_t wait)
{
    struct timespec deadline;
    HAL_CHECK(clock_gettime(CLOCK_REALTIME, &deadline) == 0);
    deadline.tv_sec += wait / 1000U;
    deadline.tv_nsec += (long)(wait % 1000U) * 1000000L;
    if (deadline.tv_nsec >= 1000000000L) {
        ++deadline.tv_sec;
        deadline.tv_nsec -= 1000000000L;
    }
    pthread_mutex_lock(&sem->lock);
    while (!sem->available && wait != 0U) {
        const int err = wait == portMAX_DELAY ? pthread_cond_wait(&sem->changed, &sem->lock)
                                             : pthread_cond_timedwait(&sem->changed, &sem->lock, &deadline);
        if (err == ETIMEDOUT) break;
        HAL_CHECK(err == 0);
    }
    const bool taken = sem->available;
    sem->available = false;
    pthread_mutex_unlock(&sem->lock);
    return taken ? pdTRUE : pdFALSE;
}

BaseType_t xSemaphoreGive(SemaphoreHandle_t sem)
{
    pthread_mutex_lock(&sem->lock);
    sem->available = true;
    pthread_cond_signal(&sem->changed);
    pthread_mutex_unlock(&sem->lock);
    return pdTRUE;
}

void vSemaphoreDelete(SemaphoreHandle_t sem)
{
    pthread_cond_destroy(&sem->changed);
    pthread_mutex_destroy(&sem->lock);
    free(sem);
}

TickType_t xTaskGetTickCount(void)
{
    struct timespec now;
    HAL_CHECK(clock_gettime(CLOCK_MONOTONIC, &now) == 0);
    return (TickType_t)(now.tv_sec * 1000U + now.tv_nsec / 1000000L);
}

uint32_t esp_random(void)
{
    static _Atomic uint32_t value = 23456;
    return atomic_fetch_add(&value, 1U);
}

void *heap_caps_calloc(size_t count, size_t size, unsigned capabilities)
{
    (void)capabilities;
    return calloc(count, size);
}

static pthread_mutex_t usb_lock = PTHREAD_MUTEX_INITIALIZER;
static int usb_fd = -1;
static bool drop_tx, drop_rx, hold_info_ack;
static uint8_t info_ack_frame[128];
static size_t info_ack_size;
static const esp_vfs_fs_ops_t *vfs;

void test_usb_attach(int fd)
{
    pthread_mutex_lock(&usb_lock);
    if (usb_fd >= 0) close(usb_fd);
    usb_fd = fd;
    pthread_mutex_unlock(&usb_lock);
}

void test_usb_drop(bool tx, bool rx)
{
    pthread_mutex_lock(&usb_lock);
    drop_tx = tx;
    drop_rx = rx;
    pthread_mutex_unlock(&usb_lock);
}

esp_err_t usb_serial_jtag_driver_install(usb_serial_jtag_driver_config_t *config)
{
    (void)config;
    return ESP_OK;
}

esp_err_t usb_serial_jtag_driver_uninstall(void) { return ESP_OK; }

bool usb_serial_jtag_is_connected(void)
{
    pthread_mutex_lock(&usb_lock);
    const bool connected = usb_fd >= 0;
    pthread_mutex_unlock(&usb_lock);
    return connected;
}

void test_usb_hold_info_ack(bool hold)
{
    pthread_mutex_lock(&usb_lock);
    hold_info_ack = hold;
    pthread_mutex_unlock(&usb_lock);
}

size_t test_usb_last_info_ack(void *data, size_t size)
{
    pthread_mutex_lock(&usb_lock);
    const size_t bytes = info_ack_size <= size ? info_ack_size : 0U;
    memcpy(data, info_ack_frame, bytes);
    pthread_mutex_unlock(&usb_lock);
    return bytes;
}

bool test_usb_inject(const void *data, size_t size)
{
    pthread_mutex_lock(&usb_lock);
    const bool sent = usb_fd >= 0 && write(usb_fd, data, size) == (ssize_t)size;
    pthread_mutex_unlock(&usb_lock);
    return sent;
}

static atomic_uint read_requests;
static atomic_bool dropped_mkdir;
bool test_usb_dropped_mkdir(void) { return atomic_load(&dropped_mkdir); }
unsigned test_usb_read_requests(void) { return atomic_load(&read_requests); }

static bool capture_info_ack(const void *data, size_t size)
{
    uint8_t decoded[sizeof(info_ack_frame)];
    size_t bytes;
    pb2_frame_header_t header;
    const uint8_t *payload;
    pb2_ack_payload_t ack;
    if (size < 2U || size > sizeof(info_ack_frame) ||
        pb2_cobs_decode(data, size - 1U, decoded, sizeof(decoded), &bytes) != PB2_PROTO_OK ||
        pb2_frame_decode(decoded, bytes, &header, &payload) != PB2_PROTO_OK) return false;
    if (header.msg_type == PB2_MSG_FILE_REQUEST && header.payload_len >= PB2_FS_HEADER_BYTES &&
        payload[0] == PB2_FS_READ) atomic_fetch_add(&read_requests, 1);
    if (drop_tx && usb_fd >= 0 && header.msg_type == PB2_MSG_FILE_REQUEST &&
        header.payload_len >= PB2_FS_HEADER_BYTES && payload[0] == PB2_FS_MKDIR &&
        (header.flags & PB2_FILE_FLAG_PEER_EPOCH) && !(header.flags & PB2_FILE_FLAG_RECEIPT_ONLY))
        atomic_store(&dropped_mkdir, true);
    if (header.msg_type != PB2_MSG_ACK ||
        pb2_decode_ack(payload, header.payload_len, &ack) != PB2_PROTO_OK ||
        ack.acked_msg_type != PB2_MSG_FILE_RESPONSE) return false;
    memcpy(info_ack_frame, data, size);
    info_ack_size = size;
    return hold_info_ack;
}

int usb_serial_jtag_write_bytes(const void *data, size_t size, TickType_t wait)
{
    (void)wait;
    pthread_mutex_lock(&usb_lock);
    const bool drop = capture_info_ack(data, size) || drop_tx;
    const int count = usb_fd < 0 ? 0 : drop ? (int)size : (int)write(usb_fd, data, size);
    pthread_mutex_unlock(&usb_lock);
    return count > 0 ? count : 0;
}

int usb_serial_jtag_read_bytes(void *data, size_t size, TickType_t wait)
{
    (void)wait;
    pthread_mutex_lock(&usb_lock);
    const int count = usb_fd < 0 ? 0 : (int)read(usb_fd, data, size);
    const bool dropped = drop_rx;
    pthread_mutex_unlock(&usb_lock);
    return count > 0 && !dropped ? count : 0;
}

esp_err_t esp_vfs_register_fs(const char *path, const esp_vfs_fs_ops_t *ops, int flags, void *ctx)
{
    (void)flags;
    (void)ctx;
    HAL_CHECK(strcmp(path, "/sdcard") == 0);
    vfs = ops;
    return ESP_OK;
}

const esp_vfs_fs_ops_t *test_usb_vfs(void) { return vfs; }

#ifndef PB2_USB_REAL_PREVIEW
/* The test uses USB storage. The ESP ADC and live waveform sink are absent. */
bool ad7606_raw_to_uv_for_config(int16_t raw, uint8_t ratio, uint32_t full_scale_mv, float *output)
{
    (void)raw; (void)ratio; (void)full_scale_mv; (void)output;
    return false;
}
#endif
esp_err_t seismic_acquisition_get_snapshot(seismic_acquisition_snapshot_t *snapshot)
{
    (void)snapshot;
    return ESP_ERR_INVALID_STATE;
}
#ifndef PB2_USB_REAL_PREVIEW
esp_err_t seismic_buffer_configure(seismic_source_t source, uint32_t rate)
{
    (void)source; (void)rate;
    return ESP_OK;
}
esp_err_t seismic_buffer_push_indexed(int64_t timestamp_us, uint64_t index,
                                     const float channels[SEISMIC_CHANNEL_COUNT])
{
    (void)timestamp_us; (void)index; (void)channels;
    return ESP_OK;
}
esp_err_t seismic_buffer_copy_since_with_source_indices(uint64_t *cursor, seismic_frame_t *frames,
    uint64_t *indices, size_t capacity, size_t *copied, uint64_t *dropped, seismic_buffer_info_t *info)
{
    (void)cursor; (void)frames; (void)indices; (void)capacity; (void)copied; (void)dropped; (void)info;
    return ESP_ERR_INVALID_STATE;
}
#endif

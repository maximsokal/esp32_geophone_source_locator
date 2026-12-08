#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "object_store_internal.h"
#include "storage_manager.h"

static unsigned operation_depth;
static bool object_locked;
static unsigned cache_resets;
static const char *marker = "OBJ_0001";
static const char *existing_object = "OBJ_0001";
static esp_err_t marker_status = ESP_OK;
static esp_err_t path_status = ESP_OK;

SemaphoreHandle_t xSemaphoreCreateMutex(void)
{
    return &object_locked;
}

BaseType_t xSemaphoreTake(SemaphoreHandle_t semaphore, TickType_t timeout)
{
    (void)timeout;
    assert(semaphore == &object_locked && !object_locked);
    object_locked = true;
    return pdTRUE;
}

BaseType_t xSemaphoreGive(SemaphoreHandle_t semaphore)
{
    assert(semaphore == &object_locked && object_locked);
    object_locked = false;
    return pdTRUE;
}

void vSemaphoreDelete(SemaphoreHandle_t semaphore)
{
    assert(semaphore == &object_locked && !object_locked);
}

esp_err_t storage_manager_operation_begin(void)
{
    assert(!object_locked);
    ++operation_depth;
    return ESP_OK;
}

void storage_manager_operation_end(void)
{
    assert(!object_locked && operation_depth > 0U);
    --operation_depth;
}

void object_store_profile_cache_reset(void)
{
    assert(object_locked);
    ++cache_resets;
}

esp_err_t object_store_fs_load_active(char *object_id, size_t size)
{
    assert(object_locked && operation_depth == 1U);
    if (marker_status == ESP_OK) snprintf(object_id, size, "%s", marker);
    return marker_status;
}

bool object_store_fs_object_exists(const char *object_id)
{
    assert(object_locked && operation_depth == 1U);
    return path_status == ESP_OK && strcmp(object_id, existing_object) == 0;
}

esp_err_t storage_manager_path_status(const char *path, bool *exists)
{
    assert(object_locked && operation_depth == 1U);
    char expected[OBJECT_STORE_FS_PATH_SIZE];
    const int written = snprintf(expected, sizeof(expected), "%s/%s/object.json", STORAGE_MANAGER_OBJECTS_PATH,
                                 existing_object);
    assert(written > 0 && (size_t)written < sizeof(expected));
    *exists = path_status == ESP_OK && strcmp(path, expected) == 0;
    return path_status;
}

int main(void)
{
    marker_status = ESP_FAIL;
    assert(object_store_reload() == ESP_FAIL);
    assert(!object_store_internal_is_initialized());
    marker_status = ESP_OK;
    assert(object_store_reload() == ESP_OK);
    object_store_summary_t active;
    assert(object_store_get_active(&active) == ESP_OK);
    assert(strcmp(active.id, "OBJ_0001") == 0);

    object_store_lease_t recording = {0};
    assert(object_store_lease_acquire("OBJ_0001", &recording) == ESP_OK);
    const uint64_t owned_token = recording.token_id;
    assert(owned_token != 0U);

    marker = "OBJ_0002";
    existing_object = "OBJ_0002";
    const unsigned previous_resets = cache_resets;
    assert(object_store_reload() == ESP_OK);
    assert(object_store_get_active(&active) == ESP_OK);
    assert(strcmp(active.id, "OBJ_0002") == 0);
    assert(cache_resets == previous_resets + 1U);

    bool leased;
    assert(object_store_object_is_leased("OBJ_0001", &leased) == ESP_OK && leased);
    assert(object_store_object_is_leased("OBJ_0002", &leased) == ESP_OK && !leased);
    assert(recording.token_id == owned_token);

    path_status = ESP_FAIL;
    assert(object_store_reload() == ESP_FAIL);
    assert(object_store_get_active(&active) == ESP_ERR_NOT_FOUND);
    path_status = ESP_OK;
    existing_object = "OBJ_0003";
    assert(object_store_reload() == ESP_OK);
    assert(object_store_get_active(&active) == ESP_ERR_NOT_FOUND);
    marker_status = ESP_ERR_NOT_FOUND;
    assert(object_store_reload() == ESP_OK);
    assert(object_store_get_active(&active) == ESP_ERR_NOT_FOUND);
    assert(object_store_object_is_leased("OBJ_0001", &leased) == ESP_OK && leased);
    assert(!object_locked && operation_depth == 0U);

    assert(object_store_lease_release(&recording) == ESP_OK);
    return 0;
}

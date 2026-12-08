#include "object_store_internal.h"

#include <stdint.h>

#include "esp_log.h"
#include "storage_manager.h"


static const char *TAG =
    "OBJECT_STORE";


static void object_store_log_boot_timing(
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


esp_err_t object_store_internal_restore_active(void)
{
    char active_id[
        OBJECT_STORE_ID_SIZE
    ];

    uint32_t stage_started_ms =
        esp_log_timestamp();

    esp_err_t err =
        object_store_fs_load_active(
            active_id,
            sizeof(active_id)
        );

    object_store_log_boot_timing(
        "load_active_object_marker",
        stage_started_ms
    );

    if (err == ESP_OK) {
        stage_started_ms =
            esp_log_timestamp();

        char metadata_path[OBJECT_STORE_FS_PATH_SIZE];
        bool object_exists = false;
        err = object_store_fs_metadata_path(active_id, metadata_path, sizeof(metadata_path));
        if (err == ESP_OK) {
            err = storage_manager_path_status(metadata_path, &object_exists);
        }

        object_store_log_boot_timing(
            "check_active_object_exists",
            stage_started_ms
        );

        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Cannot check active object %s: %s", active_id, esp_err_to_name(err));
            return err;
        }
        if (object_exists) {
            object_store_internal_set_active_id(
                active_id
            );

            ESP_LOGI(
                TAG,
                "Restored active object: %s",
                active_id
            );

            return ESP_OK;
        }

        ESP_LOGW(
            TAG,
            "Active object does not exist: %s",
            active_id
        );

        return ESP_OK;
    }

    if (err == ESP_ERR_NOT_FOUND) {
        ESP_LOGI(
            TAG,
            "No active object"
        );

        return ESP_OK;
    }

    ESP_LOGW(TAG, "Cannot restore active object marker: %s", esp_err_to_name(err));
    return err == ESP_ERR_INVALID_RESPONSE ? ESP_OK : err;
}

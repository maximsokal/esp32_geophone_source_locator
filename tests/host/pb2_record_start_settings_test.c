#include "seismic_recorder_remote.h"
#include "pb2_uart_bridge.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static uint32_t expected_rate;
static uint32_t expected_oversampling;
static uint32_t expected_full_scale;
static unsigned calls;
static bool calibrated;

esp_err_t seismic_recorder_fs_build_session_path(
    const char *object_id, const char *session_id, char *path, size_t path_size)
{
    const int size = snprintf(path, path_size, "/sdcard/geolocator/objects/%s/sessions/%s",
                              object_id, session_id);
    return size >= 0 && (size_t)size < path_size ? ESP_OK : ESP_ERR_INVALID_SIZE;
}

esp_err_t pb2_uart_bridge_rpc(uint8_t request_type, uint8_t response_type,
                             const uint8_t *request, uint16_t req_len,
                             uint8_t *response, uint16_t resp_cap,
                             uint16_t *resp_len, uint32_t timeout_ms)
{
    const char path[] = "/geolocator/objects/OBJ_0001/sessions/S000001";
    ++calls;
    assert(request_type == PB2_MSG_START_ACQUISITION);
    assert(response_type == PB2_MSG_RECORD_RESULT && timeout_ms > 0U);
    const unsigned prefix = calibrated ? 48U : PB2_RECORD_START_BYTES;
    assert(req_len == prefix + sizeof(path));
    if (calibrated) {
        assert(memcmp(request + 12, "GC01", 4) == 0);
        assert(pb2_storage_get_u32(request + 16) == 0x43180000U); /* 152 */
        assert(pb2_storage_get_u32(request + 28) == 0x431b0000U); /* 155 */
        assert(pb2_storage_get_u32(request + 32) == 0xc0000000U); /* -2 */
        assert(pb2_storage_get_u32(request + 44) == 0x3f800000U); /* +1 */
    }
    assert(pb2_storage_get_u32(request) == expected_rate);
    assert(pb2_storage_get_u32(request + 4) == expected_oversampling);
    assert(pb2_storage_get_u32(request + 8) == expected_full_scale);
    assert(memcmp(request + prefix, path, sizeof(path)) == 0);

    *resp_len = PB2_RECORD_RESULT_BYTES + sizeof(path);
    assert(resp_cap >= *resp_len);
    memset(response, 0, *resp_len);
    pb2_storage_put_u32(response + 8, PB2_RECORD_ACTIVE);
    pb2_storage_put_u32(response + 12, expected_rate);
    pb2_storage_put_u32(response + PB2_RECORD_RESULT_EPOCH_OFFSET, 23U);
    memcpy(response + PB2_RECORD_RESULT_BYTES, path, sizeof(path));
    return ESP_OK;
}

int main(void)
{
    const seismic_recorder_snapshot_t session = {
        .object_id = "OBJ_0001",
        .session_id = "S000001",
        .sample_rate_hz = 4000,
    };
    const pb2_record_start_settings_t settings = {
        .rate = 4000,
        .oversampling = 8,
        .full_scale_mv = 10000,
    };
    expected_rate = settings.rate;
    expected_oversampling = settings.oversampling;
    expected_full_scale = settings.full_scale_mv;
    pb2_record_result_t result;

    assert(pb2_record_command(PB2_MSG_START_ACQUISITION, &session, &settings, &result) == ESP_OK);
    assert(result.rate == settings.rate && result.state == PB2_RECORD_ACTIVE);
    assert(pb2_record_command(PB2_MSG_START_ACQUISITION, &session, &settings, &result) == ESP_OK);
    assert(calls == 2U);
    assert(pb2_record_command(PB2_MSG_START_ACQUISITION, &session, NULL, &result) == ESP_ERR_INVALID_ARG);
    assert(calls == 2U);
    const pb2_record_start_settings_t fast = {.rate = 200000, .oversampling = 1, .full_scale_mv = 5000};
    expected_rate = fast.rate;
    expected_oversampling = fast.oversampling;
    expected_full_scale = fast.full_scale_mv;
    assert(pb2_record_command(PB2_MSG_START_ACQUISITION, &session, &fast, &result) == ESP_OK);
    assert(result.rate == 200000 && calls == 3U);
    pb2_record_start_settings_t adjusted = fast;
    adjusted.correction = (pb2_correction_t){true, {152, 153, 154, 155}, {-2, -1, 0, 1}};
    calibrated = true;
    assert(pb2_record_command(PB2_MSG_START_ACQUISITION, &session, &adjusted, &result) == ESP_OK);
    adjusted.full_scale_mv = 10000;
    assert(pb2_record_command(PB2_MSG_START_ACQUISITION, &session, &adjusted, &result) == ESP_ERR_INVALID_ARG);
    assert(calls == 4U);
    return 0;
}

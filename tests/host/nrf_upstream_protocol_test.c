#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "nrf_orientation.h"
#include "nrf_upstream_protocol.h"

static nrf_upstream_assign_t make_assign(void)
{
    nrf_upstream_assign_t assign;
    memset(&assign, 0, sizeof(assign));
    assign.request_id = 0x78563412U;
    assign.hardware_id_length = 4U;
    assign.hardware_id[0] = 0xAAU;
    assign.hardware_id[1] = 0xBBU;
    assign.hardware_id[2] = 0xCCU;
    assign.hardware_id[3] = 0xDDU;
    assign.role = NRF_UPSTREAM_ROLE_REMOTE;
    assign.node_id = 3U;
    assign.mux_channel = 2U;
    return assign;
}

static nrf_upstream_status_t make_remote_status(void)
{
    nrf_upstream_status_t status;
    memset(&status, 0, sizeof(status));
    status.request_id = 0x04030201U;
    status.hardware_id_length = 4U;
    status.hardware_id[0] = 1U;
    status.hardware_id[1] = 2U;
    status.hardware_id[2] = 3U;
    status.hardware_id[3] = 4U;
    status.role = NRF_UPSTREAM_ROLE_REMOTE;
    status.node_id = 4U;
    status.mux_channel = 3U;
    status.target_address = NRF_UPSTREAM_ADDRESS_REMOTE;
    status.lifecycle = NRF_UPSTREAM_LIFECYCLE_READY;
    status.result = NRF_UPSTREAM_RESULT_OK;
    status.flags = NRF_UPSTREAM_STATUS_FLAG_ASSIGNED |
                   NRF_UPSTREAM_STATUS_FLAG_TARGET_REGISTERED;
    return status;
}

static nrf_upstream_sensor_snapshot_t make_sensor_snapshot(void)
{
    nrf_upstream_sensor_snapshot_t sensor;
    memset(&sensor, 0, sizeof(sensor));
    sensor.request_id = 0x44332211U;
    sensor.sequence = 9U;
    sensor.valid_mask = NRF_UPSTREAM_SENSOR_VALID_MASK;
    sensor.sample_complete_uptime_ms = UINT64_C(0x0807060504030201);
    sensor.result = NRF_UPSTREAM_SENSOR_RESULT_OK;
    sensor.flags = NRF_UPSTREAM_SENSOR_FLAG_PREPARE_ATTEMPTED |
                   NRF_UPSTREAM_SENSOR_FLAG_IMU_READY |
                   NRF_UPSTREAM_SENSOR_FLAG_ENV_READY |
                   NRF_UPSTREAM_SENSOR_FLAG_SAMPLE_AVAILABLE |
                   NRF_UPSTREAM_SENSOR_FLAG_FILTERED;
    sensor.accel_mg[0] = -1001;
    sensor.accel_mg[1] = 2;
    sensor.accel_mg[2] = 1003;
    sensor.gyro_mdps[0] = INT32_MIN;
    sensor.gyro_mdps[1] = 0;
    sensor.gyro_mdps[2] = INT32_MAX;
    sensor.imu_temperature_milli_c = -12345;
    sensor.env_temperature_milli_c = 23456;
    sensor.pressure_pa = 100123U;
    sensor.humidity_milli_percent = 56789U;
    sensor.altitude_mm = -9876;
    sensor.orientation_state = 2U; /* NRF_ORIENTATION_STATE_ACCEPTED */
    sensor.orientation_blink_class = 0U; /* NRF_ORIENTATION_BLINK_NONE */
    sensor.orientation_tilt_sin2_ppm = 12345U;
    sensor.relative_z_mm = -5432;
    sensor.reference_state = NRF_UPSTREAM_REFERENCE_VALID;
    sensor.reference_generation = 0x3412U;
    sensor.gyro_bias_mdps[0] = 1234;
    sensor.gyro_bias_mdps[1] = -2345;
    sensor.gyro_bias_mdps[2] = 300;
    sensor.gravity_ref_mg[0] = -100;
    sensor.gravity_ref_mg[1] = 200;
    sensor.gravity_ref_mg[2] = 975;
    sensor.imu_cal_state = NRF_UPSTREAM_IMU_CALIBRATION_CALIBRATED;
    sensor.imu_cal_generation = 0x5678U;
    return sensor;
}

static void refresh_assign_crc(uint8_t frame[NRF_UPSTREAM_PROTOCOL_ASSIGN_LENGTH])
{
    uint16_t crc = nrf_upstream_protocol_crc16_ccitt_false(frame, 22U);
    frame[22] = (uint8_t)(crc & 0xFFU);
    frame[23] = (uint8_t)(crc >> 8U);
}

static void refresh_sensor_request_crc(uint8_t frame[NRF_UPSTREAM_PROTOCOL_SENSOR_REFRESH_LENGTH])
{
    uint16_t crc = nrf_upstream_protocol_crc16_ccitt_false(frame, 10U);
    frame[10] = (uint8_t)(crc & 0xFFU);
    frame[11] = (uint8_t)(crc >> 8U);
}

static void refresh_height_reference_crc(
    uint8_t frame[NRF_UPSTREAM_PROTOCOL_HEIGHT_REFERENCE_LENGTH])
{
    uint16_t crc = nrf_upstream_protocol_crc16_ccitt_false(frame, 14U);
    frame[14] = (uint8_t)(crc & 0xFFU);
    frame[15] = (uint8_t)(crc >> 8U);
}

static void refresh_imu_calibrate_crc(uint8_t frame[NRF_UPSTREAM_PROTOCOL_IMU_CALIBRATE_LENGTH])
{
    uint16_t crc = nrf_upstream_protocol_crc16_ccitt_false(frame, 18U);
    frame[18] = (uint8_t)(crc & 0xFFU);
    frame[19] = (uint8_t)(crc >> 8U);
}

static void refresh_remote_snapshot_crc_v2(uint8_t frame[NRF_UPSTREAM_PROTOCOL_REMOTE_SNAPSHOT_V2_LENGTH])
{
    uint16_t crc = nrf_upstream_protocol_crc16_ccitt_false(frame, 118U);
    frame[118] = (uint8_t)(crc & 0xFFU);
    frame[119] = (uint8_t)(crc >> 8U);
}

static void refresh_remote_snapshot_crc_v3(uint8_t frame[NRF_UPSTREAM_PROTOCOL_REMOTE_SNAPSHOT_V3_LENGTH])
{
    uint16_t crc = nrf_upstream_protocol_crc16_ccitt_false(frame, 134U);
    frame[134] = (uint8_t)(crc & 0xFFU);
    frame[135] = (uint8_t)(crc >> 8U);
}

static void refresh_remote_snapshot_crc_v1(uint8_t frame[NRF_UPSTREAM_PROTOCOL_REMOTE_SNAPSHOT_V1_LENGTH])
{
    uint16_t crc = nrf_upstream_protocol_crc16_ccitt_false(frame, 110U);
    frame[110] = (uint8_t)(crc & 0xFFU);
    frame[111] = (uint8_t)(crc >> 8U);
}

static void test_crc_known_vector(void)
{
    static const uint8_t text[] = "123456789";
    assert(nrf_upstream_protocol_crc16_ccitt_false(text, 9U) == 0x29B1U);
}

static void test_crc_empty_and_null_inputs(void)
{
    const uint8_t empty_frame = 0U;
    assert(nrf_upstream_protocol_crc16_ccitt_false(&empty_frame, 0U) == 0xFFFFU);
    assert(nrf_upstream_protocol_crc16_ccitt_false(NULL, 0U) == 0xFFFFU);
    assert(nrf_upstream_protocol_crc16_ccitt_false(NULL, 1U) == 0U);
}

static void test_assign_exact_layout_and_roundtrip(void)
{
    nrf_upstream_assign_t assign = make_assign();
    nrf_upstream_assign_t decoded;
    uint8_t frame[NRF_UPSTREAM_PROTOCOL_ASSIGN_LENGTH];

    assert(nrf_upstream_protocol_encode_assign(&assign, frame) == NRF_UPSTREAM_RESULT_OK);
    assert(frame[0] == 0x47U && frame[1] == 0x53U);
    assert(frame[2] == 1U && frame[3] == 0x01U);
    assert(frame[4] == 24U && frame[5] == 0U);
    assert(frame[6] == 0x12U && frame[7] == 0x34U && frame[8] == 0x56U && frame[9] == 0x78U);
    assert(frame[10] == 4U);
    assert(memcmp(&frame[11], assign.hardware_id, 4U) == 0);
    assert(frame[15] == 0U && frame[18] == 0U);
    assert(frame[19] == NRF_UPSTREAM_ROLE_REMOTE);
    assert(frame[20] == 3U && frame[21] == 2U);
    assert(nrf_upstream_protocol_decode_assign(frame, sizeof(frame), &decoded) == NRF_UPSTREAM_RESULT_OK);
    assert(memcmp(&assign, &decoded, sizeof(assign)) == 0);
    assert(nrf_upstream_protocol_request_id_hint(frame, sizeof(frame)) == assign.request_id);
}

static void test_assign_rejects_corruption_and_header_errors(void)
{
    nrf_upstream_assign_t assign = make_assign();
    nrf_upstream_assign_t decoded;
    uint8_t frame[NRF_UPSTREAM_PROTOCOL_ASSIGN_LENGTH];

    assert(nrf_upstream_protocol_encode_assign(&assign, frame) == NRF_UPSTREAM_RESULT_OK);
    frame[20] ^= 1U;
    assert(nrf_upstream_protocol_decode_assign(frame, sizeof(frame), &decoded) == NRF_UPSTREAM_RESULT_BAD_CRC);

    assert(nrf_upstream_protocol_encode_assign(&assign, frame) == NRF_UPSTREAM_RESULT_OK);
    frame[2] = 2U;
    refresh_assign_crc(frame);
    assert(nrf_upstream_protocol_decode_assign(frame, sizeof(frame), &decoded) == NRF_UPSTREAM_RESULT_UNSUPPORTED_VERSION);

    assert(nrf_upstream_protocol_encode_assign(&assign, frame) == NRF_UPSTREAM_RESULT_OK);
    frame[3] = 0x44U;
    refresh_assign_crc(frame);
    assert(nrf_upstream_protocol_decode_assign(frame, sizeof(frame), &decoded) == NRF_UPSTREAM_RESULT_UNSUPPORTED_TYPE);

    assert(nrf_upstream_protocol_encode_assign(&assign, frame) == NRF_UPSTREAM_RESULT_OK);
    frame[4] = 23U;
    assert(nrf_upstream_protocol_decode_assign(frame, sizeof(frame), &decoded) == NRF_UPSTREAM_RESULT_INVALID_FRAME);
    assert(nrf_upstream_protocol_decode_assign(frame, sizeof(frame) - 1U, &decoded) == NRF_UPSTREAM_RESULT_INVALID_FRAME);
}

static void test_assign_field_validation(void)
{
    nrf_upstream_assign_t assign = make_assign();
    uint8_t frame[NRF_UPSTREAM_PROTOCOL_ASSIGN_LENGTH];

    assign.request_id = 0U;
    assert(nrf_upstream_protocol_encode_assign(&assign, frame) == NRF_UPSTREAM_RESULT_REQUEST_ID_INVALID);
    assign = make_assign();
    assign.role = NRF_UPSTREAM_ROLE_UNASSIGNED;
    assert(nrf_upstream_protocol_encode_assign(&assign, frame) == NRF_UPSTREAM_RESULT_ROLE_INVALID);
    assign = make_assign();
    assign.node_id = NRF_UPSTREAM_NODE_ID_UNASSIGNED;
    assert(nrf_upstream_protocol_encode_assign(&assign, frame) == NRF_UPSTREAM_RESULT_NODE_ID_INVALID);
    assign = make_assign();
    assign.role = NRF_UPSTREAM_ROLE_MAIN;
    assert(nrf_upstream_protocol_encode_assign(&assign, frame) == NRF_UPSTREAM_RESULT_CHANNEL_INVALID);
    assign.mux_channel = NRF_UPSTREAM_MUX_CHANNEL_NONE;
    assert(nrf_upstream_protocol_encode_assign(&assign, frame) == NRF_UPSTREAM_RESULT_OK);
    assign = make_assign();
    assign.mux_channel = 8U;
    assert(nrf_upstream_protocol_encode_assign(&assign, frame) == NRF_UPSTREAM_RESULT_CHANNEL_INVALID);
}

static void test_status_exact_layout(void)
{
    nrf_upstream_status_t status;
    uint8_t frame[NRF_UPSTREAM_PROTOCOL_STATUS_LENGTH];
    nrf_upstream_status_t decoded;
    memset(&status, 0, sizeof(status));
    status.request_id = 0x04030201U;
    status.hardware_id_length = 3U;
    status.hardware_id[0] = 1U;
    status.hardware_id[1] = 2U;
    status.hardware_id[2] = 3U;
    status.role = NRF_UPSTREAM_ROLE_MAIN;
    status.node_id = 7U;
    status.mux_channel = NRF_UPSTREAM_MUX_CHANNEL_NONE;
    status.target_address = NRF_UPSTREAM_ADDRESS_MAIN;
    status.lifecycle = NRF_UPSTREAM_LIFECYCLE_READY;
    status.result = NRF_UPSTREAM_RESULT_OK;
    status.flags = NRF_UPSTREAM_STATUS_FLAG_ASSIGNED | NRF_UPSTREAM_STATUS_FLAG_TARGET_REGISTERED;

    assert(nrf_upstream_protocol_encode_status(&status, frame) == NRF_UPSTREAM_RESULT_OK);
    assert(frame[0] == 0x47U && frame[1] == 0x53U && frame[3] == 0x80U);
    assert(frame[4] == 28U && frame[5] == 0U);
    assert(frame[6] == 1U && frame[7] == 2U && frame[8] == 3U && frame[9] == 4U);
    assert(frame[10] == 3U && frame[11] == 1U && frame[12] == 2U && frame[13] == 3U);
    assert(frame[19] == NRF_UPSTREAM_ROLE_MAIN && frame[20] == 7U && frame[21] == 0xFFU);
    assert(frame[22] == 0x31U && frame[23] == 1U && frame[24] == 0U && frame[25] == 3U);
    assert(((uint16_t)frame[26] | ((uint16_t)frame[27] << 8U)) ==
           nrf_upstream_protocol_crc16_ccitt_false(frame, 26U));
    assert(nrf_upstream_protocol_decode_status(frame, sizeof(frame), &decoded) == NRF_UPSTREAM_RESULT_OK);
    assert(memcmp(&status, &decoded, sizeof(status)) == 0);
    assert(nrf_upstream_protocol_decode_status(
               frame, sizeof(frame) + 1U, &decoded) == NRF_UPSTREAM_RESULT_INVALID_FRAME);
}

static void test_sensor_refresh_layout_and_validation(void)
{
    nrf_upstream_sensor_refresh_t request = {.request_id = 0x78563412U};
    nrf_upstream_sensor_refresh_t decoded = {0};
    uint8_t frame[NRF_UPSTREAM_PROTOCOL_SENSOR_REFRESH_LENGTH];

    assert(nrf_upstream_protocol_encode_sensor_refresh(&request, frame) == NRF_UPSTREAM_RESULT_OK);
    assert(frame[0] == 0x47U && frame[1] == 0x53U && frame[2] == 1U && frame[3] == 0x02U);
    assert(frame[4] == 12U && frame[5] == 0U);
    assert(frame[6] == 0x12U && frame[7] == 0x34U && frame[8] == 0x56U && frame[9] == 0x78U);
    assert(nrf_upstream_protocol_decode_sensor_refresh(frame, sizeof(frame), &decoded) == NRF_UPSTREAM_RESULT_OK);
    assert(decoded.request_id == request.request_id && !decoded.imu_only);

    request.imu_only = true;
    assert(nrf_upstream_protocol_encode_sensor_refresh(&request, frame) == NRF_UPSTREAM_RESULT_OK);
    assert(frame[3] == NRF_UPSTREAM_MESSAGE_IMU_REFRESH);
    assert(nrf_upstream_protocol_decode_sensor_refresh(frame, sizeof(frame), &decoded) == NRF_UPSTREAM_RESULT_OK);
    assert(decoded.request_id == request.request_id && decoded.imu_only);

    frame[6] ^= 1U;
    assert(nrf_upstream_protocol_decode_sensor_refresh(frame, sizeof(frame), &decoded) == NRF_UPSTREAM_RESULT_BAD_CRC);

    assert(nrf_upstream_protocol_encode_sensor_refresh(&request, frame) == NRF_UPSTREAM_RESULT_OK);
    frame[3] = 0x77U;
    refresh_sensor_request_crc(frame);
    assert(nrf_upstream_protocol_decode_sensor_refresh(frame, sizeof(frame), &decoded) == NRF_UPSTREAM_RESULT_UNSUPPORTED_TYPE);

    request.request_id = 0U;
    assert(nrf_upstream_protocol_encode_sensor_refresh(&request, frame) == NRF_UPSTREAM_RESULT_REQUEST_ID_INVALID);
}

static void test_sensor_scan_layout_and_validation(void)
{
    nrf_upstream_sensor_refresh_t request = {.request_id = 1234U}, decoded = {0};
    uint8_t frame[NRF_UPSTREAM_PROTOCOL_SENSOR_SCAN_LENGTH];
    assert(nrf_upstream_protocol_encode_sensor_scan(&request, frame) == NRF_UPSTREAM_RESULT_OK);
    assert(frame[3] == NRF_UPSTREAM_MESSAGE_SENSOR_SCAN);
    assert(nrf_upstream_protocol_decode_sensor_scan(frame, sizeof(frame), &decoded) == NRF_UPSTREAM_RESULT_OK);
    assert(decoded.request_id == request.request_id);
    assert(nrf_upstream_protocol_decode_sensor_refresh(frame, sizeof(frame), &decoded) == NRF_UPSTREAM_RESULT_UNSUPPORTED_TYPE);
    frame[6] ^= 1U;
    assert(nrf_upstream_protocol_decode_sensor_scan(frame, sizeof(frame), &decoded) == NRF_UPSTREAM_RESULT_BAD_CRC);
    request.request_id = 0U;
    assert(nrf_upstream_protocol_encode_sensor_scan(&request, frame) == NRF_UPSTREAM_RESULT_REQUEST_ID_INVALID);
}

static void refresh_read_window_crc(uint8_t frame[NRF_UPSTREAM_PROTOCOL_READ_WINDOW_LENGTH])
{
    uint16_t crc = nrf_upstream_protocol_crc16_ccitt_false(frame, 10U);
    frame[10] = (uint8_t)(crc & 0xFFU);
    frame[11] = (uint8_t)(crc >> 8U);
}

static void test_read_window_exact_layout_and_roundtrip(void)
{
    uint8_t frame[NRF_UPSTREAM_PROTOCOL_READ_WINDOW_LENGTH];
    nrf_upstream_read_window_t decoded = {0xFFFFU};
    nrf_upstream_read_window_t request;
    uint16_t offset;

    request.offset = 0x0058U;
    assert(nrf_upstream_protocol_encode_read_window(&request, frame) == NRF_UPSTREAM_RESULT_OK);
    assert(frame[0] == 0x47U && frame[1] == 0x53U && frame[2] == 1U && frame[3] == 0x0AU);
    assert(frame[4] == 12U && frame[5] == 0U);
    assert(frame[6] == 0x58U && frame[7] == 0x00U);
    assert(frame[8] == 0U && frame[9] == 0U);
    assert(nrf_upstream_protocol_decode_read_window(frame, sizeof(frame), &decoded) == NRF_UPSTREAM_RESULT_OK);
    assert(decoded.offset == 0x58U);

    /* every offset inside the largest response round-trips, none outside does */
    for (offset = 0U; offset < NRF_UPSTREAM_PROTOCOL_REMOTE_SNAPSHOT_LENGTH; ++offset) {
        request.offset = offset;
        decoded.offset = 0xFFFFU;
        assert(nrf_upstream_protocol_encode_read_window(&request, frame) == NRF_UPSTREAM_RESULT_OK);
        assert(nrf_upstream_protocol_decode_read_window(frame, sizeof(frame), &decoded) == NRF_UPSTREAM_RESULT_OK);
        assert(decoded.offset == offset);
    }
    request.offset = NRF_UPSTREAM_PROTOCOL_REMOTE_SNAPSHOT_LENGTH;
    memset(frame, 0xA5, sizeof(frame));
    assert(nrf_upstream_protocol_encode_read_window(&request, frame) == NRF_UPSTREAM_RESULT_INVALID_FRAME);
    request.offset = UINT16_MAX;
    assert(nrf_upstream_protocol_encode_read_window(&request, frame) == NRF_UPSTREAM_RESULT_INVALID_FRAME);
    assert(nrf_upstream_protocol_encode_read_window(NULL, frame) == NRF_UPSTREAM_RESULT_INVALID_FRAME);
    request.offset = 1U;
    assert(nrf_upstream_protocol_encode_read_window(&request, NULL) == NRF_UPSTREAM_RESULT_INVALID_FRAME);
}

static void test_read_window_decode_rejects_invalid_input(void)
{
    uint8_t frame[NRF_UPSTREAM_PROTOCOL_READ_WINDOW_LENGTH];
    uint8_t longer[NRF_UPSTREAM_PROTOCOL_READ_WINDOW_LENGTH + 1U];
    nrf_upstream_read_window_t request = {.offset = 28U};
    nrf_upstream_read_window_t decoded = {.offset = 0x1234U};
    size_t index;

    assert(nrf_upstream_protocol_encode_read_window(&request, frame) == NRF_UPSTREAM_RESULT_OK);

    assert(nrf_upstream_protocol_decode_read_window(NULL, sizeof(frame), &decoded) == NRF_UPSTREAM_RESULT_INVALID_FRAME);
    assert(nrf_upstream_protocol_decode_read_window(frame, sizeof(frame), NULL) == NRF_UPSTREAM_RESULT_INVALID_FRAME);
    assert(nrf_upstream_protocol_decode_read_window(frame, sizeof(frame) - 1U, &decoded) == NRF_UPSTREAM_RESULT_INVALID_FRAME);
    memcpy(longer, frame, sizeof(frame));
    longer[sizeof(frame)] = 0U;
    assert(nrf_upstream_protocol_decode_read_window(longer, sizeof(longer), &decoded) == NRF_UPSTREAM_RESULT_INVALID_FRAME);
    assert(nrf_upstream_protocol_decode_read_window(frame, 0U, &decoded) == NRF_UPSTREAM_RESULT_INVALID_FRAME);

    /* a single flipped bit anywhere in the frame is rejected and leaves the output alone */
    for (index = 0U; index < sizeof(frame); ++index) {
        uint8_t corrupt[NRF_UPSTREAM_PROTOCOL_READ_WINDOW_LENGTH];
        nrf_upstream_result_t result;
        memcpy(corrupt, frame, sizeof(frame));
        corrupt[index] ^= 0x01U;
        decoded.offset = 0x1234U;
        result = nrf_upstream_protocol_decode_read_window(corrupt, sizeof(corrupt), &decoded);
        assert(result != NRF_UPSTREAM_RESULT_OK);
        assert(decoded.offset == 0x1234U);
    }

    memcpy(longer, frame, sizeof(frame));
    frame[0] = 0x00U;
    refresh_read_window_crc(frame);
    assert(nrf_upstream_protocol_decode_read_window(frame, sizeof(frame), &decoded) == NRF_UPSTREAM_RESULT_INVALID_FRAME);

    memcpy(frame, longer, sizeof(frame));
    frame[2] = 2U;
    refresh_read_window_crc(frame);
    assert(nrf_upstream_protocol_decode_read_window(frame, sizeof(frame), &decoded) == NRF_UPSTREAM_RESULT_UNSUPPORTED_VERSION);

    memcpy(frame, longer, sizeof(frame));
    frame[3] = NRF_UPSTREAM_MESSAGE_SENSOR_REFRESH;
    refresh_read_window_crc(frame);
    assert(nrf_upstream_protocol_decode_read_window(frame, sizeof(frame), &decoded) == NRF_UPSTREAM_RESULT_UNSUPPORTED_TYPE);

    memcpy(frame, longer, sizeof(frame));
    frame[4] = 13U;
    refresh_read_window_crc(frame);
    assert(nrf_upstream_protocol_decode_read_window(frame, sizeof(frame), &decoded) == NRF_UPSTREAM_RESULT_INVALID_FRAME);

    /* reserved bytes must be zero, and a valid CRC does not excuse that */
    memcpy(frame, longer, sizeof(frame));
    frame[8] = 1U;
    refresh_read_window_crc(frame);
    assert(nrf_upstream_protocol_decode_read_window(frame, sizeof(frame), &decoded) == NRF_UPSTREAM_RESULT_INVALID_FRAME);
    memcpy(frame, longer, sizeof(frame));
    frame[9] = 1U;
    refresh_read_window_crc(frame);
    assert(nrf_upstream_protocol_decode_read_window(frame, sizeof(frame), &decoded) == NRF_UPSTREAM_RESULT_INVALID_FRAME);

    /* an offset past the largest response is invalid even with a good CRC */
    memcpy(frame, longer, sizeof(frame));
    frame[6] = (uint8_t)NRF_UPSTREAM_PROTOCOL_REMOTE_SNAPSHOT_LENGTH;
    frame[7] = 0U;
    refresh_read_window_crc(frame);
    assert(nrf_upstream_protocol_decode_read_window(frame, sizeof(frame), &decoded) == NRF_UPSTREAM_RESULT_INVALID_FRAME);
    memcpy(frame, longer, sizeof(frame));
    frame[7] = 1U;
    refresh_read_window_crc(frame);
    assert(nrf_upstream_protocol_decode_read_window(frame, sizeof(frame), &decoded) == NRF_UPSTREAM_RESULT_INVALID_FRAME);
    assert(decoded.offset == 0x1234U);
}

static void test_height_reference_codec(void)
{
    static const uint16_t generations[] = {0U, UINT16_MAX};
    static const uint8_t actions[] = {
        NRF_UPSTREAM_HEIGHT_REFERENCE_CAPTURE,
        NRF_UPSTREAM_HEIGHT_REFERENCE_CLEAR,
    };
    nrf_upstream_height_reference_t request = {
        .action = NRF_UPSTREAM_HEIGHT_REFERENCE_CAPTURE,
        .request_id = 0x78563412U,
        .generation = 0U,
    };
    nrf_upstream_height_reference_t decoded = {0};
    uint8_t frame[NRF_UPSTREAM_PROTOCOL_HEIGHT_REFERENCE_LENGTH];

    for (size_t i = 0U; i < sizeof(generations) / sizeof(generations[0]); ++i) {
        request.action = actions[i];
        request.generation = generations[i];
        assert(nrf_upstream_protocol_encode_height_reference(&request, frame) ==
               NRF_UPSTREAM_RESULT_OK);
        assert(frame[0] == 0x47U && frame[1] == 0x53U &&
               frame[2] == 1U && frame[3] == NRF_UPSTREAM_MESSAGE_HEIGHT_REFERENCE);
        assert(frame[4] == 16U && frame[5] == 0U);
        assert(frame[6] == request.action && frame[7] == 0U);
        assert(frame[8] == 0x12U && frame[9] == 0x34U &&
               frame[10] == 0x56U && frame[11] == 0x78U);
        assert(frame[12] == (uint8_t)(request.generation & 0xFFU));
        assert(frame[13] == (uint8_t)(request.generation >> 8U));
        assert(((uint16_t)frame[14] | ((uint16_t)frame[15] << 8U)) ==
               nrf_upstream_protocol_crc16_ccitt_false(frame, 14U));
        assert(nrf_upstream_protocol_decode_height_reference(
                   frame, sizeof(frame), &decoded) == NRF_UPSTREAM_RESULT_OK);
        assert(decoded.action == request.action);
        assert(decoded.request_id == request.request_id);
        assert(decoded.generation == request.generation);
    }

    request.action = NRF_UPSTREAM_HEIGHT_REFERENCE_CAPTURE;
    request.generation = 65535U;
    assert(nrf_upstream_protocol_encode_height_reference(&request, frame) ==
           NRF_UPSTREAM_RESULT_OK);
    frame[8] ^= 1U;
    assert(nrf_upstream_protocol_decode_height_reference(
               frame, sizeof(frame), &decoded) == NRF_UPSTREAM_RESULT_BAD_CRC);

    assert(nrf_upstream_protocol_encode_height_reference(&request, frame) ==
           NRF_UPSTREAM_RESULT_OK);
    assert(nrf_upstream_protocol_decode_height_reference(
               frame, sizeof(frame) - 1U, &decoded) == NRF_UPSTREAM_RESULT_INVALID_FRAME);

    frame[3] = 0x04U;
    refresh_height_reference_crc(frame);
    assert(nrf_upstream_protocol_decode_height_reference(
               frame, sizeof(frame), &decoded) == NRF_UPSTREAM_RESULT_UNSUPPORTED_TYPE);

    assert(nrf_upstream_protocol_encode_height_reference(&request, frame) ==
           NRF_UPSTREAM_RESULT_OK);
    frame[7] = 1U;
    refresh_height_reference_crc(frame);
    assert(nrf_upstream_protocol_decode_height_reference(
               frame, sizeof(frame), &decoded) == NRF_UPSTREAM_RESULT_INVALID_FRAME);

    assert(nrf_upstream_protocol_encode_height_reference(&request, frame) ==
           NRF_UPSTREAM_RESULT_OK);
    frame[6] = 4U;
    refresh_height_reference_crc(frame);
    assert(nrf_upstream_protocol_decode_height_reference(
               frame, sizeof(frame), &decoded) == NRF_UPSTREAM_RESULT_INVALID_FRAME);

    request.request_id = 0U;
    assert(nrf_upstream_protocol_encode_height_reference(&request, frame) ==
           NRF_UPSTREAM_RESULT_REQUEST_ID_INVALID);
}

static void test_imu_calibrate_codec(void)
{
    static const uint16_t generations[] = {0U, UINT16_MAX};
    static const uint8_t actions[] = {
        NRF_UPSTREAM_IMU_CALIBRATE_CAPTURE,
        NRF_UPSTREAM_IMU_CALIBRATE_CLEAR,
    };
    nrf_upstream_imu_calibrate_t request = {
        .action = NRF_UPSTREAM_IMU_CALIBRATE_CAPTURE,
        .request_id = 0x78563412U,
        .generation = 0U,
    };
    nrf_upstream_imu_calibrate_t decoded = {0};
    uint8_t frame[NRF_UPSTREAM_PROTOCOL_IMU_CALIBRATE_LENGTH];

    for (size_t i = 0U; i < sizeof(generations) / sizeof(generations[0]); ++i) {
        request.action = actions[i];
        request.generation = generations[i];
        assert(nrf_upstream_protocol_encode_imu_calibrate(&request, frame) ==
               NRF_UPSTREAM_RESULT_OK);
        assert(frame[0] == 0x47U && frame[1] == 0x53U && frame[2] == 1U);
        assert(frame[3] == NRF_UPSTREAM_MESSAGE_IMU_CALIBRATE);
        assert(frame[4] == 20U && frame[5] == 0U);
        assert(frame[6] == request.action && frame[7] == 0U);
        assert(frame[8] == 0x12U && frame[9] == 0x34U &&
               frame[10] == 0x56U && frame[11] == 0x78U);
        assert(frame[12] == (uint8_t)request.generation);
        assert(frame[13] == (uint8_t)(request.generation >> 8U));
        assert(frame[14] == 0U && frame[15] == 0U &&
               frame[16] == 0U && frame[17] == 0U);
        assert(((uint16_t)frame[18] | ((uint16_t)frame[19] << 8U)) ==
               nrf_upstream_protocol_crc16_ccitt_false(frame, 18U));
        assert(nrf_upstream_protocol_decode_imu_calibrate(
                   frame, sizeof(frame), &decoded) == NRF_UPSTREAM_RESULT_OK);
        assert(decoded.action == request.action);
        assert(decoded.request_id == request.request_id);
        assert(decoded.generation == request.generation);
    }

    request.action = NRF_UPSTREAM_IMU_CALIBRATE_CAPTURE;
    request.generation = 0U;
    assert(nrf_upstream_protocol_encode_imu_calibrate(&request, frame) ==
           NRF_UPSTREAM_RESULT_OK);
    frame[8] ^= 1U;
    assert(nrf_upstream_protocol_decode_imu_calibrate(
               frame, sizeof(frame), &decoded) == NRF_UPSTREAM_RESULT_BAD_CRC);
    assert(nrf_upstream_protocol_encode_imu_calibrate(&request, frame) ==
           NRF_UPSTREAM_RESULT_OK);
    assert(nrf_upstream_protocol_decode_imu_calibrate(
               frame, sizeof(frame) - 1U, &decoded) == NRF_UPSTREAM_RESULT_INVALID_FRAME);
    frame[14] = 1U;
    refresh_imu_calibrate_crc(frame);
    assert(nrf_upstream_protocol_decode_imu_calibrate(
               frame, sizeof(frame), &decoded) == NRF_UPSTREAM_RESULT_INVALID_FRAME);
    assert(nrf_upstream_protocol_encode_imu_calibrate(&request, frame) ==
           NRF_UPSTREAM_RESULT_OK);
    frame[3] = 0x04U;
    refresh_imu_calibrate_crc(frame);
    assert(nrf_upstream_protocol_decode_imu_calibrate(
               frame, sizeof(frame), &decoded) == NRF_UPSTREAM_RESULT_UNSUPPORTED_TYPE);
    request.action = 3U;
    assert(nrf_upstream_protocol_encode_imu_calibrate(&request, frame) ==
           NRF_UPSTREAM_RESULT_INVALID_FRAME);
    request.action = NRF_UPSTREAM_IMU_CALIBRATE_CAPTURE;
    request.request_id = 0U;
    assert(nrf_upstream_protocol_encode_imu_calibrate(&request, frame) ==
           NRF_UPSTREAM_RESULT_REQUEST_ID_INVALID);
}

static void test_remote_snapshot_prefix_and_roundtrip(void)
{
    nrf_upstream_status_t status = make_remote_status();
    nrf_upstream_sensor_snapshot_t sensor = make_sensor_snapshot();
    nrf_upstream_status_t decoded_status;
    nrf_upstream_sensor_snapshot_t decoded_sensor;
    uint8_t status_frame[NRF_UPSTREAM_PROTOCOL_STATUS_LENGTH];
    uint8_t frame[NRF_UPSTREAM_PROTOCOL_REMOTE_SNAPSHOT_LENGTH];

    assert(nrf_upstream_protocol_encode_status(&status, status_frame) == NRF_UPSTREAM_RESULT_OK);
    assert(nrf_upstream_protocol_encode_remote_snapshot(&status, &sensor, frame) == NRF_UPSTREAM_RESULT_OK);
    assert(memcmp(frame, status_frame, sizeof(status_frame)) == 0);
    assert(frame[28] == 0x53U && frame[29] == 0x4EU);
    assert(frame[30] == 3U && frame[31] == 1U);
    assert(frame[32] == 136U && frame[33] == 0U);
    assert(frame[34] == 0x11U && frame[35] == 0x22U && frame[36] == 0x33U && frame[37] == 0x44U);
    assert(frame[50] == 0x01U && frame[57] == 0x08U);
    /* MAX-114 extension: signed altitude, state/blink enums and tilt metric
     * have fixed little-endian offsets after the legacy 100-byte payload. */
    assert(frame[100] == 0x6CU && frame[101] == 0xD9U &&
           frame[102] == 0xFFU && frame[103] == 0xFFU);
    assert(frame[104] == NRF_UPSTREAM_ORIENTATION_STATE_ACCEPTED);
    assert(frame[105] == NRF_ORIENTATION_BLINK_NONE);
    assert(frame[106] == 0x39U && frame[107] == 0x30U &&
           frame[108] == 0x00U && frame[109] == 0x00U);
    assert(frame[110] == 0xC8U && frame[111] == 0xEAU &&
           frame[112] == 0xFFU && frame[113] == 0xFFU);
    assert(frame[114] == NRF_UPSTREAM_REFERENCE_VALID);
    assert(frame[115] == 0U);
    assert(frame[116] == 0x12U && frame[117] == 0x34U);
    assert(frame[118] == 0xD2U && frame[119] == 0x04U);
    assert(frame[120] == 0xD7U && frame[121] == 0xF6U);
    assert(frame[122] == 0x2CU && frame[123] == 0x01U);
    assert(frame[124] == 0x9CU && frame[125] == 0xFFU);
    assert(frame[126] == 0xC8U && frame[127] == 0x00U);
    assert(frame[128] == 0xCFU && frame[129] == 0x03U);
    assert(frame[130] == NRF_UPSTREAM_IMU_CALIBRATION_CALIBRATED);
    assert(frame[131] == 0U);
    assert(frame[132] == 0x78U && frame[133] == 0x56U);
    assert(((uint16_t)frame[134] | ((uint16_t)frame[135] << 8U)) ==
           nrf_upstream_protocol_crc16_ccitt_false(frame, 134U));
    assert(nrf_upstream_protocol_decode_status(frame, NRF_UPSTREAM_PROTOCOL_STATUS_LENGTH, &decoded_status) == NRF_UPSTREAM_RESULT_OK);
    assert(memcmp(&status, &decoded_status, sizeof(status)) == 0);
    assert(nrf_upstream_protocol_decode_remote_snapshot(frame, sizeof(frame), &decoded_status, &decoded_sensor) == NRF_UPSTREAM_RESULT_OK);
    assert(memcmp(&status, &decoded_status, sizeof(status)) == 0);
    assert(memcmp(&sensor, &decoded_sensor, sizeof(sensor)) == 0);
    assert(nrf_upstream_protocol_decode_remote_snapshot(
               frame, sizeof(frame) + 1U, &decoded_status, &decoded_sensor) == NRF_UPSTREAM_RESULT_INVALID_FRAME);
}

static void test_remote_snapshot_corruption_and_validation(void)
{
    nrf_upstream_status_t status = make_remote_status();
    nrf_upstream_sensor_snapshot_t sensor = make_sensor_snapshot();
    nrf_upstream_status_t decoded_status;
    nrf_upstream_sensor_snapshot_t decoded_sensor;
    uint8_t frame[NRF_UPSTREAM_PROTOCOL_REMOTE_SNAPSHOT_LENGTH];

    assert(nrf_upstream_protocol_encode_remote_snapshot(&status, &sensor, frame) == NRF_UPSTREAM_RESULT_OK);
    frame[99] ^= 1U;
    assert(nrf_upstream_protocol_decode_remote_snapshot(frame, sizeof(frame), &decoded_status, &decoded_sensor) == NRF_UPSTREAM_RESULT_BAD_CRC);

    sensor.flags |= 0x80U;
    assert(nrf_upstream_protocol_encode_remote_snapshot(&status, &sensor, frame) == NRF_UPSTREAM_RESULT_INVALID_FRAME);

    sensor = make_sensor_snapshot();
    sensor.flags &= (uint8_t)(
        NRF_UPSTREAM_SENSOR_FLAG_MASK ^
        NRF_UPSTREAM_SENSOR_FLAG_SAMPLE_AVAILABLE
    );
    assert(nrf_upstream_protocol_encode_remote_snapshot(&status, &sensor, frame) == NRF_UPSTREAM_RESULT_INVALID_FRAME);

    sensor = make_sensor_snapshot();
    sensor.fault_mask = NRF_UPSTREAM_SENSOR_VALID_IMU;
    assert(nrf_upstream_protocol_encode_remote_snapshot(&status, &sensor, frame) == NRF_UPSTREAM_RESULT_INVALID_FRAME);

    sensor = make_sensor_snapshot();
    sensor.orientation_state = NRF_UPSTREAM_ORIENTATION_STATE_MAX + 1U;
    assert(nrf_upstream_protocol_encode_remote_snapshot(&status, &sensor, frame) == NRF_UPSTREAM_RESULT_INVALID_FRAME);

    sensor = make_sensor_snapshot();
    sensor.orientation_blink_class = NRF_UPSTREAM_ORIENTATION_BLINK_MAX + 1U;
    assert(nrf_upstream_protocol_encode_remote_snapshot(&status, &sensor, frame) == NRF_UPSTREAM_RESULT_INVALID_FRAME);

    sensor = make_sensor_snapshot();
    assert(nrf_upstream_protocol_encode_remote_snapshot(&status, &sensor, frame) == NRF_UPSTREAM_RESULT_OK);
    frame[104] = NRF_UPSTREAM_ORIENTATION_STATE_MAX + 1U;
    refresh_remote_snapshot_crc_v3(frame);
    assert(nrf_upstream_protocol_decode_remote_snapshot(
               frame, sizeof(frame), &decoded_status, &decoded_sensor) ==
           NRF_UPSTREAM_RESULT_INVALID_FRAME);
    assert(decoded_sensor.request_id == 0U && decoded_sensor.valid_mask == 0U);

    sensor = make_sensor_snapshot();
    assert(nrf_upstream_protocol_encode_remote_snapshot(&status, &sensor, frame) == NRF_UPSTREAM_RESULT_OK);
    frame[105] = NRF_UPSTREAM_ORIENTATION_BLINK_MAX + 1U;
    refresh_remote_snapshot_crc_v3(frame);
    assert(nrf_upstream_protocol_decode_remote_snapshot(
               frame, sizeof(frame), &decoded_status, &decoded_sensor) ==
           NRF_UPSTREAM_RESULT_INVALID_FRAME);
    assert(decoded_sensor.request_id == 0U && decoded_sensor.valid_mask == 0U);

    sensor = make_sensor_snapshot();
    sensor.reference_state = NRF_UPSTREAM_REFERENCE_SENSOR_INVALID + 1U;
    assert(nrf_upstream_protocol_encode_remote_snapshot(&status, &sensor, frame) ==
           NRF_UPSTREAM_RESULT_INVALID_FRAME);

    sensor = make_sensor_snapshot();
    sensor.reference_state = NRF_UPSTREAM_REFERENCE_REJECTED_MOVING;
    assert(nrf_upstream_protocol_encode_remote_snapshot(&status, &sensor, frame) ==
           NRF_UPSTREAM_RESULT_INVALID_FRAME);

    sensor = make_sensor_snapshot();
    sensor.imu_cal_state = NRF_UPSTREAM_IMU_CALIBRATION_SENSOR_INVALID + 1U;
    assert(nrf_upstream_protocol_encode_remote_snapshot(&status, &sensor, frame) ==
           NRF_UPSTREAM_RESULT_INVALID_FRAME);
}

static void test_remote_snapshot_v1_v2_compatibility_and_v3_rejections(void)
{
    nrf_upstream_status_t status = make_remote_status();
    nrf_upstream_status_t decoded_status;
    nrf_upstream_sensor_snapshot_t sensor = make_sensor_snapshot();
    nrf_upstream_sensor_snapshot_t decoded_sensor;
    uint8_t frame[NRF_UPSTREAM_PROTOCOL_REMOTE_SNAPSHOT_LENGTH];
    uint8_t frame_v1[NRF_UPSTREAM_PROTOCOL_REMOTE_SNAPSHOT_V1_LENGTH];
    uint8_t frame_v2[NRF_UPSTREAM_PROTOCOL_REMOTE_SNAPSHOT_V2_LENGTH];

    assert(nrf_upstream_protocol_encode_remote_snapshot(&status, &sensor, frame) ==
           NRF_UPSTREAM_RESULT_OK);
    memcpy(frame_v1, frame, 110U);
    frame_v1[30] = 1U;
    frame_v1[32] = (uint8_t)NRF_UPSTREAM_PROTOCOL_REMOTE_SNAPSHOT_V1_LENGTH;
    frame_v1[33] = 0U;
    refresh_remote_snapshot_crc_v1(frame_v1);
    assert(nrf_upstream_protocol_decode_remote_snapshot(
               frame_v1, sizeof(frame_v1), &decoded_status, &decoded_sensor) ==
           NRF_UPSTREAM_RESULT_OK);
    assert(decoded_sensor.request_id == sensor.request_id);
    assert(decoded_sensor.altitude_mm == sensor.altitude_mm);
    assert(decoded_sensor.relative_z_mm == 0);
    assert(decoded_sensor.reference_state == NRF_UPSTREAM_REFERENCE_NOT_ESTABLISHED);
    assert(decoded_sensor.reference_generation == 0U);
    assert(decoded_sensor.imu_cal_state == NRF_UPSTREAM_IMU_CALIBRATION_NOT_CALIBRATED);
    assert(decoded_sensor.imu_cal_generation == 0U);
    assert(decoded_sensor.gyro_bias_mdps[0] == 0);

    memcpy(frame_v2, frame, 118U);
    frame_v2[30] = 2U;
    frame_v2[32] = (uint8_t)NRF_UPSTREAM_PROTOCOL_REMOTE_SNAPSHOT_V2_LENGTH;
    frame_v2[33] = 0U;
    refresh_remote_snapshot_crc_v2(frame_v2);
    assert(nrf_upstream_protocol_decode_remote_snapshot(
               frame_v2, sizeof(frame_v2), &decoded_status, &decoded_sensor) ==
           NRF_UPSTREAM_RESULT_OK);
    assert(decoded_sensor.relative_z_mm == sensor.relative_z_mm);
    assert(decoded_sensor.reference_state == sensor.reference_state);
    assert(decoded_sensor.reference_generation == sensor.reference_generation);
    assert(decoded_sensor.imu_cal_state == NRF_UPSTREAM_IMU_CALIBRATION_NOT_CALIBRATED);
    assert(decoded_sensor.imu_cal_generation == 0U);
    assert(decoded_sensor.gyro_bias_mdps[0] == 0);

    for (size_t i = 0U; i < 2U; ++i) {
        sensor.imu_cal_generation = i == 0U ? 0U : UINT16_MAX;
        assert(nrf_upstream_protocol_encode_remote_snapshot(&status, &sensor, frame) ==
               NRF_UPSTREAM_RESULT_OK);
        assert(nrf_upstream_protocol_decode_remote_snapshot(
                   frame, sizeof(frame), &decoded_status, &decoded_sensor) ==
               NRF_UPSTREAM_RESULT_OK);
        assert(decoded_sensor.imu_cal_generation == sensor.imu_cal_generation);
    }

    assert(nrf_upstream_protocol_decode_remote_snapshot(
               frame, sizeof(frame) - 1U, &decoded_status, &decoded_sensor) ==
           NRF_UPSTREAM_RESULT_INVALID_FRAME);
    assert(nrf_upstream_protocol_decode_remote_snapshot(
               frame_v2, sizeof(frame_v2) - 1U, &decoded_status, &decoded_sensor) ==
           NRF_UPSTREAM_RESULT_INVALID_FRAME);
    frame[30] = 9U;
    refresh_remote_snapshot_crc_v3(frame);
    assert(nrf_upstream_protocol_decode_remote_snapshot(
               frame, sizeof(frame), &decoded_status, &decoded_sensor) ==
           NRF_UPSTREAM_RESULT_INVALID_FRAME);

    memcpy(frame_v2, frame, 118U);
    frame_v2[30] = 2U;
    frame_v2[32] = (uint8_t)NRF_UPSTREAM_PROTOCOL_REMOTE_SNAPSHOT_V2_LENGTH;
    frame_v2[33] = 0U;
    frame_v2[115] = 1U;
    refresh_remote_snapshot_crc_v2(frame_v2);
    assert(nrf_upstream_protocol_decode_remote_snapshot(
               frame_v2, sizeof(frame_v2), &decoded_status, &decoded_sensor) ==
           NRF_UPSTREAM_RESULT_INVALID_FRAME);

    assert(nrf_upstream_protocol_encode_remote_snapshot(&status, &sensor, frame) ==
           NRF_UPSTREAM_RESULT_OK);
    frame[131] = 1U;
    refresh_remote_snapshot_crc_v3(frame);
    assert(nrf_upstream_protocol_decode_remote_snapshot(
               frame, sizeof(frame), &decoded_status, &decoded_sensor) ==
           NRF_UPSTREAM_RESULT_INVALID_FRAME);
}

static void test_orientation_wire_constants_match_estimator_enums(void)
{
    /*
     * nrf_upstream_protocol.h intentionally duplicates these numeric values
     * instead of including nrf_orientation.h (kept dependency-free for the
     * ESP32 build). This test is the drift guard: if nrf_orientation_state_t
     * or nrf_orientation_blink_class_t's ordering ever changes, this must
     * be updated in lockstep or ESP32's leveling-gate check silently breaks.
     */
    assert((uint8_t)NRF_ORIENTATION_STATE_UNAVAILABLE == 0U);
    assert((uint8_t)NRF_ORIENTATION_STATE_MOVING == 1U);
    assert((uint8_t)NRF_ORIENTATION_STATE_ACCEPTED ==
           NRF_UPSTREAM_ORIENTATION_STATE_ACCEPTED);
    assert((uint8_t)NRF_ORIENTATION_STATE_OUTSIDE ==
           NRF_UPSTREAM_ORIENTATION_STATE_MAX);
    assert((uint8_t)NRF_ORIENTATION_BLINK_NONE == 0U);
    assert((uint8_t)NRF_ORIENTATION_BLINK_SLOW == 1U);
    assert((uint8_t)NRF_ORIENTATION_BLINK_MEDIUM == 2U);
    assert((uint8_t)NRF_ORIENTATION_BLINK_FAST ==
           NRF_UPSTREAM_ORIENTATION_BLINK_MAX);
}

static void test_role_address_contract(void)
{
    assert(nrf_upstream_protocol_address_for_role(NRF_UPSTREAM_ROLE_MAIN) == 0x31U);
    assert(nrf_upstream_protocol_address_for_role(NRF_UPSTREAM_ROLE_REMOTE) == 0x32U);
    assert(nrf_upstream_protocol_address_for_role(NRF_UPSTREAM_ROLE_UNASSIGNED) == 0U);
}

int main(void)
{
    test_crc_known_vector();
    test_crc_empty_and_null_inputs();
    test_assign_exact_layout_and_roundtrip();
    test_assign_rejects_corruption_and_header_errors();
    test_assign_field_validation();
    test_status_exact_layout();
    test_sensor_refresh_layout_and_validation();
    test_sensor_scan_layout_and_validation();
    test_read_window_exact_layout_and_roundtrip();
    test_read_window_decode_rejects_invalid_input();
    test_height_reference_codec();
    test_imu_calibrate_codec();
    test_remote_snapshot_prefix_and_roundtrip();
    test_remote_snapshot_corruption_and_validation();
    test_remote_snapshot_v1_v2_compatibility_and_v3_rejections();
    test_orientation_wire_constants_match_estimator_enums();
    test_role_address_contract();
    return 0;
}

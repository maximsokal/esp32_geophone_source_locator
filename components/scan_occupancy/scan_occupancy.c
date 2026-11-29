#include "scan_occupancy.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "json_number.h"
#include "scan_sha256.h"


#define FIXED_HEADER_BYTES 20U
/* Sanity bound only: production clamps fine voxels to 0.08..0.50 m, fixtures may use coarser grids. */
#define MAX_SUPPORTED_VOXEL_SIZE_M 10.0
/* Below 1 mm a cell is not physically meaningful and the ray sampler (step = voxel / 2) would need an unbounded number of samples. */
#define MIN_SUPPORTED_VOXEL_SIZE_M 0.001
static const uint8_t MAGIC[8] = { 'G', 'O', 'C', 'C', 'U', 'P', 'Y', '1' };


static uint32_t read_u32(const uint8_t *bytes)
{
    return (uint32_t)bytes[0] |
        ((uint32_t)bytes[1] << 8) |
        ((uint32_t)bytes[2] << 16) |
        ((uint32_t)bytes[3] << 24);
}


static int16_t read_i16(const uint8_t *bytes)
{
    return (int16_t)(uint16_t)((uint16_t)bytes[0] | ((uint16_t)bytes[1] << 8));
}


static uint32_t crc32(const uint8_t *bytes, size_t length)
{
    uint32_t crc = 0xFFFFFFFFU;
    for (size_t i = 0U; i < length; ++i) {
        crc ^= bytes[i];
        for (int bit = 0; bit < 8; ++bit) {
            const uint32_t mask = (uint32_t)(-(int32_t)(crc & 1U));
            crc = (crc >> 1) ^ (0xEDB88320U & mask);
        }
    }
    return crc ^ 0xFFFFFFFFU;
}


static int64_t pack_key(int32_t ix, int32_t iy, int32_t iz)
{
    /* Each index fits int16; offset to unsigned 16-bit fields. */
    return ((int64_t)(ix + 32768) << 32) | ((int64_t)(iy + 32768) << 16) | (int64_t)(iz + 32768);
}


static int compare_keys(const void *a, const void *b)
{
    const int64_t left = *(const int64_t *)a;
    const int64_t right = *(const int64_t *)b;
    return left < right ? -1 : (left > right ? 1 : 0);
}


static bool contains_key(const int64_t *keys, size_t count, int64_t key)
{
    size_t low = 0U;
    size_t high = count;
    while (low < high) {
        const size_t mid = low + (high - low) / 2U;
        if (keys[mid] == key) {
            return true;
        }
        if (keys[mid] < key) {
            low = mid + 1U;
        } else {
            high = mid;
        }
    }
    return false;
}


static bool read_number(const cJSON *object, const char *key, double *out)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(object, key);
    if (!cJSON_IsNumber(item) || !isfinite(item->valuedouble)) {
        return false;
    }
    *out = item->valuedouble;
    return true;
}


static bool read_vec3(const cJSON *array, double out[3])
{
    if (!cJSON_IsArray(array) || cJSON_GetArraySize(array) != 3) {
        return false;
    }
    for (int i = 0; i < 3; ++i) {
        const cJSON *item = cJSON_GetArrayItem(array, i);
        if (!cJSON_IsNumber(item) || !isfinite(item->valuedouble)) {
            return false;
        }
        out[i] = item->valuedouble;
    }
    return true;
}


static bool parse_registration(
    const cJSON *item,
    uint32_t schema,
    scan_occupancy_registration_t *out
)
{
    memset(out, 0, sizeof(*out));
    if (item == NULL || cJSON_IsNull(item)) {
        /* null/absent: a valid artifact whose constraint stays disabled. */
        return true;
    }
    if (!cJSON_IsObject(item)) return false;
    const cJSON *source = cJSON_GetObjectItemCaseSensitive(item, "source");
    const cJSON *matrix = cJSON_GetObjectItemCaseSensitive(item, "sensor_to_scan");
    const cJSON *frame = cJSON_GetObjectItemCaseSensitive(item, "frame");
    double geometry_ms = 0.0;
    uint64_t geometry_at_ms = 0U;
    double residual = 0.0;
    double threshold = 0.0;
    if (
        !cJSON_IsString(source) ||
        !read_number(item, "geometry_computed_at_ms", &geometry_ms) ||
        !json_number_to_uint64(geometry_ms, &geometry_at_ms) ||
        !read_number(item, "residual_m", &residual) ||
        !cJSON_IsArray(matrix) || cJSON_GetArraySize(matrix) != 16 ||
        (schema >= SCAN_OCCUPANCY_REGISTERED_SCHEMA &&
         (!read_number(item, "threshold_m", &threshold) || !(threshold > 0.0) ||
          !cJSON_IsString(frame) || strcmp(frame->valuestring, "project_z_up") != 0))
    ) {
        return false;
    }
    for (int i = 0; i < 16; ++i) {
        const cJSON *value = cJSON_GetArrayItem(matrix, i);
        if (!cJSON_IsNumber(value) || !isfinite(value->valuedouble)) {
            return false;
        }
        out->sensor_to_scan[i] = value->valuedouble;
    }
    snprintf(out->source, sizeof(out->source), "%s", source->valuestring);
    out->geometry_computed_at_ms = geometry_at_ms;
    out->residual_m = residual;
    out->threshold_m = threshold;
    if (schema >= SCAN_OCCUPANCY_REGISTERED_SCHEMA) {
        out->present = true;
    } else {
        memset(out, 0, sizeof(*out));
    }
    return true;
}


static esp_err_t parse_header(const char *json, size_t length, scan_occupancy_t *out, size_t *free_count, size_t *occupied_count,
                              size_t *restored_count)
{
    /* NUL-terminated copy: the header is not terminated inside the file. */
    char *text = malloc(length + 1U);
    if (text == NULL) {
        return ESP_ERR_NO_MEM;
    }
    memcpy(text, json, length);
    text[length] = '\0';
    cJSON *root = cJSON_Parse(text);
    free(text);
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        return ESP_ERR_INVALID_ARG;
    }

    double schema_value = 0.0;
    double voxel = 0.0;
    double below = 0.0;
    double frees = 0.0;
    double occupieds = 0.0;
    double created = 0.0;
    size_t free_cells = 0U;
    size_t occupied_cells = 0U;
    uint64_t created_ms = 0U;
    const cJSON *frame_id = cJSON_GetObjectItemCaseSensitive(root, "frame_id");
    const cJSON *envelope = cJSON_GetObjectItemCaseSensitive(root, "envelope");
    const cJSON *saturated = cJSON_GetObjectItemCaseSensitive(root, "saturated");

    const cJSON *restoreds = cJSON_GetObjectItemCaseSensitive(root, "restored_count");
    esp_err_t err = ESP_OK;
    if (!read_number(root, "schema", &schema_value) ||
        (schema_value != (double)SCAN_OCCUPANCY_SCHEMA &&
         schema_value != (double)SCAN_OCCUPANCY_REGISTERED_SCHEMA &&
         schema_value != (double)SCAN_OCCUPANCY_LEGACY_SCHEMA) ||
        (restoreds != NULL) != (schema_value == (double)SCAN_OCCUPANCY_SCHEMA)) {
        err = ESP_ERR_INVALID_VERSION;
    } else if (
        !cJSON_IsString(frame_id) || frame_id->valuestring[0] == '\0' ||
        !read_number(root, "voxel_size_m", &voxel) || !(voxel >= MIN_SUPPORTED_VOXEL_SIZE_M) ||
        voxel > MAX_SUPPORTED_VOXEL_SIZE_M ||
        !read_number(root, "below_surface_m", &below) || below < 0.0 ||
        !read_number(root, "free_count", &frees) ||
        !json_number_to_size(frees, &free_cells) ||
        !read_number(root, "occupied_count", &occupieds) ||
        !json_number_to_size(occupieds, &occupied_cells) ||
        !read_number(root, "created_at_ms", &created) ||
        !json_number_to_uint64(created, &created_ms) ||
        !parse_registration(
            cJSON_GetObjectItemCaseSensitive(root, "registration"),
            (uint32_t)schema_value,
            &out->registration)
    ) {
        err = ESP_ERR_INVALID_ARG;
    } else {
        snprintf(out->frame_id, sizeof(out->frame_id), "%s", frame_id->valuestring);
        out->voxel_size_m = voxel;
        out->below_surface_m = below;
        out->saturated = cJSON_IsTrue(saturated);
        out->created_at_ms = created_ms;
        out->has_scan_sha256 = false;
        const cJSON *scan_sha = cJSON_GetObjectItemCaseSensitive(root, "scan_sha256");
        if (scan_sha != NULL && !cJSON_IsNull(scan_sha)) {
            if (cJSON_IsString(scan_sha) && scan_sha256_from_hex(scan_sha->valuestring, out->scan_sha256)) out->has_scan_sha256 = true;
            else err = ESP_ERR_INVALID_ARG;
        }
        out->has_envelope = false;
        if (err == ESP_OK && cJSON_IsObject(envelope)) {
            if (
                !read_vec3(cJSON_GetObjectItemCaseSensitive(envelope, "min"), out->envelope_min) ||
                !read_vec3(cJSON_GetObjectItemCaseSensitive(envelope, "max"), out->envelope_max)
            ) {
                err = ESP_ERR_INVALID_ARG;
            } else if (
                /* An inverted box would classify every point OUTSIDE and veto every source candidate without any measured FREE air. */
                out->envelope_min[0] > out->envelope_max[0] ||
                out->envelope_min[1] > out->envelope_max[1] ||
                out->envelope_min[2] > out->envelope_max[2]
            ) {
                err = ESP_ERR_INVALID_ARG;
            } else {
                out->has_envelope = true;
            }
        }
        *free_count = free_cells;
        *occupied_count = occupied_cells;
        /* absent in an artifact without restored cells */
        *restored_count = 0U;
        double restored_value = 0.0;
        if (err == ESP_OK && restoreds != NULL &&
            (!read_number(root, "restored_count", &restored_value) || !json_number_to_size(restored_value, restored_count))) {
            err = ESP_ERR_INVALID_ARG;
        }
    }

    cJSON_Delete(root);
    return err;
}


static int64_t *read_keys(const uint8_t *payload, size_t count)
{
    int64_t *keys = malloc((count > 0U ? count : 1U) * sizeof(int64_t));
    if (keys == NULL) {
        return NULL;
    }
    for (size_t i = 0U; i < count; ++i) {
        const uint8_t *cell = payload + i * 6U;
        keys[i] = pack_key(read_i16(cell), read_i16(cell + 2), read_i16(cell + 4));
    }
    qsort(keys, count, sizeof(int64_t), compare_keys);
    return keys;
}


static bool has_duplicate_keys(const int64_t *keys, size_t count)
{
    for (size_t i = 1U; i < count; ++i) {
        if (keys[i - 1U] == keys[i]) {
            return true;
        }
    }
    return false;
}


static bool key_lists_intersect(
    const int64_t *left,
    size_t left_count,
    const int64_t *right,
    size_t right_count
)
{
    size_t left_index = 0U;
    size_t right_index = 0U;
    while (left_index < left_count && right_index < right_count) {
        if (left[left_index] == right[right_index]) {
            return true;
        }
        if (left[left_index] < right[right_index]) {
            ++left_index;
        } else {
            ++right_index;
        }
    }
    return false;
}


esp_err_t scan_occupancy_parse(
    const uint8_t *data,
    size_t length,
    scan_occupancy_t *out
)
{
    if (data == NULL || out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(out, 0, sizeof(*out));

    if (length < FIXED_HEADER_BYTES || length > SCAN_OCCUPANCY_MAX_BYTES) {
        return ESP_ERR_INVALID_SIZE;
    }
    if (memcmp(data, MAGIC, sizeof(MAGIC)) != 0) {
        return ESP_ERR_INVALID_VERSION;
    }
    const uint32_t header_length = read_u32(data + 8);
    const uint32_t payload_length = read_u32(data + 12);
    if (
        header_length == 0U ||
        (uint64_t)FIXED_HEADER_BYTES + header_length + payload_length != (uint64_t)length
    ) {
        return ESP_ERR_INVALID_SIZE;
    }
    if (crc32(data + FIXED_HEADER_BYTES, length - FIXED_HEADER_BYTES) != read_u32(data + 16)) {
        return ESP_ERR_INVALID_CRC;
    }

    size_t free_count = 0U;
    size_t occupied_count = 0U;
    size_t restored_count = 0U;
    esp_err_t err = parse_header(
        (const char *)(data + FIXED_HEADER_BYTES), header_length, out, &free_count, &occupied_count, &restored_count
    );
    if (err != ESP_OK) {
        memset(out, 0, sizeof(*out));
        return err;
    }
    /* each count is bounded by the payload before they are added: the sum cannot wrap */
    if (free_count > payload_length / 6U || occupied_count > payload_length / 6U || restored_count > payload_length / 6U ||
        (uint64_t)payload_length != 6ULL * ((uint64_t)free_count + (uint64_t)occupied_count + (uint64_t)restored_count)) {
        memset(out, 0, sizeof(*out));
        return ESP_ERR_INVALID_SIZE;
    }

    const uint8_t *payload = data + FIXED_HEADER_BYTES + header_length;
    out->free_keys = read_keys(payload, free_count);
    out->occupied_keys = read_keys(payload + 6U * free_count, occupied_count);
    out->restored_keys = read_keys(payload + 6U * (free_count + occupied_count), restored_count);
    if (out->free_keys == NULL || out->occupied_keys == NULL || out->restored_keys == NULL) {
        scan_occupancy_free(out);
        return ESP_ERR_NO_MEM;
    }
    out->free_count = free_count;
    out->occupied_count = occupied_count;
    out->restored_count = restored_count;
    if (has_duplicate_keys(out->free_keys, free_count) ||
        has_duplicate_keys(out->occupied_keys, occupied_count) ||
        has_duplicate_keys(out->restored_keys, restored_count) ||
        key_lists_intersect(out->free_keys, free_count, out->occupied_keys, occupied_count) ||
        key_lists_intersect(out->free_keys, free_count, out->restored_keys, restored_count) ||
        key_lists_intersect(out->occupied_keys, occupied_count, out->restored_keys, restored_count)) {
        scan_occupancy_free(out);
        return ESP_ERR_INVALID_ARG;
    }
    return ESP_OK;
}


void scan_occupancy_free(scan_occupancy_t *occupancy)
{
    if (occupancy == NULL) {
        return;
    }
    free(occupancy->free_keys);
    free(occupancy->occupied_keys);
    free(occupancy->restored_keys);
    memset(occupancy, 0, sizeof(*occupancy));
}


scan_occupancy_class_t scan_occupancy_classify(
    const scan_occupancy_t *occupancy,
    const double point_scan[3]
)
{
    if (occupancy == NULL || point_scan == NULL || !(occupancy->voxel_size_m > 0.0)) {
        return SCAN_OCCUPANCY_UNKNOWN;
    }

    int32_t index[3];
    for (int axis = 0; axis < 3; ++axis) {
        if (!isfinite(point_scan[axis])) {
            return SCAN_OCCUPANCY_UNKNOWN;
        }
        const double cell = floor(point_scan[axis] / occupancy->voxel_size_m);
        if (cell < -32768.0 || cell > 32767.0) {
            return occupancy->has_envelope ? SCAN_OCCUPANCY_OUTSIDE : SCAN_OCCUPANCY_UNKNOWN;
        }
        index[axis] = (int32_t)cell;
    }

    const int64_t key = pack_key(index[0], index[1], index[2]);
    if (contains_key(occupancy->free_keys, occupancy->free_count, key)) {
        return SCAN_OCCUPANCY_FREE;
    }
    if (contains_key(occupancy->occupied_keys, occupancy->occupied_count, key)) {
        return SCAN_OCCUPANCY_OCCUPIED;
    }
    /* a restored cell is not a measurement: UNKNOWN wherever it lies (above the envelope, "outside" would mean open air) */
    if (contains_key(occupancy->restored_keys, occupancy->restored_count, key)) {
        return SCAN_OCCUPANCY_UNKNOWN;
    }

    if (occupancy->has_envelope) {
        for (int axis = 0; axis < 3; ++axis) {
            const double low = occupancy->envelope_min[axis] - (axis == 2 ? occupancy->below_surface_m : 0.0);
            if (point_scan[axis] < low || point_scan[axis] > occupancy->envelope_max[axis]) {
                return SCAN_OCCUPANCY_OUTSIDE;
            }
        }
    }
    return SCAN_OCCUPANCY_UNKNOWN;
}


const char *scan_occupancy_registration_reason(
    const scan_occupancy_t *occupancy,
    uint64_t geometry_computed_at_ms
)
{
    if (
        occupancy == NULL ||
        !occupancy->registration.present ||
        geometry_computed_at_ms == 0U ||
        occupancy->registration.geometry_computed_at_ms != geometry_computed_at_ms
    ) {
        return "invalid_registration";
    }

    const double residual_m = occupancy->registration.residual_m;
    const double threshold_m = occupancy->registration.threshold_m;
    if (
        !isfinite(residual_m) || residual_m < 0.0 ||
        !isfinite(threshold_m) || !(threshold_m > 0.0) ||
        residual_m > threshold_m
    ) {
        return "invalid_registration";
    }

    const double *m = occupancy->registration.sensor_to_scan;
    for (size_t i = 0U; i < 16U; ++i) {
        if (!isfinite(m[i])) {
            return "invalid_registration";
        }
    }
    if (m[12] != 0.0 || m[13] != 0.0 || m[14] != 0.0 || m[15] != 1.0) {
        return "invalid_registration";
    }
    /* Rotation block must be orthonormal within the existing 1e-3 tolerance. */
    for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 3; ++c) {
            double dot = 0.0;
            for (int k = 0; k < 3; ++k) {
                dot += m[r * 4 + k] * m[c * 4 + k];
            }
            if (fabs(dot - (r == c ? 1.0 : 0.0)) > 1e-3) {
                return "invalid_registration";
            }
        }
    }

    const double determinant =
        m[0] * (m[5] * m[10] - m[6] * m[9]) -
        m[1] * (m[4] * m[10] - m[6] * m[8]) +
        m[2] * (m[4] * m[9] - m[5] * m[8]);
    if (fabs(determinant - 1.0) <= 1e-3) {
        return NULL;
    }
    if (determinant < 0.0 && fabs(determinant + 1.0) <= 1e-3) {
        return "reflected_transform";
    }
    return "invalid_registration";
}


bool scan_occupancy_registration_usable(
    const scan_occupancy_t *occupancy,
    uint64_t geometry_computed_at_ms
)
{
    return scan_occupancy_registration_reason(occupancy, geometry_computed_at_ms) == NULL;
}


void scan_occupancy_sensor_to_scan(
    const scan_occupancy_t *occupancy,
    const double point_sensor[3],
    double point_scan[3]
)
{
    const double *m = occupancy->registration.sensor_to_scan;
    for (int r = 0; r < 3; ++r) {
        point_scan[r] =
            m[r * 4 + 0] * point_sensor[0] +
            m[r * 4 + 1] * point_sensor[1] +
            m[r * 4 + 2] * point_sensor[2] +
            m[r * 4 + 3];
    }
}

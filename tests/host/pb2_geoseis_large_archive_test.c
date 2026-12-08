#include "seismic_recorder_internal.h"

#include <assert.h>
#include <stdint.h>
#include <string.h>

/* An independently generated contiguous GEOSEIS1 v2 stream avoids allocating
 * a multi-GiB fixture while exercising the real sequential block parser. */
static const uint64_t prefix_bytes = 68;
static const uint64_t block_bytes = 2068;
static const uint64_t frames_per_block = 256;
static unsigned repaired_blocks;

static esp_err_t read_synthetic(void *context, uint64_t offset, void *out, size_t size)
{
    const uint64_t last_boundary = *(const uint64_t *)context;
    if (offset == 0) {
        const seismic_recorder_binary_header_t header = {
            .magic = {'G', 'E', 'O', 'S', 'E', 'I', 'S', '1'}, .version = 2, .channel_count = 4,
            .sample_rate_hz = 500, .frame_size_bytes = 8,
        };
        assert(size == sizeof(header));
        memcpy(out, &header, size);
    } else if (offset == 24) {
        const seismic_recorder_binary_v2_metadata_t metadata = {
            .scale_uv_per_lsb = {2.0f, 2.0f, 2.0f, 2.0f},
            .input_range_v = 5.0f, .oversampling_ratio = 4, .spi_clock_hz = 10000000U,
        };
        assert(size == sizeof(metadata));
        memcpy(out, &metadata, size);
    } else {
        assert(offset >= prefix_bytes);
        const uint64_t block_index = (offset - prefix_bytes) / block_bytes;
        const uint64_t within_block = (offset - prefix_bytes) % block_bytes;
        if (within_block == 0) {
            const uint64_t first_frame = block_index * frames_per_block;
            const seismic_recorder_binary_v2_block_header_t block = {
                .first_sample_index = first_frame, .first_timestamp_us = first_frame * 2000,
                .frame_count = 256,
            };
            assert(size == sizeof(block));
            memcpy(out, &block, size);
        } else {
            assert(offset > last_boundary && within_block == 20);
            const int16_t codes[4] = {42, -51, 100, -100};
            assert(size == sizeof(codes));
            memcpy(out, codes, size);
        }
    }
    return ESP_OK;
}

static esp_err_t write_repaired_tail(void *context, uint64_t offset, const void *data, size_t size)
{
    const uint64_t tail_offset = *(const uint64_t *)context;
    assert(offset == tail_offset && offset > (UINT64_C(4) << 30));
    assert(size == sizeof(seismic_recorder_binary_v2_block_header_t));
    const seismic_recorder_binary_v2_block_header_t *block = data;
    assert(block->frame_count == 3 && block->flags == 0);
    assert(block->first_sample_index == ((offset - prefix_bytes) / block_bytes) * frames_per_block);
    ++repaired_blocks;
    return ESP_OK;
}

int main(void)
{
    const uint64_t blocks = ((UINT64_C(4) << 30) / block_bytes) + 2;
    const uint64_t file_size = prefix_bytes + blocks * block_bytes;
    uint64_t boundary = 0;
    const seismic_recorder_session_summary_t summary = {
        .complete = true, .readable = true, .format_version = 2,
        .sample_rate_hz = 500, .channel_count = 4,
        .samples_written = blocks * frames_per_block,
    };
    seismic_recorder_samples_reader_t reader;
    assert(seismic_recorder_samples_reader_open(read_synthetic, &boundary, file_size, &summary, &reader) == ESP_OK);
    uint64_t consumed = 0;
    for (unsigned gib = 2; gib <= 4; gib += 2) {
        boundary = (uint64_t)gib << 30;
        const uint64_t first_block_after_boundary = (boundary - prefix_bytes) / block_bytes + 1;
        const uint64_t target = first_block_after_boundary * frames_per_block;
        assert(seismic_recorder_samples_reader_skip(read_synthetic, &boundary, &reader, target - consumed) == ESP_OK);
        seismic_frame_t frame;
        size_t count = 0;
        uint64_t first_sample_index = 0;
        assert(seismic_recorder_samples_reader_next(read_synthetic, &boundary, &reader,
            &frame, 1, &count, &first_sample_index, NULL) == ESP_OK);
        assert(count == 1 && first_sample_index == target && frame.timestamp_us == (int64_t)(target * 2000));
        assert(frame.channel_uv[0] == 84.0f && frame.channel_uv[1] == -102.0f);
        consumed = target + 1;
    }
    uint64_t tail_offset = file_size;
    uint64_t recovered = 0;
    uint64_t target_bytes = 0;
    uint16_t version = 0;
    /* Three complete int16 frames and four bytes of the next frame survived. */
    assert(seismic_recorder_samples_recover_source(read_synthetic, write_repaired_tail, &tail_offset,
        tail_offset + 20 + 3 * 8 + 4, 500, 4, &recovered, &target_bytes, &version) == ESP_OK);
    assert(repaired_blocks == 1 && version == 2 && recovered == blocks * frames_per_block + 3);
    assert(target_bytes == tail_offset + 20 + 3 * 8);
    return 0;
}

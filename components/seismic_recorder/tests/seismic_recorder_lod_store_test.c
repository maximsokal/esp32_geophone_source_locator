/* The disposable waveform index written next to samples.bin: what reaches the SD card. */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "seismic_recorder_lod.h"
#include "seismic_recorder_lod_store.h"
#include "storage_manager.h"

#define SESSION "."
#define LOD SESSION "/waveform-lod64.bin"

static int s_held;
static bool s_storage_refuses;

esp_err_t storage_manager_operation_begin(void)
{
    if (s_storage_refuses) return ESP_ERR_INVALID_STATE;
    ++s_held;
    return ESP_OK;
}
void storage_manager_operation_end(void) { assert(s_held > 0); --s_held; }

static seismic_frame_t frame(uint64_t n)
{
    seismic_frame_t f = {.timestamp_us = (int64_t)(1000 + n * 2000)};
    for (unsigned ch = 0U; ch < SEISMIC_CHANNEL_COUNT; ++ch) f.channel_uv[ch] = (float)(n % 64U) - (float)ch;
    return f;
}

static void append(uint64_t *next, size_t count)
{
    static seismic_frame_t frames[20000];
    for (size_t i = 0U; i < count; ++i) frames[i] = frame((*next)++);
    assert(seismic_recorder_lod_store_append(frames, count) == ESP_OK);
}

static long read_file(seismic_recorder_lod_file_header_t *header, seismic_recorder_lod_record_t *records, size_t max)
{
    FILE *file = fopen(LOD, "rb");
    if (!file) return -1;
    assert(fread(header, sizeof(*header), 1U, file) == 1U);
    const size_t n = records ? fread(records, sizeof(*records), max, file) : 0U;
    (void)n;
    assert(fseek(file, 0L, SEEK_END) == 0);
    const long size = ftell(file);
    fclose(file);
    return size;
}

static void a_closed_index_holds_every_whole_block(void)
{
    static const size_t chunks[] = {1, 63, 64, 65, 255, 256, 257, 4096, 7, 9000, 33};
    uint64_t next = 0U;
    assert(seismic_recorder_lod_store_begin(SESSION, 500U) == ESP_OK);
    for (size_t i = 0U; i < sizeof(chunks) / sizeof(chunks[0]); ++i) append(&next, chunks[i]);
    assert(seismic_recorder_lod_store_close() == ESP_OK);
    assert(!seismic_recorder_lod_store_is_active() && s_held == 0);

    static seismic_recorder_lod_record_t records[512];
    seismic_recorder_lod_file_header_t header;
    uint64_t expected_size = 0U;
    assert(seismic_recorder_lod_expected_file_size(next, &expected_size));
    assert((uint64_t)read_file(&header, records, 512U) == expected_size);
    assert(seismic_recorder_lod_header_valid(&header, 500U) && seismic_recorder_lod_header_is_complete(&header));
    for (uint64_t r = 0U; r < next / 64U; ++r) {
        assert(records[r].first_session_frame == r * 64U && records[r].frame_count == 64U);
        assert(records[r].start_timestamp_us == (int64_t)(1000 + r * 64U * 2000U));
        assert(records[r].end_timestamp_us == records[r].start_timestamp_us + 63 * 2000);
        assert(records[r].min_uv[1] == -1.0f && records[r].max_uv[1] == 62.0f);
    }
}

static void an_unclosed_index_is_not_marked_complete(void)
{
    uint64_t next = 0U;
    assert(seismic_recorder_lod_store_begin(SESSION, 500U) == ESP_OK);
    append(&next, 640U);
    assert(seismic_recorder_lod_store_flush(true) == ESP_OK);
    seismic_recorder_lod_file_header_t header;
    assert(read_file(&header, NULL, 0U) == 32 + 10 * 64);
    assert(!seismic_recorder_lod_header_is_complete(&header));
    seismic_recorder_lod_store_abort();
    assert(read_file(&header, NULL, 0U) == -1 && s_held == 0);
}

static void a_refused_final_write_never_yields_a_complete_index(void)
{
    uint64_t next = 0U;
    assert(seismic_recorder_lod_store_begin(SESSION, 500U) == ESP_OK);
    append(&next, 128U);
    s_storage_refuses = true;
    assert(seismic_recorder_lod_store_close() == ESP_ERR_INVALID_STATE);
    s_storage_refuses = false;
    assert(!seismic_recorder_lod_store_is_active());
    seismic_recorder_lod_file_header_t header;
    assert(read_file(&header, NULL, 0U) >= 0 && !seismic_recorder_lod_header_is_complete(&header));
    assert(remove(LOD) == 0);
}

static void bad_arguments_leave_no_index(void)
{
    assert(seismic_recorder_lod_store_begin(NULL, 500U) == ESP_ERR_INVALID_ARG);
    assert(seismic_recorder_lod_store_begin(SESSION, 0U) == ESP_ERR_INVALID_ARG);
    seismic_frame_t one = frame(0U);
    assert(seismic_recorder_lod_store_append(&one, 1U) == ESP_ERR_INVALID_STATE);
    assert(seismic_recorder_lod_store_close() == ESP_OK);
}

int main(void)
{
    (void)remove(LOD);
    bad_arguments_leave_no_index();
    a_closed_index_holds_every_whole_block();
    an_unclosed_index_is_not_marked_complete();
    a_refused_final_write_never_yields_a_complete_index();
    (void)remove(LOD);
    puts("PASS seismic_recorder_lod_store");
    return 0;
}

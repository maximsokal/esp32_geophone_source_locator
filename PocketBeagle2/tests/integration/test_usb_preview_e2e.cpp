#include "pb2/runtime/pipeline.hpp"
#include <algorithm>
#include <chrono>
#include <fstream>
#include <filesystem>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sys/socket.h>
#include <unistd.h>
extern "C" {
#include "pb2_uart_bridge.h"
#include "seismic_buffer.h"
#include "pb2_preview.h"
#include "pb2_storage_wire.h"
#include "ui_measurement_trace.h"
esp_err_t test_request_preview_json(char *, size_t);
#include "usb_storage_test_hal.h"
}
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "line %d: %s\n", __LINE__, #x); std::abort(); } } while (0)

static void check_charts(const seismic_frame_t *frames, size_t count, const std::string &output = {})
{
    char json[16384]{};
    CHECK(test_request_preview_json(json, sizeof(json)) == ESP_OK);
    if (!output.empty()) {
        std::ofstream out(output);
        CHECK(out << json);
    }
    pb2_preview_status_t p{};
    pb2_preview_get_status(&p);
    const auto generation = std::string("\"preview_generation\":") + std::to_string(p.generation) + ",";
    CHECK(std::strstr(json, generation.c_str()));
    const auto idx = std::string("\"first_index\":") +
        std::to_string(p.last_source_index - (count - 1) * p.source_stride) +
        ",\"last_index\":" + std::to_string(p.last_source_index) + ",\"source_stride\":" +
        std::to_string(p.source_stride);
    CHECK(std::strstr(json, idx.c_str()));
    const char *cursor = json;
    int32_t lo[4][48]{}, hi[4][48]{};
    CHECK(count <= 48);
    ui_measurement_trace_reduce(frames, count, lo, hi);
    double mean[4]{};
    for (size_t i = 0; i < count; ++i)
        for (int c = 0; c < 4; ++c) mean[c] += frames[i].channel_uv[c] / double(count);
    for (size_t i = 0; i < count; ++i) {
        for (int c = 0; c < 4; ++c) {
            const auto value = frames[i].channel_uv[c];
            char expected[128];
            std::snprintf(expected, sizeof(expected), "{\"id\":%d,\"min_uv\":%.3f,\"max_uv\":%.3f}",
                          c + 1, value, value);
            cursor = std::strstr(cursor, expected);
            CHECK(cursor);
            cursor += std::strlen(expected);
            const auto x = 48 - count + i;
            CHECK(std::abs(lo[c][x] - (value - mean[c])) <= 1);
            CHECK(lo[c][x] == hi[c][x]);
        }
    }
    CHECK(!std::strstr(cursor, "\"min_uv\""));
}

// The optional directory comes from tests/python/capture_pru_preview.py.
// The byte-for-byte reference was computed at V1..V8 before serialisation.
static void replay(const std::string &base, bool dual, int fd)
{
    using namespace pb2;
    runtime::PipelineConfig cfg{};
    cfg.source_kind = runtime::PipelineSourceKind::PruSnapshotFile;
    cfg.pru_path = base + ".shm";
    cfg.sample_rate_hz = 500;
    cfg.preview_target_hz = 500;
    cfg.profile = dual ? acquisition::AdcWiringProfile::SerialDualDout
                       : acquisition::AdcWiringProfile::SerialSingleDout;
    cfg.session_epoch = 42;
    cfg.boot_epoch = 17;
    cfg.uart_fd = fd;
    cfg.enable_dsp = false;
    cfg.record_base_path = base + "." + std::to_string(getpid()) + ".bin";
    std::ifstream reference(base + ".adc", std::ios::binary);
    std::vector<int16_t> codes;
    int16_t code;
    while (reference.read(reinterpret_cast<char *>(&code), 2)) codes.push_back(code);
    const size_t n = codes.size() / 4;
    CHECK(n > 16 && n <= 32);
    runtime::RuntimePipeline pipeline(cfg);
    std::atomic<bool> stop{false};
    const auto rep = pipeline.run(stop);
    if (!rep.ok) std::fprintf(stderr, "%s\n", rep.error_message.c_str());
    CHECK(rep.ok && rep.frames_acquired == n && rep.frames_written == n && rep.dropped_frames == 0);
    CHECK(pb2_uart_bridge_poll_once() == ESP_OK);
    pb2_preview_status_t status{};
    pb2_preview_get_status(&status);
    CHECK(status.state == PB2_PREVIEW_LIVE && status.samples == n);
    static const uint8_t dual_inputs[4] = {1, 2, 5, 6}; // G1..G4 per schematic
    for (int ch = 0; ch < 4; ++ch) CHECK(status.channels[ch].input == (dual ? dual_inputs[ch] : ch + 1));
    seismic_frame_t frames[32]{};
    seismic_buffer_info_t info{};
    uint64_t cursor = 0, indices[32]{}, dropped = 0;
    size_t count = 0;
    CHECK(seismic_buffer_copy_since_with_source_indices(&cursor, frames, indices, 32,
        &count, &dropped, &info) == ESP_OK);
    CHECK(count == n && info.total_frames == n && dropped == 0);
    std::ifstream record(rep.recorded_file_path, std::ios::binary);
    record.seekg(68); // GEOSEIS v2 base header + metadata
    size_t offset = 0;
    while (offset < n) {
        uint64_t first, time;
        uint16_t length, flags;
        CHECK(record.read(reinterpret_cast<char *>(&first), 8));
        CHECK(record.read(reinterpret_cast<char *>(&time), 8));
        CHECK(record.read(reinterpret_cast<char *>(&length), 2));
        CHECK(record.read(reinterpret_cast<char *>(&flags), 2));
        CHECK(first == offset && length > 0 && length <= n - offset);
        CHECK(time == uint64_t(frames[first].timestamp_us));
        for (size_t i = first; i < first + length; ++i) {
            CHECK(indices[i] == i && frames[i].timestamp_us == frames[0].timestamp_us + int64_t(i*2000));
            for (unsigned ch = 0; ch < 4; ++ch) {
                CHECK(record.read(reinterpret_cast<char *>(&code), 2));
                CHECK(code == codes[4*i+ch]);
                CHECK(std::abs(frames[i].channel_uv[ch] - code * (5000000.0/32768)) < 0.01);
            }
        }
        offset += length;
    }
    CHECK(record.peek() == EOF);
    check_charts(frames, n, base + ".json");
    std::printf("%s: %zu frames matched PRU, GEOSEIS, USB, ADC, TFT and HTTP\n", base.c_str(), n);
    record.close();
    std::filesystem::remove(rep.recorded_file_path);
}

int main(int argc, char **argv) {
    int fd[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, fd) == 0);
    test_usb_attach(fd[0]);
    CHECK(seismic_buffer_init() == ESP_OK);
    CHECK(pb2_uart_bridge_init() == ESP_OK);
    pb2_uart_bridge_set_epochs(31, 42);
    pb2_uart_bridge_tick(100);
    uint32_t seq = 0;
    auto deliver = [&](uint8_t type, uint32_t session, const uint8_t *data, uint16_t size) {
        pb2_frame_header_t hdr{PB2_PROTO_VERSION, type, 0, ++seq, 17, session, size};
        if (type == PB2_MSG_STORAGE_STATUS) hdr.flags = PB2_STORAGE_DIAGNOSTICS_V1;
        uint8_t wire[PB2_PROTO_MAX_COBS_BYTES + 1];
        size_t len = 0;
        CHECK(pb2_wire_encode(&hdr, data, wire, sizeof(wire), &len) == PB2_PROTO_OK);
        CHECK(write(fd[1], wire, 7) == 7);
        CHECK(pb2_uart_bridge_poll_once() == ESP_OK);
        CHECK(write(fd[1], wire + 7, len - 7) == ssize_t(len - 7));
        CHECK(pb2_uart_bridge_poll_once() == ESP_OK);
    };
    auto capabilities = [&]() {
        const pb2_capabilities_payload_t caps{0xff, 115200, 2, 4};
        uint8_t buffer[32];
        uint16_t size = 0;
        CHECK(pb2_encode_capabilities(&caps, buffer, sizeof(buffer), &size) == PB2_PROTO_OK);
        deliver(PB2_MSG_CAPABILITIES, 42, buffer, size);
    };
    capabilities();
    uint32_t lost = 0;
    char line[PB2_PROTO_MAX_PAYLOAD + 1]{};
    const auto report = [&](uint32_t session, const char *text) {
        deliver(PB2_MSG_STORAGE_STATUS, session, reinterpret_cast<const uint8_t*>(text), std::strlen(text));
    };
    report(41, "ADC8 old");
    CHECK(!pb2_uart_bridge_take_adc8(line, &lost));
    report(42, "ADC8 one");
    report(42, "SUMMARY two");
    CHECK(pb2_uart_bridge_take_adc8(line, &lost) && !std::strcmp(line, "ADC8 one") && lost == 0);
    CHECK(!pb2_uart_bridge_take_adc8(line, &lost));
    report(42, "ADC8 three");
    report(42, "ADC8 four");
    CHECK(pb2_uart_bridge_take_adc8(line, &lost) && !std::strcmp(line, "ADC8 four") && lost == 1);
    const bool swap = argc == 2 && std::strcmp(argv[1], "--swap-g2-g3") == 0;
    const bool bench = argc == 2 && std::strcmp(argv[1], "--benchmark") == 0;
    if (argc == 2 && !swap && !bench) {
        replay(std::string(argv[1]) + "/single", false, fd[1]);
        replay(std::string(argv[1]) + "/dual", true, fd[1]);
    }
    // Check diagnostic publication separately from the normal four graph samples.
    {
        pb2_preview_block_t block{};
        block.first_sample_index = 468;
        block.first_timestamp_us = 936000;
        block.source_sample_rate_hz = 500;
        block.decimation_factor = 1;
        block.frame_count = 32;
        block.block_flags = PB2_PREVIEW_FLAG_GAP_BEFORE;
        block.clock_domain = PB2_CLOCK_PB2_PRU_US;
        block.sample_format = PB2_SAMPLE_FMT_INT16_ADC;
        block.channel_count = 4;
        const uint8_t inputs[] = {1,2,5,6};
        std::copy_n(inputs, 4, block.channel_map);
        uint8_t data[PB2_PROTO_MAX_PAYLOAD];
        uint16_t size = 0;
        CHECK(pb2_encode_preview_block(&block, data, sizeof(data), &size) == PB2_PROTO_OK);
        deliver(PB2_MSG_PREVIEW_BLOCK, 42, data, size);
        pb2_preview_status_t preview{};
        pb2_preview_get_status(&preview);
        CHECK(preview.last_source_index == 499 && preview.source_stride == 1);
        pb2_adc8_t adc{}, copy{};
        adc.generation = preview.generation;
        adc.last = 499;
        adc.low[3] = -32768;
        adc.latest[3] = -101;
        adc.high[3] = 32767;
        adc.cables[2] = {"ABCD1234", 3, 400, PB2_CABLE_DROP, 4, 26845, 339};
        pb2_adc8_publish(&adc);
        char response[16384]{};
        CHECK(test_request_preview_json(response, sizeof(response)) == ESP_OK);
        CHECK(std::strstr(response, "\"inputs\":[[0,0,0],[0,0,0],[0,0,0],[-32768,-101,32767]"));
        CHECK(std::strstr(response, "\"id\":\"ABCD1234\",\"step\":3,\"down_at\":400,\"result\":\"drop\",\"input\":4"));
        CHECK(pb2_adc8_read(&preview, &copy) && copy.latest[3] == -101);
        auto changed = preview;
        ++changed.generation;
        CHECK(!pb2_adc8_read(&changed, &copy));
        changed = preview;
        changed.last_source_index = 498;
        CHECK(!pb2_adc8_read(&changed, &copy));
        changed.last_source_index = 1500;
        CHECK(!pb2_adc8_read(&changed, &copy));
        pb2_adc8_publish(nullptr);
        CHECK(!pb2_adc8_read(&preview, &copy));
    }
    const int16_t codes[] = {1024, -2048, 4096, -8192};
    uint64_t now = 100;
    pb2_preview_status_t status{};
    /* 0: single V1..V4; 1, 2: dual V1,V2,V5,V6; 3: alternate sender V2,V1,V6,V5. */
    for (int scenario = 0; scenario < 4; ++scenario) {
        const int dual = scenario != 0;
        pb2_preview_block_t block{};
        block.first_sample_index = 100;
        block.first_timestamp_us = 123000;
        block.source_sample_rate_hz = scenario >= 2 ? 200000 : 500;
        block.decimation_factor = scenario >= 2 ? 2000 : 5;
        block.frame_count = 32;
        block.block_flags = PB2_PREVIEW_FLAG_GAP_BEFORE;
        block.clock_domain = PB2_CLOCK_PB2_PRU_US;
        block.sample_format = PB2_SAMPLE_FMT_INT16_ADC;
        block.channel_count = 4;
        static const uint8_t wired[4] = {2, 1, 6, 5};
        for (int ch = 0; ch < 4; ++ch) {
            block.channel_map[ch] = scenario == 3 ? wired[ch] : ch + 1 + ((dual && ch >= 2) ? 2 : 0);
            block.samples_uv[ch][ch] = codes[ch];
        }
        if (swap)
            for (auto &frame : block.samples_uv) std::swap(frame[1], frame[2]);
        uint8_t payload[PB2_PROTO_MAX_PAYLOAD];
        uint16_t size = 0;
        CHECK(pb2_encode_preview_block(&block, payload, sizeof(payload), &size) == PB2_PROTO_OK);
        deliver(PB2_MSG_PREVIEW_BLOCK, 42, payload, size);
        deliver(PB2_MSG_PREVIEW_BLOCK, 0, payload, size);
        deliver(PB2_MSG_PREVIEW_BLOCK, 41, payload, size);
        seismic_frame_t frames[32]{};
        seismic_buffer_info_t info{};
        uint64_t cursor = 0, indices[32]{}, dropped = 0;
        size_t count = 0;
        CHECK(seismic_buffer_copy_since_with_source_indices(&cursor, frames, indices, 32,
            &count, &dropped, &info) == ESP_OK);
        CHECK(count == 32 && dropped == 0 && info.total_frames == 32 && info.sample_rate_hz == 100);
        for (int i = 0; i < 32; ++i) {
            CHECK(indices[i] == uint64_t(100 + block.decimation_factor*i));
            CHECK(frames[i].timestamp_us == 123000 + 10000*i);
            for (int ch = 0; ch < 4; ++ch) {
                const double expected = i == ch ? codes[ch] * 5000000.0 / 32768 : 0;
                CHECK(std::abs(frames[i].channel_uv[ch] - expected) < 0.01);
            }
        }
        check_charts(frames, count);
        pb2_preview_get_status(&status);
        CHECK(status.source_rate_hz == block.source_sample_rate_hz);
        CHECK(status.state == PB2_PREVIEW_LIVE && status.samples == 32 && status.rate_hz == 100);
        for (int ch = 0; ch < 4; ++ch) {
            const auto &c = status.channels[ch];
            const double peak = codes[ch] * 5000000.0 / 32768;
            CHECK(c.input == block.channel_map[ch]);
            CHECK(c.max_uv - c.min_uv == std::abs(peak));
            CHECK(std::abs(c.rms_uv - std::abs(peak)*std::sqrt(31.0)/32) < 0.5*5000000/32768);
        }
        const auto generation = status.generation;
        CHECK(status.published_frames == count);
        // Model the first frame of an interrupted publication in the real ring.
        CHECK(seismic_buffer_push_indexed(443000, 100 + 32 * block.decimation_factor, frames[0].channel_uv) == ESP_OK);
        char partial[16384]{};
        CHECK(test_request_preview_json(partial, sizeof(partial)) != ESP_OK);
        for (int age = 999; age <= 1001; ++age) {
            pb2_uart_bridge_tick(now + age);
            pb2_preview_get_status(&status);
            CHECK(status.state == (age <= 1000 ? PB2_PREVIEW_LIVE : PB2_PREVIEW_STALE));
            CHECK(status.age_ms == uint32_t(age));
        }
        now += 1001;
        block.block_flags = 0;
        for (auto &frame : block.samples_uv) {
            frame[0] = -32768; frame[1] = 32767; frame[2] = 101; frame[3] = -102;
        }
        auto next = [&]() {
            block.first_sample_index += block.frame_count * block.decimation_factor;
            block.first_timestamp_us += 320000;
            CHECK(pb2_encode_preview_block(&block, payload, sizeof(payload), &size) == PB2_PROTO_OK);
            deliver(PB2_MSG_PREVIEW_BLOCK, 42, payload, size);
            pb2_preview_get_status(&status);
        };
        for (int i = 0; i < 4; ++i) next();
        CHECK(status.generation != generation && status.samples == 100);
        CHECK(status.channels[0].min_uv == -5000000 && status.channels[1].max_uv > 4999800);
        for (const auto &c : status.channels) CHECK(c.min_uv == c.max_uv && c.rms_uv == 0);
        if (bench) {
            std::vector<double> us;
            using clock = std::chrono::steady_clock;
            for (int i = 0; i < 1050; ++i) {
                const auto start = clock::now();
                next();
                const auto elapsed = std::chrono::duration<double, std::micro>(clock::now()-start).count();
                if (i >= 50) us.push_back(elapsed);
                CHECK(status.samples == 100 && status.state == PB2_PREVIEW_LIVE);
            }
            std::sort(us.begin(), us.end());
            std::printf("map=%d 32x4 host us n=1000 warmup=50 p50=%g p95=%g p99=%g max=%g\n",
                        dual, us[499], us[949], us[989], us.back());
        }
        ++block.first_sample_index;
        next();
        CHECK(status.samples == 32);
        CHECK(status.gaps > 0);
        static const uint8_t announcement[] = PB2_STORAGE_LINK_OPEN;
        deliver(PB2_MSG_STORAGE_STATUS, 0, announcement, sizeof(announcement) - 1);
        next();
        CHECK(status.state == PB2_PREVIEW_WAITING);
        CHECK(!pb2_uart_bridge_service_hello());
        uint8_t hello_wire[128];
        const auto bytes = read(fd[1], hello_wire, sizeof(hello_wire));
        CHECK(bytes > 0);
        pb2_stream_decoder_t decoder{};
        pb2_frame_header_t hello{};
        pb2_stream_decoder_feed(&decoder, hello_wire, bytes,
            [](const pb2_frame_header_t *hdr, const uint8_t *, void *ctx) {
                *static_cast<pb2_frame_header_t *>(ctx) = *hdr;
            }, &hello);
        CHECK(hello.msg_type == PB2_MSG_HELLO && hello.session_epoch == 42);
        if (dual) {
            // CAPABILITIES lost, only the correlated success ACK arrived.
            pb2_ack_payload_t ack{hello.sequence, PB2_MSG_HELLO, 0};
            uint8_t response[16]{};
            uint16_t length = 0;
            CHECK(pb2_encode_ack(&ack, response, sizeof(response), &length) == PB2_PROTO_OK);
            deliver(PB2_MSG_ACK, 42, response, length);
            CHECK(pb2_uart_bridge_service_hello());
        } else {
            capabilities();
        }
        next();
        CHECK(status.state == PB2_PREVIEW_LIVE);
        block.channel_map[1] = 3;
        next();
        CHECK(status.state == PB2_PREVIEW_WAITING && status.samples == 0);
        CHECK(status.invalid_map);
    }
    pb2_uart_bridge_set_epochs(31, 43);
    pb2_preview_get_status(&status);
    CHECK(status.state == PB2_PREVIEW_WAITING && status.samples == 0);
    pb2_uart_bridge_on_disconnect();
    pb2_preview_get_status(&status);
    CHECK(status.state == PB2_PREVIEW_OFFLINE);
    pb2_uart_bridge_deinit();
    CHECK(seismic_buffer_configure(SEISMIC_SOURCE_NONE, 0) == ESP_OK);
    close(fd[1]);
    test_usb_attach(-1);
}

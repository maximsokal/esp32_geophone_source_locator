// Production ESP command codec and bridge over a PTY, PB2 storage daemon and
// signed Dual DOUT frames captured from the PRU ELF. Logical time, not a disk benchmark.
#include "pb2/runtime/pipeline.hpp"
extern "C" {
#include "pb2_remote_fs.h"
#include "pb2_uart_bridge.h"
#include "seismic_recorder_remote.h"
}
#include "usb_storage_test_hal.h"
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <thread>
#include <fcntl.h>
#include <pty.h>
#include <unistd.h>

#define CHECK(c) do { if (!(c)) { std::cerr << __LINE__ << " failed: " << #c << std::endl; std::abort(); } } while (false)
namespace fs = std::filesystem;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
extern "C" bool power_control_is_shutdown_requested(void) { return false; }
extern "C" esp_err_t seismic_recorder_fs_build_session_path(const char* obj, const char* id, char* path, size_t capacity) {
    int n = snprintf(path, capacity, "/sdcard/geolocator/objects/%s/sessions/%s", obj, id);
    return n > 0 && size_t(n) < capacity ? ESP_OK : ESP_FAIL;
}

template<class F> void await(F ready) {
    auto limit = Clock::now() + 10s;
    while (!ready()) {
        CHECK(Clock::now() < limit);
        std::this_thread::sleep_for(1ms);
    }
}

using Frame = std::array<int16_t, 4>;

static std::vector<Frame> load_capture(const std::string& prefix, uint32_t rate,
                                       pb2_pru_shared_t& capture, size_t bytes) {
    std::ifstream raw(prefix + ".shm", std::ios::binary);
    CHECK(raw.read(reinterpret_cast<char*>(&capture), offsetof(pb2_pru_shared_t, pru_clock_hz)));
    CHECK(capture.sample_rate_hz == rate && capture.profile == 1 && capture.iep_clock_hz == 200000000);
    CHECK(capture.total_frames > 0 && capture.total_frames * 8 == bytes);
    CHECK(capture.write_block_idx < PB2_PRU_BLOCK_CAPACITY);
    std::vector<Frame> frames;
    for (unsigned i = 0; i < capture.write_block_idx; ++i) {
        const auto& b = capture.blocks[i];
        CHECK(b.first_sample_index == frames.size() && b.frame_count <= PB2_PRU_BLOCK_FRAMES);
        for (unsigned j = 0; j < b.frame_count; ++j) {
            frames.push_back({});
            std::copy_n(b.channels[j], 4, frames.back().begin());
        }
    }
    CHECK(frames.size() == capture.total_frames);
    return frames;
}

int main(int argc, char** argv) {
    CHECK(argc == 3 || argc == 4);
    const auto rate = static_cast<uint32_t>(std::stoul(argv[2]));
    CHECK(rate == 500 || rate == 200000);
    const fs::path dir(argv[1]);
    const auto prefix = (dir / ("record-" + std::to_string(rate))).string();
    std::ifstream reference(prefix + ".adc", std::ios::binary);
    std::vector<unsigned char> codes((std::istreambuf_iterator<char>(reference)), {});
    pb2_pru_shared_t capture{};
    pb2_record_start_settings_t settings{rate, 1, 5000, {}};
    std::vector<Frame> frames;
    const bool synthetic = argc == 4;
    if (synthetic) {
        CHECK(codes.size() == rate * sizeof(Frame));
        capture.profile = 1;
        capture.iep_clock_hz = 200000000;
        frames.resize(rate);
        std::memcpy(frames.data(), codes.data(), codes.size());
        if (std::string(argv[3]) == "on") {
            std::ifstream meta(dir / "correction.txt");
            for (float& v : settings.correction.scale) CHECK(meta >> v);
            for (float& v : settings.correction.offset) CHECK(meta >> v);
            settings.correction.valid = true;
        } else CHECK(std::string(argv[3]) == "off");
    } else {
        frames = load_capture(prefix, rate, capture, codes.size());
    }
    const char* probe = std::getenv("PB2_ADC_PROBE");
    const bool preview_probe = !probe || std::strcmp(probe, "1") == 0;

    char temporary[] = "/tmp/pb2-record-XXXXXX";
    CHECK(::mkdtemp(temporary) != nullptr);
    const fs::path base(temporary);
    const auto root = base / "geolocator";
    const auto session = root / "objects/OBJ_0001/sessions/S000001";
    fs::create_directories(session);
    std::ofstream(session / "session.json") << R"({"status":"recording","samples_written":0})";

    pb2::runtime::PipelineConfig cfg;
    cfg.storage_root = root;
    cfg.uart_device = base / "tty";
    cfg.pru_path = base / "pru";
    cfg.source_kind = pb2::runtime::PipelineSourceKind::PruLiveFile;
    cfg.sample_rate_hz = 500;
    cfg.preview_target_hz = 100;
    const auto initialized = std::make_unique<pb2_pru_shared_t>();
    initialized->magic = PB2_PRU_RING_MAGIC;
    initialized->version = PB2_PRU_RING_VERSION;
    initialized->channel_count = PB2_PRU_CHANNEL_COUNT;
    std::ofstream(cfg.pru_path, std::ios::binary).write(reinterpret_cast<const char*>(initialized.get()), sizeof(*initialized));
    pb2::acquisition::PruSharedMemory shared;
    CHECK(shared.open_file(cfg.pru_path, true));
    int master, slave;
    char tty[128];
    CHECK(::openpty(&master, &slave, tty, nullptr, nullptr) == 0);
    CHECK(::fcntl(master, F_SETFL, O_NONBLOCK) == 0);
    fs::create_symlink(tty, cfg.uart_device);
    CHECK(::close(slave) == 0);
    test_usb_attach(master);
    CHECK(pb2_uart_bridge_init() == ESP_OK && pb2_remote_fs_register() == ESP_OK);
    std::atomic<bool> done{false};

    auto node = std::async(std::launch::async, [&] { return pb2::runtime::RuntimePipeline(cfg).run_storage_service(done); });
    std::atomic<unsigned> starts{0}, sent{0};
    std::atomic<bool> finish_pru{false};
    std::thread pru([&] {
        auto* shm = shared.get();
        unsigned ack = 0, write = 0;
        bool active = false;
        while (!finish_pru.load()) {
            unsigned seq = __atomic_load_n(&shm->cmd_seq, __ATOMIC_ACQUIRE);
            if (seq != ack) {
                uint32_t state = PB2_PRU_STATE_FAULT;
                switch (shm->cmd) {
                case PB2_PRU_CMD_CONFIGURE:
                    CHECK(shm->sample_rate_hz == (starts == 1 ? rate : 500U));
                    CHECK(shm->profile == capture.profile);
                    CHECK(shm->probe_request == (starts != 1 && preview_probe ? PB2_PRU_PROBE_128 : 0U));
                    state = PB2_PRU_STATE_CONFIGURED;
                    break;
                case PB2_PRU_CMD_ARM:
                    write = 0;
                    __atomic_store_n(&shm->read_block_idx, 0U, __ATOMIC_RELAXED);
                    __atomic_store_n(&shm->write_block_idx, 0U, __ATOMIC_RELAXED);
                    state = PB2_PRU_STATE_ARMED;
                    break;
                case PB2_PRU_CMD_START:
                    active = ++starts == 2;
                    state = PB2_PRU_STATE_ACQUIRING;
                    break;
                case PB2_PRU_CMD_STOP:
                    active = false;
                    state = PB2_PRU_STATE_STOPPED;
                    break;
                default: CHECK(false);
                }
                __atomic_store_n(&shm->state, state, __ATOMIC_RELEASE);
                __atomic_store_n(&shm->last_cmd_ack, seq, __ATOMIC_RELEASE);
                ack = seq;
            }
            const auto next = (write + 1) % PB2_PRU_BLOCK_CAPACITY;
            if (!active || sent >= rate || next == __atomic_load_n(&shm->read_block_idx, __ATOMIC_ACQUIRE)) {
                std::this_thread::sleep_for(100us);
                continue;
            }
            const unsigned first = sent.load();
            auto& b = shm->blocks[write];
            b.first_sample_index = first;
            b.first_iep_ticks = uint64_t(first) * (capture.iep_clock_hz / rate);
            b.sequence = first / PB2_PRU_BLOCK_FRAMES + 1;
            b.frame_count = std::min<unsigned>(PB2_PRU_BLOCK_FRAMES, rate - first);
            for (unsigned i = 0; i < b.frame_count; ++i) {
                const auto& frame = frames[(first + i) % frames.size()];
                std::copy(frame.begin(), frame.end(), b.channels[i]);
            }
            sent = first + b.frame_count;
            __atomic_store_n(&shm->total_frames, first + b.frame_count, __ATOMIC_RELAXED);
            __atomic_store_n(&shm->write_block_idx, next, __ATOMIC_RELEASE);
            write = next;
            std::this_thread::sleep_for(80us);
        }
    });
    std::thread esp([&] {
        auto hello = Clock::now();
        while (!done.load()) {
            const auto now = Clock::now();
            pb2_uart_bridge_tick(std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count());
            pb2_uart_bridge_poll_once();
            if (now >= hello) { pb2_uart_bridge_send_hello(); hello = now + 100ms; }
            pb2_uart_bridge_service_rpc();
            std::this_thread::sleep_for(1ms);
        }
    });
    await([&] { return starts >= 1 && pb2_remote_fs_refresh(nullptr, nullptr) == ESP_OK; });
    seismic_recorder_snapshot_t target{};
    strcpy(target.object_id, "OBJ_0001");
    strcpy(target.session_id, "S000001");
    pb2_record_result_t result{};
    auto command = [&](uint8_t op) {
        CHECK(pb2_record_command(op, &target, &settings, &result) == ESP_OK);
        CHECK(result.status == PB2_FS_OK && result.rate == rate && result.dropped == 0);
    };
    command(PB2_MSG_START_ACQUISITION);
    CHECK(result.state == PB2_RECORD_ACTIVE);
    await([&] { return sent == rate; });
    command(PB2_MSG_RECORD_QUERY);
    CHECK(result.state == PB2_RECORD_ACTIVE);
    // The ESP session listing started reading before PB2 published the final metadata.
    const auto* vfs = test_usb_vfs();
    constexpr auto path = "/geolocator/objects/OBJ_0001/sessions/S000001/session.json";
    int fd = vfs->open(path, O_RDONLY, 0);
    CHECK(fd >= 0);
    char json[4096]{};
    CHECK(vfs->read(fd, json, 5) == 5);
    command(PB2_MSG_STOP_ACQUISITION);
    CHECK(result.state == PB2_RECORD_COMPLETED && result.frames == rate);
    const auto tail = vfs->read(fd, json + 5, sizeof(json) - 5);
    if (tail < 0) std::cerr << "session.json errno=" << errno << std::endl;
    CHECK(tail > 0 && vfs->close(fd) == 0);
    CHECK(std::string(json, 5 + tail) == R"({"status":"recording","samples_written":0})");
    fd = vfs->open(path, O_RDONLY, 0);
    CHECK(fd >= 0);
    const auto len = vfs->read(fd, json, sizeof(json));
    CHECK(len > 0 && vfs->close(fd) == 0);
    const std::string final(json, len);
    CHECK(final.find(R"("status":"complete")") != std::string::npos);
    CHECK(final.find(R"("samples_written":)" + std::to_string(rate) + R"(,"missing_samples":0})") != std::string::npos);
    await([&] { return starts >= 3; });
    std::ifstream file(session / "samples.bin", std::ios::binary);
    auto le = [&](unsigned bytes) {
        uint64_t value = 0;
        for (unsigned i = 0; i < bytes; ++i) {
            int byte = file.get();
            CHECK(byte != EOF);
            value |= uint64_t(byte) << (8*i);
        }
        return value;
    };
    file.seekg(8);
    CHECK(le(2) == 2 && le(2) == 4 && le(4) == rate);
    file.seekg(24);
    auto check_float = [&](float expected) {
        uint32_t bits;
        std::memcpy(&bits, &expected, sizeof(bits));
        CHECK(le(4) == bits);
    };
    for (float v : settings.correction.scale) check_float(settings.correction.valid ? v : 5000000.f / 32768);
    for (float v : settings.correction.offset) check_float(settings.correction.valid ? v : 0.f);
    check_float(5.f);
    CHECK(le(4) == 1);
    file.seekg(68);
    for (unsigned i = 0; i < rate;) {
        CHECK(le(8) == i && le(8) == uint64_t(i) * (1000000 / rate));
        auto count = le(2);
        CHECK(count && count <= 256 && i + count <= rate && le(2) == 0);
        for (unsigned j = 0; j < count; ++j, ++i)
            for (unsigned k = 0; k < 8; ++k) CHECK(le(1) == codes[(i * 8 + k) % codes.size()]);
    }
    CHECK(file.peek() == EOF);
    std::cout << "rate=" << rate << " frames=" << result.frames << " dropped=" << result.dropped
              << " source_frames=" << frames.size() << " bytes=" << fs::file_size(session / "samples.bin") << std::endl;
    done = true;
    esp.join();
    CHECK(node.wait_for(4s) == std::future_status::ready && node.get());
    CHECK(shared.get()->state == PB2_PRU_STATE_STOPPED);
    finish_pru = true;
    pru.join();
    test_usb_attach(-1);
    pb2_uart_bridge_deinit();
    if (synthetic) fs::copy_file(session / "samples.bin", dir / (std::string(argv[3]) + ".bin"),
                                 fs::copy_options::overwrite_existing);
    fs::remove_all(base);
}

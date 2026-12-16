#include "pb2/runtime/pipeline.hpp"
#include "pb2_storage_wire.h"

extern "C" {
#include "app_pb2_live_localization.h"
#include "localization_run_store.h"
#include "pb2_remote_fs.h"
#include "pb2_uart_bridge.h"
#include "storage_manager.h"
}
#include "usb_storage_test_hal.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <memory>
#include <mutex>
#include <thread>
#include <fcntl.h>
#include <pty.h>
#include <unistd.h>

#define CHECK(condition) do { if (!(condition)) { std::cerr << __LINE__ << ": " << #condition << '\n'; std::abort(); } } while (false)

namespace {
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
namespace fs = std::filesystem;
constexpr char object_id[] = "OBJ_0001";
constexpr char session_id[] = "S000001";
constexpr char wire_session[] = "/geolocator/objects/OBJ_0001/sessions/S000001";
constexpr float speed = 1380.0f;
constexpr std::uint32_t rate = 20000;
constexpr pb2_pod_geom_input_t pods[4] = {
    {true, 1000, 500, 200, 9}, {true, 6000, 500, 300, 9},
    {true, 1000, 6000, 400, 9}, {true, 5000, 5000, 2000, 9},
};
seismic_recorder_snapshot_t snapshot{};

struct LiveResults {
    std::mutex mutex;
    pb2_localization_result_t latest{};
    std::atomic<unsigned> count{0};
};

const char* vfs_path(const char* path) {
    CHECK(std::strncmp(path, "/sdcard/", 8) == 0);
    return path + 7;
}

template<class Predicate> bool wait_for(Predicate condition, std::chrono::milliseconds timeout = 4s)
{
    const auto end = Clock::now() + timeout;
    while (!condition() && Clock::now() < end) std::this_thread::sleep_for(1ms);
    return condition();
}

void emulate_pru(pb2_pru_shared_t* shm, const std::atomic<bool>& finished,
                 std::atomic<unsigned>& starts, const std::atomic<unsigned>& pulses)
{
    std::array<double, 4> distances{};
    for (std::size_t ch = 0; ch < 4; ++ch) {
        distances[ch] = std::hypot(pods[ch].x_mm / 1000.0 - 2.5, pods[ch].y_mm / 1000.0 - 2.0,
                                  pods[ch].z_mm / 1000.0 + 3.0);
    }
    const auto first = *std::min_element(distances.begin(), distances.end());
    std::array<std::uint64_t, 4> delays{};
    for (std::size_t ch = 0; ch < 4; ++ch) delays[ch] = std::llround((distances[ch] - first) * rate / speed);

    std::uint32_t acknowledged = 0, write_index = 0;
    std::uint64_t sample = 0, pulse = UINT64_MAX;
    unsigned last_pulse = 0;
    bool acquiring = false;
    while (!finished.load()) {
        const auto command = __atomic_load_n(&shm->cmd_seq, __ATOMIC_ACQUIRE);
        if (command != acknowledged) {
            std::uint32_t state = PB2_PRU_STATE_FAULT;
            if (shm->cmd == PB2_PRU_CMD_CONFIGURE) state = PB2_PRU_STATE_CONFIGURED;
            if (shm->cmd == PB2_PRU_CMD_ARM) {
                state = PB2_PRU_STATE_ARMED;
                write_index = 0;
                sample = 0;
                pulse = UINT64_MAX;
                __atomic_store_n(&shm->read_block_idx, 0U, __ATOMIC_RELAXED);
                __atomic_store_n(&shm->write_block_idx, 0U, __ATOMIC_RELAXED);
            }
            if (shm->cmd == PB2_PRU_CMD_START) {
                state = PB2_PRU_STATE_ACQUIRING;
                acquiring = true;
                starts.fetch_add(1);
            }
            if (shm->cmd == PB2_PRU_CMD_STOP) { state = PB2_PRU_STATE_STOPPED; acquiring = false; }
            __atomic_store_n(&shm->state, state, __ATOMIC_RELEASE);
            __atomic_store_n(&shm->last_cmd_ack, command, __ATOMIC_RELEASE);
            acknowledged = command;
        }
        if (acquiring && write_index - __atomic_load_n(&shm->read_block_idx, __ATOMIC_ACQUIRE) < PB2_PRU_BLOCK_CAPACITY) {
            const auto pulse_request = pulses.load();
            if (last_pulse != pulse_request) { pulse = sample + 128; last_pulse = pulse_request; }
            pb2_pru_block_t block{};
            block.first_sample_index = sample;
            block.first_iep_ticks = sample * 10000ULL;
            block.sequence = write_index + 1U;
            block.frame_count = PB2_PRU_BLOCK_FRAMES;
            for (std::size_t i = 0; i < PB2_PRU_BLOCK_FRAMES; ++i) {
                for (std::size_t ch = 0; ch < 4; ++ch) {
                    const auto index = sample + i;
                    const bool burst = pulse != UINT64_MAX && index >= pulse + delays[ch] &&
                                       index < pulse + delays[ch] + 16U;
                    block.channels[i][ch] = burst ? 8000 : (index % 2 ? -5 : 5);
                }
            }
            shm->blocks[write_index % PB2_PRU_BLOCK_CAPACITY] = block;
            sample += PB2_PRU_BLOCK_FRAMES;
            __atomic_store_n(&shm->write_block_idx, ++write_index, __ATOMIC_RELEASE);
        }
        std::this_thread::sleep_for(1ms);
    }
}

std::uint32_t record_command(std::uint8_t type, pb2_record_state_t state)
{
    const bool start = type == PB2_MSG_START_ACQUISITION;
    std::array<std::uint8_t, PB2_RECORD_START_BYTES + sizeof(wire_session)> data{};
    const auto prefix = start ? static_cast<std::size_t>(PB2_RECORD_START_BYTES) : 0U;
    pb2_storage_put_u32(data.data(), rate);
    pb2_storage_put_u32(data.data() + 4, 1);
    pb2_storage_put_u32(data.data() + 8, 5000);
    std::memcpy(data.data() + prefix, wire_session, sizeof(wire_session));
    std::uint8_t reply[PB2_PROTO_MAX_PAYLOAD];
    std::uint16_t size = 0;
    CHECK(pb2_uart_bridge_rpc(type, PB2_MSG_RECORD_RESULT, data.data(), prefix + sizeof(wire_session),
                             reply, sizeof(reply), &size, 3000) == ESP_OK);
    CHECK(pb2_storage_get_u32(reply + 4) == PB2_FS_OK);
    CHECK(pb2_storage_get_u32(reply + 8) == state);
    CHECK(pb2_storage_get_u64(reply + 16) > 0U);
    return pb2_storage_get_u32(reply + PB2_RECORD_RESULT_EPOCH_OFFSET);
}

void stage_result(const std::string& temporary)
{
    const auto* vfs = test_usb_vfs();
    const int fd = vfs->open(temporary.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    CHECK(fd >= 0);
    constexpr char json[] = "{\"computed_at_ms\":42}";
    CHECK(vfs->write(fd, json, sizeof(json) - 1) == sizeof(json) - 1);
    CHECK(vfs->fsync(fd) == 0 && vfs->close(fd) == 0);
}
} // namespace

extern "C" bool power_control_is_shutdown_requested(void) { return false; }

extern "C" esp_err_t seismic_recorder_get_snapshot(seismic_recorder_snapshot_t* out) {
    *out = snapshot;
    return ESP_OK;
}

// Route the ESP directory API to the same USB-backed filesystem as file writes.
// PB2 core itself is built against Linux dirent, so preserve native directories.
extern "C" DIR *__real_opendir(const char *);
extern "C" struct dirent *__real_readdir(DIR *);
extern "C" int __real_closedir(DIR *);
static thread_local DIR *remote_dir;
extern "C" DIR *__wrap_opendir(const char *path) {
    if (std::strncmp(path, STORAGE_MANAGER_MOUNT_POINT "/", sizeof(STORAGE_MANAGER_MOUNT_POINT)) != 0)
        return __real_opendir(path);
    return remote_dir = test_usb_vfs()->dir->opendir(vfs_path(path));
}
extern "C" struct dirent *__wrap_readdir(DIR *d) {
    return d == remote_dir ? test_usb_vfs()->dir->readdir(d) : __real_readdir(d);
}
extern "C" int __wrap_closedir(DIR *d) {
    if (d != remote_dir) return __real_closedir(d);
    remote_dir = nullptr;
    return test_usb_vfs()->dir->closedir(d);
}
static std::recursive_mutex storage_lock;
extern "C" esp_err_t storage_manager_operation_begin() { storage_lock.lock(); return ESP_OK; }
extern "C" void storage_manager_operation_end() { storage_lock.unlock(); }

extern "C" esp_err_t storage_manager_path_status(const char* path, bool* exists) {
    struct stat info{};
    const int result = test_usb_vfs()->dir->stat(vfs_path(path), &info);
    if (result != 0 && errno != ENOENT) return ESP_FAIL;
    *exists = result == 0;
    return ESP_OK;
}

extern "C" esp_err_t storage_manager_atomic_write_text(const char* path, const char* text) {
    // Model ESP's newlib dispatch without a device VFS in the host C library.
    const auto* vfs = test_usb_vfs();
    const std::string temporary = std::string(vfs_path(path)) + ".tmp";
    const int fd = vfs->open(temporary.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return ESP_FAIL;
    const auto len = std::strlen(text);
    const bool committed = vfs->write(fd, text, len) == static_cast<ssize_t>(len) && vfs->fsync(fd) == 0;
    if (vfs->close(fd) != 0 || !committed) return ESP_FAIL;
    return vfs->dir->rename(temporary.c_str(), vfs_path(path)) == 0 ? ESP_OK : ESP_FAIL;
}

int main()
{
    char temporary[] = "/tmp/pb2-usb-live-XXXXXX";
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
    cfg.sample_rate_hz = rate;
    cfg.preview_target_hz = 500;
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
    std::atomic<unsigned> starts{0}, pulses{0}, offered{0}, acked{0};
    LiveResults results;
    std::atomic<std::uint32_t> offer_epoch{0};
    std::atomic<unsigned> conflict{0};
    pb2_uart_bridge_set_localization_callback([](const pb2_localization_result_t* result, void* user) {
        auto& received = *static_cast<LiveResults*>(user);
        std::lock_guard<std::mutex> lock(received.mutex);
        received.latest = *result;
        received.count.fetch_add(1);
    }, &results);
    auto node = std::async(std::launch::async, [&] { return pb2::runtime::RuntimePipeline(cfg).run_storage_service(done); });
    std::thread pru(emulate_pru, shared.get(), std::cref(done), std::ref(starts), std::cref(pulses));
    std::thread esp([&] {
        auto last_hello = Clock::now() - 1s;
        unsigned submitted = 0;
        while (!done.load()) {
            const auto now = Clock::now();
            pb2_uart_bridge_tick(std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count());
            pb2_uart_bridge_poll_once();
            pb2_uart_bridge_stats_t stats{};
            pb2_uart_bridge_get_stats(&stats);
            acked = stats.geometry_acked ? stats.active_geometry_revision : 0U;
            if (now - last_hello >= 100ms) { pb2_uart_bridge_send_hello(); last_hello = now; }
            if (conflict.load() == 1U) {
                pb2_geometry_update_t changed{};
                pb2_bridge_build_geometry_update(offer_epoch.load(), 91U, PB2_GEOMETRY_SRC_BLE_CS, pods, speed, &changed);
                changed.sensor_positions_m[0][0] += 1.0f;
                if (pb2_uart_bridge_send_geometry_update(&changed) == ESP_OK) conflict = 2U;
            } else if (conflict.load() == 2U && !stats.geometry_pending) {
                CHECK(!stats.geometry_acked);
                conflict = 3U;
                submitted = 0; // Replay the unchanged original after the rejected update.
            }
            const auto revision = offered.load();
            if (revision != submitted) {
                const auto epoch = offer_epoch.load();
                pb2_geometry_update_t geometry{};
                pb2_bridge_build_geometry_update(epoch, revision, PB2_GEOMETRY_SRC_BLE_CS, pods, speed, &geometry);
                pb2_uart_bridge_set_epochs(0, epoch);
                if (pb2_uart_bridge_send_geometry_update(&geometry) == ESP_OK) submitted = revision;
            }
            pb2_uart_bridge_service_rpc();
            std::this_thread::sleep_for(1ms);
        }
    });

    CHECK(wait_for([] { return pb2_remote_fs_refresh(nullptr, nullptr) == ESP_OK; }));
    CHECK(wait_for([&] { return starts.load() >= 1U; }));
    const auto first_epoch = record_command(PB2_MSG_START_ACQUISITION, PB2_RECORD_ACTIVE);
    CHECK(first_epoch >= 2U && first_epoch == record_command(PB2_MSG_RECORD_QUERY, PB2_RECORD_ACTIVE));
    offer_epoch = first_epoch;
    offered = 91;
    CHECK(wait_for([&] { return acked.load() == 91U; }));
    conflict = 1U;
    CHECK(wait_for([&] { return conflict.load() == 3U && acked.load() == 91U; }));
    pulses = 1;
    CHECK(wait_for([&] { return results.count.load() > 0; }));

    snapshot.running = true;
    snapshot.state = SEISMIC_RECORDER_RECORDING;
    snapshot.remote_session_epoch = first_epoch;
    std::strcpy(snapshot.object_id, object_id);
    std::strcpy(snapshot.session_id, session_id);
    localization_run_record_t run{};
    run.schema_version = LOCALIZATION_RUN_SCHEMA_VERSION;
    std::strcpy(run.object_id, object_id);
    std::strcpy(run.session_id, session_id);
    std::strcpy(run.method_name, "pb2_pru1_tdoa");
    run.kind = LOCALIZATION_RUN_KIND_INDIVIDUAL_METHOD;
    run.method_version = 1;
    run.dimensionality = LOCALIZATION_DIMENSIONALITY_CAPABLE_3D;
    {
        std::lock_guard<std::mutex> lock(results.mutex);
        const auto& result = results.latest;
        CHECK(result.session_epoch == first_epoch && result.geometry_revision == 91U && result.valid);
        run.solved = true;
        run.converged = true;
        run.iterations = result.iterations;
        run.rms_residual_us = result.rms_residual_us;
        run.source_position = {result.source_x_m, result.source_y_m, result.source_z_m};
    }
    run.computed_at_ms = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch()).count();
    const auto generation = pb2_uart_bridge_rpc_generation();
    const auto now_ms = run.computed_at_ms;
    // An earlier boot has already persisted a higher time than this boot.
    std::ofstream(session / ("localization_run_individual_legacy_" + std::to_string(now_ms - 1) + ".json")) << "{}";
    run.computed_at_ms = 100U;
    CHECK(pb2_store_live_localization(&run, first_epoch, generation) == ESP_OK && run.computed_at_ms == now_ms);
    CHECK(pb2_store_live_localization(&run, first_epoch, generation) == ESP_OK && run.computed_at_ms == now_ms + 1);
    for (const auto timestamp : {now_ms, now_ms + 1}) {
        std::ifstream input(session / ("localization_run_individual_pb2_pru1_tdoa_" + std::to_string(timestamp) + ".json"));
        const std::string json((std::istreambuf_iterator<char>(input)), {});
        localization_run_record_t persisted{};
        CHECK(localization_run_record_from_json(json.c_str(), &persisted) == ESP_OK);
        CHECK(persisted.computed_at_ms == timestamp);
        CHECK(std::abs(persisted.source_position.x_m - run.source_position.x_m) < 1e-5);
    }

    const std::string path = std::string(wire_session) + "/localization_run_individual_pb2_pru1_tdoa_42.json";
    stage_result(path + ".tmp");
    const auto* vfs = test_usb_vfs();
    CHECK(vfs->dir->rename((path + ".tmp").c_str(), path.c_str()) == 0);
    CHECK(fs::exists(session / "localization_run_individual_pb2_pru1_tdoa_42.json"));
    const auto late = std::string(wire_session) + "/localization_run_individual_pb2_pru1_tdoa_43.json";
    stage_result(late + ".tmp");
    snapshot.state = SEISMIC_RECORDER_STOPPING;
    CHECK(pb2_store_live_localization(&run, first_epoch, generation) == ESP_ERR_INVALID_STATE);
    record_command(PB2_MSG_STOP_ACQUISITION, PB2_RECORD_COMPLETED);
    CHECK(wait_for([&] { return starts.load() >= 3U; }));
    std::this_thread::sleep_for(120ms);
    const auto before = results.count.load();
    offered = 92;
    pulses = 2;
    std::this_thread::sleep_for(230ms);
    CHECK(acked.load() != 92U && results.count.load() == before);
    CHECK(vfs->dir->rename((late + ".tmp").c_str(), late.c_str()) == -1 && errno == EBUSY);
    CHECK(!fs::exists(session / "localization_run_individual_pb2_pru1_tdoa_43.json"));

    fs::remove_all(session);
    fs::create_directories(session);
    std::ofstream(session / "session.json") << R"({"status":"recording","samples_written":0})";
    const auto next_epoch = record_command(PB2_MSG_START_ACQUISITION, PB2_RECORD_ACTIVE);
    CHECK(next_epoch >= 2U && first_epoch != next_epoch);
    snapshot.state = SEISMIC_RECORDER_RECORDING;
    snapshot.remote_session_epoch = next_epoch;
    CHECK(pb2_store_live_localization(&run, first_epoch, generation) == ESP_ERR_INVALID_STATE);
    offered = 91;
    std::this_thread::sleep_for(120ms);
    CHECK(acked.load() != 91U);
    offer_epoch = next_epoch;
    offered = 93;
    CHECK(wait_for([&] { return acked.load() == 93U; }));
    record_command(PB2_MSG_STOP_ACQUISITION, PB2_RECORD_COMPLETED);

    done = true;
    esp.join();
    CHECK(node.wait_for(4s) == std::future_status::ready && node.get());
    pru.join();
    test_usb_attach(-1);
    pb2_uart_bridge_deinit();
    fs::remove_all(base);
}

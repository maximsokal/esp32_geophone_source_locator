#include "pb2/runtime/pipeline.hpp"
#include "pb2_storage_wire.h"

#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <pty.h>
#include <sys/wait.h>
#include <sys/prctl.h>
#include <thread>
#include <unistd.h>

#define CHECK(expr) do { if (!(expr)) { \
    std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #expr); std::abort(); \
} } while (false)

namespace {
using namespace std::chrono_literals;
namespace fs = std::filesystem;
using pb2::runtime::PipelineConfig;
constexpr auto kSessionA = "/geolocator/objects/O000001/sessions/S000001";
constexpr auto kSessionB = "/geolocator/objects/O000001/sessions/S000002";
constexpr auto kGeometry = "\"geometry\":[{\"label\":\"x,\\\"quoted\\\"\",\"status\":\"frozen\"}]";

std::string session_dir(const std::string& root, const std::string& path) {
    return root + path.substr(std::strlen("/geolocator"));
}

std::string samples_path(const std::string& root, const std::string& path) {
    return session_dir(root, path) + "/samples.bin";
}

void make_session(const std::string& root, const std::string& path) {
    const auto dir = session_dir(root, path);
    CHECK(fs::create_directories(dir));
    std::ofstream metadata(dir + "/session.json");
    metadata << "{\"status\":\"recording\",\"sample_rate_hz\":0,\"samples_written\":0,"
                "\"dropped_frames\":0,\"ring_dropped_frames\":0,\"source_gap_samples\":0,"
                "\"recording_ms\":0,\"has_gaps\":false,\"stop_stage\":\"none\","
                "\"stop_error_stage\":\"none\",\"stop_stage_error\":0,\"last_error\":0,"
                "\"recording_ms_available\":true,\"dropped_frames_available\":true,"
             << kGeometry << "}";
    CHECK(static_cast<bool>(metadata));
}

void check_metadata(const std::string& root, const std::string& path, const char* status,
                    std::uint64_t frames) {
    std::ifstream metadata(session_dir(root, path) + "/session.json");
    const std::string json((std::istreambuf_iterator<char>(metadata)), {});
    CHECK(json.find("\"status\":\"" + std::string(status) + "\"") != std::string::npos);
    CHECK(json.find("\"samples_written\":" + std::to_string(frames) + ",") != std::string::npos);
    CHECK(json.find(kGeometry) != std::string::npos);
}

struct Daemon {
    pid_t pid = -1;

    void start(const PipelineConfig& cfg) {
        CHECK(pid < 0);
        const pid_t parent = ::getpid();
        pid = ::fork();
        CHECK(pid >= 0);
        if (pid == 0) {
            if (::prctl(PR_SET_PDEATHSIG, SIGKILL) != 0 || ::getppid() != parent) ::_exit(1);
            std::atomic<bool> stop{false};
            ::_exit(pb2::runtime::RuntimePipeline(cfg).run_storage_service(stop) ? 0 : 1);
        }
    }
    void power_cut() {
        CHECK(::kill(pid, SIGKILL) == 0);
        int status = 0;
        CHECK(::waitpid(pid, &status, 0) == pid);
        CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
        pid = -1;
    }
    ~Daemon() { if (pid > 0) power_cut(); }
};

struct Peer {
    explicit Peer(const std::string& path, std::uint32_t epoch) : boot(epoch) {
        int slave = -1;
        char tty[128]{};
        CHECK(::openpty(&master, &slave, tty, nullptr, nullptr) == 0);
        CHECK(::close(slave) == 0);
        CHECK(::symlink(tty, path.c_str()) == 0);
        CHECK(wire.attach_fd(master, false));
    }
    ~Peer() { ::close(master); }

    void hello() {
        // A fresh PTY initially has no slave until the daemon opens the symlink.
        for (unsigned attempt = 0; attempt < 100U; ++attempt) {
            CHECK(wire.enqueue_frame(header(PB2_MSG_HELLO, 0U), nullptr));
            bool ack = false;
            for (unsigned j = 0; j < 3; ++j) {
                (void)wire.poll_once(5, [&](const pb2_frame_header_t& h, const std::uint8_t*) {
                    if (h.msg_type == PB2_MSG_CAPABILITIES) ack = true;
                });
            }
            if (ack) return;
            std::this_thread::sleep_for(10ms);
        }
        CHECK(false);
    }

    std::vector<std::uint8_t> rpc(std::uint8_t type, const std::vector<std::uint8_t>& data,
                                  std::uint8_t reply_type = PB2_MSG_RECORD_RESULT) {
        const auto hdr = header(type, static_cast<std::uint16_t>(data.size()));
        return rpc(hdr, data, reply_type);
    }

    std::vector<std::uint8_t> rpc(const pb2_frame_header_t& hdr, const std::vector<std::uint8_t>& data,
                                  std::uint8_t reply_type) {
        CHECK(wire.enqueue_frame(hdr, data.data()));
        std::vector<std::uint8_t> reply;
        for (unsigned attempt = 0; reply.empty() && attempt < 400U; ++attempt) {
            CHECK(wire.poll_once(5, [&](const pb2_frame_header_t& h, const std::uint8_t* payload) {
                if (h.msg_type == reply_type &&
                    pb2_storage_reply_matches(h.msg_type, payload, h.payload_len, hdr.sequence)) {
                    reply.assign(payload, payload + h.payload_len);
                }
            }));
        }
        CHECK(!reply.empty());
        return reply;
    }

    void send_without_waiting_for_reply(std::uint8_t type, const std::vector<std::uint8_t>& data) {
        CHECK(wire.enqueue_frame(header(type, static_cast<std::uint16_t>(data.size())), data.data()));
        CHECK(wire.drain_tx(100U));
    }

    pb2_frame_header_t header(std::uint8_t type, std::uint16_t length) {
        return {PB2_PROTO_VERSION, type, 0U, sequence++, boot, boot, length};
    }
    pb2::transport::UartTransport wire;
    int master = -1;
    std::uint32_t boot;
    std::uint32_t sequence = 1U;
};

std::vector<std::uint8_t> file_request(pb2_fs_op_t op, std::uint32_t handle, std::string data,
                                       std::uint8_t flags = 0U) {
    std::vector<std::uint8_t> request(PB2_FS_HEADER_BYTES + data.size(), 0U);
    request[0] = static_cast<std::uint8_t>(op);
    request[1] = flags;
    pb2_storage_put_u32(request.data() + 4, handle);
    std::memcpy(request.data() + PB2_FS_HEADER_BYTES, data.data(), data.size());
    return request;
}

void check_file_replays(const std::string& root, const std::string& device, std::uint32_t pb2_epoch) {
    std::vector<std::uint8_t> rename;
    pb2_frame_header_t lost_rename{};
    {
        Peer peer(device, 30U);
        peer.hello();
        const auto file_call = [&](const std::vector<std::uint8_t>& data) {
            auto request = peer.header(PB2_MSG_FILE_REQUEST, data.size());
            request.flags = PB2_FILE_FLAG_PEER_EPOCH;
            request.session_epoch = pb2_epoch;
            const auto result = peer.rpc(request, data, PB2_MSG_FILE_RESPONSE);
            CHECK(pb2_storage_get_u32(result.data() + 4) == PB2_FS_OK);
            CHECK(peer.rpc(request, data, PB2_MSG_FILE_RESPONSE) == result);
            return result;
        };
        CHECK(file_call(file_request(PB2_FS_MKDIR, 0U, std::string("/geolocator/replay-dir") + '\0')).size() ==
              PB2_FS_HEADER_BYTES);
        file_call(file_request(PB2_FS_RMDIR, 0U, std::string("/geolocator/replay-dir") + '\0'));
        auto open = file_request(PB2_FS_OPEN, 0U, std::string("/geolocator/replay.bin") + '\0',
                                 PB2_FS_OPEN_CREATE | PB2_FS_OPEN_EXCL | PB2_FS_OPEN_WRITE | PB2_FS_OPEN_APPEND);
        const auto open_id = peer.header(PB2_MSG_FILE_REQUEST, open.size());
        const auto opened = peer.rpc(open_id, open, PB2_MSG_FILE_RESPONSE);
        CHECK(pb2_storage_get_u32(opened.data() + 4) == PB2_FS_OK);
        const auto reopened = peer.rpc(open_id, open, PB2_MSG_FILE_RESPONSE);
        CHECK(reopened == opened);
        const auto handle = pb2_storage_get_u32(opened.data() + 8);
        auto write = file_request(PB2_FS_WRITE, handle, "1234");
        const auto write_id = peer.header(PB2_MSG_FILE_REQUEST, write.size());
        const auto written = peer.rpc(write_id, write, PB2_MSG_FILE_RESPONSE);
        CHECK(pb2_storage_get_u32(written.data() + 4) == PB2_FS_OK);
        CHECK(peer.rpc(write_id, write, PB2_MSG_FILE_RESPONSE) == written);
        CHECK(fs::file_size(root + "/replay.bin") == 4U);
        auto truncate = file_request(PB2_FS_TRUNCATE, handle, {});
        pb2_storage_put_u64(truncate.data() + 8, 2U);
        file_call(truncate);
        file_call(file_request(PB2_FS_FSYNC, handle, {}));
        file_call(file_request(PB2_FS_CLOSE, handle, {}));
        CHECK(fs::file_size(root + "/replay.bin") == 2U);
        rename = file_request(PB2_FS_RENAME, 0U,
            std::string("/geolocator/replay.bin") + '\0' + "/geolocator/renamed.bin" + '\0');
        lost_rename = peer.header(PB2_MSG_FILE_REQUEST, rename.size());
        lost_rename.flags = PB2_FILE_FLAG_PEER_EPOCH;
        lost_rename.session_epoch = pb2_epoch;
        CHECK(peer.wire.enqueue_frame(lost_rename, rename.data()));
        CHECK(peer.wire.drain_tx(100U));
        for (unsigned attempt = 0; !fs::exists(root + "/renamed.bin") && attempt < 100; ++attempt) {
            std::this_thread::sleep_for(5ms);
        }
        CHECK(fs::exists(root + "/renamed.bin"));
        CHECK(::unlink(device.c_str()) == 0);
    }
    {
        Peer peer(device, 30U);
        peer.hello();
        const auto renamed = peer.rpc(lost_rename, rename, PB2_MSG_FILE_RESPONSE);
        CHECK(pb2_storage_get_u32(renamed.data() + 4) == PB2_FS_OK);
        peer.sequence = lost_rename.sequence + 1U;
        const auto remove = file_request(PB2_FS_UNLINK, 0U, std::string("/geolocator/renamed.bin") + '\0');
        const auto remove_id = peer.header(PB2_MSG_FILE_REQUEST, remove.size());
        const auto removed = peer.rpc(remove_id, remove, PB2_MSG_FILE_RESPONSE);
        CHECK(pb2_storage_get_u32(removed.data() + 4) == PB2_FS_OK);
        CHECK(peer.rpc(remove_id, remove, PB2_MSG_FILE_RESPONSE) == removed);
        CHECK(!fs::exists(root + "/renamed.bin"));
        CHECK(::unlink(device.c_str()) == 0);
    }
}

std::vector<std::uint8_t> path_request(const char* path, bool start = false) {
    const std::size_t prefix = start ? static_cast<std::size_t>(PB2_RECORD_START_BYTES) : 0U;
    std::vector<std::uint8_t> data(prefix + std::strlen(path) + 1U, 0);
    std::memcpy(data.data() + prefix, path, std::strlen(path));
    return data;
}

std::uint64_t record_frames(const std::vector<std::uint8_t>& record, pb2_record_state_t expected) {
    CHECK(pb2_storage_get_u32(record.data() + 4) == PB2_FS_OK);
    CHECK(pb2_storage_get_u32(record.data() + 8) == static_cast<std::uint32_t>(expected));
    return pb2_storage_get_u64(record.data() + 16);
}
} // namespace

int main() {
    char temporary[] = "/tmp/pb2-storage-runtime-XXXXXX";
    CHECK(::mkdtemp(temporary) != nullptr);
    const std::string base = temporary;
    const std::string root = base + "/geolocator";
    const std::string device = base + "/esp";
    make_session(root, kSessionA);
    make_session(root, kSessionB);

    PipelineConfig cfg{};
    cfg.storage_root = root;
    cfg.uart_device = device;
    cfg.sample_rate_hz = 20000U;
    cfg.boot_epoch = 101U;
    cfg.enable_dsp = false;
    Daemon node;
    node.start(cfg);
    check_file_replays(root, device, cfg.boot_epoch);
    std::uint64_t started_frames = 0;
    {
        Peer peer(device, 11U);
        peer.hello();
        const auto idle = peer.rpc(PB2_MSG_RECORD_QUERY, {});
        CHECK(record_frames(idle, PB2_RECORD_IDLE) == 0U);
        CHECK(pb2_storage_get_u32(idle.data() + 12) == cfg.sample_rate_hz);
        peer.send_without_waiting_for_reply(PB2_MSG_START_ACQUISITION, path_request(kSessionA, true));
        started_frames = record_frames(peer.rpc(PB2_MSG_START_ACQUISITION, path_request(kSessionA, true)), PB2_RECORD_ACTIVE);
        CHECK(::unlink(device.c_str()) == 0);
    }
    std::this_thread::sleep_for(300ms);
    std::uint64_t committed_at_power_loss = 0;
    {
        Peer peer(device, 12U);
        peer.hello();
        CHECK(record_frames(peer.rpc(PB2_MSG_RECORD_QUERY, {}), PB2_RECORD_ACTIVE) > started_frames);
        peer.send_without_waiting_for_reply(PB2_MSG_STOP_ACQUISITION, path_request(kSessionA));
        const auto finished = peer.rpc(PB2_MSG_STOP_ACQUISITION, path_request(kSessionA));
        const auto frames = record_frames(finished, PB2_RECORD_COMPLETED);
        CHECK(frames > started_frames);
        CHECK(pb2::storage::recover_geoseis_v2_file(samples_path(root, kSessionA), false).valid_frames == frames);
        CHECK(record_frames(peer.rpc(PB2_MSG_STOP_ACQUISITION, path_request(kSessionA)), PB2_RECORD_COMPLETED) == frames);
        CHECK(record_frames(peer.rpc(PB2_MSG_START_ACQUISITION, path_request(kSessionA, true)), PB2_RECORD_COMPLETED) == frames);
        check_metadata(root, kSessionA, "complete", frames);

        for (const auto* name : {"/samples.bin", "/session.json"}) {
            const auto removed = peer.rpc(PB2_MSG_FILE_REQUEST,
                file_request(PB2_FS_UNLINK, 0U, std::string(kSessionA) + name + '\0'), PB2_MSG_FILE_RESPONSE);
            CHECK(pb2_storage_get_u32(removed.data() + 4) == PB2_FS_OK);
        }
        const auto erased = peer.rpc(PB2_MSG_FILE_REQUEST,
            file_request(PB2_FS_RMDIR, 0U, std::string(kSessionA) + '\0'), PB2_MSG_FILE_RESPONSE);
        CHECK(pb2_storage_get_u32(erased.data() + 4) == PB2_FS_OK);
        CHECK(!fs::exists(session_dir(root, kSessionA)));
        CHECK(record_frames(peer.rpc(PB2_MSG_RECORD_QUERY, {}), PB2_RECORD_IDLE) == 0U);
        make_session(root, kSessionA);
        record_frames(peer.rpc(PB2_MSG_START_ACQUISITION, path_request(kSessionA, true)), PB2_RECORD_ACTIVE);
        record_frames(peer.rpc(PB2_MSG_STOP_ACQUISITION, path_request(kSessionA)), PB2_RECORD_COMPLETED);

        record_frames(peer.rpc(PB2_MSG_START_ACQUISITION, path_request(kSessionB, true)), PB2_RECORD_ACTIVE);
        for (unsigned attempt = 0; committed_at_power_loss == 0U && attempt < 20U; ++attempt) {
            std::this_thread::sleep_for(15ms);
            committed_at_power_loss = record_frames(peer.rpc(PB2_MSG_RECORD_QUERY, {}), PB2_RECORD_ACTIVE);
        }
        CHECK(committed_at_power_loss > 0U);
        node.power_cut();
        CHECK(::unlink(device.c_str()) == 0);
    }
    {
        std::ofstream torn(samples_path(root, kSessionB), std::ios::binary | std::ios::app);
        torn.put('\x12');
        torn.put('\x34');
        CHECK(static_cast<bool>(torn));
    }
    cfg.source_kind = pb2::runtime::PipelineSourceKind::PruLiveFile;
    cfg.pru_path = base + "/absent-pru";
    const auto old_epoch = cfg.boot_epoch;
    cfg.boot_epoch = 102U;
    node.start(cfg);
    {
        Peer peer(device, 13U);
        peer.hello();
        const auto stale = file_request(PB2_FS_MKDIR, 0U, std::string("/geolocator/stale-epoch") + '\0');
        auto old_request = peer.header(PB2_MSG_FILE_REQUEST, stale.size());
        old_request.flags = PB2_FILE_FLAG_PEER_EPOCH;
        old_request.session_epoch = old_epoch;
        const auto rejected = peer.rpc(old_request, stale, PB2_MSG_FILE_RESPONSE);
        CHECK(pb2_storage_get_u32(rejected.data() + 4) == PB2_FS_INVAL);
        CHECK(!fs::exists(root + "/stale-epoch"));
        const auto frames = record_frames(peer.rpc(PB2_MSG_RECORD_QUERY, {}), PB2_RECORD_INTERRUPTED);
        CHECK(frames >= committed_at_power_loss);
        const auto recovery = pb2::storage::recover_geoseis_v2_file(samples_path(root, kSessionB), false);
        CHECK(recovery.ok && recovery.valid_frames == frames);
        CHECK(recovery.valid_bytes == fs::file_size(samples_path(root, kSessionB)));
        CHECK(record_frames(peer.rpc(PB2_MSG_STOP_ACQUISITION, path_request(kSessionB)), PB2_RECORD_INTERRUPTED) == frames);
        check_metadata(root, kSessionB, "recovered_error", frames);

        std::vector<std::uint8_t> info(PB2_FS_HEADER_BYTES, 0U);
        pb2_storage_put_u32(info.data(), PB2_FS_INFO);
        const auto response = peer.rpc(PB2_MSG_FILE_REQUEST, info, PB2_MSG_FILE_RESPONSE);
        CHECK(pb2_storage_get_u32(response.data() + 4) == PB2_FS_OK);
    }
    node.power_cut();
    fs::remove_all(base);
}

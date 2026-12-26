#include "pb2/runtime/pipeline.hpp"
#include "pb2_storage_wire.h"

#include <chrono>
#include <csignal>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fcntl.h>
#include <fstream>
#include <poll.h>
#include <pty.h>
#include <string_view>
#include <sys/wait.h>
#include <sys/prctl.h>
#include <thread>
#include <unistd.h>

#define CHECK(expr) do { if (!(expr)) { \
    std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #expr); std::abort(); \
} } while (false)

namespace {
bool fail_samples_close = false;
thread_local int samples_fd = -1;
int slow_open_notify_fd = -1;
int preview_open_notify_fd = -1;
}

extern "C" int __real_close(int);
extern "C" int __wrap_close(int fd) {
    const int rc = __real_close(fd);
    if (fd < 0 || fd != samples_fd) return rc;
    samples_fd = -1;
    errno = EIO;
    return -1;
}

extern "C" int __real_open(const char* path, int flags, ...);
static void observe_open(const char* path, int flags) {
    if (preview_open_notify_fd >= 0 && std::strstr(path, "/missing-preview") != nullptr) {
        CHECK(::write(preview_open_notify_fd, "!", 1) == 1);
    }
    if (slow_open_notify_fd >= 0 && (flags & O_ACCMODE) == O_RDONLY &&
        std::strstr(path, "/sessions/S000001/.pb2-record.state") != nullptr) {
        const char marker = '!';
        CHECK(::write(slow_open_notify_fd, &marker, sizeof(marker)) == 1);
        std::this_thread::sleep_for(std::chrono::milliseconds(400));
    }
}

// Optimized glibc sends two-argument open with variable flags here.
#ifdef __GLIBC__
extern "C" int __real___open_2(const char*, int);
extern "C" int __wrap___open_2(const char* path, int flags) {
    observe_open(path, flags);
    return __real___open_2(path, flags);
}
#endif

extern "C" int __wrap_open(const char* path, int flags, ...) {
    observe_open(path, flags);
    if ((flags & O_CREAT) != 0 || (flags & O_TMPFILE) == O_TMPFILE) {
        va_list args;
        va_start(args, flags);
        const mode_t mode = va_arg(args, mode_t);
        va_end(args);
        const int fd = __real_open(path, flags, mode);
        if (fail_samples_close && (flags & O_ACCMODE) == O_WRONLY &&
            std::strstr(path, "/samples.bin") != nullptr) samples_fd = fd;
        return fd;
    }
    return __real_open(path, flags);
}

namespace {
using namespace std::chrono_literals;
namespace fs = std::filesystem;
using pb2::runtime::PipelineConfig;
constexpr auto kSessionA = "/geolocator/objects/O000001/sessions/S000001";
constexpr auto kSessionB = "/geolocator/objects/O000001/sessions/S000002";
constexpr auto kSessionC = "/geolocator/objects/O000001/sessions/S000003";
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
    if (std::string(status) == "complete") CHECK(json.find("\"missing_samples\":") != std::string::npos);
    CHECK(json.find(kGeometry) != std::string::npos);
}

struct Daemon {
    pid_t pid = -1;

    void start(const PipelineConfig& cfg, const char* log = nullptr) {
        CHECK(pid < 0);
        const pid_t parent = ::getpid();
        pid = ::fork();
        CHECK(pid >= 0);
        if (pid == 0) {
            if (::prctl(PR_SET_PDEATHSIG, SIGKILL) != 0 || ::getppid() != parent) ::_exit(1);
            if (log) CHECK(std::freopen(log, "w", stderr) != nullptr);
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

    void hello(bool diagnostics = false, bool preview_peer = false) {
        std::uint8_t data[8]{};
        std::uint16_t size = 0;
        if (diagnostics || preview_peer) {
            const pb2_hello_payload_t hello{1U, 1U, PB2_PROTO_MAX_PAYLOAD, diagnostics ? PB2_FEATURE_STORAGE_DIAGNOSTICS : 0U};
            CHECK(pb2_encode_hello(&hello, data, sizeof(data), &size) == PB2_PROTO_OK);
        }
        // A fresh PTY initially has no slave until the daemon opens the symlink.
        for (unsigned attempt = 0; attempt < 100U; ++attempt) {
            const auto request = header(PB2_MSG_HELLO, size);
            CHECK(wire.enqueue_frame(request, data));
            bool ack = false;
            bool capabilities = false;
            for (unsigned j = 0; j < 3; ++j) {
                (void)wire.poll_once(5, [&](const pb2_frame_header_t& h, const std::uint8_t* payload) {
                    collect_diagnostics(h, payload);
                    if (h.session_epoch != request.session_epoch) return;
                    pb2_capabilities_payload_t cap{};
                    if (h.msg_type == PB2_MSG_CAPABILITIES &&
                        pb2_decode_capabilities(payload, h.payload_len, &cap) == PB2_PROTO_OK) capabilities = true;
                    pb2_ack_payload_t response{};
                    if (h.msg_type == PB2_MSG_ACK && pb2_decode_ack(payload, h.payload_len, &response) == PB2_PROTO_OK &&
                        response.acked_msg_type == PB2_MSG_HELLO && response.acked_sequence == request.sequence &&
                        response.status_code == 0U) ack = true;
                });
                if (ack && capabilities) return;
            }
            std::this_thread::sleep_for(10ms);
        }
        CHECK(false);
    }

    std::string diagnostics(std::string_view event) {
        const auto deadline = std::chrono::steady_clock::now() + 2s;
        do {
            for (const auto& report : diagnostic_messages) {
                if (report.compare(0, event.size(), event) == 0) return report;
            }
            (void)wire.poll_once(10, [&](const pb2_frame_header_t& hdr, const std::uint8_t* payload) {
                collect_diagnostics(hdr, payload);
            });
        } while (std::chrono::steady_clock::now() < deadline);
        return {};
    }

    void collect_diagnostics(const pb2_frame_header_t& hdr, const std::uint8_t* payload) {
        if (hdr.msg_type == PB2_MSG_STORAGE_STATUS && hdr.flags == PB2_STORAGE_DIAGNOSTICS_V1) {
            diagnostic_messages.emplace_back(reinterpret_cast<const char*>(payload), hdr.payload_len);
        }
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
                collect_diagnostics(h, payload);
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

    std::vector<std::uint8_t> receive_record(std::uint32_t seq, std::chrono::milliseconds timeout) {
        std::vector<std::uint8_t> result;
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (result.empty() && std::chrono::steady_clock::now() < deadline) {
            CHECK(wire.poll_once(5, [&](const pb2_frame_header_t& h, const std::uint8_t* data) {
                if (h.msg_type == PB2_MSG_RECORD_RESULT &&
                    pb2_storage_reply_matches(h.msg_type, data, h.payload_len, seq)) {
                    result.assign(data, data + h.payload_len);
                }
            }));
        }
        return result;
    }

    pb2_frame_header_t header(std::uint8_t type, std::uint16_t length) {
        return {PB2_PROTO_VERSION, type, 0U, sequence++, boot, boot, length};
    }
    pb2::transport::UartTransport wire;
    std::vector<std::string> diagnostic_messages;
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

void check_record_close_error(const PipelineConfig& cfg) {
    make_session(cfg.storage_root, kSessionA);
    Daemon node;
    fail_samples_close = true;
    node.start(cfg);
    fail_samples_close = false;
    Peer peer(cfg.uart_device, 71U);
    CHECK(peer.diagnostics(PB2_STORAGE_LINK_OPEN) == PB2_STORAGE_LINK_OPEN);
    peer.hello();
    const auto active = peer.rpc(PB2_MSG_START_ACQUISITION, path_request(kSessionA, true));
    const auto frames = record_frames(active, PB2_RECORD_ACTIVE);
    CHECK(frames > 0U);
    const auto stop = peer.rpc(PB2_MSG_STOP_ACQUISITION, path_request(kSessionA));
    CHECK(stop.size() >= PB2_RECORD_RESULT_BYTES);
    CHECK(pb2_storage_get_u32(stop.data() + 8) == PB2_RECORD_INTERRUPTED);
    CHECK(pb2_storage_get_u32(stop.data() + 4) == PB2_FS_IO);
    CHECK(record_frames(peer.rpc(PB2_MSG_RECORD_QUERY, path_request(kSessionA)),
                        PB2_RECORD_INTERRUPTED) >= frames);
}

void check_adc_contract(PipelineConfig cfg, std::uint32_t rate = 0U) {
    make_session(cfg.storage_root, kSessionA);
    Daemon node;
    const auto policy = cfg.storage_root + "/governor";
    cfg.set_cpu_busy = [policy](bool busy) {
        std::ofstream out(policy);
        out << (busy ? "ondemand" : "powersave");
        return out.good();
    };
    auto governor = [&] {
        std::string mode;
        std::ifstream(policy) >> mode;
        return mode;
    };
    node.start(cfg);
    Peer peer(cfg.uart_device, 71U);
    // Before the storage service opens the slave in raw mode a PTY can
    // echo or discard binary HELLO bytes. Require the real startup frame.
    CHECK(peer.diagnostics(PB2_STORAGE_LINK_OPEN) == PB2_STORAGE_LINK_OPEN);
    peer.hello();
    for (const auto& incompatible : std::array<std::array<std::uint32_t, 3>, 3>{{
             {500U, 4U, 5000U}, {500U, 1U, 10000U}, {400U, 1U, 5000U}}}) {
        auto start = path_request(kSessionA, true);
        for (std::size_t field = 0; field < incompatible.size(); ++field) {
            pb2_storage_put_u32(start.data() + field * 4U, incompatible[field]);
        }
        const auto reply = peer.rpc(PB2_MSG_START_ACQUISITION, start);
        CHECK(pb2_storage_get_u32(reply.data() + 4) == PB2_FS_INVAL);
        CHECK(!fs::exists(samples_path(cfg.storage_root, kSessionA)));
    }
    CHECK(governor() == "powersave");
    auto start = path_request(kSessionA, true);
    pb2_storage_put_u32(start.data(), rate);
    pb2_storage_put_u32(start.data() + 4, 1U);
    pb2_storage_put_u32(start.data() + 8, 5000U);
    auto active = peer.rpc(PB2_MSG_START_ACQUISITION, start);
    record_frames(active, PB2_RECORD_ACTIVE);
    CHECK(governor() == "ondemand");
    CHECK(pb2_storage_get_u32(active.data() + 12) == (rate ? rate : cfg.sample_rate_hz));
    record_frames(peer.rpc(PB2_MSG_START_ACQUISITION, rate ? start : path_request(kSessionA, true)), PB2_RECORD_ACTIVE);
    CHECK(record_frames(peer.rpc(PB2_MSG_STOP_ACQUISITION, path_request(kSessionA)), PB2_RECORD_COMPLETED) > 0U);

    CHECK(governor() == "powersave");
    std::ifstream raw(samples_path(cfg.storage_root, kSessionA), std::ios::binary);
    std::array<std::uint8_t, 68U> header{};
    raw.read(reinterpret_cast<char*>(header.data()), header.size());
    CHECK(raw.gcount() == static_cast<std::streamsize>(header.size()));
    float scale = 0.0F;
    CHECK(pb2_storage_get_u32(header.data() + 12) == (rate ? rate : cfg.sample_rate_hz));
    const auto stored_scale = pb2_storage_get_u32(header.data() + 24);
    std::memcpy(&scale, &stored_scale, sizeof(scale));
    CHECK(scale == static_cast<float>(5000000.0 / 32768.0));
    CHECK(pb2_storage_get_u32(header.data() + 60) == 1U);
}

void check_calibration(const PipelineConfig& cfg) {
    make_session(cfg.storage_root, kSessionA);
    make_session(cfg.storage_root, kSessionB);
    Daemon node;
    node.start(cfg);
    Peer peer(cfg.uart_device, 71U);
    CHECK(peer.diagnostics(PB2_STORAGE_LINK_OPEN) == PB2_STORAGE_LINK_OPEN);
    peer.hello();

    // The daemon may still be resolving the last journal when the tty opens.
    CHECK(record_frames(peer.rpc(PB2_MSG_RECORD_QUERY, {}), PB2_RECORD_IDLE) == 0U);
    // Independent wire fixture: 12 legacy bytes, GC01, LE binary32 scales then offsets, path.
    auto start = path_request(kSessionA, true);
    start.insert(start.begin() + 12, 36, 0);
    std::memcpy(start.data() + 12, "GC01", 4);
    const float coefficients[] = {150.5F, 156.0F, 170.0F, 144.0F, 0.5F, -11.0F, 2063.5F, -70002.25F};
    for (unsigned i = 0; i < 8; ++i) {
        std::uint32_t bits;
        std::memcpy(&bits, &coefficients[i], sizeof(bits));
        pb2_storage_put_u32(start.data() + 16 + i * 4, bits);
    }
    const auto reject = [&](const std::vector<std::uint8_t>& request) {
        const auto reply = peer.rpc(PB2_MSG_START_ACQUISITION, request);
        CHECK(pb2_storage_get_u32(reply.data() + 4) == PB2_FS_INVAL);
    };
    for (const auto& field : std::array<std::array<std::uint32_t, 2>, 7>{{
             {12, 0U}, {16, 0U}, {20, 0xBF800000U}, {24, 0x7FC00000U}, {28, 0x7F7FFFFFU},
             {32, 0xFF800000U}, {44, 0x7F7FFFFFU}}}) {
        auto bad = start;
        pb2_storage_put_u32(bad.data() + field[0], field[1]);
        reject(bad);
    }
    reject({start.begin(), start.begin() + 47});
    CHECK(!fs::exists(samples_path(cfg.storage_root, kSessionA)));
    auto changed = start;
    changed[43] ^= 0x80U;
    const auto activated = peer.rpc(PB2_MSG_START_ACQUISITION, start);
    CHECK(pb2_storage_get_u32(activated.data() + 4) == PB2_FS_OK);
    record_frames(activated, PB2_RECORD_ACTIVE);
    reject(changed);
    reject(path_request(kSessionA, true));
    record_frames(peer.rpc(PB2_MSG_START_ACQUISITION, start), PB2_RECORD_ACTIVE);
    const auto frames = record_frames(peer.rpc(PB2_MSG_STOP_ACQUISITION, path_request(kSessionA)), PB2_RECORD_COMPLETED);
    CHECK(frames >= 2);
    reject(changed);
    CHECK(record_frames(peer.rpc(PB2_MSG_START_ACQUISITION, start), PB2_RECORD_COMPLETED) == frames);
    // New session without GC01 must use the stock scaling and record identical raw samples.
    record_frames(peer.rpc(PB2_MSG_START_ACQUISITION, path_request(kSessionB, true)), PB2_RECORD_ACTIVE);
    record_frames(peer.rpc(PB2_MSG_STOP_ACQUISITION, path_request(kSessionB)), PB2_RECORD_COMPLETED);
    const auto read = [&](const char* path) {
        std::ifstream stream(samples_path(cfg.storage_root, path), std::ios::binary);
        std::array<std::uint8_t, 68 + 20 + 16> bytes{};
        CHECK(stream.read(reinterpret_cast<char*>(bytes.data()), bytes.size()));
        return bytes;
    };
    const auto calibrated = read(kSessionA);
    const auto stock = read(kSessionB);
    CHECK(!std::memcmp(calibrated.data() + 24, start.data() + 16, 32));
    CHECK(!std::memcmp(calibrated.data() + 88, stock.data() + 88, 16));
    for (unsigned i = 0; i < 4; ++i) {
        CHECK(pb2_storage_get_u32(stock.data() + 24 + i * 4) == 0x43189680U); // 5000000 / 32768
        CHECK(pb2_storage_get_u32(stock.data() + 40 + i * 4) == 0U);
    }
}

void check_preview_retries(PipelineConfig cfg, const std::string& base) {
    cfg.source_kind = pb2::runtime::PipelineSourceKind::PruLiveFile;
    CHECK(fs::create_directories(cfg.storage_root));
    cfg.pru_path = base + "/missing-preview";
    const auto log = base + "/preview.log";
    int events[2];
    CHECK(::pipe(events) == 0);
    preview_open_notify_fd = events[1];
    Daemon node;
    node.start(cfg, log.c_str());
    preview_open_notify_fd = -1;
    ::close(events[1]);
    const auto attempted = [&](int timeout) {
        pollfd input{events[0], POLLIN, 0};
        const auto count = ::poll(&input, 1, timeout);
        if (count == 0) return false;
        char marker;
        CHECK(count == 1 && ::read(events[0], &marker, 1) == 1 && marker == '!');
        return true;
    };
    {
        Peer peer(cfg.uart_device, 81U);
        CHECK(peer.diagnostics(PB2_STORAGE_LINK_OPEN) == PB2_STORAGE_LINK_OPEN);
        CHECK(!attempted(300));
        peer.hello(false, true);
        CHECK(attempted(500));
        CHECK(attempted(1500));
        // Repeated HELLO from the same peer must not reset the two-second backoff.
        peer.hello(false, true);
        CHECK(!attempted(1200));
        std::ifstream errors(log);
        std::string line;
        unsigned faults = 0;
        while (std::getline(errors, line)) {
            if (line.find("pb2 preview: Failed to open PRU shared memory backend") == 0) ++faults;
        }
        CHECK(faults == 1);
        CHECK(::unlink(cfg.uart_device.c_str()) == 0);
    }
    CHECK(!attempted(1000));
    Peer next(cfg.uart_device, 82U);
    next.hello(false, true);
    CHECK(attempted(500));
    node.power_cut();
    ::close(events[0]);
}

void check_first_pru_block(PipelineConfig cfg, const std::string& base, bool recover) {
    make_session(cfg.storage_root, kSessionA);
    make_session(cfg.storage_root, kSessionB);
    make_session(cfg.storage_root, kSessionC);
    cfg.source_kind = pb2::runtime::PipelineSourceKind::PruLiveFile;
    cfg.pru_path = base + "/shared-pru";
    CHECK(::setenv("PB2_ADC_PROBE", "1", 1) == 0);
    cfg.pru_cmd_timeout_ms = 250U;
    auto initial = std::make_unique<pb2_pru_shared_t>();
    initial->magic = PB2_PRU_RING_MAGIC;
    initial->version = PB2_PRU_RING_VERSION;
    initial->channel_count = PB2_PRU_CHANNEL_COUNT;
    {
        std::ofstream shared(cfg.pru_path, std::ios::binary);
        shared.write(reinterpret_cast<const char*>(initial.get()), sizeof(*initial));
        CHECK(shared.good());
    }
    Daemon node;
    const auto recovery_log = base + "/recovery.log";
    node.start(cfg, recover ? recovery_log.c_str() : nullptr);
    pb2::acquisition::PruSharedMemory simulated;
    CHECK(simulated.open_file(cfg.pru_path, true));
    auto* shm = simulated.get();
    std::atomic<bool> done{false};
    std::atomic<bool> allow_block{false}, next_preview{false};
    std::atomic<unsigned> starts{0U};
    std::thread pru([&] {
        std::uint32_t acknowledged = 0U;
        bool acquiring = false;
        bool published = false;
        while (!done.load()) {
            const auto command = __atomic_load_n(&shm->cmd_seq, __ATOMIC_ACQUIRE);
            if (command != acknowledged) {
                const auto cmd = shm->cmd;
                std::uint32_t state = PB2_PRU_STATE_FAULT;
                if (cmd == PB2_PRU_CMD_CONFIGURE) state = PB2_PRU_STATE_CONFIGURED;
                if (cmd == PB2_PRU_CMD_ARM) {
                    state = PB2_PRU_STATE_ARMED;
                    published = false;
                    __atomic_store_n(&shm->total_frames, 0U, __ATOMIC_RELAXED);
                    __atomic_store_n(&shm->read_block_idx, 0U, __ATOMIC_RELAXED);
                    __atomic_store_n(&shm->write_block_idx, 0U, __ATOMIC_RELAXED);
                }
                if (cmd == PB2_PRU_CMD_START) {
                    state = PB2_PRU_STATE_ACQUIRING;
                    acquiring = true;
                    if (starts.load() == 0U) {
                        CHECK(shm->probe_request == PB2_PRU_PROBE_128);
                        shm->probe_first = 1;
                        shm->probe_words[12] = 123;
                        shm->probe_words[13] = -456;
                        __atomic_store_n(&shm->probe_seq, 2U, __ATOMIC_RELEASE);
                    }
                    starts.fetch_add(1U);
                }
                if (cmd == PB2_PRU_CMD_STOP) {
                    state = PB2_PRU_STATE_STOPPED;
                    acquiring = false;
                }
                __atomic_store_n(&shm->state, state, __ATOMIC_RELEASE);
                __atomic_store_n(&shm->last_cmd_ack, command, __ATOMIC_RELEASE);
                acknowledged = command;
            }
            if (acquiring && !published && (starts.load() == 1U || allow_block.load())) {
                auto& block = shm->blocks[0];
                block.frame_count = PB2_PRU_BLOCK_FRAMES;
                for (auto& frame : block.channels) for (auto& value : frame) value = 0;
                if (starts.load() == 1U) {
                    for (auto& frame : block.channels) frame[0] = frame[1] = -1;
                    block.channels[0][2] = 42;
                    shm->trace_version = 1U;
                    for (auto& row : shm->trace[0]) {
                        row.input[0] = row.input[1] = -1;
                        row.first_mask = 1;
                    }
                    shm->trace[0][0].input[4] = 42;
                    shm->trace[0][11].input[3] = -32768;
                    shm->trace[0][2].input[5] = 32767; // intentional mapping error
                    shm->trace[0][5].first_mask = 0;
                    shm->trace[0][3].mismatch_mask = 8;
                } else {
                    block.channels[0][0] = 42;
                }
                __atomic_store_n(&shm->total_frames, PB2_PRU_BLOCK_FRAMES, __ATOMIC_RELAXED);
                __atomic_store_n(&shm->write_block_idx, 1U, __ATOMIC_RELEASE);
                published = true;
            }
            if (acquiring && starts.load() == 1U && next_preview.exchange(false)) {
                for (unsigned r = 1; r <= 3; ++r) {
                    auto& block = shm->blocks[r];
                    block.frame_count = PB2_PRU_BLOCK_FRAMES;
                    block.first_sample_index = r * PB2_PRU_BLOCK_FRAMES + (r == 3 ? 2 : 0);
                    block.channels[11][2] = -1494;
                    for (auto& row : shm->trace[r]) row.first_mask = 1;
                    shm->trace[r][11].input[4] = -1494;
                }
                __atomic_store_n(&shm->write_block_idx, 4U, __ATOMIC_RELEASE);
            }
            std::this_thread::sleep_for(200us);
        }
    });
    // No device, then an open tty without a consumer: neither needs ADC samples.
    std::this_thread::sleep_for(350ms);
    CHECK(starts.load() == 0U);
    if (recover) fs::rename(cfg.pru_path, cfg.pru_path + ".offline");
    Peer peer(cfg.uart_device, 72U);
    CHECK(peer.diagnostics(PB2_STORAGE_LINK_OPEN) == PB2_STORAGE_LINK_OPEN);
    std::this_thread::sleep_for(100ms);
    CHECK(starts.load() == 0U);
    peer.hello(false, true);
    const auto logged = [&](const char* message) {
        std::ifstream errors(recovery_log);
        std::string line;
        while (std::getline(errors, line)) if (line == message) return true;
        return false;
    };
    if (recover) {
        const char* error = "pb2 preview: Failed to open PRU shared memory backend";
        for (int i = 0; i < 100 && !logged(error); ++i) std::this_thread::sleep_for(5ms);
        CHECK(logged(error));
        CHECK(starts.load() == 0U);
        fs::rename(cfg.pru_path + ".offline", cfg.pru_path);
        std::this_thread::sleep_for(1000ms);
    }
    const auto wait_for_starts = [&](unsigned wanted) {
        for (unsigned attempt = 0; starts.load() < wanted && attempt < 300U; ++attempt) {
            std::this_thread::sleep_for(2ms);
        }
        CHECK(starts.load() >= wanted);
    };
    wait_for_starts(1U);
    // A single PRU block must reach the display even if the producer stalls.
    const auto started = std::chrono::steady_clock::now();
    unsigned partial = 0;
    while (!partial && std::chrono::steady_clock::now() - started < 150ms) {
        peer.wire.poll_once(5, [&](const pb2_frame_header_t& h, const std::uint8_t* payload) {
            if (h.msg_type != PB2_MSG_PREVIEW_BLOCK) return;
            pb2_preview_block_t block{};
            CHECK(pb2_decode_preview_block(payload, h.payload_len, &block) == PB2_PROTO_OK);
            CHECK(block.first_sample_index == 0 && block.frame_count == 16);
            CHECK(block.source_sample_rate_hz == 500 && block.decimation_factor == 1);
            CHECK(block.sample_format == PB2_SAMPLE_FMT_INT16_ADC && block.samples_uv[0][2] == 42);
            CHECK(block.samples_uv[11][2] == 0 && block.block_flags == 0);
            ++partial;
        });
    }
    CHECK(partial == 1);
    const auto elapsed = std::chrono::steady_clock::now() - started;
    std::fprintf(stderr, "PTY partial preview received after %lld us from observed START\n",
                 static_cast<long long>(std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count()));
    std::this_thread::sleep_for(1200ms); // first one-second progress window
    peer.hello(true);
    const auto summary = peer.diagnostics("SUMMARY ");
    CHECK(summary.find("raw1256=-1,-1,0,0 DOUTA=FFFF DOUTB=vary") != std::string::npos);
    CHECK(summary.find("B56781234=0,0,0,0,123,-456,0,0") != std::string::npos);
    const auto trace = peer.diagnostics("ADC8 ");
    CHECK(trace.find("v=1 first=0 last=15 n=16 gaps=0 frst_bad=1 ab_bad=1 map_bad=1") != std::string::npos);
    CHECK(trace.find("span=0,0,0,32768,42,32767,0,0 ab_mask=8") != std::string::npos);
    CHECK(trace.find("hi_at=0,0,0,0,0,2,0,0") != std::string::npos);
    CHECK(trace.find("lo_at=0,0,0,11,1,0,0,0") != std::string::npos);
    next_preview.store(true);
    unsigned preview_blocks = 0;
    for (unsigned attempt = 0; preview_blocks < 2 && attempt < 100; ++attempt) {
        peer.wire.poll_once(10, [&](const pb2_frame_header_t& h, const uint8_t* payload) {
            if (h.msg_type != PB2_MSG_PREVIEW_BLOCK) return;
            pb2_preview_block_t block{};
            CHECK(pb2_decode_preview_block(payload, h.payload_len, &block) == PB2_PROTO_OK);
            CHECK(block.source_sample_rate_hz == 500 && block.decimation_factor == 1);
            CHECK(block.first_sample_index == (preview_blocks == 0 ? 16U : 50U));
            CHECK(block.frame_count == (preview_blocks == 0 ? 32 : 16));
            CHECK(block.block_flags == (preview_blocks == 0 ? 0 : PB2_PREVIEW_FLAG_GAP_BEFORE));
            CHECK(block.samples_uv[11][2] == -1494);
            if (preview_blocks == 0) CHECK(block.samples_uv[27][2] == -1494);
            CHECK(block.samples_uv[10][2] == 0 && block.samples_uv[12][2] == 0);
            ++preview_blocks;
        });
    }
    CHECK(preview_blocks == 2);
    if (recover) CHECK(logged("pb2 preview: samples resumed"));
    auto data = path_request(kSessionA, true);
    const auto start = peer.header(PB2_MSG_START_ACQUISITION, data.size());
    CHECK(peer.wire.enqueue_frame(start, data.data()));
    CHECK(peer.wire.drain_tx(100U));
    wait_for_starts(2U);
    CHECK(shm->probe_request == 0U);
    CHECK(peer.receive_record(start.sequence, 50ms).empty());
    allow_block.store(true);
    const auto active = peer.receive_record(start.sequence, 1000ms);
    CHECK(!active.empty());
    CHECK(record_frames(active, PB2_RECORD_ACTIVE) == PB2_PRU_BLOCK_FRAMES);
    CHECK(record_frames(peer.rpc(PB2_MSG_STOP_ACQUISITION, path_request(kSessionA)), PB2_RECORD_COMPLETED) ==
          PB2_PRU_BLOCK_FRAMES);
    const auto final = peer.diagnostics("STOP ");
    CHECK(final.find("pru=5 abi=" + std::to_string(PB2_PRU_RING_VERSION) + " ") != std::string::npos);
    CHECK(final.find(" adc_frames=" + std::to_string(PB2_PRU_BLOCK_FRAMES) + " ") != std::string::npos);

    allow_block.store(false);
    CHECK(record_frames(peer.rpc(PB2_MSG_START_ACQUISITION, path_request(kSessionB, true)), PB2_RECORD_INTERRUPTED) == 0U);
    CHECK(record_frames(peer.rpc(PB2_MSG_STOP_ACQUISITION, path_request(kSessionB)), PB2_RECORD_INTERRUPTED) == 0U);
    check_metadata(cfg.storage_root, kSessionB, "error", 0U);

    peer.send_without_waiting_for_reply(PB2_MSG_START_ACQUISITION, path_request(kSessionC, true));
    CHECK(record_frames(peer.rpc(PB2_MSG_STOP_ACQUISITION, path_request(kSessionC)), PB2_RECORD_INTERRUPTED) == 0U);
    check_metadata(cfg.storage_root, kSessionC, "error", 0U);
    done.store(true);
    pru.join();
}

void check_slow_disk_rx(PipelineConfig cfg, const std::string& base) {
    make_session(cfg.storage_root, kSessionA);
    // Freeze preview traffic so this measures RX admission during disk I/O.
    cfg.source_kind = pb2::runtime::PipelineSourceKind::PruLiveFile;
    cfg.pru_path = base + "/missing-pru";
    int observed[2]{};
    CHECK(::pipe(observed) == 0);
    slow_open_notify_fd = observed[1];
    Daemon node;
    node.start(cfg);
    slow_open_notify_fd = -1;
    CHECK(::close(observed[1]) == 0);
    Peer peer(cfg.uart_device, 73U);
    peer.hello();
    auto data = path_request(kSessionA);
    const auto lookup = peer.header(PB2_MSG_RECORD_QUERY, data.size());
    CHECK(peer.wire.enqueue_frame(lookup, data.data()));
    CHECK(peer.wire.drain_tx(100U));
    struct pollfd wait_for_open{observed[0], POLLIN, 0};
    CHECK(::poll(&wait_for_open, 1U, 1000) == 1);
    CHECK((wait_for_open.revents & POLLIN) != 0);
    CHECK(::close(observed[0]) == 0);
    CHECK(peer.wire.enqueue_frame(peer.header(PB2_MSG_PING, 0U), nullptr));
    bool got_pong = false;
    const auto sent = std::chrono::steady_clock::now();
    const auto deadline = sent + 130ms;
    while (!got_pong && std::chrono::steady_clock::now() < deadline) {
        CHECK(peer.wire.poll_once(5, [&](const pb2_frame_header_t& h, const std::uint8_t*) {
            if (h.msg_type == PB2_MSG_PONG) got_pong = true;
        }));
    }
    CHECK(got_pong);
    const auto pong_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - sent).count();
    std::printf("PONG in %lld ms during a 400 ms recording lookup\n", static_cast<long long>(pong_ms));
    const auto result = peer.receive_record(lookup.sequence, 1000ms);
    CHECK(!result.empty());
    CHECK(pb2_storage_get_u32(result.data() + 4) == PB2_FS_NOENT);
}
void check_idle_hotplug(const char* executable, const std::string& root) {
    CHECK(fs::create_directory(root));
    const auto dir = root + "/serial/by-id";
    const auto device = dir + "/esp";
    const auto missing_pru = root + "/missing-pru";
    Daemon node;
    const auto parent = ::getpid();
    node.pid = ::fork();
    CHECK(node.pid >= 0);
    if (node.pid == 0) {
        if (::prctl(PR_SET_PDEATHSIG, SIGKILL) || ::getppid() != parent) ::_exit(1);
        ::execl(executable, executable, "--mode", "service", "--storage-root", root.c_str(),
                "--uart", device.c_str(), "--pru-live-file", missing_pru.c_str(), nullptr);
        ::_exit(1);
    }
    const auto switches = [&] {
        std::ifstream status("/proc/" + std::to_string(node.pid) + "/status");
        std::string line;
        while (std::getline(status, line)) {
            if (line.find("voluntary_ctxt_switches:") == 0)
                return std::stoul(line.substr(line.find(':') + 1));
        }
        CHECK(false);
        return 0UL;
    };
    for (int i = 0; i < 200 && !fs::exists(root + "/.pb2-record.lock"); ++i)
        std::this_thread::sleep_for(10ms);
    CHECK(fs::exists(root + "/.pb2-record.lock"));
    const auto check_sleep = [&] {
        std::this_thread::sleep_for(400ms);
        const auto before = switches();
        std::this_thread::sleep_for(1500ms);
        const auto count = switches() - before;
        std::fprintf(stderr, "Disconnected voluntary switches in 1500ms: %lu\n", count);
        CHECK(count < 3);
    };
    check_sleep();
    CHECK(fs::create_directories(dir));
    for (unsigned epoch : {13U, 14U}) {
        Peer peer(device, epoch);
        const auto started = std::chrono::steady_clock::now();
        CHECK(peer.diagnostics(PB2_STORAGE_LINK_OPEN) == PB2_STORAGE_LINK_OPEN);
        CHECK(std::chrono::steady_clock::now() - started < 500ms);
        CHECK(::unlink(device.c_str()) == 0);
    }
    check_sleep();
    CHECK(::kill(node.pid, SIGTERM) == 0);
    int status = 0;
    for (int i = 0; i < 50; ++i) {
        const auto done = ::waitpid(node.pid, &status, WNOHANG);
        CHECK(done >= 0);
        if (done == node.pid) {
            node.pid = -1;
            CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
            return;
        }
        std::this_thread::sleep_for(10ms);
    }
    CHECK(false);
}

void check_link_open(PipelineConfig cfg) {
    fs::create_directory(cfg.storage_root);
    cfg.boot_epoch = 45U;
    Daemon node;
    node.start(cfg);
    Peer peer(cfg.uart_device, 13U);
    bool announced = false;
    const auto deadline = std::chrono::steady_clock::now() + 1500ms;
    while (!announced && std::chrono::steady_clock::now() < deadline) {
        (void)peer.wire.poll_once(10, [&](const pb2_frame_header_t& h, const std::uint8_t* data) {
            if (h.msg_type != PB2_MSG_STORAGE_STATUS) return;
            CHECK(h.flags == PB2_STORAGE_DIAGNOSTICS_V1);
            CHECK(h.boot_epoch == cfg.boot_epoch && h.session_epoch == 0U);
            CHECK(data != nullptr && std::string_view(reinterpret_cast<const char*>(data), h.payload_len) == "LINK_OPEN");
            announced = true;
        });
    }
    CHECK(announced);
    peer.hello();
}

} // namespace

int main(int argc, char* argv[]) {
    char temporary[] = "/tmp/pb2-storage-runtime-XXXXXX";
    CHECK(::mkdtemp(temporary) != nullptr);
    const std::string base = temporary;
    const std::string root = base + "/geolocator";
    const std::string device = base + "/esp";
    if (argc == 3 && std::string_view(argv[1]) == "idle-hotplug") {
        check_idle_hotplug(argv[2], root);
        fs::remove_all(base);
        return 0;
    }
    if (argc == 2) {
        PipelineConfig cfg{};
        cfg.storage_root = root;
        cfg.uart_device = device;
        cfg.sample_rate_hz = 500U;
        cfg.enable_dsp = false;
        const std::string test = argv[1];
        if (test == "adc-contract") check_adc_contract(cfg);
        else if (test == "calibration") check_calibration(cfg);
        else if (test == "close-error") check_record_close_error(cfg);
        else if (test == "rate-200k") check_adc_contract(cfg, 200000U);
        else if (test == "preview-retries") check_preview_retries(cfg, base);
        else if (test == "first-block" || test == "preview-recovery")
            check_first_pru_block(cfg, base, test == "preview-recovery");
        else if (test == "slow-disk") check_slow_disk_rx(cfg, base);
        else if (test == "link-open") check_link_open(cfg);
        else CHECK(false);
        fs::remove_all(base);
        return 0;
    }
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
        peer.hello(true);
        const auto diagnostic = peer.diagnostics("SUMMARY ");
        CHECK(diagnostic.find("raw1256=") == std::string::npos);
        CHECK(diagnostic.find("pru=unavailable") != std::string::npos);
        CHECK(diagnostic.find("pb2_crc=") != std::string::npos);
        CHECK(diagnostic.find("ram_kib=") != std::string::npos);
        const auto idle = peer.rpc(PB2_MSG_RECORD_QUERY, {});
        CHECK(record_frames(idle, PB2_RECORD_IDLE) == 0U);
        CHECK(pb2_storage_get_u32(idle.data() + 12) == cfg.sample_rate_hz);
        peer.send_without_waiting_for_reply(PB2_MSG_START_ACQUISITION, path_request(kSessionA, true));
        started_frames = record_frames(peer.rpc(PB2_MSG_START_ACQUISITION, path_request(kSessionA, true)), PB2_RECORD_ACTIVE);
        CHECK(peer.diagnostics("START ").find(" record=1 ") != std::string::npos);
        CHECK(::unlink(device.c_str()) == 0);
    }
    std::this_thread::sleep_for(300ms);
    std::uint64_t committed_at_power_loss = 0;
    {
        Peer peer(device, 12U);
        CHECK(peer.diagnostics(PB2_STORAGE_LINK_OPEN) == PB2_STORAGE_LINK_OPEN);
        const auto quiet_until = std::chrono::steady_clock::now() + 100ms;
        while (std::chrono::steady_clock::now() < quiet_until) {
            CHECK(peer.wire.poll_once(5, [](const auto& h, const auto*) {
                CHECK(h.msg_type != PB2_MSG_PREVIEW_BLOCK);
            }));
        }
        peer.hello(true);
        CHECK(record_frames(peer.rpc(PB2_MSG_RECORD_QUERY, {}), PB2_RECORD_ACTIVE) > started_frames);
        peer.send_without_waiting_for_reply(PB2_MSG_STOP_ACQUISITION, path_request(kSessionA));
        const auto finished = peer.rpc(PB2_MSG_STOP_ACQUISITION, path_request(kSessionA));
        const auto frames = record_frames(finished, PB2_RECORD_COMPLETED);
        CHECK(frames > started_frames);
        const auto summary = peer.diagnostics("STOP ");
        CHECK(summary.find(" written=" + std::to_string(frames) + " ") != std::string::npos);
        CHECK(summary.find(" file_bytes=" + std::to_string(fs::file_size(samples_path(root, kSessionA))) + " ") !=
              std::string::npos);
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

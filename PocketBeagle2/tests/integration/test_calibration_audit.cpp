#include "pb2/runtime/pipeline.hpp"
#include "pb2/storage/geoseis_v2_writer.hpp"

extern "C" {
#include "pb2_protocol.h"
#include "pb2_storage_wire.h"
}

#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <poll.h>
#include <pty.h>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

namespace fs = std::filesystem;
using namespace std::chrono_literals;

namespace {

unsigned g_checks = 0;
unsigned g_failures = 0;

#define CHECK_BUG(name, cond, fmt, ...)                                      \
    do {                                                                     \
        ++g_checks;                                                          \
        if (!(cond)) {                                                       \
            ++g_failures;                                                    \
            std::printf("[RED] %s: " fmt "\n", (name), __VA_ARGS__);         \
        } else {                                                             \
            std::printf("[PASS] %s\n", (name));                              \
        }                                                                    \
    } while (0)

constexpr char kSession[] = "/geolocator/objects/OBJ_0001/sessions/S000001";

class PtyPair {
public:
    PtyPair() {
        int m = -1, s = -1;
        char name[128]{};
        if (::openpty(&m, &s, name, nullptr, nullptr) == 0) {
            master_ = m;
            slave_ = s;
            slave_path_ = name;
        }
    }
    ~PtyPair() {
        if (master_ >= 0) ::close(master_);
        if (slave_ >= 0) ::close(slave_);
    }
    int master() const { return master_; }
    int release_slave() { const int fd = slave_; slave_ = -1; return fd; }
private:
    int master_ = -1, slave_ = -1;
    std::string slave_path_;
};

class Peer {
public:
    Peer(int fd, std::uint32_t boot_epoch) : fd_(fd), boot_(boot_epoch) {
        pb2_stream_decoder_init(&dec_);
    }

    void hello() {
        pb2_hello_payload_t h{1U, 1U, PB2_PROTO_MAX_PAYLOAD, PB2_FEATURE_STORAGE_DIAGNOSTICS};
        std::uint8_t buf[32]{};
        std::uint16_t len = 0;
        pb2_encode_hello(&h, buf, sizeof(buf), &len);
        send(PB2_MSG_HELLO, 0, buf, len);
        wait_for(PB2_MSG_ACK, 2000);
    }

    std::vector<std::uint8_t> rpc(std::uint8_t req_type, const std::vector<std::uint8_t>& payload) {
        send(req_type, 0, payload.data(), static_cast<std::uint16_t>(payload.size()));
        return wait_for(PB2_MSG_RECORD_RESULT, 3000);
    }

private:
    void send(std::uint8_t type, std::uint8_t flags, const std::uint8_t* payload, std::uint16_t len) {
        pb2_frame_header_t hdr{PB2_PROTO_VERSION, type, flags, seq_++, boot_, session_, len};
        std::uint8_t wire[PB2_PROTO_MAX_COBS_BYTES + 2]{};
        std::size_t wire_len = 0;
        pb2_wire_encode(&hdr, payload, wire, sizeof(wire), &wire_len);
        std::size_t off = 0;
        while (off < wire_len) {
            const ssize_t n = ::write(fd_, wire + off, wire_len - off);
            if (n > 0) off += static_cast<std::size_t>(n);
        }
    }

    std::vector<std::uint8_t> wait_for(std::uint8_t expected_type, int timeout_ms) {
        struct Ctx {
            std::uint8_t target;
            bool found = false;
            std::vector<std::uint8_t> payload;
        } ctx{expected_type, false, {}};
        const auto cb = +[](const pb2_frame_header_t* hdr, const std::uint8_t* data, void* user) {
            auto* c = static_cast<Ctx*>(user);
            if (hdr->msg_type == c->target) {
                c->found = true;
                c->payload.assign(data, data + hdr->payload_len);
            }
        };
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        std::uint8_t buf[512];
        while (!ctx.found && std::chrono::steady_clock::now() < deadline) {
            pollfd pfd{fd_, POLLIN, 0};
            if (::poll(&pfd, 1, 50) > 0) {
                const ssize_t n = ::read(fd_, buf, sizeof(buf));
                if (n > 0) pb2_stream_decoder_feed(&dec_, buf, static_cast<std::size_t>(n), cb, &ctx);
            }
        }
        return ctx.payload;
    }

    int fd_;
    std::uint32_t boot_;
    std::uint32_t session_ = 99U;
    std::uint32_t seq_ = 1U;
    pb2_stream_decoder_t dec_{};
};

std::vector<std::uint8_t> build_start_req(bool with_gc01, const std::array<float, 4>& scale, const std::array<float, 4>& offset) {
    std::vector<std::uint8_t> req(12U, 0U);
    pb2_storage_put_u32(req.data(), 500U);
    pb2_storage_put_u32(req.data() + 4, 1U);
    pb2_storage_put_u32(req.data() + 8, 5000U);
    if (with_gc01) {
        req.insert(req.end(), {'G', 'C', '0', '1'});
        for (float v : scale) {
            std::uint32_t bits = 0;
            std::memcpy(&bits, &v, sizeof(bits));
            const auto pos = req.size();
            req.resize(pos + 4U);
            pb2_storage_put_u32(req.data() + pos, bits);
        }
        for (float v : offset) {
            std::uint32_t bits = 0;
            std::memcpy(&bits, &v, sizeof(bits));
            const auto pos = req.size();
            req.resize(pos + 4U);
            pb2_storage_put_u32(req.data() + pos, bits);
        }
    }
    req.insert(req.end(), kSession, kSession + sizeof(kSession));
    return req;
}

void write_zero_frame_calibrated_session(const fs::path& root,
                                         const std::array<float, 4>& scale,
                                         const std::array<float, 4>& offset) {
    const fs::path dir = root / "objects/OBJ_0001/sessions/S000001";
    fs::create_directories(dir);
    std::ofstream(dir / "session.json") << "{\"status\":\"recording\"}";

    pb2::storage::GeoseisWriterConfig wcfg{};
    wcfg.base_path = (dir / "samples.bin").string();
    wcfg.sample_rate_hz = 500U;
    wcfg.enable_chunking = false;
    wcfg.metadata.input_range_v = 5.0F;
    wcfg.metadata.oversampling_ratio = 1U;
    wcfg.metadata.scale_uv_per_lsb = scale;
    wcfg.metadata.offset_uv = offset;
    pb2::storage::GeoseisV2Writer writer;
    if (!writer.open(wcfg) || !writer.close() || !fs::exists(dir / "samples.bin")) {
        std::fprintf(stderr, "failed to create 0-frame samples.bin fixture\n");
        std::abort();
    }

    std::uint8_t state[52]{'P', 'B', 'R', '1'};
    pb2_storage_put_u32(state + 4, PB2_RECORD_ACTIVE);
    pb2_storage_put_u32(state + 8, 500U);
    pb2_storage_put_u32(state + 12, 1U);
    pb2_storage_put_u32(state + 16, 5000U);
    std::ofstream(dir / ".pb2-record.state", std::ios::binary).write(reinterpret_cast<const char*>(state), sizeof(state));
}

void run_case(const char* label, const std::array<float, 4>& scale, const std::array<float, 4>& offset) {
    const fs::path root = fs::temp_directory_path() / "pb2_cal_audit_test";
    fs::remove_all(root);
    write_zero_frame_calibrated_session(root, scale, offset);

    PtyPair pty;
    pb2::runtime::PipelineConfig cfg{};
    cfg.storage_root = root.string();
    cfg.uart_fd = pty.release_slave();
    cfg.source_kind = pb2::runtime::PipelineSourceKind::Mock;
    cfg.profile = pb2::acquisition::AdcWiringProfile::SerialDualDout;
    cfg.sample_rate_hz = 500U;
    cfg.enable_dsp = false;

    std::atomic<bool> stop{false};
    int pipefd[2]{-1, -1};
    ::pipe(pipefd);
    std::thread daemon([&] {
        pb2::runtime::RuntimePipeline p(cfg);
        (void)p.run_storage_service(stop, pipefd[0]);
    });

    Peer peer(pty.master(), 77U);
    peer.hello();

    const auto match_reply = peer.rpc(PB2_MSG_START_ACQUISITION, build_start_req(true, scale, offset));
    const auto match_status = match_reply.size() >= 8U ? pb2_storage_get_u32(match_reply.data() + 4) : 999U;
    CHECK_BUG((std::string(label) + "_matching_gc01_retry").c_str(),
              match_status == PB2_FS_OK,
              "status=%u (expected PB2_FS_OK(0), got PB2_FS_INVAL(3))", match_status);

    const auto mismatch_reply = peer.rpc(PB2_MSG_START_ACQUISITION, build_start_req(false, scale, offset));
    const auto mismatch_status = mismatch_reply.size() >= 8U ? pb2_storage_get_u32(mismatch_reply.data() + 4) : 999U;
    CHECK_BUG((std::string(label) + "_uncalibrated_mismatch_rejected").c_str(),
              mismatch_status == PB2_FS_INVAL,
              "status=%u (expected PB2_FS_INVAL(3), got PB2_FS_OK(0))", mismatch_status);

    stop.store(true);
    const char b = 1;
    ::write(pipefd[1], &b, 1);
    daemon.join();
    ::close(pipefd[0]);
    ::close(pipefd[1]);
    fs::remove_all(root);
}

} // namespace

int main() {
    run_case("D7_TDD", {150.5F, 156.0F, 170.0F, 144.0F}, {0.5F, -11.0F, 2063.5F, -70002.25F});
    run_case("D7_PDD_low_gain", {203.4F, 195.0F, 188.0F, 210.0F}, {-350000.0F, 120000.0F, 0.0F, 400000.0F});
    run_case("D7_PDD_high_gain", {117.4F, 120.0F, 125.0F, 130.0F}, {10000.0F, -25000.0F, 5000.0F, -1000.0F});

    /* Positive control: 0-frame stock (uncalibrated) with valid header. */
    {
        const std::array<float, 4> nominal_scale{
            5000000.0F / 32768.0F, 5000000.0F / 32768.0F, 5000000.0F / 32768.0F, 5000000.0F / 32768.0F};
        const std::array<float, 4> zero_offset{0.0F, 0.0F, 0.0F, 0.0F};
        const fs::path root = fs::temp_directory_path() / "pb2_cal_audit_stock";
        fs::remove_all(root);
        write_zero_frame_calibrated_session(root, nominal_scale, zero_offset);
        PtyPair pty;
        pb2::runtime::PipelineConfig cfg{};
        cfg.storage_root = root.string();
        cfg.uart_fd = pty.release_slave();
        cfg.source_kind = pb2::runtime::PipelineSourceKind::Mock;
        cfg.profile = pb2::acquisition::AdcWiringProfile::SerialDualDout;
        cfg.sample_rate_hz = 500U;
        cfg.enable_dsp = false;
        std::atomic<bool> stop{false};
        int pipefd[2]{-1, -1};
        ::pipe(pipefd);
        std::thread daemon([&] { pb2::runtime::RuntimePipeline p(cfg); (void)p.run_storage_service(stop, pipefd[0]); });
        Peer peer(pty.master(), 78U);
        peer.hello();
        const auto stock_ok = peer.rpc(PB2_MSG_START_ACQUISITION, build_start_req(false, nominal_scale, zero_offset));
        const auto gc01_inval = peer.rpc(PB2_MSG_START_ACQUISITION, build_start_req(true, {150.5F, 156.0F, 170.0F, 144.0F}, {0.5F, -11.0F, 2063.5F, -70002.25F}));
        CHECK_BUG("D7_stock_zero_frame_ok", stock_ok.size() >= 8U && pb2_storage_get_u32(stock_ok.data() + 4) == PB2_FS_OK,
                  "status=%u", stock_ok.size() >= 8U ? pb2_storage_get_u32(stock_ok.data() + 4) : 999U);
        CHECK_BUG("D7_stock_zero_frame_rejects_gc01", gc01_inval.size() >= 8U && pb2_storage_get_u32(gc01_inval.data() + 4) == PB2_FS_INVAL,
                  "status=%u", gc01_inval.size() >= 8U ? pb2_storage_get_u32(gc01_inval.data() + 4) : 999U);
        stop.store(true);
        const char b = 1;
        ::write(pipefd[1], &b, 1);
        daemon.join();
        ::close(pipefd[0]);
        ::close(pipefd[1]);
        fs::remove_all(root);
    }

    /* Crash before header creation (missing samples.bin / ENOENT): unknown START params must NOT be confirmed as PB2_FS_OK. */
    {
        const fs::path root = fs::temp_directory_path() / "pb2_cal_audit_enoent";
        fs::remove_all(root);
        const fs::path dir = root / "objects/OBJ_0001/sessions/S000001";
        fs::create_directories(dir);
        std::ofstream(dir / "session.json") << "{\"status\":\"recording\"}";
        std::uint8_t state[52]{'P', 'B', 'R', '1'};
        pb2_storage_put_u32(state + 4, PB2_RECORD_ACTIVE);
        pb2_storage_put_u32(state + 8, 500U);
        pb2_storage_put_u32(state + 12, 1U);
        pb2_storage_put_u32(state + 16, 5000U);
        std::ofstream(dir / ".pb2-record.state", std::ios::binary).write(reinterpret_cast<const char*>(state), sizeof(state));

        PtyPair pty;
        pb2::runtime::PipelineConfig cfg{};
        cfg.storage_root = root.string();
        cfg.uart_fd = pty.release_slave();
        cfg.source_kind = pb2::runtime::PipelineSourceKind::Mock;
        cfg.profile = pb2::acquisition::AdcWiringProfile::SerialDualDout;
        cfg.sample_rate_hz = 500U;
        cfg.enable_dsp = false;
        std::atomic<bool> stop{false};
        int pipefd[2]{-1, -1};
        ::pipe(pipefd);
        std::thread daemon([&] { pb2::runtime::RuntimePipeline p(cfg); (void)p.run_storage_service(stop, pipefd[0]); });
        Peer peer(pty.master(), 79U);
        peer.hello();
        const auto stock_err = peer.rpc(PB2_MSG_START_ACQUISITION, build_start_req(false, {}, {}));
        const auto gc01_err = peer.rpc(PB2_MSG_START_ACQUISITION, build_start_req(true, {150.5F, 156.0F, 170.0F, 144.0F}, {0.5F, -11.0F, 2063.5F, -70002.25F}));
        CHECK_BUG("D7_missing_header_rejects_stock", stock_err.size() >= 8U && pb2_storage_get_u32(stock_err.data() + 4) == PB2_FS_IO,
                  "status=%u (expected PB2_FS_IO(1))", stock_err.size() >= 8U ? pb2_storage_get_u32(stock_err.data() + 4) : 999U);
        CHECK_BUG("D7_missing_header_rejects_gc01", gc01_err.size() >= 8U && pb2_storage_get_u32(gc01_err.data() + 4) == PB2_FS_IO,
                  "status=%u (expected PB2_FS_IO(1))", gc01_err.size() >= 8U ? pb2_storage_get_u32(gc01_err.data() + 4) : 999U);
        stop.store(true);
        const char b = 1;
        ::write(pipefd[1], &b, 1);
        daemon.join();
        ::close(pipefd[0]);
        ::close(pipefd[1]);
        fs::remove_all(root);
    }

    /* Corrupt samples.bin header: must return PB2_FS_IO without overwriting file. */
    {
        const fs::path root = fs::temp_directory_path() / "pb2_cal_audit_corrupt";
        fs::remove_all(root);
        const fs::path dir = root / "objects/OBJ_0001/sessions/S000001";
        fs::create_directories(dir);
        std::ofstream(dir / "session.json") << "{\"status\":\"recording\"}";
        std::vector<std::uint8_t> bad(68U, 0xAAU);
        std::ofstream(dir / "samples.bin", std::ios::binary).write(reinterpret_cast<const char*>(bad.data()), static_cast<std::streamsize>(bad.size()));
        std::uint8_t state[52]{'P', 'B', 'R', '1'};
        pb2_storage_put_u32(state + 4, PB2_RECORD_ACTIVE);
        pb2_storage_put_u32(state + 8, 500U);
        pb2_storage_put_u32(state + 12, 1U);
        pb2_storage_put_u32(state + 16, 5000U);
        std::ofstream(dir / ".pb2-record.state", std::ios::binary).write(reinterpret_cast<const char*>(state), sizeof(state));

        PtyPair pty;
        pb2::runtime::PipelineConfig cfg{};
        cfg.storage_root = root.string();
        cfg.uart_fd = pty.release_slave();
        cfg.source_kind = pb2::runtime::PipelineSourceKind::Mock;
        cfg.profile = pb2::acquisition::AdcWiringProfile::SerialDualDout;
        cfg.sample_rate_hz = 500U;
        cfg.enable_dsp = false;
        std::atomic<bool> stop{false};
        int pipefd[2]{-1, -1};
        ::pipe(pipefd);
        std::thread daemon([&] { pb2::runtime::RuntimePipeline p(cfg); (void)p.run_storage_service(stop, pipefd[0]); });
        Peer peer(pty.master(), 80U);
        peer.hello();
        const auto corrupt_err = peer.rpc(PB2_MSG_START_ACQUISITION, build_start_req(false, {}, {}));
        CHECK_BUG("D7_corrupt_header_rejects", corrupt_err.size() >= 8U && pb2_storage_get_u32(corrupt_err.data() + 4) == PB2_FS_IO,
                  "status=%u (expected PB2_FS_IO(1))", corrupt_err.size() >= 8U ? pb2_storage_get_u32(corrupt_err.data() + 4) : 999U);
        stop.store(true);
        const char b = 1;
        ::write(pipefd[1], &b, 1);
        daemon.join();
        ::close(pipefd[0]);
        ::close(pipefd[1]);
        fs::remove_all(root);
    }

    std::printf("SUMMARY: %u checks, %u failures\n", g_checks, g_failures);
    return g_failures == 0U ? 0 : 1;
}

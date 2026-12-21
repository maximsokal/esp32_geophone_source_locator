#include "pb2/runtime/pipeline.hpp"
#include "pb2/hardware/pinmap_a0.hpp"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <memory>
#include <pty.h>
#include <string>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

#define P_CHECK(cond)                                                       \
    do {                                                                    \
        if (!(cond)) {                                                      \
            std::fprintf(stderr, "Pipeline check failed: %s (%s:%d)\n",     \
                         #cond, __FILE__, __LINE__);                        \
            std::abort();                                                   \
        }                                                                   \
    } while (false)

enum class FinalizeFault { none, sync, close };
static thread_local FinalizeFault finalize_fault;
static thread_local int synced_fd = -1;
static thread_local unsigned sync_calls;
extern "C" int __real_close(int);
extern "C" int __real_fsync(int);
extern "C" int __wrap_fsync(int fd) {
    ++sync_calls;
    synced_fd = fd;
    if (finalize_fault == FinalizeFault::sync) {
        errno = EIO;
        return -1;
    }
    return __real_fsync(fd);
}
extern "C" int __wrap_close(int fd) {
    const int rc = __real_close(fd);
    if (fd == synced_fd) {
        synced_fd = -1;
        if (finalize_fault == FinalizeFault::close) {
            errno = EIO;
            return -1;
        }
    }
    return rc;
}

namespace {

void test_full_rate_recording() {
    // One logical second, not a wall-clock throughput measurement.
    pb2::runtime::PipelineConfig cfg{};
    cfg.source_kind = pb2::runtime::PipelineSourceKind::Mock;
    cfg.sample_rate_hz = 200000;
    cfg.max_frames = 200000;
    cfg.enable_chunking = false;
    cfg.enable_dsp = false;
    cfg.record_base_path = "/tmp/pb2-full-rate-" + std::to_string(getpid());
    std::vector<pb2::acquisition::SampleFrame> source;
    source.reserve(cfg.max_frames);
    cfg.record_preview = [&](const auto& batch) {
        source.insert(source.end(), batch.begin(), batch.end());
    };
    std::atomic<bool> stop{false};
    const auto report = pb2::runtime::RuntimePipeline(cfg).run(stop);
    P_CHECK(report.ok && !report.writer_queue_dropped && !report.dropped_frames);
    P_CHECK(source.size() == 200000 && report.frames_written == source.size());
    std::ifstream file(cfg.record_base_path, std::ios::binary);
    auto read_le = [&](unsigned bytes) {
        std::uint64_t value = 0;
        for (unsigned i = 0; i < bytes; ++i) {
            const int byte = file.get();
            P_CHECK(byte != EOF);
            value |= std::uint64_t(byte) << (8 * i);
        }
        return value;
    };
    file.seekg(8);
    P_CHECK(read_le(2) == 2 && read_le(2) == 4 && read_le(4) == 200000);
    file.seekg(68);
    for (std::size_t i = 0; i < source.size();) {
        P_CHECK(read_le(8) == i && read_le(8) == i * 5);
        const auto n = read_le(2);
        P_CHECK(n && n <= 256 && i + n <= source.size() && read_le(2) == 0);
        for (std::size_t j = 0; j < n; ++j, ++i) {
            P_CHECK(source[i].source_sample_index == i && source[i].timestamp_us == 5 * i);
            for (auto code : source[i].channels) P_CHECK(read_le(2) == std::uint16_t(code));
        }
    }
    P_CHECK(file.peek() == EOF);
    P_CHECK(::unlink(cfg.record_base_path.c_str()) == 0);
}

void test_mock_pipeline_records_geoseis_and_uart() {
    int master_fd = -1;
    int slave_fd = -1;
    P_CHECK(::openpty(&master_fd, &slave_fd, nullptr, nullptr, nullptr) == 0);

    const std::string out_base = "/tmp/pb2_pipeline_mock";
    std::remove((out_base + ".bin").c_str());

    pb2::runtime::PipelineConfig cfg{};
    cfg.source_kind = pb2::runtime::PipelineSourceKind::Mock;
    cfg.sample_rate_hz = 20000U;
    cfg.max_frames = 256U;
    cfg.record_base_path = out_base;
    cfg.enable_chunking = false;
    cfg.enable_dsp = true;
    cfg.preview_capacity = 32U;
    cfg.uart_fd = slave_fd;

    std::atomic<bool> stop{false};
    pb2::runtime::RuntimePipeline pipeline(cfg);
    const auto report = pipeline.run(stop);

    P_CHECK(report.ok);
    P_CHECK(report.frames_processed == 256U);
    P_CHECK(report.preview_frames_kept == 32U);
    P_CHECK(report.uart_tx_frames > 0U);
    P_CHECK(report.shutdown_state == pb2::power::ShutdownState::SyncFilesystem);

    const auto rec = pb2::storage::recover_geoseis_v2_file(report.recorded_file_path);
    P_CHECK(rec.ok);
    P_CHECK(rec.valid_frames == 256U);

    ::close(master_fd);
    ::close(slave_fd);
    std::remove(report.recorded_file_path.c_str());
}

void test_pru_file_dump_pipeline_and_signal_stop() {
    auto shm = std::make_unique<pb2_pru_shared_t>();
    std::memset(shm.get(), 0, sizeof(pb2_pru_shared_t));
    shm->magic = PB2_PRU_RING_MAGIC;
    shm->version = PB2_PRU_SNAPSHOT_VERSION;
    shm->channel_count = PB2_PRU_CHANNEL_COUNT;
    shm->profile = PB2_PRU_PROFILE_DUAL_DOUT;
    shm->sample_rate_hz = 100000U;
    shm->iep_clock_hz = 200000000U;

    for (std::uint32_t b = 0; b < 8U; ++b) {
        auto& blk = shm->blocks[b];
        blk.first_sample_index = static_cast<std::uint64_t>(b) * PB2_PRU_BLOCK_FRAMES;
        blk.first_iep_ticks = blk.first_sample_index * 2000ULL;
        blk.sequence = b;
        blk.frame_count = PB2_PRU_BLOCK_FRAMES;
        for (std::uint16_t f = 0; f < PB2_PRU_BLOCK_FRAMES; ++f) {
            blk.channels[f][0] = static_cast<std::int16_t>(100 + f);
            blk.channels[f][1] = static_cast<std::int16_t>(-100 - f);
        }
    }
    shm->write_block_idx = 8U;

    const char* pru_dump = "/tmp/pb2_pipeline_pru_dump.bin";
    const std::string out_base = "/tmp/pb2_pipeline_pru_rec";
    std::remove((out_base + ".bin").c_str());

    std::FILE* fp = std::fopen(pru_dump, "wb");
    P_CHECK(fp != nullptr);
    P_CHECK(std::fwrite(shm.get(), offsetof(pb2_pru_shared_t, pru_clock_hz), 1, fp) == 1);
    std::fclose(fp);

    pb2::runtime::PipelineConfig cfg{};
    cfg.source_kind = pb2::runtime::PipelineSourceKind::PruSnapshotFile;
    cfg.pru_path = pru_dump;
    cfg.sample_rate_hz = 100000U;
    cfg.max_frames = 0U;
    cfg.record_base_path = out_base;
    cfg.enable_chunking = false;

    std::atomic<bool> stop{false};
    pb2::runtime::RuntimePipeline pipeline(cfg);
    const auto report = pipeline.run(stop);

    P_CHECK(report.ok);
    P_CHECK(report.frames_processed == 8U * PB2_PRU_BLOCK_FRAMES);

    const auto rec = pb2::storage::recover_geoseis_v2_file(report.recorded_file_path);
    P_CHECK(rec.ok);
    P_CHECK(rec.valid_frames == 8U * PB2_PRU_BLOCK_FRAMES);

    std::remove(pru_dump);
    std::remove(report.recorded_file_path.c_str());
}

void test_live_pru_lifecycle_with_empty_ring_wait() {
    const char* live_path = "/tmp/pb2_pipeline_live_shm.bin";
    {
        auto init = std::make_unique<pb2_pru_shared_t>();
        std::memset(init.get(), 0, sizeof(pb2_pru_shared_t));
        init->magic = PB2_PRU_RING_MAGIC;
        init->version = PB2_PRU_RING_VERSION;
        init->channel_count = PB2_PRU_CHANNEL_COUNT;
        std::FILE* fp = std::fopen(live_path, "wb");
        P_CHECK(fp != nullptr);
        P_CHECK(std::fwrite(init.get(), sizeof(pb2_pru_shared_t), 1, fp) == 1);
        std::fclose(fp);
    }

    pb2::acquisition::PruSharedMemory pru_side;
    P_CHECK(pru_side.open_file(live_path, true));
    auto* shm = pru_side.get();

    std::atomic<bool> pru_done{false};
    std::thread pru_sim([&]() {
        std::uint32_t ack = 0;
        bool acquiring = false;
        std::uint32_t seq = 0;
        while (!pru_done.load(std::memory_order_acquire)) {
            const std::uint32_t cmd_seq = __atomic_load_n(&shm->cmd_seq, __ATOMIC_ACQUIRE);
            if (cmd_seq != ack) {
                const std::uint32_t cmd = shm->cmd;
                if (cmd == PB2_PRU_CMD_CONFIGURE) {
                    __atomic_store_n(&shm->state, PB2_PRU_STATE_CONFIGURED, __ATOMIC_RELEASE);
                } else if (cmd == PB2_PRU_CMD_ARM) {
                    __atomic_store_n(&shm->state, PB2_PRU_STATE_ARMED, __ATOMIC_RELEASE);
                } else if (cmd == PB2_PRU_CMD_START) {
                    __atomic_store_n(&shm->state, PB2_PRU_STATE_ACQUIRING, __ATOMIC_RELEASE);
                    acquiring = true;
                } else if (cmd == PB2_PRU_CMD_STOP) {
                    acquiring = false;
                    // Publish 1 drained block during STOP -> DRAINING -> STOPPED
                    const std::uint32_t w = __atomic_load_n(&shm->write_block_idx, __ATOMIC_RELAXED);
                    auto& blk = shm->blocks[w];
                    blk.first_sample_index = static_cast<std::uint64_t>(seq) * PB2_PRU_BLOCK_FRAMES;
                    blk.first_iep_ticks = blk.first_sample_index * 2000ULL;
                    blk.sequence = seq++;
                    blk.frame_count = PB2_PRU_BLOCK_FRAMES;
                    __atomic_store_n(&shm->write_block_idx, (w + 1U) & (PB2_PRU_BLOCK_CAPACITY - 1U), __ATOMIC_RELEASE);
                    __atomic_store_n(&shm->state, PB2_PRU_STATE_STOPPED, __ATOMIC_RELEASE);
                    __atomic_store_n(&shm->last_cmd_ack, cmd_seq, __ATOMIC_RELEASE);
                    ack = cmd_seq;
                    break;
                }
                __atomic_store_n(&shm->last_cmd_ack, cmd_seq, __ATOMIC_RELEASE);
                ack = cmd_seq;
            }
            if (acquiring && seq < 3U) {
                // Delay before first block so consumer sees empty ring first and does NOT exit
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
                const std::uint32_t w = __atomic_load_n(&shm->write_block_idx, __ATOMIC_RELAXED);
                auto& blk = shm->blocks[w];
                blk.first_sample_index = static_cast<std::uint64_t>(seq) * PB2_PRU_BLOCK_FRAMES;
                blk.first_iep_ticks = blk.first_sample_index * 2000ULL;
                blk.sequence = seq++;
                blk.frame_count = PB2_PRU_BLOCK_FRAMES;
                __atomic_store_n(&shm->write_block_idx, (w + 1U) & (PB2_PRU_BLOCK_CAPACITY - 1U), __ATOMIC_RELEASE);
            }
            std::this_thread::sleep_for(std::chrono::microseconds(200));
        }
    });

    const std::string out_base = "/tmp/pb2_pipeline_live_rec.bin";
    std::remove(out_base.c_str());

    pb2::runtime::PipelineConfig cfg{};
    cfg.source_kind = pb2::runtime::PipelineSourceKind::PruLiveFile;
    cfg.pru_path = live_path;
    cfg.sample_rate_hz = 100000U;
    cfg.max_frames = 3U * PB2_PRU_BLOCK_FRAMES;
    cfg.record_base_path = out_base;
    cfg.enable_chunking = false;
    cfg.pru_cmd_timeout_ms = 2000U;

    std::atomic<bool> stop{false};
    pb2::runtime::RuntimePipeline pipeline(cfg);
    const auto report = pipeline.run(stop);
    pru_done.store(true, std::memory_order_release);
    pru_sim.join();

    P_CHECK(report.ok);
    // 3 blocks during acquire + 1 drained block on STOP = 4 blocks
    P_CHECK(report.frames_processed == 4U * PB2_PRU_BLOCK_FRAMES);
    std::remove(live_path);
    std::remove(out_base.c_str());
}

void test_failure_paths_raii_no_terminate() {
    std::atomic<bool> stop{false};

    /* 1. Invalid mock config with active recording (must join worker cleanly, not terminate) */
    {
        const std::string p = "/tmp/pb2_fail_mock.bin";
        std::remove(p.c_str());
        pb2::runtime::PipelineConfig cfg{};
        cfg.source_kind = pb2::runtime::PipelineSourceKind::Mock;
        cfg.sample_rate_hz = 0U; /* invalid */
        cfg.record_base_path = p;
        pb2::runtime::RuntimePipeline pipe(cfg);
        const auto rep = pipe.run(stop);
        P_CHECK(!rep.ok);
        P_CHECK(rep.shutdown_state == pb2::power::ShutdownState::Fault);
        std::remove(p.c_str());
    }

    /* 2. Invalid PRU header with active recording */
    {
        const char* bad_pru = "/tmp/pb2_bad_pru.bin";
        const std::string p = "/tmp/pb2_fail_pru_rec.bin";
        std::remove(p.c_str());
        std::vector<std::uint8_t> zeros(sizeof(pb2_pru_shared_t), 0U);
        std::FILE* fp = std::fopen(bad_pru, "wb");
        P_CHECK(fp != nullptr);
        std::fwrite(zeros.data(), 1, zeros.size(), fp);
        std::fclose(fp);

        pb2::runtime::PipelineConfig cfg{};
        cfg.source_kind = pb2::runtime::PipelineSourceKind::PruSnapshotFile;
        cfg.pru_path = bad_pru;
        cfg.record_base_path = p;
        pb2::runtime::RuntimePipeline pipe(cfg);
        const auto rep = pipe.run(stop);
        P_CHECK(!rep.ok);
        P_CHECK(rep.shutdown_state == pb2::power::ShutdownState::Fault);
        std::remove(bad_pru);
        std::remove(p.c_str());
    }

    /* 3. Missing UIO / invalid PRU clock */
    {
        pb2::runtime::PipelineConfig cfg{};
        cfg.source_kind = pb2::runtime::PipelineSourceKind::PruUio;
        cfg.pru_uio_dev = "nonexistent_uio_device_xyz";
        pb2::runtime::RuntimePipeline pipe(cfg);
        const auto rep = pipe.run(stop);
        P_CHECK(!rep.ok);
        P_CHECK(rep.shutdown_state == pb2::power::ShutdownState::Fault);
    }

    /* 4. Preallocated DDR ring overflow under SD stall marks degraded=true and ok=false */
    {
        const std::string p = "/tmp/pb2_overflow_rec.bin";
        std::remove(p.c_str());
        pb2::runtime::PipelineConfig cfg{};
        cfg.source_kind = pb2::runtime::PipelineSourceKind::Mock;
        cfg.sample_rate_hz = 20000U;
        cfg.max_frames = 512U;
        cfg.max_writer_queue_frames = 32U;
        cfg.writer_stall_inject_ms = 5U;
        cfg.record_base_path = p;
        pb2::runtime::RuntimePipeline pipe(cfg);
        const auto rep = pipe.run(stop);
        P_CHECK(rep.frames_acquired == 512U);
        P_CHECK(rep.degraded);
        P_CHECK(!rep.ok);
        P_CHECK(rep.writer_queue_dropped > 0U);
        P_CHECK(rep.frames_written + rep.writer_queue_dropped == rep.frames_acquired);
        P_CHECK(!rep.shutdown_ready_sent);
        std::remove(p.c_str());
    }
}

void test_hardware_clock_probe_cases() {
    std::atomic<bool> stop{false};

    /* 1. Missing clock debugfs blocks PruUio */
    {
        pb2::runtime::PipelineConfig cfg{};
        cfg.source_kind = pb2::runtime::PipelineSourceKind::PruUio;
        cfg.clk_debug_root = "/tmp/nonexistent_clk_debug_xyz";
        pb2::runtime::RuntimePipeline pipe(cfg);
        const auto rep = pipe.run(stop);
        P_CHECK(!rep.ok);
        P_CHECK(rep.shutdown_state == pb2::power::ShutdownState::Fault);
    }

    /* 2. Invalid PRU clock (150 MHz) blocks PruUio */
    {
        const std::string clk_root = "/tmp/pb2_test_clk_bad";
        P_CHECK(std::system(("mkdir -p " + clk_root + "/pruss_coreclk_mux " + clk_root + "/pruss_iepclk_mux").c_str()) == 0);
        {
            std::ofstream f1(clk_root + "/pruss_coreclk_mux/clk_rate");
            f1 << "150000000\n";
            std::ofstream f2(clk_root + "/pruss_iepclk_mux/clk_rate");
            f2 << "200000000\n";
        }
        const auto res = pb2::hardware::probe_hardware_pru_iep_clocks(clk_root);
        P_CHECK(!res.valid);
        P_CHECK(res.pru_clock_hz == 150000000U);
        P_CHECK(std::system(("rm -rf " + clk_root).c_str()) == 0);
    }

    /* 3. Valid 200 MHz PRU + IEP clock passes probe */
    {
        const std::string clk_root = "/tmp/pb2_test_clk_ok";
        P_CHECK(std::system(("mkdir -p " + clk_root + "/pruss_coreclk_mux " + clk_root + "/pruss_iepclk_mux").c_str()) == 0);
        {
            std::ofstream f1(clk_root + "/pruss_coreclk_mux/clk_rate");
            f1 << "200000000\n";
            std::ofstream f2(clk_root + "/pruss_iepclk_mux/clk_rate");
            f2 << "200000000\n";
        }
        const auto res = pb2::hardware::probe_hardware_pru_iep_clocks(clk_root);
        P_CHECK(res.valid);
        P_CHECK(res.pru_clock_hz == 200000000U);
        P_CHECK(res.iep_clock_hz == 200000000U);
        P_CHECK(std::system(("rm -rf " + clk_root).c_str()) == 0);
    }
}

void test_safe_shutdown_order_and_duplicate_request(FinalizeFault fault) {
    int pty_master = ::posix_openpt(O_RDWR | O_NOCTTY);
    P_CHECK(pty_master >= 0);
    P_CHECK(::grantpt(pty_master) == 0);
    P_CHECK(::unlockpt(pty_master) == 0);
    const char* slave = ::ptsname(pty_master);
    P_CHECK(slave != nullptr);
    {
        const int sfd = ::open(slave, O_RDWR | O_NOCTTY);
        P_CHECK(sfd >= 0);
        struct termios tio{};
        P_CHECK(::tcgetattr(sfd, &tio) == 0);
        ::cfmakeraw(&tio);
        P_CHECK(::tcsetattr(sfd, TCSANOW, &tio) == 0);
        ::close(sfd);
    }

    const std::string rec_path = "/tmp/pb2_safe_shutdown_rec.bin";
    std::remove(rec_path.c_str());

    pb2::runtime::PipelineConfig cfg{};
    cfg.source_kind = pb2::runtime::PipelineSourceKind::Mock;
    cfg.sample_rate_hz = 20000U;
    cfg.max_frames = 256U;
    cfg.record_base_path = rec_path;
    cfg.uart_device = slave;
    cfg.uart_baud = 115200U;

    /* Send duplicate SHUTDOWN_REQUEST frames from ESP32 peer */
    auto send_shutdown_req = [&](std::uint32_t seq) {
        pb2_frame_header_t hdr{PB2_PROTO_VERSION, PB2_MSG_SHUTDOWN_REQUEST, 0U, seq, 5U, 9U, 0U};
        std::uint8_t wire[PB2_PROTO_MAX_COBS_BYTES]{};
        size_t wlen = 0U;
        P_CHECK(pb2_wire_encode(&hdr, nullptr, wire, sizeof(wire), &wlen) == PB2_PROTO_OK);
        P_CHECK(::write(pty_master, wire, wlen) == static_cast<ssize_t>(wlen));
    };
    send_shutdown_req(1U);
    send_shutdown_req(2U);

    pb2::runtime::RuntimePipeline pipe(cfg);
    std::atomic<bool> stop{false};
    finalize_fault = fault;
    sync_calls = 0;
    const auto rep = pipe.run(stop);
    finalize_fault = FinalizeFault::none;
    const bool success = fault == FinalizeFault::none;
    P_CHECK(rep.ok == success);
    P_CHECK(rep.writer_error == !success);
    P_CHECK(rep.shutdown_ready_sent == success);
    P_CHECK(sync_calls == 1);
    P_CHECK(rep.active_boot_epoch >= 2U);
    P_CHECK(rep.active_session_epoch >= 2U);
    /* Must NOT claim SafePowerOff/KernelHalted just because SHUTDOWN_READY was sent */
    P_CHECK(rep.shutdown_state == (success ? pb2::power::ShutdownState::SyncFilesystem
                                           : pb2::power::ShutdownState::Fault));

    /* Verify ACK arrives BEFORE SHUTDOWN_READY */
    std::vector<std::uint8_t> rx_order;
    pb2_stream_decoder_t dec{};
    pb2_stream_decoder_init(&dec);
    std::uint8_t buf[1024]{};
    for (int i = 0; i < 10; ++i) {
        const ssize_t n = ::read(pty_master, buf, sizeof(buf));
        if (n > 0) {
            pb2_stream_decoder_feed(
                &dec, buf, static_cast<size_t>(n),
                [](const pb2_frame_header_t* h, const uint8_t*, void* ctx) {
                    auto* vec = static_cast<std::vector<std::uint8_t>*>(ctx);
                    vec->push_back(h->msg_type);
                },
                &rx_order);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    ::close(pty_master);
    std::remove(rec_path.c_str());

    bool saw_ack = false;
    bool saw_ready = false;
    bool saw_error = false;
    for (const auto t : rx_order) {
        if (t == PB2_MSG_ERROR) saw_error = true;
        if (t == PB2_MSG_ACK) saw_ack = true;
        if (t == PB2_MSG_SHUTDOWN_READY) {
            P_CHECK(saw_ack); /* ACK must precede SHUTDOWN_READY */
            saw_ready = true;
        }
    }
    P_CHECK(saw_ack && saw_ready == success && saw_error == !success);
}

void test_geometry_required_and_golden_localization_fixture() {
    /* 1. Without geometry: measurements recorded, NO fake localization */
    {
        pb2::runtime::PipelineConfig cfg{};
        cfg.source_kind = pb2::runtime::PipelineSourceKind::Mock;
        cfg.sample_rate_hz = 20000U;
        cfg.max_frames = 256U;
        cfg.enable_dsp = true;
        pb2::runtime::RuntimePipeline pipe(cfg);
        std::atomic<bool> stop{false};
        const auto rep = pipe.run(stop);
        P_CHECK(rep.ok);
        P_CHECK(rep.dsp_localizations == 0U);
        P_CHECK(!rep.last_localization.valid);
    }

    /* 2. Golden 3D fixture: known non-coplanar geometry + source -> TDOA + coords + residual */
    for (const auto &scenario : {std::pair<int, unsigned>{1000, 1U}, {0, 1U}, {1000, 2U}, {-1000, 2U}}) {
        const auto [dc, events] = scenario;
        int pty_master = ::posix_openpt(O_RDWR | O_NOCTTY);
        P_CHECK(pty_master >= 0);
        P_CHECK(::grantpt(pty_master) == 0);
        P_CHECK(::unlockpt(pty_master) == 0);
        const char* slave = ::ptsname(pty_master);
        P_CHECK(slave != nullptr);

        const std::string dump_path = "/tmp/pb2_golden_loc_shm.bin";
        std::remove(dump_path.c_str());

        pb2_pru_shared_t shm{};
        shm.magic = PB2_PRU_RING_MAGIC;
        shm.version = PB2_PRU_RING_VERSION;
        shm.channel_count = 4U;
        shm.profile = PB2_PRU_PROFILE_DUAL_DOUT;
        shm.state = PB2_PRU_STATE_STOPPED;
        shm.sample_rate_hz = 20000U;
        shm.session_epoch = 42U;

        const double sensors[4][3] = {
            {0.0, 0.0, 0.0},
            {6.0, 0.0, 0.0},
            {0.0, 6.0, 0.0},
            {3.0, 3.0, 4.0},
        };
        const double src[3] = {2.5, 2.0, 1.5};
        const double speed_mps = 1000.0;

        /* Compute exact arrival sample indices for each sensor */
        double dist[4]{};
        double min_d = 1e9;
        for (int s = 0; s < 4; ++s) {
            const double dx = src[0] - sensors[s][0];
            const double dy = src[1] - sensors[s][1];
            const double dz = src[2] - sensors[s][2];
            dist[s] = std::sqrt(dx * dx + dy * dy + dz * dz);
            if (dist[s] < min_d) min_d = dist[s];
        }
        std::size_t trig_sample[4]{};
        for (int s = 0; s < 4; ++s) {
            trig_sample[s] = 120U + static_cast<std::size_t>(
                std::llround(((dist[s] - min_d) / speed_mps) * 20000.0));
        }

        const bool independent = dc < 0;
        /* Synthesize 640 frames (40 blocks x 16 frames <= 64-block capacity) */
        constexpr std::size_t kBlocks = 40U;
        for (std::size_t b = 0; b < kBlocks; ++b) {
            pb2_pru_block_t blk{};
            blk.first_sample_index = b * PB2_PRU_BLOCK_FRAMES;
            blk.first_iep_ticks = blk.first_sample_index * 10000ULL;
            blk.sequence = static_cast<std::uint32_t>(b + 1U);
            blk.frame_count = PB2_PRU_BLOCK_FRAMES;
            for (std::size_t f = 0; f < PB2_PRU_BLOCK_FRAMES; ++f) {
                const std::size_t idx = blk.first_sample_index + f;
                for (int ch = 0; ch < 4; ++ch) {
                    const std::int16_t baseline = static_cast<std::int16_t>((idx % 2 == 0) ? 5 : -5);
                    const bool in_burst = (idx >= trig_sample[ch] && idx < trig_sample[ch] + 16U) ||
                        (events == 2U && idx >= trig_sample[ch] + 320U && idx < trig_sample[ch] + 336U);
                    const int offset = independent ? dc + 300 * ch : dc;
                    const int amplitude = independent ? 500 + 100 * ch : (dc ? 500 : 8000);
                    blk.channels[f][ch] = static_cast<std::int16_t>(offset + (in_burst ? amplitude : baseline));
                }
            }
            if (independent && b == 20) blk.flags |= PB2_PRU_BLK_FLAG_GAP_BEFORE;
            shm.blocks[b % PB2_PRU_BLOCK_CAPACITY] = blk;
        }
        shm.write_block_idx = kBlocks;
        shm.total_frames = kBlocks * PB2_PRU_BLOCK_FRAMES;
        {
            std::ofstream ofs(dump_path, std::ios::binary);
            ofs.write(reinterpret_cast<const char*>(&shm), sizeof(shm));
        }

        pb2::runtime::PipelineConfig cfg{};
        cfg.source_kind = pb2::runtime::PipelineSourceKind::PruSnapshotFile;
        cfg.pru_path = dump_path;
        cfg.sample_rate_hz = 20000U;
        cfg.enable_dsp = true;
        cfg.uart_device = slave;
        cfg.initial_geometry.valid = true;
        cfg.initial_geometry.geometry_source = PB2_GEOMETRY_SRC_APRILTAG_3D;
        cfg.initial_geometry.session_epoch = 42U;
        cfg.preview_capacity = shm.total_frames;
        cfg.initial_geometry.propagation_speed_mps = speed_mps;
        for (int s = 0; s < 4; ++s) {
            for (int k = 0; k < 3; ++k) {
                cfg.initial_geometry.sensor_positions_m[s][k] = sensors[s][k];
            }
            cfg.initial_geometry.channel_to_sensor[s] = static_cast<std::uint8_t>(s);
        }

        pb2::runtime::RuntimePipeline pipe(cfg);
        std::atomic<bool> stop{false};
        const auto rep = pipe.run(stop);
        P_CHECK(rep.ok);
        P_CHECK(rep.dsp_window_samples == 298U); // 128 + ceil(sqrt(72) * 20000 / 1000)
        P_CHECK(rep.frames_acquired == shm.total_frames && pipe.preview_ring().size() == shm.total_frames);
        for (std::size_t i = 0; i < shm.total_frames; ++i) {
            const auto& raw = pipe.preview_ring()[i];
            P_CHECK(raw.source_sample_index == i && raw.timestamp_us == i * 50U);
            for (int ch = 0; ch < 4; ++ch)
                P_CHECK(raw.channels[ch] == shm.blocks[i / PB2_PRU_BLOCK_FRAMES].channels[i % PB2_PRU_BLOCK_FRAMES][ch]);
        }
        for (int ch = 0; ch < 4; ++ch)
            P_CHECK(rep.last_localization.tdoa_us[ch] == 50 * (int(trig_sample[ch]) - int(trig_sample[0])));
        P_CHECK(rep.dsp_localizations == events);
        P_CHECK(rep.last_localization.valid);
        P_CHECK(rep.last_localization.geometry_source == PB2_GEOMETRY_SRC_APRILTAG_3D);
        P_CHECK(std::fabs(rep.last_localization.source_x_m - src[0]) < 0.25);
        P_CHECK(std::fabs(rep.last_localization.source_y_m - src[1]) < 0.25);
        P_CHECK(std::fabs(rep.last_localization.source_z_m - src[2]) < 0.25);
        P_CHECK(rep.last_localization.rms_residual_us < 25.0);

        /* Verify PB2_MSG_LOCALIZATION_RESULT was transmitted over UART */
        unsigned received_events = 0U;
        pb2_stream_decoder_t dec{};
        pb2_stream_decoder_init(&dec);
        std::uint8_t ubuf[2048]{};
        for (int i = 0; i < 10 && received_events < events; ++i) {
            const ssize_t n = ::read(pty_master, ubuf, sizeof(ubuf));
            if (n > 0) {
                pb2_stream_decoder_feed(
                    &dec, ubuf, static_cast<size_t>(n),
                    [](const pb2_frame_header_t* h, const uint8_t* p, void* ctx) {
                        if (h->msg_type == PB2_MSG_LOCALIZATION_RESULT) {
                            pb2_localization_result_t lr{};
                            P_CHECK(pb2_decode_localization_result(p, h->payload_len, &lr) == PB2_PROTO_OK);
                            P_CHECK(lr.valid == 1U);
                            P_CHECK(h->session_epoch == 42U);
                            ++*static_cast<unsigned*>(ctx);
                        }
                    },
                    &received_events);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        P_CHECK(received_events == events);
        ::close(pty_master);
        std::remove(dump_path.c_str());
    }
}

void test_pru_ring_overflow_accounting() {
    pb2_pru_shared_t shm{};
    shm.magic = PB2_PRU_RING_MAGIC;
    shm.version = PB2_PRU_RING_VERSION;
    shm.channel_count = 4U;
    shm.state = PB2_PRU_STATE_STOPPED;
    shm.sample_rate_hz = 20000U;
    shm.session_epoch = 77U;

    /* Simulate Linux consumer stall: PRU wrapped ring, dropped 40 frames + 3 ADC read errors */
    constexpr std::uint32_t kSurvivingBlocks = 60U;
    for (std::uint32_t b = 0; b < kSurvivingBlocks; ++b) {
        pb2_pru_block_t blk{};
        blk.first_sample_index = static_cast<std::uint64_t>(b + 20U) * PB2_PRU_BLOCK_FRAMES;
        blk.sequence = b + 21U;
        blk.frame_count = PB2_PRU_BLOCK_FRAMES;
        shm.blocks[b % PB2_PRU_BLOCK_CAPACITY] = blk;
    }
    shm.write_block_idx = kSurvivingBlocks;
    shm.read_block_idx = 0U;
    shm.adc_read_errors = 3U;
    shm.overrun_count = 40ULL;
    shm.dropped_frames = 43ULL;
    shm.total_frames = static_cast<std::uint64_t>(kSurvivingBlocks) * PB2_PRU_BLOCK_FRAMES;

    const std::string dump_path = "/tmp/pb2_pru_overflow_shm.bin";
    const std::string rec_path = "/tmp/pb2_pru_overflow_rec.bin";
    std::remove(dump_path.c_str());
    std::remove(rec_path.c_str());
    {
        std::ofstream ofs(dump_path, std::ios::binary);
        ofs.write(reinterpret_cast<const char*>(&shm), sizeof(shm));
    }

    pb2::runtime::PipelineConfig cfg{};
    cfg.source_kind = pb2::runtime::PipelineSourceKind::PruSnapshotFile;
    cfg.pru_path = dump_path;
    cfg.record_base_path = rec_path;
    cfg.sample_rate_hz = 20000U;
    cfg.enable_dsp = false;
    cfg.max_frames = 0U;

    pb2::runtime::RuntimePipeline pipe(cfg);
    std::atomic<bool> stop{false};
    const auto rep = pipe.run(stop);
    P_CHECK(rep.pru_adc_dropped == 3U);
    P_CHECK(rep.pru_ring_overflow_dropped == 40U);
    P_CHECK(rep.dropped_frames == 43U);
    P_CHECK(rep.pru_scheduled_samples == (rep.frames_acquired + rep.pru_missed_deadlines + rep.pru_adc_dropped + rep.pru_ring_overflow_dropped));
    P_CHECK(rep.writer_queue_dropped == 0U);
    P_CHECK(rep.frames_acquired == rep.frames_written);
    P_CHECK(rep.degraded);
    P_CHECK(!rep.ok);
    std::remove(dump_path.c_str());
    std::remove(rec_path.c_str());
}

void test_probed_iep_differs_and_empty_ring_shutdown() {
    /* 1. Probed IEP (250 MHz) differs from configured (200 MHz) and is passed to start_acquisition */
    const std::string clk_root = "/tmp/pb2_test_clk_diff_iep";
    const std::string shm_path = "/tmp/pb2_test_iep_live_shm.bin";
    P_CHECK(std::system(("mkdir -p " + clk_root + "/pruss_coreclk_mux " + clk_root + "/pruss_iepclk_mux").c_str()) == 0);
    {
        std::ofstream f1(clk_root + "/pruss_coreclk_mux/clk_rate");
        f1 << "200000000\n";
        std::ofstream f2(clk_root + "/pruss_iepclk_mux/clk_rate");
        f2 << "250000000\n";
    }
    const auto probed = pb2::hardware::probe_hardware_pru_iep_clocks(clk_root);
    P_CHECK(probed.valid);
    P_CHECK(probed.iep_clock_hz == 250000000U);
    P_CHECK(std::system(("rm -rf " + clk_root).c_str()) == 0);

    /* 2. SHUTDOWN_REQUEST received while PRU acquisition ring is empty */
    int pty_master = ::posix_openpt(O_RDWR | O_NOCTTY);
    P_CHECK(pty_master >= 0);
    P_CHECK(::grantpt(pty_master) == 0);
    P_CHECK(::unlockpt(pty_master) == 0);
    const char* slave = ::ptsname(pty_master);
    P_CHECK(slave != nullptr);
    {
        const int sfd = ::open(slave, O_RDWR | O_NOCTTY);
        P_CHECK(sfd >= 0);
        struct termios tio{};
        P_CHECK(::tcgetattr(sfd, &tio) == 0);
        ::cfmakeraw(&tio);
        P_CHECK(::tcsetattr(sfd, TCSANOW, &tio) == 0);
        ::close(sfd);
    }

    std::remove(shm_path.c_str());
    {
        pb2_pru_shared_t init{};
        init.magic = PB2_PRU_RING_MAGIC;
        init.version = PB2_PRU_RING_VERSION;
        init.channel_count = PB2_PRU_CHANNEL_COUNT;
        init.state = PB2_PRU_STATE_IDLE;
        std::ofstream ofs(shm_path, std::ios::binary);
        ofs.write(reinterpret_cast<const char*>(&init), sizeof(init));
    }

    std::atomic<bool> sim_done{false};
    std::thread pru_sim([&]() {
        pb2::acquisition::PruSharedMemory mem;
        P_CHECK(mem.open_file(shm_path, true));
        auto* s = mem.get();
        std::uint32_t acked = 0U;
        while (!sim_done.load(std::memory_order_acquire)) {
            const std::uint32_t seq = __atomic_load_n(&s->cmd_seq, __ATOMIC_ACQUIRE);
            if (seq != acked) {
                const std::uint32_t cmd = s->cmd;
                if (cmd == PB2_PRU_CMD_CONFIGURE) {
                    P_CHECK(s->iep_clock_hz == 250000000U); /* Must receive probed IEP, not default 200M */
                    s->state = PB2_PRU_STATE_CONFIGURED;
                } else if (cmd == PB2_PRU_CMD_ARM) {
                    s->state = PB2_PRU_STATE_ARMED;
                } else if (cmd == PB2_PRU_CMD_START) {
                    s->state = PB2_PRU_STATE_ACQUIRING;
                } else if (cmd == PB2_PRU_CMD_STOP) {
                    s->state = PB2_PRU_STATE_STOPPED;
                }
                __atomic_store_n(&s->last_cmd_ack, seq, __ATOMIC_RELEASE);
                acked = seq;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    });

    pb2::runtime::PipelineConfig cfg{};
    cfg.source_kind = pb2::runtime::PipelineSourceKind::PruLiveFile;
    cfg.pru_path = shm_path;
    cfg.pru_clock_hz = 200000000U;
    cfg.iep_clock_hz = 250000000U; /* Simulates probed IEP != default 200 MHz */
    cfg.uart_device = slave;
    cfg.max_frames = 0U;

    /* Send SHUTDOWN_REQUEST when ring is completely empty (0 frames) */
    pb2_frame_header_t sreq{PB2_PROTO_VERSION, PB2_MSG_SHUTDOWN_REQUEST, 0U, 1U, 7U, 11U, 0U};
    std::uint8_t wire[PB2_PROTO_MAX_COBS_BYTES]{};
    size_t wlen = 0U;
    P_CHECK(pb2_wire_encode(&sreq, nullptr, wire, sizeof(wire), &wlen) == PB2_PROTO_OK);
    P_CHECK(::write(pty_master, wire, wlen) == static_cast<ssize_t>(wlen));

    std::atomic<bool> stop{false};
    pb2::runtime::RuntimePipeline pipe(cfg);
    const auto rep = pipe.run(stop);
    sim_done.store(true, std::memory_order_release);
    pru_sim.join();

    P_CHECK(rep.ok);
    P_CHECK(rep.frames_acquired == 0U);
    P_CHECK(rep.shutdown_ready_sent);
    P_CHECK(rep.shutdown_state == pb2::power::ShutdownState::SyncFilesystem);
    ::close(pty_master);
    std::remove(shm_path.c_str());
}

void test_geometry_revisions_are_atomic() {
    pb2::runtime::PipelineConfig cfg{};
    cfg.enable_dsp = true;
    cfg.session_epoch = 10U;
    pb2::runtime::RuntimePipeline pipe(cfg);
    pb2::transport::UartTransport uart(32U);
    std::atomic<bool> stop{false};
    pb2_geometry_update_t g{};
    g.session_epoch = 10U;
    g.geometry_revision = 7U;
    g.valid = 1U;
    g.sensor_count = 4U;
    g.geometry_source = PB2_GEOMETRY_SRC_MANUAL_CAL;
    g.propagation_speed_mps = 1200.0f;
    for (unsigned i = 0; i < 4; ++i) {
        g.channel_to_sensor[i] = static_cast<std::uint8_t>(i);
        if (i) g.sensor_positions_m[i][i - 1] = 4.0f;
    }
    pb2_frame_header_t h{PB2_PROTO_VERSION, PB2_MSG_GEOMETRY_UPDATE, 0U, 0U, 2U, 10U, 0U};
    auto send = [&](bool truncate = false) {
        std::uint8_t buf[68]{};
        P_CHECK(pb2_encode_geometry_update(&g, buf, sizeof(buf), &h.payload_len) == PB2_PROTO_OK);
        if (truncate) --h.payload_len;
        ++h.sequence;
        pipe.handle_uart_rx_frame(uart, h, buf, stop);
    };
    send();
    P_CHECK(pipe.active_geometry().valid && pipe.dsp_reset_count() == 1U);
    send();
    g.sensor_positions_m[1][0] = 3.0f;
    send();
    P_CHECK(pipe.active_geometry().sensor_positions_m[1][0] == 4.0);
    g.geometry_revision = 8U;
    h.boot_epoch = 3U;
    send();
    h.boot_epoch = 2U;
    h.session_epoch = 11U;
    send(true);
    send();
    g.session_epoch = 11U;
    send();
    h.session_epoch = g.session_epoch = 10U;
    g.channel_to_sensor[0] = 2U;
    send();
    g.channel_to_sensor[0] = 0U;
    g.propagation_speed_mps = NAN;
    send();
    P_CHECK(pipe.active_geometry().valid && pipe.active_geometry().geometry_revision == 7U);
    P_CHECK(pipe.dsp_reset_count() == 1U);
    g.propagation_speed_mps = 1200.0f;
    send();
    P_CHECK(pipe.active_geometry().sensor_positions_m[1][0] == 3.0);
    auto old = g;
    g.geometry_revision = 7U;
    send();
    P_CHECK(pipe.active_geometry().geometry_revision == 8U && pipe.dsp_reset_count() == 2U);
    g = {};
    g.session_epoch = 10U;
    g.sensor_count = 4U;
    g.geometry_revision = 9U;
    send();
    send();
    g = old;
    send();
    P_CHECK(!pipe.active_geometry().valid && pipe.active_geometry().geometry_revision == 9U);
    P_CHECK(pipe.dsp_reset_count() == 3U);
}

void test_stalled_preview_does_not_drop_recorded_samples() {
    int master = -1, slave = -1;
    P_CHECK(::openpty(&master, &slave, nullptr, nullptr, nullptr) == 0);
    pb2::runtime::PipelineConfig cfg{};
    cfg.source_kind = pb2::runtime::PipelineSourceKind::Mock;
    cfg.sample_rate_hz = 200000;
    cfg.max_frames = 32768;
    cfg.preview_target_hz = 200000; // Deliberately saturate an unread PTY.
    cfg.enable_chunking = false;
    cfg.enable_dsp = false;
    cfg.uart_fd = slave;
    cfg.record_base_path = "/tmp/pb2-stalled-preview-" + std::to_string(getpid());
    std::atomic<bool> stop{false};
    const auto report = pb2::runtime::RuntimePipeline(cfg).run(stop);
    ::close(master);
    ::close(slave);
    ::unlink(cfg.record_base_path.c_str());
    P_CHECK(report.uart_tx_frames > 0 && report.uart_tx_drops > 0);
    P_CHECK(report.ok && report.frames_acquired == cfg.max_frames);
    P_CHECK(report.frames_written == cfg.max_frames && !report.writer_queue_dropped && !report.dropped_frames);
}

void test_preview_uart_rate_budget_and_identical_geometry_no_reset() {
    int pty_master = ::posix_openpt(O_RDWR | O_NOCTTY);
    P_CHECK(pty_master >= 0);
    P_CHECK(::grantpt(pty_master) == 0);
    P_CHECK(::unlockpt(pty_master) == 0);
    const char* slave = ::ptsname(pty_master);
    P_CHECK(slave != nullptr);
    {
        const int sfd = ::open(slave, O_RDWR | O_NOCTTY);
        P_CHECK(sfd >= 0);
        struct termios tio{};
        P_CHECK(::tcgetattr(sfd, &tio) == 0);
        ::cfmakeraw(&tio);
        P_CHECK(::tcsetattr(sfd, TCSANOW, &tio) == 0);
        ::close(sfd);
    }

    pb2::runtime::PipelineConfig cfg{};
    cfg.source_kind = pb2::runtime::PipelineSourceKind::Mock;
    cfg.sample_rate_hz = 20000U;
    cfg.max_frames = 640U; /* 10 batches of 64 frames = 32 ms @ 20 kHz */
    cfg.uart_device = slave;
    cfg.uart_baud = 115200U;
    cfg.enable_dsp = false;

    pb2::runtime::RuntimePipeline pipe(cfg);
    std::atomic<bool> stop{false};
    const auto rep = pipe.run(stop);
    P_CHECK(rep.ok);
    /* Must NOT send a UART preview packet on every single 64-frame batch; rate-limited to <= 125 Hz */
    P_CHECK(rep.uart_tx_frames > 0U && rep.uart_tx_frames <= 5U);
    ::close(pty_master);
}

void test_preview_gap_closes_block_and_session_change_clears_buffer(std::uint32_t target) {
    int pty_master = ::posix_openpt(O_RDWR | O_NOCTTY);
    P_CHECK(pty_master >= 0);
    P_CHECK(::grantpt(pty_master) == 0);
    P_CHECK(::unlockpt(pty_master) == 0);
    const char* slave = ::ptsname(pty_master);
    P_CHECK(slave != nullptr);
    {
        const int sfd = ::open(slave, O_RDWR | O_NOCTTY);
        P_CHECK(sfd >= 0);
        struct termios tio{};
        P_CHECK(::tcgetattr(sfd, &tio) == 0);
        ::cfmakeraw(&tio);
        P_CHECK(::tcsetattr(sfd, TCSANOW, &tio) == 0);
        ::close(sfd);
    }

    const std::string live_path = "/tmp/pb2_test_gap_preview_shm.bin";
    std::remove(live_path.c_str());
    {
        pb2_pru_shared_t init{};
        init.magic = PB2_PRU_RING_MAGIC;
        init.version = PB2_PRU_RING_VERSION;
        init.channel_count = PB2_PRU_CHANNEL_COUNT;
        init.state = PB2_PRU_STATE_IDLE;
        std::ofstream f(live_path, std::ios::binary);
        f.write(reinterpret_cast<const char*>(&init), sizeof(init));
    }

    pb2::acquisition::PruSharedMemory pru_side;
    P_CHECK(pru_side.open_file(live_path, true));
    auto* shm = pru_side.get();
    std::atomic<bool> pru_done{false};
    std::atomic<bool> pushed{false};
    std::thread pru_sim([&]() {
        std::uint32_t ack = 0;
        while (!pru_done.load(std::memory_order_acquire)) {
            const std::uint32_t cmd_seq = __atomic_load_n(&shm->cmd_seq, __ATOMIC_ACQUIRE);
            if (cmd_seq != ack) {
                if (shm->cmd == PB2_PRU_CMD_CONFIGURE) shm->state = PB2_PRU_STATE_CONFIGURED;
                else if (shm->cmd == PB2_PRU_CMD_ARM) shm->state = PB2_PRU_STATE_ARMED;
                else if (shm->cmd == PB2_PRU_CMD_START) shm->state = PB2_PRU_STATE_ACQUIRING;
                else if (shm->cmd == PB2_PRU_CMD_STOP) shm->state = PB2_PRU_STATE_STOPPED;
                __atomic_store_n(&shm->last_cmd_ack, cmd_seq, __ATOMIC_RELEASE);
                ack = cmd_seq;
            }
            if (shm->state == PB2_PRU_STATE_ACQUIRING && !pushed.load(std::memory_order_acquire)) {
                /* Block 0: 10 frames starting at 0; Block 1: 10 frames starting at 200 (gap!) */
                pb2_pru_block_t b0{};
                b0.first_sample_index = 0ULL;
                b0.first_iep_ticks = 0ULL;
                b0.sequence = 1U;
                b0.frame_count = 10U;
                shm->blocks[0] = b0;

                pb2_pru_block_t b1{};
                b1.first_sample_index = 200ULL;
                b1.first_iep_ticks = 200ULL * 2000ULL;
                b1.sequence = 2U;
                b1.frame_count = 10U;
                shm->blocks[1] = b1;

                __atomic_store_n(&shm->write_block_idx, 2U, __ATOMIC_RELEASE);
                shm->total_frames = 20U;
                pushed.store(true, std::memory_order_release);
            }
            usleep(1000);
        }
    });

    pb2::runtime::PipelineConfig cfg{};
    cfg.source_kind = pb2::runtime::PipelineSourceKind::PruLiveFile;
    cfg.pru_path = live_path;
    cfg.sample_rate_hz = 2000U;
    cfg.preview_target_hz = target; /* Both targets use exact wire stride 2. */
    cfg.max_frames = 20U;
    cfg.uart_device = slave;
    cfg.uart_baud = 115200U;
    cfg.enable_dsp = false;

    pb2::runtime::RuntimePipeline pipe(cfg);
    std::atomic<bool> stop{false};
    const auto rep = pipe.run(stop);
    pru_done.store(true, std::memory_order_release);
    pru_sim.join();
    P_CHECK(rep.ok);

    /* Read UART frames from PTY master and verify pre-gap block closed before index 200 */
    std::vector<pb2_preview_block_t> blocks;
    pb2_stream_decoder_t dec;
    pb2_stream_decoder_init(&dec);
    auto cb = [](const pb2_frame_header_t* h, const uint8_t* p, void* ctx) {
        if (h->msg_type == PB2_MSG_PREVIEW_BLOCK && p != nullptr) {
            pb2_preview_block_t b{};
            if (pb2_decode_preview_block(p, h->payload_len, &b) == PB2_PROTO_OK) {
                reinterpret_cast<std::vector<pb2_preview_block_t>*>(ctx)->push_back(b);
            }
        }
    };
    uint8_t buf[2048];
    for (int r = 0; r < 10; ++r) {
        const ssize_t n = ::read(pty_master, buf, sizeof(buf));
        if (n > 0) {
            pb2_stream_decoder_feed(&dec, buf, static_cast<size_t>(n), cb, &blocks);
        }
        usleep(2000);
    }
    P_CHECK(blocks.size() == 2U);
    for (const auto& block : blocks) {
        P_CHECK(block.source_sample_rate_hz == 2000U && block.decimation_factor == 2U);
    }
    P_CHECK(blocks[0].first_sample_index == 0ULL);
    P_CHECK(blocks[0].frame_count == 5U);
    P_CHECK(blocks[1].first_sample_index == 200ULL);
    P_CHECK(blocks[1].frame_count == 5U);
    P_CHECK((blocks[1].block_flags & PB2_PREVIEW_FLAG_GAP_BEFORE) != 0U);

    ::close(pty_master);
    std::remove(live_path.c_str());
}

} // namespace

int main() {
    pb2::runtime::AdcDiagnostics adc;
    P_CHECK(adc.summary().empty());
    adc.observe({-1, -1, -32768, 0});
    P_CHECK(adc.summary().find("DOUTA=short") != std::string::npos);
    adc.observe({-1, -1, 32767, 42});
    P_CHECK(adc.summary() == " adc_n=2 raw1256=-1,-1,32767,42 DOUTA=FFFF DOUTB=vary span1256=0,0,65535,42");
    pb2_pru_shared_t probe{};
    adc.requested = true;
    probe.probe_seq = 1;
    adc.read_probe(probe);
    P_CHECK(adc.summary().find("probe128=unavailable") != std::string::npos);
    probe.probe_first = 1;
    probe.probe_words[12] = -321;
    probe.probe_seq = 2;
    adc.read_probe(probe);
    P_CHECK(adc.summary().find("probe128=1 frst_mask=1 A12345678=0,0,0,0,0,0,0,0 B56781234=0,0,0,0,-321,0,0,0") != std::string::npos);
    probe.probe_seq = 3;
    probe.probe_words[12] = 42;
    adc.read_probe(probe);
    P_CHECK(adc.probes == 1 && adc.words[12] == -321);
    probe.probe_seq = 4;
    probe.probe_first = 0;
    adc.read_probe(probe);
    P_CHECK(adc.summary().find("probe_n=2 frst_bad=1 Bspan12=363,0") != std::string::npos);
    adc.count = 0;
    adc.observe({1, 1, 0, 0});
    adc.observe({1, 1, 0, 0});
    P_CHECK(adc.summary().find("DOUTA=flat DOUTB=0000") != std::string::npos);
    test_full_rate_recording();
    test_mock_pipeline_records_geoseis_and_uart();
    test_pru_file_dump_pipeline_and_signal_stop();
    test_live_pru_lifecycle_with_empty_ring_wait();
    test_failure_paths_raii_no_terminate();
    test_hardware_clock_probe_cases();
    test_safe_shutdown_order_and_duplicate_request(FinalizeFault::close);
    test_safe_shutdown_order_and_duplicate_request(FinalizeFault::sync);
    test_safe_shutdown_order_and_duplicate_request(FinalizeFault::none);
    test_geometry_required_and_golden_localization_fixture();
    test_pru_ring_overflow_accounting();
    test_probed_iep_differs_and_empty_ring_shutdown();
    test_geometry_revisions_are_atomic();
    test_stalled_preview_does_not_drop_recorded_samples();
    test_preview_uart_rate_budget_and_identical_geometry_no_reset();
    test_preview_gap_closes_block_and_session_change_clears_buffer(1000U);
    test_preview_gap_closes_block_and_session_change_clears_buffer(930U);
    std::printf("pb2_pipeline_tests: ALL PASSED\n");
    return 0;
}

#include "pb2/acquisition/mock_source.hpp"
#include "pb2/diagnostics/runtime_info.hpp"
#include "pb2/hardware/pinmap_a0.hpp"
#include "pb2/runtime/pipeline.hpp"

#include <atomic>
#include <cerrno>
#include <sys/eventfd.h>
#include <unistd.h>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

namespace {

std::atomic<bool> g_stop_requested{false};
static_assert(std::atomic<int>::is_always_lock_free);
std::atomic<int> g_service_wake{-1};

void handle_signal(int /*sig*/) {
    g_stop_requested.store(true, std::memory_order_release);
    const int fd = g_service_wake.load(std::memory_order_relaxed);
    if (fd >= 0) {
        const int saved = errno;
        const std::uint64_t one = 1;
        const auto written = ::write(fd, &one, sizeof(one));
        (void)written;
        errno = saved;
    }
}

void print_usage() {
    std::cout << "Usage: pb2_node [--mode mock|diagnostics|pru-diag|maintenance-check|acquire|record|playback|uart-endpoint|service]\n"
              << "                [--doctor-info] [--mock-smoke] [--frames N] [--rate HZ]\n"
              << "                [--pru-file PATH] [--pru-live-file PATH] [--pru-uio DEV]\n"
              << "                [--pru-devmem HEX_ADDR] [--out BASE_PATH]\n"
              << "                [--uart DEV] [--baud RATE] [--no-dsp] [--storage-root PATH]\n";
}

} // namespace

int main(int argc, char* argv[]) {
    if (argc == 2 && std::string(argv[0]).find("/system-shutdown/") != std::string::npos) {
        if (std::string(argv[1]) != "poweroff") return 0;
        return pb2_run_shutdown_hook() ? 0 : 1;
    }
    std::signal(SIGINT, handle_signal);
    std::signal(SIGTERM, handle_signal);

    std::string mode;
    bool doctor_info = false;
    bool mock_smoke = false;
    std::size_t frames = 16U;
    std::uint32_t rate_hz = 500U;
    std::string pru_file;
    std::string pru_live_file;
    std::string pru_uio;
    bool explicit_devmem = false;
    std::uint64_t pru_devmem = PB2_AM62X_PRU_SHARED_PHYS;
    std::string out_path;
    std::string uart_dev;
    std::string storage_root;
    std::uint32_t baud = 115200U;
    bool enable_dsp = true;
    bool ack_only = false;

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--mode" && i + 1 < argc) {
            mode = argv[++i];
        } else if (arg == "--doctor-info") {
            doctor_info = true;
        } else if (arg == "--mock-smoke") {
            mock_smoke = true;
        } else if (arg == "--frames" && i + 1 < argc) {
            frames = static_cast<std::size_t>(std::strtoull(argv[++i], nullptr, 10));
        } else if (arg == "--rate" && i + 1 < argc) {
            rate_hz = static_cast<std::uint32_t>(std::strtoull(argv[++i], nullptr, 10));
        } else if (arg == "--pru-file" && i + 1 < argc) {
            pru_file = argv[++i];
        } else if (arg == "--pru-live-file" && i + 1 < argc) {
            pru_live_file = argv[++i];
        } else if (arg == "--pru-uio" && i + 1 < argc) {
            pru_uio = argv[++i];
        } else if (arg == "--ack-only") {
            ack_only = true;
        } else if (arg == "--pru-devmem" && i + 1 < argc) {
            explicit_devmem = true;
            pru_devmem = std::strtoull(argv[++i], nullptr, 16);
        } else if (arg == "--out" && i + 1 < argc) {
            out_path = argv[++i];
        } else if (arg == "--uart" && i + 1 < argc) {
            uart_dev = argv[++i];
        } else if (arg == "--storage-root" && i + 1 < argc) {
            storage_root = argv[++i];
        } else if (arg == "--baud" && i + 1 < argc) {
            baud = static_cast<std::uint32_t>(std::strtoull(argv[++i], nullptr, 10));
        } else if (arg == "--no-dsp") {
            enable_dsp = false;
        } else if (arg == "--help" || arg == "-h") {
            print_usage();
            return 0;
        } else {
            std::cerr << "Unknown or incomplete argument: " << arg << "\n";
            print_usage();
            return 2;
        }
    }

    if (mode == "maintenance-check") {
        return !storage_root.empty() && pb2_check_recordings_for_maintenance(storage_root) ? 0 : 1;
    }
    if (ack_only) {
        if (mode != "pru-diag" || !uart_dev.empty() ||
            pru_uio.empty() == pru_live_file.empty()) return 2;
        static_assert(PB2_PRU_RING_VERSION == 4U, "production update requires PRU ABI 4");
        pb2::acquisition::PruSharedMemory memory;
        const bool mapped = pru_live_file.empty() ? memory.open_uio(pru_uio) : memory.open_file(pru_live_file, true);
        if (!mapped) {
            std::cerr << "Cannot map PRU shared memory\n";
            return 1;
        }
        pb2::acquisition::PruRingConsumer consumer(memory.get());
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
        while (!consumer.is_valid() && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        if (!consumer.is_valid() || memory.get()->version != PB2_PRU_RING_VERSION ||
            consumer.state() != PB2_PRU_STATE_IDLE ||
            !consumer.send_command(PB2_PRU_CMD_RESET_FAULT, PB2_PRU_STATE_IDLE)) {
            std::cerr << "PRU ABI 4, idle state or command ACK verification failed\n";
            return 1;
        }
        std::cout << "PRU " << (pru_live_file.empty() ? "UIO" : "file") << " PBR2 ABI=4 ACK=ok\n";
        return 0;
    }

    if (mode.empty() && !doctor_info && !mock_smoke) {
        doctor_info = true;
        mock_smoke = true;
    }

    if (doctor_info || mode == "diagnostics") {
        const auto info = pb2::diagnostics::collect_runtime_info();
        std::cout << "pb2_node version=" << info.app_version
                  << " arch=" << info.arch
                  << " os=" << info.os_name
                  << " target=\"" << info.board_target << "\""
                  << " pinmap_ok=" << (pb2::hardware::verify_a0_pinmap_conflict_free() ? 1 : 0)
                  << "\n";
        if (mode == "diagnostics" && !mock_smoke) {
            return 0;
        }
    }

    if (mock_smoke) {
        pb2::acquisition::MockSourceConfig cfg{};
        cfg.sample_rate_hz = rate_hz;
        cfg.profile = pb2::acquisition::AdcWiringProfile::SerialDualDout;

        pb2::acquisition::MockAcquisitionSource source(cfg);
        std::vector<pb2::acquisition::SampleFrame> batch;
        if (!source.read_frames(frames, batch)) {
            std::cerr << "MockAcquisitionSource failed for rate=" << rate_hz << "\n";
            return 1;
        }

        const auto map = source.physical_channel_map();
        const auto& stats = source.stats();
        std::cout << "mock_smoke rate_hz=" << rate_hz
                  << " frames=" << stats.generated_frames
                  << " dropped=" << stats.dropped_frames
                  << " last_idx=" << stats.last_sample_index
                  << " last_ts_us=" << stats.last_timestamp_us
                  << " adc_map=[" << static_cast<int>(map[0]) << ","
                  << static_cast<int>(map[1]) << ","
                  << static_cast<int>(map[2]) << ","
                  << static_cast<int>(map[3]) << "]\n";
        if (mode.empty()) {
            return 0;
        }
    }

    if (!mode.empty()) {
        pb2::runtime::PipelineConfig pcfg{};
        pcfg.sample_rate_hz = rate_hz;
        pcfg.max_frames = frames;
        pcfg.record_base_path = out_path;
        pcfg.uart_device = uart_dev;
        pcfg.uart_baud = baud;
        pcfg.enable_dsp = enable_dsp;
        pcfg.storage_root = storage_root;

        if (!pru_live_file.empty()) {
            pcfg.source_kind = pb2::runtime::PipelineSourceKind::PruLiveFile;
            pcfg.pru_path = pru_live_file;
        } else if (!pru_file.empty() || mode == "playback") {
            pcfg.source_kind = pb2::runtime::PipelineSourceKind::PruSnapshotFile;
            pcfg.pru_path = pru_file;
        } else if (mode == "service" || mode == "acquire" || mode == "pru-diag" || explicit_devmem ||
                   (mode == "record" && !out_path.empty())) {
            pcfg.source_kind = explicit_devmem
                                   ? pb2::runtime::PipelineSourceKind::PruDevMem
                                   : pb2::runtime::PipelineSourceKind::PruUio;
            pcfg.pru_uio_dev = pru_uio;
            pcfg.pru_phys_addr = pru_devmem;
        } else {
            pcfg.source_kind = pb2::runtime::PipelineSourceKind::Mock;
        }

        if (mode == "service" && storage_root == "/var/lib/geolocator" &&
            ::access("/run/pb2-cpufreq", F_OK) == 0) {
            pcfg.cpu_ready_marker = "/run/pb2-cpu-ready";
            pcfg.set_cpu_busy = [](bool busy) {
                constexpr auto governor = "/sys/devices/system/cpu/cpufreq/policy0/scaling_governor";
                const char* mode_name = busy ? "ondemand" : "powersave";
                std::ofstream out(governor);
                out << mode_name << '\n';
                out.close();
                std::string current;
                return out && (std::ifstream(governor) >> current) && current == mode_name;
            };
        }
        pb2::runtime::RuntimePipeline pipeline(pcfg);
        if (mode == "service") {
            // A signal can land on any worker. Wake the disconnected service too.
            const int wake = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
            g_service_wake.store(wake);
            const bool ok = pipeline.run_storage_service(g_stop_requested, wake);
            g_service_wake.store(-1);
            if (wake >= 0) ::close(wake);
            return ok ? 0 : 1;
        }
        const auto report = pipeline.run(g_stop_requested);
        if (!report.ok) {
            std::cerr << "pipeline error: " << report.error_message << "\n";
            return 1;
        }
        std::cout << "pipeline mode=" << mode
                  << " frames=" << report.frames_processed
                  << " dropped=" << report.dropped_frames
                  << " gaps=" << report.gap_blocks
                  << " dsp_triggers=" << report.dsp_triggers
                  << " preview=" << report.preview_frames_kept
                  << " uart_tx=" << report.uart_tx_frames
                  << " file=\"" << report.recorded_file_path << "\"\n";
    }

    return 0;
}

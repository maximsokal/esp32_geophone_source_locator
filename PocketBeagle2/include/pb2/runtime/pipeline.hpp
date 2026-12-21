#pragma once

#include "pb2/acquisition/mock_source.hpp"
#include "pb2/acquisition/pru_ring_consumer.hpp"
#include "pb2/power/shutdown_fsm.hpp"
#include "pb2/storage/geoseis_v2_writer.hpp"
#include "pb2/transport/uart_transport.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <string>
#include <vector>

namespace pb2::runtime {

enum class PipelineSourceKind {
    Mock = 0,
    PruSnapshotFile = 1,
    PruLiveFile = 2,
    PruUio = 3,
    PruDevMem = 4,
};

struct GeometryConfig {
    bool valid = false;
    std::uint8_t geometry_source = PB2_GEOMETRY_SRC_NONE;
    std::uint32_t session_epoch = 0U;
    std::uint32_t geometry_revision = 0U;
    double propagation_speed_mps = 0.0;
    std::array<std::array<double, 3>, 4> sensor_positions_m{};
    std::array<std::uint8_t, 4> channel_to_sensor{0U, 1U, 2U, 3U};
};

struct LocalizationSummary {
    bool valid = false;
    std::uint8_t geometry_source = PB2_GEOMETRY_SRC_NONE;
    std::uint8_t iterations = 0U;
    std::uint32_t session_epoch = 0U;
    std::uint32_t geometry_revision = 0U;
    double source_x_m = 0.0;
    double source_y_m = 0.0;
    double source_z_m = 0.0;
    double rms_residual_us = 0.0;
    std::array<std::int32_t, 4> tdoa_us{};
};

struct PipelineReport;

struct PipelineConfig {
    PipelineSourceKind source_kind = PipelineSourceKind::Mock;
    std::uint32_t sample_rate_hz = 20000U;
    pb2::acquisition::AdcWiringProfile profile = pb2::acquisition::AdcWiringProfile::SerialDualDout;
    std::size_t max_frames = 1024U;
    std::string pru_path;
    std::string pru_uio_dev;
    std::uint64_t pru_phys_addr = PB2_AM62X_PRU_SHARED_PHYS;
    std::uint32_t pru_clock_hz = 200000000U;
    std::uint32_t iep_clock_hz = 200000000U;
    std::string clk_debug_root = "/sys/kernel/debug/clk";
    std::uint32_t pru_cmd_timeout_ms = 2000U;

    std::string record_base_path;
    std::string storage_root;
    // Only the production PB2 service opts into the board-wide CPU policy.
    std::function<bool(bool)> set_cpu_busy;
    std::string cpu_ready_marker;
    pb2::storage::GeoseisV2Metadata record_metadata{};
    std::uint64_t record_reserve_bytes = 64ULL * 1024ULL * 1024ULL;
    bool durable_recording = false;
    bool preview_probe = false;
    std::function<void(const std::vector<pb2::acquisition::SampleFrame>&)> record_preview;
    std::atomic<std::uint64_t>* committed_frames = nullptr;
    std::atomic<std::uint64_t>* record_bytes = nullptr;
    std::function<void(const PipelineReport&)> capture_progress;
    bool enable_chunking = false;
    bool allow_overwrite = false;
    std::uint64_t max_chunk_bytes = 2ULL * 1024ULL * 1024ULL * 1024ULL;
    /* 262144 SampleFrames (~1.31 s @ 200 kHz, ~10 MB preallocated ring in 512 MB LPDDR4 A1) */
    std::size_t max_writer_queue_frames = 262144U;
    std::uint32_t writer_stall_inject_ms = 0U; /* For deterministic virtual SD stall tests */

    bool enable_dsp = true;
    GeometryConfig initial_geometry{};
    std::size_t preview_capacity = 64U;
    std::uint32_t preview_target_hz = 100U;

    std::string uart_device;
    std::uint32_t uart_baud = 115200U;
    int uart_fd = -1;
    std::uint32_t boot_epoch = 0U;
    std::uint32_t session_epoch = 0U;
};

struct AdcDiagnostics {
    pb2::acquisition::AdcTrace trace;
    std::uint32_t count = 0;
    std::array<std::int16_t, 4> raw{}, minimum{}, maximum{};
    bool requested = false;
    std::uint32_t sequence = 0, first_mask = 0;
    std::array<std::int16_t, 16> words{};
    std::uint32_t probes = 0, bad_first = 0;
    std::array<std::int16_t, 2> b_min{}, b_max{};

    void observe(const std::array<std::int16_t, 4>& sample);
    void read_probe(const volatile pb2_pru_shared_t& shared);
    std::string summary() const;
};

struct PipelineReport {
    AdcDiagnostics adc;
    bool ok = false;
    bool degraded = false;
    bool shutdown_ready_sent = false;
    std::uint32_t active_boot_epoch = 0;
    std::uint32_t active_session_epoch = 0;
    std::uint64_t frames_processed = 0;
    std::uint64_t frames_acquired = 0;
    std::uint64_t frames_queued = 0;
    std::uint64_t frames_written = 0;
    std::uint16_t pru_abi = 0;
    pb2_pru_state_t pru_state = PB2_PRU_STATE_IDLE;
    std::uint32_t pru_rate_hz = 0;
    std::uint64_t pru_total_frames = 0;
    std::uint32_t pru_error_flags = 0;
    bool writer_error = false;
    std::uint64_t pru_scheduled_samples = 0;
    std::uint64_t pru_missed_deadlines = 0;
    std::uint64_t pru_adc_dropped = 0;
    std::uint64_t pru_ring_overflow_dropped = 0;
    std::uint64_t writer_queue_dropped = 0;
    std::uint64_t dropped_frames = 0;
    std::uint64_t gap_blocks = 0;
    std::uint64_t source_gap_samples = 0;
    bool pru_stop_failed = false;
    std::uint64_t dsp_triggers = 0;
    std::uint64_t dsp_localizations = 0;
    std::size_t dsp_window_samples = 0;
    LocalizationSummary last_localization{};
    std::uint64_t preview_frames_kept = 0;
    std::uint64_t uart_tx_frames = 0;
    std::uint64_t uart_rx_frames = 0;
    std::uint64_t uart_tx_drops = 0;
    std::string recorded_file_path;
    pb2::power::ShutdownState shutdown_state = pb2::power::ShutdownState::Running;
    std::string error_message;
};

class RuntimePipeline {
public:
    explicit RuntimePipeline(const PipelineConfig& cfg);

    PipelineReport run(const std::atomic<bool>& stop_requested);
    bool run_storage_service(const std::atomic<bool>& stop_requested, int stop_fd = -1);

    /// Production UART RX handler (HELLO/PING/HEARTBEAT/GEOMETRY_UPDATE/SHUTDOWN_REQUEST).
    void handle_uart_rx_frame(pb2::transport::UartTransport& uart,
                              const pb2_frame_header_t& rx_hdr,
                              const uint8_t* rx_payload,
                              std::atomic<bool>& remote_stop,
                              std::uint32_t recording_epoch = 0U);

    std::uint64_t dsp_reset_count() const noexcept { return dsp_reset_count_; }
    const GeometryConfig& active_geometry() const noexcept { return active_geometry_; }

    const std::deque<pb2::acquisition::SampleFrame>& preview_ring() const noexcept {
        return preview_ring_;
    }

private:
    void push_preview(const pb2::acquisition::SampleFrame* frames, std::size_t count);
    void reset_dsp_windows() noexcept;
    std::size_t compute_dsp_window_samples() const noexcept;
    void analyze_dsp_batch(const pb2::acquisition::SampleFrame* frames, std::size_t count,
                           pb2::transport::UartTransport& uart, PipelineReport& report);
    void run_dsp_window(const pb2::acquisition::SampleFrame* frames,
                        std::size_t count,
                        pb2::transport::UartTransport& uart,
                        PipelineReport& report);
    void flush_due_preview(pb2::transport::UartTransport& uart);
    void flush_pending_preview_block(pb2::transport::UartTransport& uart,
                                     std::uint32_t decimation,
                                     bool drain_now);
    void maybe_send_uart_summary(pb2::transport::UartTransport& uart,
                                 const pb2::acquisition::SampleFrame* frames,
                                 std::size_t count, bool full_rate = false);

    PipelineConfig cfg_{};
    GeometryConfig active_geometry_{};
    std::uint64_t dsp_reset_count_{};
    std::uint32_t active_boot_epoch_ = 0U;
    std::uint32_t active_session_epoch_ = 0U;
    std::uint32_t peer_boot_epoch_ = 0U;
    bool peer_epoch_known_ = false;
    bool shutdown_via_uart_ = false;
    bool pending_preview_gap_before_ = false;
    bool has_last_sample_idx_ = false;
    std::uint64_t expected_next_sample_idx_ = 0U;
    std::chrono::steady_clock::time_point preview_deadline_{};
    std::uint32_t preview_stride_ = 1;
    std::uint64_t preview_next_raw_ = 0;
    std::uint64_t preview_sample_accum_ = 0U;
    std::vector<pb2::acquisition::SampleFrame> pending_preview_frames_;
    std::deque<pb2::acquisition::SampleFrame> preview_ring_;
    std::array<std::vector<float>, 4> dsp_windows_;
    std::vector<float> centered_samples_;
    std::array<std::uint64_t, 4> next_trigger_index_{};
    std::uint32_t uart_seq_ = 1U;
};

} // namespace pb2::runtime

/// Action invoked by systemd-shutdown after the writeable data mounts are closed.
bool pb2_run_shutdown_hook();
bool pb2_check_recordings_for_maintenance(const std::string& root);

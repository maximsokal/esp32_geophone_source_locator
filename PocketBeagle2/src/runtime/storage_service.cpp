#include "pb2/runtime/pipeline.hpp"
#include "pb2/storage/file_service.hpp"
#include "pb2_storage_wire.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <future>
#include <iostream>
#include <mutex>
#include <optional>
#include <string_view>
#include <spawn.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

extern char** environ;

namespace {

using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
using pb2::storage::FileService;
using pb2::transport::UartTransport;

constexpr auto kMount = "/geolocator";
constexpr auto kState = "/.pb2-record.state";
constexpr auto kLatest = "/.pb2-record.latest";
constexpr auto kShutdownToken = "/run/pb2-storage/shutdown";
constexpr std::uint64_t kFinalizeReserve = 128ULL * 1024ULL;
constexpr std::size_t kStateBytes = 52U;

struct Record {
    std::string path;
    pb2_record_state_t state = PB2_RECORD_IDLE;
    pb2_fs_status_t status = PB2_FS_OK;
    std::uint32_t rate = 0;
    std::uint32_t oversampling = 0;
    std::uint32_t full_scale_mv = 0;
    std::uint64_t frames = 0;
    std::uint32_t dropped = 0;
    std::uint64_t recording_ms = 0;
    std::uint64_t gap_samples = 0;
    bool recovered = false;
    bool pru_stop_failed = false;
};

struct ScopedFd {
    int fd;
    ~ScopedFd() { if (fd >= 0) ::close(fd); }
};

bool valid_id(const std::string& id) {
    return !id.empty() && id.size() <= 15U &&
           id.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-") == std::string::npos;
}

bool valid_path(const std::string& path) {
    const std::string prefix = "/geolocator/objects/";
    const std::string middle = "/sessions/";
    if (path.compare(0, prefix.size(), prefix) != 0) return false;
    const auto split = path.find(middle, prefix.size());
    return split != std::string::npos &&
           valid_id(path.substr(prefix.size(), split - prefix.size())) &&
           valid_id(path.substr(split + middle.size()));
}

bool extract_path(const std::uint8_t* payload, std::size_t size, std::string& path) {
    if (size < 2U || std::memchr(payload, 0, size) != payload + size - 1U) return false;
    path.assign(reinterpret_cast<const char*>(payload), size - 1U);
    return valid_path(path);
}

std::string session_dir(const std::string& root, const std::string& path) {
    return root + path.substr(std::strlen(kMount));
}

bool write_exact(int fd, const void* data, std::size_t size) {
    auto* bytes = static_cast<const std::uint8_t*>(data);
    while (size > 0U) {
        const auto n = ::write(fd, bytes, size);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        bytes += n;
        size -= static_cast<std::size_t>(n);
    }
    return true;
}

bool atomic_write(const std::string& path, const void* data, std::size_t size,
                  const std::string& temporary) {
    ScopedFd parent{::open(path.substr(0, path.rfind('/')).c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC)};
    ScopedFd file{::open(temporary.c_str(), O_NOFOLLOW | O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600)};
    if (parent.fd < 0 || file.fd < 0 || !write_exact(file.fd, data, size) ||
        ::fsync(file.fd) != 0 || ::rename(temporary.c_str(), path.c_str()) != 0 ||
        ::fsync(parent.fd) != 0) {
        ::unlink(temporary.c_str());
        return false;
    }
    return true;
}

bool atomic_write(const std::string& path, const void* data, std::size_t size) {
    return atomic_write(path, data, size, path + ".tmp");
}

bool save_state(const std::string& dir, const Record& record) {
    std::uint8_t data[kStateBytes]{'P', 'B', 'R', '1'};
    pb2_storage_put_u32(data + 4, record.state);
    pb2_storage_put_u32(data + 8, record.rate);
    pb2_storage_put_u32(data + 12, record.oversampling);
    pb2_storage_put_u32(data + 16, record.full_scale_mv);
    pb2_storage_put_u64(data + 20, record.frames);
    pb2_storage_put_u32(data + 28, record.dropped);
    pb2_storage_put_u64(data + 32, record.recording_ms);
    pb2_storage_put_u64(data + 40, record.gap_samples);
    pb2_storage_put_u32(data + 48, record.recovered ? 1U : 0U);
    return atomic_write(dir + kState, data, sizeof(data));
}

Record read_state(const std::string& dir, const std::string& path) {
    Record record{};
    record.path = path;
    ScopedFd fd{::open((dir + kState).c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC)};
    if (fd.fd < 0) {
        record.status = errno == ENOENT ? PB2_FS_NOENT : PB2_FS_IO;
        return record;
    }
    std::uint8_t data[kStateBytes + 1U];
    ssize_t count;
    do {
        count = ::read(fd.fd, data, sizeof(data));
    } while (count < 0 && errno == EINTR);
    if (count != static_cast<ssize_t>(kStateBytes) || std::memcmp(data, "PBR1", 4) != 0) {
        record.status = PB2_FS_IO;
        return record;
    }
    const auto state = pb2_storage_get_u32(data + 4);
    if (state < PB2_RECORD_ACTIVE || state > PB2_RECORD_INTERRUPTED) {
        record.status = PB2_FS_IO;
        return record;
    }
    record.state = static_cast<pb2_record_state_t>(state);
    record.rate = pb2_storage_get_u32(data + 8);
    record.oversampling = pb2_storage_get_u32(data + 12);
    record.full_scale_mv = pb2_storage_get_u32(data + 16);
    record.frames = pb2_storage_get_u64(data + 20);
    record.dropped = pb2_storage_get_u32(data + 28);
    record.recording_ms = pb2_storage_get_u64(data + 32);
    record.gap_samples = pb2_storage_get_u64(data + 40);
    record.recovered = pb2_storage_get_u32(data + 48) == 1U;
    return record;
}

// Transform only scalar values of session.json's known top-level keys. Persist
// all unknown fields and nested objects (including frozen geometry) byte-for-byte.
bool publish_metadata(const std::string& dir, const Record& record) {
    const auto path = dir + "/session.json";
    ScopedFd file{::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC)};
    struct stat info{};
    if (file.fd < 0 || ::fstat(file.fd, &info) != 0 || !S_ISREG(info.st_mode) ||
        info.st_size <= 0 || info.st_size > 128 * 1024) return false;
    std::string old(static_cast<std::size_t>(info.st_size), '\0');
    for (std::size_t used = 0; used < old.size();) {
        const auto count = ::read(file.fd, old.data() + used, old.size() - used);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return false;
        used += static_cast<std::size_t>(count);
    }
    const bool complete = record.state == PB2_RECORD_COMPLETED;
    const char* status = complete ? "\"complete\"" : (record.recovered ? "\"recovered_error\"" : "\"error\"");
    const std::pair<std::string_view, std::string> edits[] = {
        {"status", status}, {"stop_stage", complete ? "\"complete\"" : "\"error\""},
        {"stop_error_stage", complete ? "\"none\"" : (record.recovered ? "\"none\"" : "\"drain\"")},
        {"stop_stage_error", complete ? "0" : "-1"}, {"last_error", complete ? "0" : "-1"},
        {"sample_rate_hz", std::to_string(record.rate)}, {"samples_written", std::to_string(record.frames)},
        {"dropped_frames", std::to_string(record.dropped)}, {"ring_dropped_frames", std::to_string(record.dropped)},
        {"source_gap_samples", std::to_string(record.gap_samples)},
        {"has_gaps", record.dropped || record.gap_samples ? "true" : "false"},
        {"recording_ms", std::to_string(record.recording_ms)},
        {"recording_ms_available", record.recovered ? "false" : "true"},
        {"dropped_frames_available", record.recovered ? "false" : "true"},
    };
    const auto whitespace = [&](std::size_t at) { return old.find_first_not_of(" \r\n\t", at); };
    const auto after_string = [&](std::size_t at) {
        while (++at < old.size()) {
            if (old[at] == '"') return at + 1U;
            if (old[at] == '\\') ++at;
        }
        return std::string::npos;
    };
    auto at = whitespace(0);
    if (at == std::string::npos || old[at] != '{') return false;
    at = whitespace(at + 1U);
    std::string updated;
    updated.reserve(old.size());
    std::size_t copied = 0;
    bool seen_status = false;
    while (at != std::string::npos && old[at] == '"') {
        const auto key_end = after_string(at);
        if (key_end == std::string::npos) return false;
        const auto key = std::string_view(old.data() + at + 1U, key_end - at - 2U);
        const auto colon = whitespace(key_end);
        if (colon == std::string::npos || old[colon] != ':') return false;
        const auto first = whitespace(colon + 1U);
        if (first == std::string::npos) return false;
        int depth = 0;
        auto end = first;
        for (; end < old.size(); ++end) {
            const char c = old[end];
            if (depth == 0 && (c == ',' || c == '}')) break;
            if (c == '"') {
                const auto quoted = after_string(end);
                if (quoted == std::string::npos) return false;
                end = quoted - 1U;
            } else if (c == '{' || c == '[') {
                ++depth;
            } else if (c == '}' || c == ']') {
                if (--depth < 0) return false;
            }
        }
        if (end == old.size() || end == first || depth != 0) return false;
        for (const auto& edit : edits) {
            if (edit.first == key) {
                updated.append(old, copied, first - copied);
                updated += edit.second;
                copied = old.find_last_not_of(" \r\n\t", end - 1U) + 1U;
                seen_status = seen_status || key == "status";
                break;
            }
        }
        at = old[end] == '}' ? end : whitespace(end + 1U);
    }
    if (!seen_status || at == std::string::npos || old[at] != '}' ||
        whitespace(at + 1U) != std::string::npos) return false;
    updated.append(old, copied, old.size() - copied);
    return old == updated || atomic_write(path, updated.data(), updated.size(), dir + "/.pb2-record.metadata");
}

bool recover_samples(const std::string& dir, Record& record) {
    const std::string path = dir + "/samples.bin";
    struct stat info{};
    if (::lstat(path.c_str(), &info) != 0) return errno == ENOENT;
    if (!S_ISREG(info.st_mode)) return false;
    const auto result = pb2::storage::recover_geoseis_v2_file(path);
    if (!result.ok) {
        // The power loss can land between creation and completion of the initial header.
        if (info.st_size < static_cast<off_t>(pb2::storage::kGeoseisBaseHeaderBytes +
                                               pb2::storage::kGeoseisV2MetadataBytes)) {
            return ::unlink(path.c_str()) == 0;
        }
        return false;
    }
    ScopedFd fd{::open(path.c_str(), O_WRONLY | O_NOFOLLOW | O_CLOEXEC)};
    if (fd.fd < 0 || ::fsync(fd.fd) != 0) return false;
    record.frames = result.valid_frames;
    record.gap_samples = result.gap_samples;
    return true;
}

Record get_record(FileService& fs, const std::string& root, const std::string& path) {
    const auto dir = session_dir(root, path);
    const auto reserve = fs.reserve_recording(path);
    if (reserve != PB2_FS_OK) {
        Record error{};
        error.status = reserve;
        return error;
    }
    Record record = read_state(dir, path);
    if (record.state == PB2_RECORD_ACTIVE) {
        record.state = PB2_RECORD_INTERRUPTED;
        record.recovered = true;
        if (!recover_samples(dir, record) || !save_state(dir, record)) record.status = PB2_FS_IO;
    }
    if (record.state != PB2_RECORD_IDLE && record.status == PB2_FS_OK &&
        !publish_metadata(dir, record)) record.status = PB2_FS_IO;
    fs.unprotect_recording();
    return record;
}

bool queue_record_result(UartTransport& uart, const pb2_frame_header_t& reply, std::uint32_t request,
                         const Record& record) {
    std::vector<std::uint8_t> data(PB2_RECORD_RESULT_BYTES + (record.path.empty() ? 0U : record.path.size() + 1U));
    pb2_storage_put_u32(data.data(), request);
    pb2_storage_put_u32(data.data() + 4, record.status);
    pb2_storage_put_u32(data.data() + 8, record.state);
    pb2_storage_put_u32(data.data() + 12, record.rate);
    pb2_storage_put_u64(data.data() + 16, record.frames);
    pb2_storage_put_u32(data.data() + 24, record.dropped);
    if (!record.path.empty()) std::memcpy(data.data() + PB2_RECORD_RESULT_BYTES, record.path.c_str(), record.path.size() + 1U);
    auto hdr = reply;
    hdr.payload_len = static_cast<std::uint16_t>(data.size());
    return uart.enqueue_frame(hdr, data.data());
}

bool request_poweroff() {
    char cmd[] = "/usr/bin/systemctl";
    char opt[] = "--no-block";
    char action[] = "poweroff";
    char* argv[] = {cmd, opt, action, nullptr};
    pid_t child = 0;
    if (::posix_spawn(&child, cmd, nullptr, nullptr, argv, environ) != 0) return false;
    int status = 0;
    while (::waitpid(child, &status, 0) < 0) {
        if (errno != EINTR) return false;
    }
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

} // namespace

namespace pb2::runtime {

bool RuntimePipeline::run_storage_service(const std::atomic<bool>& stop_requested) {
    if (cfg_.storage_root.empty() || (cfg_.uart_device.empty() && cfg_.uart_fd < 0)) {
        std::cerr << "pb2 storage service requires --storage-root and --uart\n";
        return false;
    }
    FileService fs(cfg_.storage_root, cfg_.record_reserve_bytes);
    if (!fs.valid()) return false;
    ScopedFd lock{::open((cfg_.storage_root + "/.pb2-record.lock").c_str(),
                         O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600)};
    if (lock.fd < 0 || ::flock(lock.fd, LOCK_EX | LOCK_NB) != 0) return false;

    Record last;
    std::ifstream latest(cfg_.storage_root + kLatest);
    std::string latest_path;
    if (std::getline(latest, latest_path) && valid_path(latest_path)) {
        last = get_record(fs, cfg_.storage_root, latest_path);
        if (last.status == PB2_FS_NOENT) last = {};
    }

    UartTransport uart;
    std::atomic<bool> source_stop{false};
    std::atomic<bool> acquisition_started{false};
    std::atomic<std::uint64_t> committed{0};
    std::atomic<bool> old_control_stop{false};
    std::future<PipelineReport> preview_source;
    std::future<Record> recorder;
    std::optional<Record> pending;
    std::optional<pb2_frame_header_t> poweroff;
    bool record_stop_requested = false;
    bool pru_stop_failed = false;
    std::deque<pb2_frame_header_t> waiters;
    std::mutex samples_mutex;
    std::vector<acquisition::SampleFrame> samples;
    std::vector<acquisition::SampleFrame> batch;
    std::vector<std::uint8_t> fs_response;
    std::vector<std::uint8_t> fs_request;
    std::optional<std::uint32_t> fs_sequence;
    bool fs_reply_pending = false;
    PipelineReport dsp_report;
    std::uint32_t generation = 1U;
    std::uint32_t link_boot = 0U;
    auto retry_link = Clock::now();
    auto retry_preview = Clock::now();
    const std::uint32_t preview_rate = cfg_.sample_rate_hz;
    const auto start_rate = [&](const std::uint8_t* payload) {
        const auto requested = pb2_storage_get_u32(payload);
        return requested != 0U ? requested : preview_rate;
    };
    const auto start_scale = [](const std::uint8_t* payload) {
        const auto requested = pb2_storage_get_u32(payload + 8);
        return requested != 0U ? requested : 5000U;
    };
    const auto same_start = [&](const std::uint8_t* payload, const Record& record) {
        return start_rate(payload) == record.rate && pb2_storage_get_u32(payload + 4) == record.oversampling &&
               start_scale(payload) == record.full_scale_mv;
    };

    auto new_reply = [&](std::uint8_t type, std::uint16_t size) {
        const std::uint8_t flags = type == PB2_MSG_FILE_RESPONSE ? PB2_FILE_FLAG_PEER_EPOCH : 0U;
        return pb2_frame_header_t{PB2_PROTO_VERSION, type, flags, uart_seq_++,
                                  active_boot_epoch_, active_session_epoch_, size};
    };
    auto reply_to = [&](const pb2_frame_header_t& hdr, const Record& record) {
        return queue_record_result(uart, new_reply(PB2_MSG_RECORD_RESULT, 0), hdr.sequence, record);
    };
    auto fail_to = [&](const pb2_frame_header_t& hdr, pb2_fs_status_t status) {
        Record error{};
        error.status = status;
        reply_to(hdr, error);
    };
    auto defer = [&](const pb2_frame_header_t& hdr) {
        if (waiters.size() < 8U) waiters.push_back(hdr);
        else fail_to(hdr, PB2_FS_BUSY);
    };
    auto clear_link = [&] {
        waiters.clear();
        pending_preview_frames_.clear();
        reset_dsp_windows();
    };
    auto keep_samples = [&](const std::vector<acquisition::SampleFrame>& incoming) {
        std::unique_lock<std::mutex> guard(samples_mutex, std::try_to_lock);
        if (!guard.owns_lock()) return;
        constexpr std::size_t limit = 4096U;
        auto first = incoming.begin() + static_cast<std::ptrdiff_t>(incoming.size() > limit ? incoming.size() - limit : 0U);
        if (samples.size() + static_cast<std::size_t>(incoming.end() - first) > limit) samples.clear();
        samples.insert(samples.end(), first, incoming.end());
    };
    auto source_configuration = [&] {
        PipelineConfig source = cfg_;
        source.max_frames = 0U;
        source.uart_device.clear();
        source.uart_fd = -1;
        source.record_base_path.clear();
        source.record_preview = keep_samples;
        return source;
    };
    auto begin_recording = [&](const Record& wanted) {
        source_stop.store(false);
        acquisition_started.store(false);
        committed.store(0U);
        cfg_.sample_rate_hz = wanted.rate;
        reset_dsp_windows();
        auto source = source_configuration();
        recorder = std::async(std::launch::async, [&, source, wanted]() mutable {
            Record result = wanted;
            const std::string dir = session_dir(cfg_.storage_root, wanted.path);
            source.record_base_path = dir + "/samples.bin";
            source.record_metadata.input_range_v = static_cast<float>(wanted.full_scale_mv) / 1000.0F;
            source.record_metadata.scale_uv_per_lsb.fill(static_cast<float>(wanted.full_scale_mv) * (1000.0F / 32768.0F));
            source.record_metadata.oversampling_ratio = wanted.oversampling;
            source.record_reserve_bytes += kFinalizeReserve;
            source.durable_recording = true;
            source.allow_overwrite = false;
            source.enable_chunking = false;
            source.acquisition_started = &acquisition_started;
            source.committed_frames = &committed;
            const std::string marker = wanted.path + "\n";
            if (!atomic_write(cfg_.storage_root + kLatest, marker.data(), marker.size()) || !save_state(dir, wanted)) {
                result.status = PB2_FS_IO;
                result.state = PB2_RECORD_INTERRUPTED;
                return result;
            }
            RuntimePipeline capture(source);
            const auto started_at = Clock::now();
            const PipelineReport report = capture.run(source_stop);
            if (!report.error_message.empty()) std::cerr << "pb2 capture: " << report.error_message << '\n';
            result.state = report.error_message.empty() && source_stop.load() ? PB2_RECORD_COMPLETED : PB2_RECORD_INTERRUPTED;
            result.frames = report.error_message.empty() ? report.frames_written : committed.load();
            result.dropped = static_cast<std::uint32_t>(std::min<std::uint64_t>(UINT32_MAX, report.dropped_frames));
            result.gap_samples = report.source_gap_samples;
            result.pru_stop_failed = report.pru_stop_failed;
            result.recording_ms = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started_at).count();
            if ((!report.error_message.empty() && !recover_samples(dir, result)) ||
                !save_state(dir, result) || !publish_metadata(dir, result)) result.status = PB2_FS_IO;
            return result;
        });
    };

    const auto on_frame = [&](const pb2_frame_header_t& hdr, const std::uint8_t* payload) {
        if (link_boot != hdr.boot_epoch) {
            fs.reset_link(++generation);
            fs_sequence.reset();
            fs_request.clear();
            fs_response.clear();
            fs_reply_pending = false;
            clear_link();
            link_boot = hdr.boot_epoch;
        }
        if (hdr.msg_type == PB2_MSG_FILE_REQUEST) {
            auto status = PB2_FS_BUSY;
            if ((hdr.flags & PB2_FILE_FLAG_PEER_EPOCH) && hdr.session_epoch != active_boot_epoch_) {
                status = PB2_FS_INVAL;
            } else if (fs_sequence && hdr.sequence == *fs_sequence) {
                if (fs_request.size() == hdr.payload_len &&
                    std::equal(fs_request.begin(), fs_request.end(), payload)) {
                    fs_reply_pending = true;
                    return;
                }
                status = PB2_FS_INVAL;
            } else if (fs_sequence && hdr.sequence - *fs_sequence > INT32_MAX) {
                status = PB2_FS_INVAL;
            } else if (!poweroff && (!fs_reply_pending || !fs_response.empty()) &&
                       hdr.payload_len >= PB2_FS_HEADER_BYTES &&
                       fs.submit(hdr.sequence, generation, payload, hdr.payload_len)) {
                fs_request.assign(payload, payload + hdr.payload_len);
                fs_sequence = hdr.sequence;
                fs_response.clear();
                fs_reply_pending = true;
                return;
            }
            std::uint8_t reply[PB2_FS_HEADER_BYTES]{};
            pb2_storage_put_u32(reply, hdr.sequence);
            pb2_storage_put_u32(reply + 4, status);
            uart.enqueue_frame(new_reply(PB2_MSG_FILE_RESPONSE, sizeof(reply)), reply);
            return;
        }
        if (hdr.msg_type == PB2_MSG_SHUTDOWN_REQUEST) {
            if (!poweroff && hdr.payload_len == 0U && link_boot != 0U && active_session_epoch_ == hdr.session_epoch) {
                poweroff = hdr;
                source_stop.store(true);
            }
            return;
        }
        const bool start = hdr.msg_type == PB2_MSG_START_ACQUISITION;
        const bool stop = hdr.msg_type == PB2_MSG_STOP_ACQUISITION;
        const bool query = hdr.msg_type == PB2_MSG_RECORD_QUERY;
        if (!start && !stop && !query) {
            handle_uart_rx_frame(uart, hdr, payload, old_control_stop);
            return;
        }
        const std::size_t prefix = start ? static_cast<std::size_t>(PB2_RECORD_START_BYTES) : 0U;
        std::string path;
        if ((!query || hdr.payload_len != 0U) &&
            (hdr.payload_len <= prefix || !extract_path(payload + prefix, hdr.payload_len - prefix, path))) {
            fail_to(hdr, PB2_FS_INVAL);
            return;
        }
        if (start && poweroff) {
            fail_to(hdr, PB2_FS_BUSY);
            return;
        }
        if (pending) {
            if (!path.empty() && path != pending->path) {
                fail_to(hdr, PB2_FS_BUSY);
                return;
            }
            if (start && !same_start(payload, *pending)) {
                fail_to(hdr, PB2_FS_INVAL);
                return;
            }
            if (stop) {
                record_stop_requested = true;
                source_stop.store(true);
            }
            if (stop || !acquisition_started.load()) defer(hdr);
            else {
                auto current = *pending;
                current.frames = committed.load();
                reply_to(hdr, current);
            }
            return;
        }
        if (!last.path.empty() && (path.empty() || path == last.path)) {
            /* A completed session may have been deleted over VFS and its ID
             * reused. The terminal outcome belongs to the on-disk session. */
            const auto current = get_record(fs, cfg_.storage_root, last.path);
            if (current.status == PB2_FS_NOENT) {
                last = {};
            } else if (current.status == PB2_FS_OK) {
                last = current;
            } else {
                reply_to(hdr, current);
                return;
            }
        }
        if (path.empty() || path == last.path) {
            if (!start || last.state != PB2_RECORD_IDLE) {
                if (start && !same_start(payload, last)) fail_to(hdr, PB2_FS_INVAL);
                else {
                    auto result = last;
                    if (result.state == PB2_RECORD_IDLE) result.rate = preview_rate;
                    reply_to(hdr, result);
                }
                return;
            }
        }
        if (!start) {
            reply_to(hdr, get_record(fs, cfg_.storage_root, path));
            return;
        }
        Record wanted{};
        wanted.path = path;
        wanted.state = PB2_RECORD_ACTIVE;
        wanted.rate = start_rate(payload);
        wanted.oversampling = pb2_storage_get_u32(payload + 4);
        wanted.full_scale_mv = start_scale(payload);
        if (wanted.rate == 0U || wanted.rate > 200000U ||
            (wanted.oversampling > 64U ||
             (wanted.oversampling != 0U && (wanted.oversampling & (wanted.oversampling - 1U)) != 0U)) ||
            (wanted.full_scale_mv != 5000U && wanted.full_scale_mv != 10000U)) {
            fail_to(hdr, PB2_FS_INVAL);
            return;
        }
        const auto reserve = fs.reserve_recording(path, kFinalizeReserve);
        if (reserve != PB2_FS_OK) {
            fail_to(hdr, reserve);
            return;
        }
        const auto dir = session_dir(cfg_.storage_root, path);
        Record previous = read_state(dir, path);
        if (previous.status != PB2_FS_NOENT) {
            fs.unprotect_recording();
            if (previous.status == PB2_FS_OK) previous = get_record(fs, cfg_.storage_root, path);
            if (previous.status == PB2_FS_OK && !same_start(payload, previous)) previous.status = PB2_FS_INVAL;
            reply_to(hdr, previous);
            return;
        }
        if (!fs.has_recording_space(kFinalizeReserve)) {
            fs.unprotect_recording();
            fail_to(hdr, PB2_FS_NOSPC);
            return;
        }
        struct stat st{};
        const int existing = ::lstat((dir + "/samples.bin").c_str(), &st);
        if (existing == 0 || errno != ENOENT) {
            fs.unprotect_recording();
            fail_to(hdr, existing == 0 ? PB2_FS_EXIST : PB2_FS_IO);
            return;
        }
        pending = wanted;
        record_stop_requested = false;
        acquisition_started.store(false);
        defer(hdr);
        source_stop.store(true);
    };

    auto flush_waiters = [&](const Record& snapshot, bool terminal) {
        for (auto it = waiters.begin(); it != waiters.end();) {
            if (!terminal && it->msg_type == PB2_MSG_STOP_ACQUISITION) {
                ++it;
                continue;
            }
            if (!reply_to(*it, snapshot)) break;
            it = waiters.erase(it);
        }
    };

    while (!stop_requested.load() || pending || preview_source.valid()) {
        if (stop_requested.load()) source_stop.store(true);
        if (preview_source.valid() && preview_source.wait_for(0s) == std::future_status::ready) {
            const auto report = preview_source.get();
            pru_stop_failed = report.pru_stop_failed;
            retry_preview = Clock::now() + 1s;
            if (!report.error_message.empty() && !pending && !poweroff) {
                std::cerr << "pb2 preview: " << report.error_message << '\n';
            }
        }
        if (pending && !recorder.valid() && !preview_source.valid()) {
            if (poweroff || stop_requested.load()) {
                last = *pending;
                last.state = PB2_RECORD_INTERRUPTED;
                last.status = PB2_FS_IO;
                pending.reset();
                fs.unprotect_recording();
            } else {
                begin_recording(*pending);
                if (record_stop_requested) source_stop.store(true);
            }
        }
        if (recorder.valid() && recorder.wait_for(0s) == std::future_status::ready) {
            last = recorder.get();
            pru_stop_failed = last.pru_stop_failed;
            pending.reset();
            fs.unprotect_recording();
        }
        if (!pending && !waiters.empty()) flush_waiters(last, true);
        if (pending && acquisition_started.load()) {
            auto current = *pending;
            current.frames = committed.load();
            flush_waiters(current, false);
        }
        if (poweroff && !pending && !preview_source.valid()) break;
        if (!pending && !preview_source.valid() && !stop_requested.load() && Clock::now() >= retry_preview) {
            source_stop.store(false);
            cfg_.sample_rate_hz = preview_rate;
            reset_dsp_windows();
            auto source = source_configuration();
            preview_source = std::async(std::launch::async, [source, &source_stop] {
                return RuntimePipeline(source).run(source_stop);
            });
        }

        if (!uart.is_open() && Clock::now() >= retry_link) {
            const bool opened = cfg_.uart_fd >= 0 ? uart.attach_fd(cfg_.uart_fd, false) :
                                                  uart.open_device(cfg_.uart_device, cfg_.uart_baud);
            retry_link = Clock::now() + 250ms;
            if (opened) clear_link();
        }
        if (uart.is_open()) {
            if (!uart.poll_once(2, on_frame)) {
                uart.close_device();
                clear_link();
                continue;
            }
            {
                std::lock_guard<std::mutex> guard(samples_mutex);
                batch.swap(samples);
            }
            if (!batch.empty()) {
                run_dsp_window(batch.data(), batch.size(), uart, dsp_report);
                maybe_send_uart_summary(uart, batch.data(), batch.size());
                batch.clear();
            }
            // Allow at most one bulk reply in the transmit queue. A partial frame must
            // finish before the next control/preview frame can be sent.
            if (fs_reply_pending && uart.pending_tx_frames() == 0U) {
                if (fs_response.empty()) fs.take_response(generation, fs_response);
                if (!fs_response.empty() && uart.enqueue_frame(new_reply(PB2_MSG_FILE_RESPONSE,
                        static_cast<std::uint16_t>(fs_response.size())), fs_response.data())) fs_reply_pending = false;
            }
        } else {
            std::this_thread::sleep_for(2ms);
        }
    }

    if (!fs.seal_and_sync()) return false;
    if (!poweroff) return true;
    if (!uart.is_open() || poweroff->boot_epoch != link_boot ||
        poweroff->session_epoch != active_session_epoch_ || last.status == PB2_FS_IO || pru_stop_failed ||
        cfg_.uart_device.compare(0, 5, "/dev/") != 0) return false;
    const auto safe_sequence = uart_seq_ + 1U;
    const std::string token = cfg_.uart_device + "\n" + cfg_.storage_root + "\n" +
                              std::to_string(cfg_.uart_baud) + " " + std::to_string(active_boot_epoch_) + " " +
                              std::to_string(active_session_epoch_) + " " + std::to_string(safe_sequence) + " " +
                              std::to_string(poweroff->sequence) + "\n";
    if (!atomic_write(kShutdownToken, token.data(), token.size())) return false;
    std::uint8_t ready[4];
    pb2_storage_put_u32(ready, poweroff->sequence);
    if (uart.enqueue_frame(new_reply(PB2_MSG_SHUTDOWN_READY, sizeof(ready)), ready) &&
        uart.drain_tx(500U) && request_poweroff()) return true;
    ::unlink(kShutdownToken);
    return false;
}

} // namespace pb2::runtime

bool pb2_run_shutdown_hook() {
    std::ifstream info(kShutdownToken);
    if (!info.is_open()) return true;
    std::string device, root;
    std::uint32_t baud, boot, session, sequence, request;
    if (!std::getline(info, device) || !std::getline(info, root) ||
        !(info >> baud >> boot >> session >> sequence >> request) ||
        device.compare(0, 5, "/dev/") != 0) return false;
    struct statvfs mount{};
    // systemd-shutdown executes the hook after unmounting/remounting filesystems.
    if (::statvfs(root.c_str(), &mount) != 0 || (mount.f_flag & ST_RDONLY) == 0) return false;
    UartTransport uart;
    if (!uart.open_device(device, baud)) return false;
    std::uint8_t data[4];
    pb2_storage_put_u32(data, request);
    const pb2_frame_header_t hdr{PB2_PROTO_VERSION, PB2_MSG_SHUTDOWN_SAFE, 0U,
                                 sequence, boot, session, sizeof(data)};
    return uart.enqueue_frame(hdr, data) && uart.drain_tx(500U);
}

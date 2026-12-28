#include "pb2/runtime/pipeline.hpp"
#include "pb2/diagnostics/runtime_info.hpp"
#include "pb2/storage/file_service.hpp"
#include "pb2_storage_wire.h"
#include "pb2/archive.hpp"
#include "pb2/cJSON.h"

#include <memory>
#include <charconv>
#include <cmath>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <cstdlib>
#include <fcntl.h>
#include <fstream>
#include <filesystem>
#include <future>
#include <iostream>
#include <mutex>
#include <optional>
#include <sstream>
#include <string_view>
#include <spawn.h>
#include <sys/file.h>
#include <poll.h>
#include <sys/inotify.h>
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
// The A1's module wiring grounds RANGE and OS2:OS0.
constexpr std::uint32_t kAdcFullScaleMv = 5000U;
constexpr std::uint32_t kAdcOversampling = 1U;
constexpr float kNominalScale = kAdcFullScaleMv * (1000.0F / 32768.0F);

struct Record {
    std::string path;
    pb2_record_state_t state = PB2_RECORD_IDLE;
    pb2_fs_status_t status = PB2_FS_OK;
    std::uint32_t rate = 0;
    std::uint32_t oversampling = 0;
    std::uint32_t full_scale_mv = 0;
    std::array<float, 4> scale_uv_per_lsb{kNominalScale, kNominalScale, kNominalScale, kNominalScale};
    std::array<float, 4> offset_uv{};
    std::uint32_t epoch = 0;
    std::uint64_t frames = 0;
    std::uint32_t dropped = 0;
    std::uint64_t recording_ms = 0;
    std::uint64_t gap_samples = 0;
    std::uint64_t missing_samples = 0;
    bool loss_total_known = false;
    std::uint64_t file_bytes = 0;  // Runtime only. Recovered records may lack this value.
    bool recovered = false;
    bool pru_stop_failed = false;
};

struct RecordLookup {
    Record record;
    bool reserved = false;
};

Record record_error(pb2_fs_status_t status) {
    Record error{};
    error.status = status;
    return error;
}

std::uint32_t normalize_oversampling(std::uint32_t value) {
    return value == 0U ? kAdcOversampling : value;
}

bool same_start(const Record& requested, const Record& saved) {
    return requested.rate == saved.rate && requested.full_scale_mv == saved.full_scale_mv &&
           requested.scale_uv_per_lsb == saved.scale_uv_per_lsb && requested.offset_uv == saved.offset_uv &&
           requested.oversampling == normalize_oversampling(saved.oversampling);
}

// GC01 uses the exact first 32 metadata bytes of GEOSEIS v2. Only the reader
// applies raw * scale + offset. Keep raw rail codes, live preview and ADC8 intact.
bool decode_coefficients(const std::uint8_t* bytes, Record& record) {
    static_assert(sizeof(float) == 4 && PB2_RECORD_CAL_BYTES == 4 + 8 * sizeof(float));
    const auto decode = [](const std::uint8_t* p) {
        const auto bits = pb2_storage_get_u32(p);
        float value;
        std::memcpy(&value, &bits, sizeof(value));
        return value;
    };
    for (std::size_t i = 0; i < record.scale_uv_per_lsb.size(); ++i) {
        const float scale = decode(bytes + 4 * i);
        const float offset = decode(bytes + 16 + 4 * i);
        // Broad wire sanity limits, not the ESP's narrower acceptance criteria.
        if (!std::isfinite(scale) || scale < 1.0F || scale > 1000.0F ||
            !std::isfinite(offset) || std::abs(offset) > kAdcFullScaleMv * 1000.0F) return false;
        record.scale_uv_per_lsb[i] = scale;
        record.offset_uv[i] = offset;
    }
    return true;
}

struct ScopedFd {
    int fd;
    bool close_checked() {
        const int owned = fd;
        fd = -1;
        return ::close(owned) == 0;
    }
    ~ScopedFd() { if (fd >= 0) ::close(fd); }
};

// udev may create /dev/serial/by-id itself on the first plug. Watch the
// nearest existing parent, then recheck the missing component to close
// the race between open and inotify_add_watch. Never wait on a dangling
// symlink or an existing but temporarily unusable port.
bool wait_for_missing_tty(const std::string& device, int stop_fd) {
    if (stop_fd < 0 || device.empty()) return false;
    struct stat st{};
    if (::lstat(device.c_str(), &st) == 0 || errno != ENOENT) return false;
    ScopedFd changes{::inotify_init1(IN_NONBLOCK | IN_CLOEXEC)};
    if (changes.fd < 0) return false;
    std::filesystem::path missing(device);
    while (missing.has_parent_path() && missing != missing.parent_path()) {
        auto parent = missing.parent_path();
        if (::inotify_add_watch(changes.fd, parent.c_str(),
                                IN_ONLYDIR | IN_CREATE | IN_MOVED_TO | IN_MOVE_SELF | IN_DELETE_SELF) >= 0) {
            if (::lstat(missing.c_str(), &st) == 0) return true;
            if (errno != ENOENT) return false;
            pollfd events[] = {{changes.fd, POLLIN, 0}, {stop_fd, POLLIN, 0}};
            // Periodic fallback for missed events, mounts and queue overflow.
            return ::poll(events, 2, 5000) >= 0;
        }
        if (errno != ENOENT) return false;
        missing = std::move(parent);
    }
    return false;
}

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

// The archive worker never traverses paths supplied as filenames by the peer.
// Pin every directory and publish in the same directory as the opened recording.
bool run_archive(const std::string& root, const std::string& path, std::uint64_t attempt,
                 std::atomic<unsigned>* progress) {
    const auto split = path.find("/sessions/");
    constexpr std::size_t offset = sizeof("/geolocator/objects/") - 1;
    const auto object = path.substr(offset, split - offset);
    const auto session = path.substr(split + 10);
    const auto suffix = std::to_string(attempt);
    constexpr int directory = O_DIRECTORY | O_RDONLY | O_NOFOLLOW | O_CLOEXEC;
    ScopedFd base{::open(root.c_str(), directory)};
    ScopedFd objects{::openat(base.fd, "objects", directory)};
    ScopedFd obj{::openat(objects.fd, object.c_str(), directory)};
    ScopedFd sessions{::openat(obj.fd, "sessions", directory)};
    ScopedFd dir{::openat(sessions.fd, session.c_str(), directory)};
    if (dir.fd < 0) return false;
    constexpr int reading = O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK;
    const auto input_name = "archive_input_" + suffix + ".json";
    ScopedFd input{::openat(dir.fd, input_name.c_str(), reading)};
    ScopedFd samples{::openat(dir.fd, "samples.bin", reading)};
    struct stat st{};
    if (::fstat(samples.fd, &st) || !S_ISREG(st.st_mode) || ::fstat(input.fd, &st) ||
        !S_ISREG(st.st_mode) || st.st_size <= 0 || st.st_size > 16384) return false;
    std::string bytes(static_cast<std::size_t>(st.st_size), 0);
    if (::read(input.fd, bytes.data(), bytes.size()) != st.st_size ||
        bytes.find(char(0)) != std::string::npos) return false;
    using Json = std::unique_ptr<cJSON, decltype(&cJSON_Delete)>;
    using Text = std::unique_ptr<char, decltype(&cJSON_free)>;
    Json request(cJSON_ParseWithOpts(bytes.c_str(), nullptr, true), cJSON_Delete);
    const auto field = [&](const char* key) { return cJSON_GetObjectItemCaseSensitive(request.get(), key); };
    const auto text = [&](const char* key) -> std::string {
        const char* value = cJSON_GetStringValue(field(key));
        return value ? value : "";
    };
    if (text("object_id") != object || text("session_id") != session || text("attempt") != suffix ||
        !cJSON_IsObject(field("geometry")) || !cJSON_IsObject(field("config"))) return false;
    const auto count = text("samples_written");
    std::uint64_t written = 0;
    const auto parsed = std::from_chars(count.data(), count.data()+count.size(), written);
    const double rate = cJSON_GetNumberValue(field("sample_rate_hz"));
    const double horizontal = cJSON_GetNumberValue(field("search_horizontal_m"));
    const double below = cJSON_GetNumberValue(field("search_below_m"));
    if (!written || parsed.ec != std::errc{} || parsed.ptr != count.data()+count.size() ||
        !(rate >= 1 && rate <= 200000 && std::floor(rate) == rate) ||
        !std::isfinite(horizontal) || horizontal < 0 || !std::isfinite(below) || below < 0) return false;
    Text geometry(cJSON_PrintUnformatted(field("geometry")), cJSON_free);
    Text config(cJSON_PrintUnformatted(field("config")), cJSON_free);
    std::string result;
    if (!geometry || !config || !pb2::calculate_archive(samples.fd, object, session, geometry.get(),
        config.get(), attempt, horizontal, below, static_cast<std::uint32_t>(rate), written, result, obj.fd, dir.fd,
        [](std::uint32_t value, void* ctx) {
            static_cast<std::atomic<unsigned>*>(ctx)->store(value);
        }, progress)) return false;
    Json output(cJSON_ParseWithOpts(result.c_str(), nullptr, true), cJSON_Delete);
    if (!output || !cJSON_AddStringToObject(output.get(), "object_id", object.c_str()) ||
        !cJSON_AddStringToObject(output.get(), "session_id", session.c_str()) ||
        !cJSON_AddStringToObject(output.get(), "attempt", suffix.c_str())) return false;
    Text serialized(cJSON_PrintUnformatted(output.get()), cJSON_free);
    if (!serialized || std::strlen(serialized.get()) > 192U * 1024U) return false;
    // An ESP deadline removes the request. Do not publish a late completion
    // into a replaced session or an attempt that lost its input lease.
    struct stat current{};
    if (::fstatat(dir.fd, input_name.c_str(), &current, AT_SYMLINK_NOFOLLOW) ||
        current.st_ino != st.st_ino || current.st_dev != st.st_dev) return false;
    const auto temporary = ".pb2-record.archive-" + suffix;
    const auto final = "archive_result_" + suffix + ".json";
    ScopedFd file{::openat(dir.fd, temporary.c_str(), O_WRONLY | O_NOFOLLOW | O_CLOEXEC | O_CREAT | O_EXCL, 0600)};
    if (file.fd < 0) return false;
    const bool ok = write_exact(file.fd, serialized.get(), std::strlen(serialized.get())) &&
        ::fsync(file.fd) == 0 && file.close_checked() &&
        ::renameat(dir.fd, temporary.c_str(), dir.fd, final.c_str()) == 0 &&
        ::fsync(dir.fd) == 0;
    if (!ok) ::unlinkat(dir.fd, temporary.c_str(), 0);
    return ok;
}

bool atomic_write(const std::string& path, const void* data, std::size_t size,
                  const std::string& temporary) {
    ScopedFd parent{::open(path.substr(0, path.rfind('/')).c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC)};
    ScopedFd file{::open(temporary.c_str(), O_NOFOLLOW | O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600)};
    if (parent.fd < 0 || file.fd < 0 || !write_exact(file.fd, data, size) ||
        ::fsync(file.fd) != 0 || !file.close_checked() ||
        ::rename(temporary.c_str(), path.c_str()) != 0 ||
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
    ScopedFd fd{::open((dir + kState).c_str(), O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC)};
    if (fd.fd < 0) {
        record.status = errno == ENOENT ? PB2_FS_NOENT : PB2_FS_IO;
        return record;
    }
    struct stat info{};
    if (::fstat(fd.fd, &info) != 0 || !S_ISREG(info.st_mode)) {
        record.status = PB2_FS_IO;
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
bool publish_metadata(const std::string& dir, const Record& record, bool check_only = false) {
    const auto path = dir + "/session.json";
    ScopedFd file{::open(path.c_str(), O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC)};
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
    bool seen_stop_stage = false;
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
                if (check_only && (key == "status" || key == "stop_stage" || key == "samples_written")) {
                    const auto last = old.find_last_not_of(" \r\n\t", end - 1U);
                    if (old.compare(first, last - first + 1U, edit.second) != 0) return false;
                }
                updated.append(old, copied, first - copied);
                updated += edit.second;
                copied = old.find_last_not_of(" \r\n\t", end - 1U) + 1U;
                seen_status = seen_status || key == "status";
                seen_stop_stage = seen_stop_stage || key == "stop_stage";
                break;
            }
        }
        at = old[end] == '}' ? end : whitespace(end + 1U);
    }
    if (!seen_status || at == std::string::npos || old[at] != '}' ||
        whitespace(at + 1U) != std::string::npos) return false;
    // Terminal publication only. Reconciliation of a PBR1 journal preserves the original
    // measured total; the journal alone cannot recover the missed-deadline counter.
    updated.append(old, copied, at - copied);
    if (record.loss_total_known && old.find("\"missing_samples\"") == std::string::npos) {
        updated += ",\"missing_samples\":" + std::to_string(record.missing_samples);
    }
    updated.append(old, at, std::string::npos);
    if (check_only) return seen_stop_stage;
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
    record.frames = result.valid_frames;
    record.gap_samples = result.gap_samples;
    record.file_bytes = result.valid_bytes;
    return true;
}

Record reconcile_record(const std::string& dir, Record record) {
    if (record.state == PB2_RECORD_ACTIVE) {
        record.state = PB2_RECORD_INTERRUPTED;
        record.recovered = true;
        if (!recover_samples(dir, record) || !save_state(dir, record)) record.status = PB2_FS_IO;
    } else if (record.state == PB2_RECORD_COMPLETED && record.frames == 0U) {
        record.state = PB2_RECORD_INTERRUPTED;
        if (!save_state(dir, record)) record.status = PB2_FS_IO;
    }
    if (record.state != PB2_RECORD_IDLE && record.status == PB2_FS_OK &&
        !publish_metadata(dir, record)) record.status = PB2_FS_IO;
    return record;
}

Record get_record(FileService& fs, const std::string& root, const std::string& path) {
    const auto reserve = fs.reserve_recording(path);
    if (reserve != PB2_FS_OK) return record_error(reserve);
    const auto dir = session_dir(root, path);
    const auto record = reconcile_record(dir, read_state(dir, path));
    fs.unprotect_recording();
    return record;
}

Record read_latest_marker(const std::string& root) {
    ScopedFd fd{::open((root + kLatest).c_str(), O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC)};
    if (fd.fd < 0) return {errno == ENOENT ? Record{} : record_error(PB2_FS_IO)};
    struct stat info{};
    if (::fstat(fd.fd, &info) != 0 || !S_ISREG(info.st_mode)) return {record_error(PB2_FS_IO)};
    char marker[128U];
    ssize_t size;
    do {
        size = ::read(fd.fd, marker, sizeof(marker));
    } while (size < 0 && errno == EINTR);
    if (size < 2 || size == static_cast<ssize_t>(sizeof(marker)) || marker[size - 1] != '\n') {
        return {record_error(PB2_FS_IO)};
    }
    const std::string path(marker, static_cast<std::size_t>(size - 1));
    if (!valid_path(path)) return {record_error(PB2_FS_IO)};
    Record marker_record;
    marker_record.path = path;
    return marker_record;
}

RecordLookup recover_latest_record(FileService& fs, const std::string& root) {
    const auto marker = read_latest_marker(root);
    if (marker.path.empty()) return {marker};
    const auto& path = marker.path;
    auto result = get_record(fs, root, path);
    if (result.status == PB2_FS_NOENT) return {};
    if (result.path.empty()) result.path = path;
    return {result};
}

// PBR1 predates per-channel calibration. A replay after STOP or restart must
// agree with the recording, without carrying its coefficients to new sessions.
pb2_fs_status_t read_recorded_coefficients(const std::string& dir, Record& record) {
    ScopedFd file{::open((dir + "/samples.bin").c_str(), O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC)};
    if (file.fd < 0) return errno == ENOENT ? PB2_FS_NOENT : PB2_FS_IO;
    struct stat info{};
    if (::fstat(file.fd, &info) != 0 || !S_ISREG(info.st_mode)) return PB2_FS_IO;
    std::uint8_t header[pb2::storage::kGeoseisBaseHeaderBytes + 32];
    ssize_t count;
    do {
        count = ::read(file.fd, header, sizeof(header));
    } while (count < 0 && errno == EINTR);
    return (count == static_cast<ssize_t>(sizeof(header)) &&
            !std::memcmp(header, "GEOSEIS1", 8) && pb2_storage_get_u32(header + 8) == (4U << 16 | 2U) &&
            decode_coefficients(header + pb2::storage::kGeoseisBaseHeaderBytes, record))
               ? PB2_FS_OK
               : PB2_FS_IO;
}

RecordLookup prepare_record(FileService& fs, const std::string& root, const Record& wanted) {
    const auto reserve = fs.reserve_recording(wanted.path, kFinalizeReserve);
    if (reserve != PB2_FS_OK) return {record_error(reserve)};
    const auto dir = session_dir(root, wanted.path);
    auto previous = read_state(dir, wanted.path);
    if (previous.status != PB2_FS_NOENT) {
        previous = reconcile_record(dir, std::move(previous));
        if (previous.status == PB2_FS_OK) {
            const auto coeff_status = read_recorded_coefficients(dir, previous);
            if (coeff_status == PB2_FS_IO || (coeff_status == PB2_FS_NOENT && previous.frames != 0U)) {
                previous.status = PB2_FS_IO;
            }
        }
        if (previous.status == PB2_FS_OK && !same_start(wanted, previous)) previous.status = PB2_FS_INVAL;
    } else if (!fs.has_recording_space(kFinalizeReserve)) {
        previous = record_error(PB2_FS_NOSPC);
    } else {
        struct stat st{};
        const int existing = ::lstat((dir + "/samples.bin").c_str(), &st);
        if (existing != 0 && errno == ENOENT) return {wanted, true};
        previous = record_error(existing == 0 ? PB2_FS_EXIST : PB2_FS_IO);
    }
    fs.unprotect_recording();
    return {previous};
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
    pb2_storage_put_u32(data.data() + PB2_RECORD_RESULT_EPOCH_OFFSET, record.epoch);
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

// The installer holds the existing exclusive recorder lock across this check and
// installation. Never run recovery here: it can convert ACTIVE to INTERRUPTED.
bool pb2_check_recordings_for_maintenance(const std::string& root) {
    namespace fs = std::filesystem;
    const auto marker = read_latest_marker(root);
    if (marker.status != PB2_FS_OK) return false;
    bool found_latest = marker.path.empty();
    const auto exists = [](const fs::path& path) {
        return fs::exists(fs::symlink_status(path));
    };
    try {
        if (exists(root + std::string(kLatest) + ".tmp")) return false;
        const fs::path objects = fs::path(root) / "objects";
        if (!exists(objects)) return found_latest;
        if (!fs::is_directory(fs::symlink_status(objects))) return false;
        for (const auto& object : fs::directory_iterator(objects)) {
            if (fs::is_symlink(object.symlink_status())) return false;
            if (!object.is_directory()) continue;
            const auto sessions = object.path() / "sessions";
            if (!exists(sessions)) continue;
            if (!fs::is_directory(fs::symlink_status(sessions))) return false;
            for (const auto& session : fs::directory_iterator(sessions)) {
                if (fs::is_symlink(session.symlink_status())) return false;
                if (!session.is_directory()) continue;
                const auto dir = session.path().string();
                const auto path = std::string(kMount) + dir.substr(root.size());
                if (exists(dir + kState + ".tmp") || exists(dir + "/.pb2-record.metadata")) return false;
                const auto record = read_state(dir, path);
                if (record.status == PB2_FS_NOENT && path != marker.path) continue;
                if (record.status != PB2_FS_OK || record.state == PB2_RECORD_ACTIVE ||
                    (record.state == PB2_RECORD_COMPLETED && record.frames == 0U) ||
                    !publish_metadata(dir, record, true)) {
                    std::cerr << "Unsafe or unfinished PBR1 record: " << path << '\n';
                    return false;
                }
                if (path == marker.path) found_latest = true;
            }
        }
    } catch (const fs::filesystem_error& error) {
        std::cerr << error.what() << '\n';
        return false;
    }
    return found_latest;
}

std::string pb2::acquisition::AdcTrace::summary() const {
    if (!count) return {};
    std::ostringstream out;
    out << "ADC8 v=" << PB2_PRU_TRACE_VERSION << " first=" << first << " last=" << last
        << " n=" << count << " gaps=" << gaps << " frst_bad=" << bad_first
        << " ab_bad=" << bad_pair << " map_bad=" << bad_map << " span=";
    for (unsigned i = 0; i < 8; ++i) {
        if (i) out << ',';
        out << high[i] - low[i];
    }
    out << " ab_mask=" << unsigned(mismatch_mask) << " us=" << first_us << ',' << last_us;
    const auto field = [&](const char* name, const auto& values) {
        out << ' ' << name << '=';
        for (unsigned i = 0; i < 8; ++i) {
            if (i) out << ',';
            out << values[i];
        }
    };
    field("A12345678", latest);
    field("lo", low);
    field("hi", high);
    field("lo_at", low_index);
    field("hi_at", high_index);
    return out.str();
}

namespace pb2::runtime {

std::string AdcDiagnostics::summary() const {
    if (!count) return {};
    std::ostringstream out;
    out << " adc_n=" << count << " raw1256=";
    for (std::size_t i = 0; i < raw.size(); ++i) {
        if (i) out << ',';
        out << raw[i];
    }
    for (unsigned i : {0U, 2U}) {
        const auto j = i + 1;
        const bool flat = minimum[i] == maximum[i] && minimum[j] == maximum[j];
        const char* state = count < 2 ? "short" : !flat ? "vary" :
            raw[i] == -1 && raw[j] == -1 ? "FFFF" :
            raw[i] == 0 && raw[j] == 0 ? "0000" : "flat";
        out << (i ? " DOUTB=" : " DOUTA=") << state;
    }
    out << " span1256=";
    for (std::size_t i = 0; i < raw.size(); ++i) {
        if (i) out << ',';
        out << maximum[i] - minimum[i];
    }
    if (requested && !probes) out << " probe128=unavailable";
    if (requested && probes) {
        out << " probe128=" << sequence / 2 << " frst_mask=" << first_mask;
        for (std::size_t i = 0; i < words.size(); ++i) {
            if (i == 0) out << " A12345678=";
            else if (i == 8) out << " B56781234=";
            else out << ',';
            out << words[i];
        }
        out << " probe_n=" << probes << " frst_bad=" << bad_first
            << " Bspan12=" << b_max[0] - b_min[0] << ',' << b_max[1] - b_min[1];
    }
    return out.str();
}


bool RuntimePipeline::run_storage_service(const std::atomic<bool>& stop_requested, int stop_fd) {
    if (cfg_.storage_root.empty() || (cfg_.uart_device.empty() && cfg_.uart_fd < 0)) {
        std::cerr << "pb2 storage service requires --storage-root and --uart\n";
        return false;
    }
    FileService fs(cfg_.storage_root, cfg_.record_reserve_bytes);
    if (!fs.valid()) return false;
    ScopedFd lock{::open((cfg_.storage_root + "/.pb2-record.lock").c_str(),
                         O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600)};
    if (lock.fd < 0 || ::flock(lock.fd, LOCK_EX | LOCK_NB) != 0) return false;
    // The service loop alone owns the shared cpufreq policy. Never switch from
    // an acquisition worker, a DSP callback or a signal handler.
    std::optional<bool> cpu_busy;
    const auto set_busy = [&](bool busy) {
        if (!cfg_.set_cpu_busy || cpu_busy == busy) return true;
        if (!cfg_.set_cpu_busy(busy)) {
            std::cerr << "PB2 CPU governor transition failed: "
                      << (busy ? "ondemand" : "powersave") << '\n';
            cpu_busy.reset();
            return false;
        }
        cpu_busy = busy;
        return true;
    };
    bool boot_complete = cfg_.cpu_ready_marker.empty();
    auto next_idle_check = Clock::time_point::min();
    (void)set_busy(true);
    std::cerr << "PB2 storage worker ready\n";

    Record last;
    UartTransport uart;
    const char* runtime_env = std::getenv("RUNTIME_DIRECTORY");
    const std::string runtime_dir = runtime_env && runtime_env[0] == '/' ? runtime_env : "";
    const std::string verify_request = runtime_dir + "/storage-verify.request";
    const std::string verify_reply = runtime_dir + "/storage-verify.reply";
    std::string info_nonce;
    std::string published_nonce;
    std::optional<std::uint32_t> info_reply_sequence;
    const auto clear_storage_verification = [&] {
        info_reply_sequence.reset();
        info_nonce.clear();
        if (!published_nonce.empty()) {
            ::unlink(verify_reply.c_str());
            published_nonce.clear();
        }
    };
    const auto requested_nonce = [&]() -> std::string {
        if (runtime_dir.empty()) return {};
        std::ifstream challenge(verify_request);
        std::string nonce;
        pid_t expected_pid = 0;
        if (!(challenge >> nonce >> expected_pid) || expected_pid != ::getpid() ||
            nonce.size() != 36U || nonce.find_first_not_of("0123456789abcdef-") != std::string::npos) {
            return {};
        }
        return nonce;
    };
    std::atomic<bool> source_stop{false};
    std::atomic<std::uint64_t> committed{0};
    std::atomic<std::uint64_t> record_bytes{0};
    std::atomic<bool> capture_finished{false};
    std::atomic<bool> old_control_stop{false};
    std::future<PipelineReport> preview_source;
    std::future<Record> recorder;
    // Must outlive the future even on early shutdown.
    std::atomic<unsigned> archive_progress{0};
    std::future<bool> archive;
    std::uint64_t archive_attempt = 0;
    std::uint32_t archive_boot = 0;
    std::string archive_path;
    unsigned archive_status = PB2_ARCHIVE_FAILED;
    std::future<RecordLookup> lookup = std::async(std::launch::async, [&] {
        return recover_latest_record(fs, cfg_.storage_root);
    });
    std::optional<Record> pending;
    std::optional<Record> lookup_reply;
    std::string lookup_path;
    bool lookup_is_latest = true;
    std::optional<pb2_frame_header_t> poweroff;
    bool record_stop_requested = false;
    bool localization_opened = false;
    bool pru_stop_failed = false;
    std::deque<pb2_frame_header_t> waiters;
    std::mutex samples_mutex;
    std::mutex capture_mutex;
    PipelineReport capture_report;
    std::deque<acquisition::AdcTrace> trace_windows;
    std::uint64_t trace_dropped = 0;
    const auto keep_trace = [&](const acquisition::AdcTrace& trace) {
        if (!trace.count) return;
        if (trace_windows.size() == 4U) {
            trace_windows.pop_front();
            ++trace_dropped;
        }
        trace_windows.push_back(trace);
    };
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
    auto preview_delay = 1s;
    std::string preview_fault;
    const std::uint32_t preview_rate = cfg_.sample_rate_hz;
    bool diagnostics_enabled = false;
    bool esp_hello_seen = false;
    const char* diagnostic_event = nullptr;
    std::optional<PipelineReport> terminal_capture;
    auto next_diagnostic = Clock::now();
    diagnostics::CpuTicks cpu_ticks;
    std::uint64_t sd_errors = 0;
    auto recording_started = Clock::now();
    std::uint32_t recording_epoch = active_boot_epoch_;
    const auto next_recording_epoch = [&] {
        if (++recording_epoch < 2U) recording_epoch = 2U;
        return recording_epoch;
    };

    auto new_reply = [&](std::uint8_t type, std::uint16_t size) {
        const std::uint8_t flags = type == PB2_MSG_FILE_RESPONSE
            ? PB2_FILE_FLAG_PEER_EPOCH | PB2_FILE_FLAG_RECEIPT_ONLY : 0U;
        return pb2_frame_header_t{PB2_PROTO_VERSION, type, flags, uart_seq_++,
                                  active_boot_epoch_, active_session_epoch_, size};
    };
    auto reply_to = [&](const pb2_frame_header_t& hdr, const Record& record) {
        return queue_record_result(uart, new_reply(PB2_MSG_RECORD_RESULT, 0), hdr.sequence, record);
    };
    auto fail_to = [&](const pb2_frame_header_t& hdr, pb2_fs_status_t status) {
        reply_to(hdr, record_error(status));
    };
    auto defer = [&](const pb2_frame_header_t& hdr) {
        if (waiters.size() < 8U) waiters.push_back(hdr);
        else fail_to(hdr, PB2_FS_BUSY);
    };
    const auto invalidate_localization = [&] {
        active_geometry_ = {};
        reset_dsp_windows();
    };
    const auto can_localize = [&] {
        return pending && committed.load(std::memory_order_acquire) != 0U &&
               !capture_finished.load() && !record_stop_requested && !poweroff;
    };
    auto clear_link = [&](bool discard_trace = true) {
        clear_storage_verification();
        esp_hello_seen = false;
        // The stop flag is shared with the recorder. Never stop a recording on HUP.
        if (preview_source.valid()) source_stop.store(true);
        waiters.clear();
        pending_preview_frames_.clear();
        preview_sample_accum_ = 0;
        diagnostics_enabled = false;
        if (discard_trace) {
            std::lock_guard<std::mutex> guard(capture_mutex);
            trace_windows.clear();
        }
        invalidate_localization();
    };
    std::atomic<std::uint64_t> preview_dropped{0};
    auto keep_samples = [&](const std::vector<acquisition::SampleFrame>& incoming, bool live) {
        // Preview can wait for the vector swap. A high-rate recording must
        // never block its PRU consumer on the display.
        std::unique_lock<std::mutex> guard(samples_mutex, std::defer_lock);
        if (live) guard.lock();
        else (void)guard.try_lock();
        if (!guard.owns_lock()) {
            preview_dropped.fetch_add(incoming.size(), std::memory_order_relaxed);
            return;
        }
        constexpr std::size_t limit = 4096U;
        auto first = incoming.begin() + static_cast<std::ptrdiff_t>(incoming.size() > limit ? incoming.size() - limit : 0U);
        if (first != incoming.begin()) preview_dropped.fetch_add(first - incoming.begin(), std::memory_order_relaxed);
        if (samples.size() + static_cast<std::size_t>(incoming.end() - first) > limit) {
            preview_dropped.fetch_add(samples.size(), std::memory_order_relaxed);
            samples.clear();
        }
        samples.insert(samples.end(), first, incoming.end());
    };
    auto source_configuration = [&](bool live) {
        PipelineConfig source = cfg_;
        source.max_frames = 0U;
        source.uart_device.clear();
        source.uart_fd = -1;
        source.record_base_path.clear();
        source.record_preview = [&, live](const auto& frames) { keep_samples(frames, live); };
        source.capture_progress = [&](const PipelineReport& report) {
            std::lock_guard<std::mutex> guard(capture_mutex);
            capture_report = report;
            keep_trace(report.adc.trace);
        };
        return source;
    };
    // A partial 500 Hz preview block must not be relabelled as recording data
    // (or vice versa), even if two sessions happen to have adjacent indices.
    const auto reset_preview_source = [&] {
        pending_preview_frames_.clear();
        preview_sample_accum_ = 0;
        pending_preview_gap_before_ = false;
        std::lock_guard<std::mutex> guard(samples_mutex);
        samples.clear();
    };
    auto begin_recording = [&](const Record& wanted) {
        source_stop.store(record_stop_requested);
        committed.store(0U);
        record_bytes.store(0U);
        capture_finished.store(false);
        recording_started = Clock::now();
        cfg_.sample_rate_hz = wanted.rate;
        dsp_report = {};
        reset_preview_source();
        preview_dropped.store(0, std::memory_order_relaxed);
        capture_report = {};
        reset_dsp_windows();
        auto source = source_configuration(false);
        recorder = std::async(std::launch::async, [&, source, wanted]() mutable {
            Record result = wanted;
            const std::string dir = session_dir(cfg_.storage_root, wanted.path);
            source.record_base_path = dir + "/samples.bin";
            source.record_metadata.input_range_v = static_cast<float>(wanted.full_scale_mv) / 1000.0F;
            source.record_metadata.scale_uv_per_lsb = wanted.scale_uv_per_lsb;
            source.record_metadata.offset_uv = wanted.offset_uv;
            source.record_metadata.oversampling_ratio = wanted.oversampling;
            source.record_reserve_bytes += kFinalizeReserve;
            source.durable_recording = true;
            source.allow_overwrite = false;
            source.enable_chunking = false;
            source.committed_frames = &committed;
            source.record_bytes = &record_bytes;
            const std::string marker = wanted.path + "\n";
            if (!atomic_write(cfg_.storage_root + kLatest, marker.data(), marker.size()) || !save_state(dir, wanted)) {
                result.status = PB2_FS_IO;
                result.state = PB2_RECORD_INTERRUPTED;
                return result;
            }
            if (source_stop.load()) {
                result.state = PB2_RECORD_INTERRUPTED;
                if (!save_state(dir, result) || !publish_metadata(dir, result)) result.status = PB2_FS_IO;
                return result;
            }
            RuntimePipeline capture(source);
            const auto started_at = Clock::now();
            const PipelineReport report = capture.run(source_stop);
            source.capture_progress(report);
            capture_finished.store(true);
            fs.stop_live_localization();
            if (!report.error_message.empty()) std::cerr << "pb2 capture: " << report.error_message << '\n';
            result.state = report.error_message.empty() && source_stop.load() && report.frames_written > 0U ?
                PB2_RECORD_COMPLETED : PB2_RECORD_INTERRUPTED;
            result.frames = report.error_message.empty() ? report.frames_written : committed.load();
            result.dropped = static_cast<std::uint32_t>(std::min<std::uint64_t>(UINT32_MAX, report.dropped_frames));
            result.gap_samples = report.source_gap_samples;
            // Disjoint loss stages include the leading/trailing samples. Index gaps overlap
            // these counters, so they are diagnostics only, never another term in the sum.
            result.missing_samples = report.dropped_frames + report.pru_missed_deadlines;
            result.loss_total_known = result.state == PB2_RECORD_COMPLETED &&
                                      result.missing_samples >= result.gap_samples;
            if (report.error_message.empty()) result.file_bytes = record_bytes.load();
            result.pru_stop_failed = report.pru_stop_failed;
            result.recording_ms = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started_at).count();
            if ((!report.error_message.empty() && !recover_samples(dir, result)) ||
                !save_state(dir, result) || !publish_metadata(dir, result)) result.status = PB2_FS_IO;
            // Recovery can salvage frames, but cannot certify the failed write.
            if (report.writer_error) result.status = PB2_FS_IO;
            return result;
        });
    };

    const auto on_frame = [&](const pb2_frame_header_t& hdr, const std::uint8_t* payload) {
        if (hdr.msg_type == PB2_MSG_GEOMETRY_UPDATE) {
            // A stale or corrupt update must not clear the verified USB link, FS, or DSP state.
            if (!esp_hello_seen || hdr.boot_epoch != link_boot) return;
            const auto previous = active_session_epoch_;
            if (can_localize()) {
                if (!pending->epoch || hdr.session_epoch != pending->epoch) return;
            } else {
                // STOP can finish before the controller sends its explicit clear.
                pb2_geometry_update_t msg{};
                if (hdr.session_epoch != previous ||
                    pb2_decode_geometry_update(payload, hdr.payload_len, &msg) != PB2_PROTO_OK || msg.valid) return;
            }
            handle_uart_rx_frame(uart, hdr, payload, old_control_stop, hdr.session_epoch);
            if (active_session_epoch_ != previous) clear_storage_verification();
            return;
        }
        // A delayed archive frame is never a link-opening handshake.
        if ((hdr.msg_type == PB2_MSG_ARCHIVE_SUBMIT || hdr.msg_type == PB2_MSG_ARCHIVE_POLL) &&
            (!esp_hello_seen || !link_boot || hdr.boot_epoch != link_boot ||
             hdr.session_epoch != active_session_epoch_)) return;
        if (link_boot != hdr.boot_epoch) {
            esp_hello_seen = false;
            fs.reset_link(++generation);
            fs_sequence.reset();
            fs_request.clear();
            fs_response.clear();
            fs_reply_pending = false;
            // A first HELLO enables the peer's diagnostics. Only a change
            // from a known peer invalidates windows collected on this link.
            clear_link(link_boot != 0U);
            link_boot = hdr.boot_epoch;
        }
        if (hdr.msg_type == PB2_MSG_HELLO &&
            hdr.session_epoch != 0U && hdr.session_epoch != active_session_epoch_) {
            clear_storage_verification();
        }
        if (hdr.msg_type == PB2_MSG_HELLO) {
            pb2_hello_payload_t hello{};
            if (pb2_decode_hello(payload, hdr.payload_len, &hello) == PB2_PROTO_OK && hello.node_role == 1U) {
                if (!esp_hello_seen) {
                    std::cerr << "ESP32 USB peer connected\n";
                    // Recording may have continued while the tty was absent.
                    // Only samples collected for this link may enter its preview.
                    reset_preview_source();
                    esp_hello_seen = true;
                    retry_preview = Clock::now();
                    preview_delay = 1s;
                }
                if ((hello.features_mask & PB2_FEATURE_STORAGE_DIAGNOSTICS) != 0U) {
                    if (!diagnostics_enabled) next_diagnostic = Clock::now();
                    diagnostics_enabled = true;
                }
            }
        }
        if (hdr.msg_type == PB2_MSG_ACK && info_reply_sequence && esp_hello_seen && !poweroff &&
            hdr.boot_epoch == link_boot && hdr.session_epoch == active_session_epoch_) {
            pb2_ack_payload_t ack{};
            if (pb2_decode_ack(payload, hdr.payload_len, &ack) == PB2_PROTO_OK &&
                ack.acked_msg_type == PB2_MSG_FILE_RESPONSE && ack.status_code == 0U &&
                ack.acked_sequence == *info_reply_sequence && info_nonce == requested_nonce()) {
                struct stat tty{};
                if (::fstat(uart.fd(), &tty) == 0 && S_ISCHR(tty.st_mode)) {
                    const std::string proof = info_nonce + " " + std::to_string(::getpid()) + " " +
                        std::to_string(uart.fd()) + " " + std::to_string(tty.st_dev) + ":" +
                        std::to_string(tty.st_ino) + ":" + std::to_string(tty.st_rdev) + "\n";
                    if (atomic_write(verify_reply, proof.data(), proof.size())) published_nonce = info_nonce;
                }
                info_reply_sequence.reset();
            }
        }
        if (hdr.msg_type == PB2_MSG_FILE_REQUEST) {
            const bool receipt_only = (hdr.flags & PB2_FILE_FLAG_RECEIPT_ONLY) != 0U;
            const bool bound = (hdr.flags & PB2_FILE_FLAG_PEER_EPOCH) != 0U;
            auto status = PB2_FS_BUSY;
            if ((receipt_only && !bound) || (bound && hdr.session_epoch != active_boot_epoch_)) {
                status = PB2_FS_INVAL;
            } else if (fs_sequence && hdr.sequence == *fs_sequence) {
                if (fs_request.size() == hdr.payload_len &&
                    std::equal(fs_request.begin(), fs_request.end(), payload)) {
                    fs_reply_pending = true;
                    return;
                }
                status = PB2_FS_INVAL;
            } else if (receipt_only) {
                status = PB2_FS_UNKNOWN_OUTCOME;
            } else if (fs_sequence && hdr.sequence - *fs_sequence > INT32_MAX) {
                status = PB2_FS_INVAL;
            } else if (!poweroff && (!fs_reply_pending || !fs_response.empty()) &&
                       hdr.payload_len >= PB2_FS_HEADER_BYTES &&
                       fs.submit(hdr.sequence, generation, payload, hdr.payload_len)) {
                info_reply_sequence.reset();
                info_nonce.clear();
                if (esp_hello_seen && active_session_epoch_ != 0U && payload[0] == PB2_FS_INFO &&
                    hdr.payload_len == PB2_FS_HEADER_BYTES) {
                    info_nonce = requested_nonce();
                    if (info_nonce == published_nonce) info_nonce.clear();
                }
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
                (void)set_busy(true);
                poweroff = hdr;
                clear_storage_verification();
                fs.stop_live_localization();
                source_stop.store(true);
            }
            return;
        }
        if (hdr.msg_type == PB2_MSG_ARCHIVE_SUBMIT || hdr.msg_type == PB2_MSG_ARCHIVE_POLL) {
            std::string path;
            const auto attempt = hdr.payload_len >= 8U ? pb2_storage_get_u64(payload) : 0ULL;
            unsigned status = PB2_ARCHIVE_FAILED;
            if (attempt && extract_path(payload + 8, hdr.payload_len - 8, path)) {
                if (archive_attempt == attempt && archive_path == path && archive_boot == link_boot) {
                    status = archive_status;
                } else if (hdr.msg_type == PB2_MSG_ARCHIVE_SUBMIT) {
                    if (poweroff || stop_requested.load() || pending || lookup.valid() || archive.valid()) {
                        status = PB2_ARCHIVE_BUSY;
                    } else if (!set_busy(true)) {
                        status = PB2_ARCHIVE_FAILED;
                    } else {
                        archive_path = path;
                        archive_attempt = attempt;
                        archive_boot = link_boot;
                        try {
                            archive_progress.store(5);
                            archive = std::async(std::launch::async, run_archive, cfg_.storage_root, path, attempt,
                                                 &archive_progress);
                            status = PB2_ARCHIVE_RUNNING;
                        } catch (const std::exception&) {
                            status = PB2_ARCHIVE_FAILED;
                        }
                        archive_status = status;
                    }
                }
            }
            std::uint8_t reply[PB2_ARCHIVE_STATUS_BYTES]{};
            pb2_storage_put_u32(reply, hdr.sequence);
            pb2_storage_put_u32(reply + 4, status);
            pb2_storage_put_u64(reply + 8, attempt);
            auto header = new_reply(PB2_MSG_ARCHIVE_STATUS, sizeof(reply));
            if (status == PB2_ARCHIVE_RUNNING) header.flags = static_cast<std::uint8_t>(archive_progress.load());
            if (status == PB2_ARCHIVE_DONE) header.flags = 90;
            uart.enqueue_frame(header, reply);
            return;
        }
        const bool start = hdr.msg_type == PB2_MSG_START_ACQUISITION;
        const bool stop = hdr.msg_type == PB2_MSG_STOP_ACQUISITION;
        const bool query = hdr.msg_type == PB2_MSG_RECORD_QUERY;
        if (!start && !stop && !query) {
            handle_uart_rx_frame(uart, hdr, payload, old_control_stop);
            return;
        }
        Record wanted{};
        std::size_t prefix = start ? static_cast<std::size_t>(PB2_RECORD_START_BYTES) : 0U;
        // Legacy START has an absolute path immediately after the fixed fields.
        if (start && hdr.payload_len > prefix && payload[prefix] != '/') {
            if (cfg_.profile != acquisition::AdcWiringProfile::SerialDualDout ||
                hdr.payload_len <= prefix + PB2_RECORD_CAL_BYTES ||
                std::memcmp(payload + prefix, PB2_RECORD_CAL_MAGIC, 4) ||
                !decode_coefficients(payload + prefix + 4, wanted)) {
                fail_to(hdr, PB2_FS_INVAL);
                return;
            }
            prefix += PB2_RECORD_CAL_BYTES;
        }
        std::string path;
        if ((!query || hdr.payload_len != 0U) &&
            (hdr.payload_len <= prefix || !extract_path(payload + prefix, hdr.payload_len - prefix, path))) {
            fail_to(hdr, PB2_FS_INVAL);
            return;
        }
        if (start && (poweroff || archive.valid())) {
            fail_to(hdr, PB2_FS_BUSY);
            return;
        }
        if (start) {
            wanted.path = path;
            wanted.state = PB2_RECORD_ACTIVE;
            wanted.rate = pb2_storage_get_u32(payload);
            if (wanted.rate == 0U) wanted.rate = preview_rate;
            wanted.oversampling = normalize_oversampling(pb2_storage_get_u32(payload + 4));
            wanted.full_scale_mv = pb2_storage_get_u32(payload + 8);
            if (wanted.full_scale_mv == 0U) wanted.full_scale_mv = kAdcFullScaleMv;
            const auto max_rate = cfg_.profile == acquisition::AdcWiringProfile::SerialDualDout ? 200000U : 80000U;
            if (wanted.rate < 500U || wanted.rate > max_rate ||
                wanted.oversampling != kAdcOversampling || wanted.full_scale_mv != kAdcFullScaleMv) {
                fail_to(hdr, PB2_FS_INVAL);
                return;
            }
        }
        if (pending) {
            if (!path.empty() && path != pending->path) {
                fail_to(hdr, PB2_FS_BUSY);
                return;
            }
            if (start && !same_start(wanted, *pending)) {
                fail_to(hdr, PB2_FS_INVAL);
                return;
            }
            if (stop) {
                fs.stop_live_localization();
                record_stop_requested = true;
                source_stop.store(true);
            }
            if (!can_localize()) defer(hdr);
            else {
                auto current = *pending;
                current.frames = committed.load();
                reply_to(hdr, current);
            }
            return;
        }
        const bool latest_query = path.empty();
        if (lookup.valid() || !waiters.empty()) {
            if (!start && lookup.valid() && ((latest_query && lookup_is_latest) ||
                                             (!latest_query && !lookup_is_latest && path == lookup_path))) {
                defer(hdr);
            } else {
                fail_to(hdr, PB2_FS_BUSY);
            }
            return;
        }
        if (latest_query && last.path.empty()) {
            auto result = last;
            if (result.status == PB2_FS_OK) result.rate = preview_rate;
            reply_to(hdr, result);
            return;
        }
        if (start && (stop_requested.load() || !set_busy(true))) {
            fail_to(hdr, PB2_FS_IO);
            return;
        }
        lookup_is_latest = latest_query;
        lookup_path = latest_query ? last.path : path;
        lookup_reply.reset();
        defer(hdr);
        if (start) {
            pending = wanted;
            terminal_capture.reset();
            record_stop_requested = false;
            committed.store(0U);
            record_bytes.store(0U);
            lookup = std::async(std::launch::async, [&, wanted] {
                return prepare_record(fs, cfg_.storage_root, wanted);
            });
        } else {
            lookup = std::async(std::launch::async, [&, target = lookup_path] {
                return RecordLookup{get_record(fs, cfg_.storage_root, target)};
            });
        }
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

    const auto send_diagnostic = [&](Clock::time_point now) {
        PipelineReport capture;
        {
            std::lock_guard<std::mutex> guard(capture_mutex);
            capture = terminal_capture ? *terminal_capture : capture_report;
        }
        const auto& transport = uart.stats();
        const auto& record = pending ? *pending : last;
        const auto written = pending ? committed.load() : record.frames;
        const auto bytes = pending ? record_bytes.load() : record.file_bytes;
        const auto duration = pending ? static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(now - recording_started).count()) : record.recording_ms;
        const auto dropped = pending ? capture.dropped_frames : record.dropped;
        const auto& loc = dsp_report.last_localization;
        std::ostringstream out;
        out << (diagnostic_event ? diagnostic_event : "SUMMARY") << " pb2_crc=" << transport.crc_errors
            << " pb2_rx=" << transport.frames_rx << " pb2_tx_drop=" << transport.tx_queue_drops
            << " pru=";
        if (capture.pru_abi == 0U) out << "unavailable";
        else out << static_cast<unsigned>(capture.pru_state);
        out << " abi=" << capture.pru_abi << " rate_hz=" << capture.pru_rate_hz
            << " adc_frames=" << capture.pru_total_frames + capture.pru_ring_overflow_dropped
            << " read_frames=" << capture.frames_acquired
            << " pru_flags=" << capture.pru_error_flags << " adc_errors=" << capture.pru_adc_dropped
            << " missed=" << capture.pru_missed_deadlines << " overrun=" << capture.pru_ring_overflow_dropped
            << " writer_drop=" << capture.writer_queue_dropped << " record_epoch=" << record.epoch
            << " record=" << (pending && (record_stop_requested || capture_finished.load()) ? "stopping" :
                              pending && written == 0U ? "starting" : std::to_string(record.state))
            << " written=" << written << " dropped=" << dropped << " file_bytes=";
        if (bytes == 0U) out << "na write_Bps=na";
        else out << bytes << " write_Bps=" << (duration ? std::to_string(bytes * 1000U / duration) : "na");
        out << " sd_errors=" << sd_errors << " record_status=" << record.status
            << " source_error=" << !capture.error_message.empty()
            << " dsp=" << (!cfg_.enable_dsp ? "off" : can_localize() ? "active" : "idle")
            << " dsp_preview_dropped=" << preview_dropped.load(std::memory_order_relaxed)
            << " dsp_resets=" << dsp_reset_count()
            << " dsp_channel_triggers=" << dsp_report.dsp_triggers << " loc_count=" << dsp_report.dsp_localizations
            << " geom=" << (active_geometry_.valid ? active_geometry_.geometry_revision : 0U)
            << " geom_src=" << unsigned(active_geometry_.geometry_source);
        if (active_geometry_.valid) {
            out << " speed_mps=" << active_geometry_.propagation_speed_mps << " map=";
            for (const auto id : active_geometry_.channel_to_sensor) out << unsigned(id);
            out << " sensors_m=";
            const char* separator = "";
            for (const auto& pos : active_geometry_.sensor_positions_m) {
                out << separator << pos[0] << ',' << pos[1] << ',' << pos[2];
                separator = "/";
            }
        }
        if (loc.valid) {
            out << " loc_geom=" << loc.geometry_revision << " xyz_m=" << loc.source_x_m << ','
                << loc.source_y_m << ',' << loc.source_z_m << " rms_us=" << loc.rms_residual_us;
        }
        out << ' ' << diagnostics::linux_load_summary(cpu_ticks);
        std::string line = out.str();
        const auto adc = capture.adc.summary();
        if (line.size() + adc.size() <= PB2_PROTO_MAX_PAYLOAD) line += adc;
        if (line.size() > PB2_PROTO_MAX_PAYLOAD) return;
        auto hdr = new_reply(PB2_MSG_STORAGE_STATUS, static_cast<std::uint16_t>(line.size()));
        hdr.flags = PB2_STORAGE_DIAGNOSTICS_V1;
        if (uart.enqueue_frame(hdr, reinterpret_cast<const std::uint8_t*>(line.data()))) {
            diagnostic_event = nullptr;
            terminal_capture.reset();
            next_diagnostic = now + 5s;
        }
    };

    while (!stop_requested.load() || pending || lookup.valid() || preview_source.valid() || archive.valid()) {
        if (archive.valid() && archive.wait_for(0s) == std::future_status::ready) {
            try {
                archive_status = archive.get() ? PB2_ARCHIVE_DONE : PB2_ARCHIVE_FAILED;
            } catch (const std::exception&) {
                archive_status = PB2_ARCHIVE_FAILED;
            }
        }
        if (stop_requested.load()) source_stop.store(true);
        if (lookup.valid() && lookup.wait_for(0s) == std::future_status::ready) {
            auto result = lookup.get();
            if (result.reserved) {
                pending->epoch = next_recording_epoch();
                localization_opened = false;
                if (record_stop_requested || poweroff) fs.stop_live_localization();
                source_stop.store(true);
            } else {
                if (pending && result.record.status != PB2_FS_OK) {
                    diagnostic_event = "ERROR";
                    if (result.record.status == PB2_FS_IO || result.record.status == PB2_FS_NOSPC) ++sd_errors;
                }
                if (lookup_is_latest || (!last.path.empty() && lookup_path == last.path)) {
                    if (result.record.status == PB2_FS_OK || (lookup_is_latest && lookup_path.empty())) {
                        last = result.record;
                    }
                    else if (result.record.status == PB2_FS_NOENT) last = {};
                }
                if (lookup_is_latest && result.record.status == PB2_FS_NOENT) result.record = {};
                if (result.record.status == PB2_FS_OK && result.record.state == PB2_RECORD_IDLE) {
                    result.record.rate = preview_rate;
                }
                lookup_reply = std::move(result.record);
                pending.reset();
            }
            lookup_path.clear();
        }
        if (preview_source.valid() && preview_source.wait_for(0s) == std::future_status::ready) {
            const auto report = preview_source.get();
            capture_report = report;
            keep_trace(report.adc.trace);
            pru_stop_failed = report.pru_stop_failed;
            if (!report.error_message.empty() && !pending && !poweroff && !source_stop.load()) {
                if (preview_fault != report.error_message) {
                    preview_fault = report.error_message;
                    std::cerr << "pb2 preview: " << preview_fault << '\n';
                }
                retry_preview = Clock::now() + preview_delay;
                preview_delay = std::min(30s, preview_delay * 2);
            }
        }
        if (pending && !lookup.valid() && !recorder.valid() && !preview_source.valid()) {
            if (poweroff || stop_requested.load()) {
                lookup_reply = record_error(PB2_FS_IO);
                pending.reset();
                fs.unprotect_recording();
            } else {
                begin_recording(*pending);
            }
        }
        if (recorder.valid() && recorder.wait_for(0s) == std::future_status::ready) {
            last = recorder.get();
            terminal_capture = capture_report;
            if (last.status == PB2_FS_IO) ++sd_errors;
            diagnostic_event = last.state == PB2_RECORD_COMPLETED && last.status == PB2_FS_OK ? "STOP" : "ERROR";
            pru_stop_failed = last.pru_stop_failed;
            lookup_reply.reset();
            pending.reset();
            fs.unprotect_recording();
        }
        // pending spans preparation, live localization, drain and final close.
        // An archive stays busy until get() consumes the completed result.
        if (cfg_.set_cpu_busy && !pending && !archive.valid() && !poweroff &&
            !stop_requested.load() && cpu_busy != false && Clock::now() >= next_idle_check) {
            if (!boot_complete) boot_complete = ::access(cfg_.cpu_ready_marker.c_str(), F_OK) == 0;
            if (!boot_complete || !set_busy(false)) next_idle_check = Clock::now() + 1s;
        }
        if (!pending && !lookup.valid() && !waiters.empty()) {
            flush_waiters(lookup_reply ? *lookup_reply : last, true);
        }
        if (can_localize()) {
            if (!localization_opened) {
                fs.start_live_localization();
                localization_opened = true;
                diagnostic_event = "START";
            }
            auto current = *pending;
            current.frames = committed.load();
            flush_waiters(current, false);
        }
        if (poweroff && !pending && !lookup.valid() && !preview_source.valid() && !archive.valid()) break;
        // The ESP bridge maintains the live scope history even with no web client.
        // Opening a tty alone is not demand. A verified peer stays live through silence.
        if (esp_hello_seen && uart.is_open() && !pending && !preview_source.valid() &&
            !poweroff && !stop_requested.load() && Clock::now() >= retry_preview) {
            source_stop.store(false);
            reset_preview_source();
            cfg_.sample_rate_hz = preview_rate;
            reset_dsp_windows();
            auto source = source_configuration(true);
            const char* probe = std::getenv("PB2_ADC_PROBE");
            source.preview_probe = !probe || std::strcmp(probe, "1") == 0;
            preview_source = std::async(std::launch::async, [source, &source_stop] {
                return RuntimePipeline(source).run(source_stop);
            });
        }

        if (!uart.is_open() && Clock::now() >= retry_link) {
            const bool opened = cfg_.uart_fd >= 0 ? uart.attach_fd(cfg_.uart_fd, false) :
                                                  uart.open_device(cfg_.uart_device, cfg_.uart_baud);
            retry_link = Clock::now() + 250ms;
            if (opened) {
                esp_hello_seen = false;
                clear_link();
                constexpr char announcement[] = PB2_STORAGE_LINK_OPEN;
                auto hdr = new_reply(PB2_MSG_STORAGE_STATUS, sizeof(announcement) - 1U);
                hdr.flags = PB2_STORAGE_DIAGNOSTICS_V1;
                hdr.session_epoch = 0U;
                uart.enqueue_frame(hdr, reinterpret_cast<const std::uint8_t*>(announcement));
            }
        }
        if (uart.is_open()) {
            int timeout_ms = 2;
            if (!pending && !preview_source.valid() && !lookup.valid() && !archive.valid() &&
                !fs_reply_pending && !poweroff && !(diagnostics_enabled && diagnostic_event)) {
                // RX and queued TX still wake poll immediately. Bound signal latency
                // by the existing reconnect period, including during PRU backoff.
                const auto now = Clock::now();
                auto deadline = now + 250ms;
                if (!pending_preview_frames_.empty()) deadline = std::min(deadline, preview_deadline_);
                if (esp_hello_seen) deadline = std::min(deadline, retry_preview);
                if (diagnostics_enabled) deadline = std::min(deadline, next_diagnostic);
                timeout_ms = std::max(0, static_cast<int>(
                    std::chrono::ceil<std::chrono::milliseconds>(deadline - now).count()));
            }
            if (!uart.poll_once(timeout_ms, on_frame)) {
                uart.close_device();
                clear_link();
                continue;
            }
            const bool localization_active = can_localize();
            if (!localization_active && active_geometry_.valid) invalidate_localization();
            {
                std::lock_guard<std::mutex> guard(samples_mutex);
                batch.swap(samples);
            }
            if (!batch.empty()) {
                if (preview_source.valid() && !preview_fault.empty() && !source_stop.load()) {
                    std::cerr << "pb2 preview: samples resumed\n";
                    preview_fault.clear();
                    preview_delay = 1s;
                }
                if (localization_active) run_dsp_window(batch.data(), batch.size(), uart, dsp_report);
                if (esp_hello_seen && !poweroff && !(preview_source.valid() && source_stop.load())) {
                    maybe_send_uart_summary(uart, batch.data(), batch.size(), preview_source.valid() && preview_rate == 500U);
                }
                batch.clear();
            } else if (esp_hello_seen && !poweroff) {
                flush_due_preview(uart);
            }
            // Allow at most one bulk reply in the transmit queue. A partial frame must
            // finish before the next control/preview frame can be sent.
            if (fs_reply_pending && uart.pending_tx_frames() == 0U) {
                if (fs_response.empty() && fs.take_response(generation, fs_response) &&
                    fs_response.size() >= PB2_FS_HEADER_BYTES) {
                    const auto status = pb2_storage_get_u32(fs_response.data() + 4);
                    if (status == PB2_FS_IO || status == PB2_FS_NOSPC) ++sd_errors;
                    if (status != PB2_FS_OK && !fs_request.empty() && fs_request[0] == PB2_FS_INFO) {
                        clear_storage_verification();
                    }
                }
                if (!fs_response.empty()) {
                    auto reply = new_reply(PB2_MSG_FILE_RESPONSE, static_cast<std::uint16_t>(fs_response.size()));
                    const bool verify_info = !info_nonce.empty() &&
                        fs_response.size() == PB2_FS_HEADER_BYTES + sizeof(std::uint64_t) &&
                        pb2_storage_get_u32(fs_response.data() + 4) == PB2_FS_OK;
                    if (verify_info) reply.flags |= PB2_FILE_FLAG_VERIFY_INFO;
                    if (uart.enqueue_frame(reply, fs_response.data())) {
                        if (verify_info) info_reply_sequence = reply.sequence;
                        fs_reply_pending = false;
                    }
                }
            }
            const auto now = Clock::now();
            if (diagnostics_enabled && !poweroff && uart.pending_tx_frames() == 0U &&
                (diagnostic_event || now >= next_diagnostic)) send_diagnostic(now);
            // Send separately from the five-second status to fit the wire limit.
            if (diagnostics_enabled && !poweroff && uart.pending_tx_frames() == 0U) {
                std::optional<acquisition::AdcTrace> trace;
                std::uint64_t dropped = 0;
                {
                    std::lock_guard<std::mutex> guard(capture_mutex);
                    if (!trace_windows.empty()) {
                        trace = trace_windows.front();
                        trace_windows.pop_front();
                        dropped = trace_dropped;
                    }
                }
                if (trace) {
                    const auto line = trace->summary() + " lost=" + std::to_string(dropped);
                    auto hdr = new_reply(PB2_MSG_STORAGE_STATUS, static_cast<std::uint16_t>(line.size()));
                    hdr.flags = PB2_STORAGE_DIAGNOSTICS_V1;
                    if (line.size() > PB2_PROTO_MAX_PAYLOAD ||
                        !uart.enqueue_frame(hdr, reinterpret_cast<const std::uint8_t*>(line.data()))) {
                        std::lock_guard<std::mutex> guard(capture_mutex);
                        ++trace_dropped;
                    }
                }
            }
        } else if (!pending && !lookup.valid() && !archive.valid() && !preview_source.valid()) {
            if (cfg_.uart_fd < 0 && !stop_requested.load() &&
                wait_for_missing_tty(cfg_.uart_device, stop_fd)) {
                retry_link = Clock::now();
            } else if (!stop_requested.load()) {
                std::this_thread::sleep_until(retry_link);
            }
        } else {
            std::this_thread::sleep_for(2ms);
        }
    }

    (void)set_busy(true);
    clear_storage_verification();
    const auto shutdown_failed = [&] {
        if (poweroff && uart.is_open() && poweroff->boot_epoch == link_boot &&
            poweroff->session_epoch == active_session_epoch_) {
            const pb2_error_payload_t error{poweroff->sequence, PB2_ERROR_SHUTDOWN_FAILED, 1U};
            std::uint8_t data[16];
            std::uint16_t size = 0;
            if (pb2_encode_error(&error, data, sizeof(data), &size) == PB2_PROTO_OK &&
                uart.enqueue_frame(new_reply(PB2_MSG_ERROR, size), data)) {
                (void)uart.drain_tx(500U);
            }
        }
        return false;
    };
    if (!fs.seal_and_sync()) return shutdown_failed();
    if (!poweroff) return true;
    if (!uart.is_open() || poweroff->boot_epoch != link_boot ||
        poweroff->session_epoch != active_session_epoch_ || last.status == PB2_FS_IO || pru_stop_failed ||
        cfg_.uart_device.compare(0, 5, "/dev/") != 0) return shutdown_failed();
    const auto safe_sequence = uart_seq_ + 1U;
    const std::string token = cfg_.uart_device + "\n" + cfg_.storage_root + "\n" +
                              std::to_string(cfg_.uart_baud) + " " + std::to_string(active_boot_epoch_) + " " +
                              std::to_string(active_session_epoch_) + " " + std::to_string(safe_sequence) + " " +
                              std::to_string(poweroff->sequence) + "\n";
    if (!atomic_write(kShutdownToken, token.data(), token.size())) return shutdown_failed();
    std::uint8_t ready[4];
    pb2_storage_put_u32(ready, poweroff->sequence);
    if (uart.enqueue_frame(new_reply(PB2_MSG_SHUTDOWN_READY, sizeof(ready)), ready) &&
        uart.drain_tx(500U) && request_poweroff()) return true;
    ::unlink(kShutdownToken);
    return shutdown_failed();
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

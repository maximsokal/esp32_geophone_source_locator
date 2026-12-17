#include "pb2/storage/file_service.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <condition_variable>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <iterator>
#include <limits>
#include <linux/openat2.h>
#include <map>
#include <mutex>
#include <optional>
#include <string_view>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <thread>
#include <unistd.h>
#include <utility>

namespace pb2::storage {
namespace {

constexpr std::string_view mount_directory = "/geolocator";
constexpr std::string_view private_prefix = ".pb2-record.";
constexpr std::size_t max_handles = 32;

pb2_fs_status_t wire_status(int error) {
    switch (error) {
    case ENOENT: return PB2_FS_NOENT;
    case EEXIST: return PB2_FS_EXIST;
    case ENOTDIR: return PB2_FS_NOTDIR;
    case EISDIR: return PB2_FS_ISDIR;
    case ENOSPC: case EDQUOT: return PB2_FS_NOSPC;
    case EBUSY: case EAGAIN: case EMFILE: return PB2_FS_BUSY;
    case EINVAL: case ENAMETOOLONG: return PB2_FS_INVAL;
    case EBADF: return PB2_FS_BADF;
    case EACCES: case EPERM: case EXDEV: case ELOOP: return PB2_FS_ACCES;
    case ENOTEMPTY: return PB2_FS_NOTEMPTY;
    case EOVERFLOW: case EFBIG: return PB2_FS_OVERFLOW;
    default: return PB2_FS_IO;
    }
}

class Descriptor {
public:
    explicit Descriptor(int fd = -1) : fd_(fd) {}
    ~Descriptor() { if (fd_ >= 0) (void)::close(fd_); }
    Descriptor(const Descriptor&) = delete;
    Descriptor& operator=(const Descriptor&) = delete;
    Descriptor(Descriptor&& other) noexcept : fd_(other.release()) {}
    Descriptor& operator=(Descriptor&& other) noexcept {
        if (fd_ >= 0) (void)::close(fd_);
        fd_ = other.release();
        return *this;
    }
    int get() const { return fd_; }
    int release() { return std::exchange(fd_, -1); }
    explicit operator bool() const { return fd_ >= 0; }
private:
    int fd_;
};

struct WirePath {
    std::string relative;
    bool virtual_root = false;
};

bool private_name(std::string_view name) {
    return name.substr(0, private_prefix.size()) == private_prefix;
}

bool parse_path(std::string_view path, WirePath& result) {
    if (path.empty() || path == "/") {
        result = {".", true};
        return true;
    }
    if (path.substr(0, mount_directory.size()) != mount_directory ||
        (path.size() > mount_directory.size() && path[mount_directory.size()] != '/')) {
        return false;
    }
    path.remove_prefix(mount_directory.size());
    if (!path.empty()) path.remove_prefix(1);
    for (auto remainder = path; !remainder.empty();) {
        const auto separator = remainder.find('/');
        const auto part = remainder.substr(0, separator);
        if (part.empty() || part == "." || part == ".." || private_name(part)) return false;
        if (separator == std::string_view::npos) break;
        remainder.remove_prefix(separator + 1);
    }
    if (!path.empty() && path.back() == '/') path.remove_suffix(1);
    result = {path.empty() ? "." : std::string(path), false};
    return true;
}

bool split_path(std::string_view& data, WirePath& path) {
    const auto terminator = data.find('\0');
    if (terminator == std::string_view::npos || !parse_path(data.substr(0, terminator), path)) return false;
    data.remove_prefix(terminator + 1);
    return true;
}

bool same_or_descendant(std::string_view path, std::string_view ancestor) {
    return path == ancestor || ancestor == "." ||
           (path.size() > ancestor.size() && path.substr(0, ancestor.size()) == ancestor &&
            path[ancestor.size()] == '/');
}

bool session_directory(std::string_view path) {
    constexpr std::string_view objects = "objects/";
    constexpr std::string_view sessions = "/sessions/";
    constexpr std::string_view id_chars = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-";
    const auto valid_id = [&](std::string_view id) {
        return !id.empty() && id.size() <= 15 && id.find_first_not_of(id_chars) == std::string_view::npos;
    };
    if (path.substr(0, objects.size()) != objects) return false;
    path.remove_prefix(objects.size());
    const auto separator = path.find(sessions);
    return separator != std::string_view::npos && valid_id(path.substr(0, separator)) &&
           valid_id(path.substr(separator + sessions.size()));
}

bool localization_run_filename(std::string_view name) {
    constexpr std::string_view individual = "localization_run_individual_";
    constexpr std::string_view joint = "localization_run_joint_";
    constexpr std::string_view suffix = ".json";
    if (name.substr(0, individual.size()) == individual) name.remove_prefix(individual.size());
    else if (name.substr(0, joint.size()) == joint) name.remove_prefix(joint.size());
    else return false;
    if (name.size() <= suffix.size() || name.substr(name.size() - suffix.size()) != suffix) return false;
    name.remove_suffix(suffix.size());
    const auto separator = name.rfind('_');
    if (separator == 0 || separator == std::string_view::npos || separator + 1 == name.size()) return false;
    return name.substr(0, separator).find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_") ==
               std::string_view::npos &&
           name.substr(separator + 1).find_first_not_of("0123456789") == std::string_view::npos;
}

Descriptor safe_open(int root, const std::string& relative, int flags, mode_t mode = 0) {
    struct open_how how {};
    how.flags = static_cast<std::uint64_t>(flags | O_CLOEXEC);
    how.mode = mode;
    how.resolve = RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS | RESOLVE_NO_MAGICLINKS | RESOLVE_NO_XDEV;
    return Descriptor(static_cast<int>(::syscall(SYS_openat2, root, relative.c_str(), &how, sizeof(how))));
}

struct Parent {
    Descriptor fd;
    std::string name;
};

Parent open_parent(int root, const std::string& relative) {
    const auto separator = relative.rfind('/');
    const auto parent = separator == std::string::npos ? "." : relative.substr(0, separator);
    return {safe_open(root, parent, O_RDONLY | O_DIRECTORY),
            separator == std::string::npos ? relative : relative.substr(separator + 1)};
}

// The export does not support special files or multiple links to a regular inode.
std::uint32_t file_type(const struct stat& st) {
    if (S_ISDIR(st.st_mode)) return PB2_FS_DIRECTORY;
    if (S_ISREG(st.st_mode) && st.st_nlink == 1) return PB2_FS_REGULAR;
    return 0;
}

bool directory_entry_allowed(const Parent& parent, bool may_be_missing, bool regular_only = false) {
    struct stat st {};
    if (::fstatat(parent.fd.get(), parent.name.c_str(), &st, AT_SYMLINK_NOFOLLOW) < 0) {
        return may_be_missing && errno == ENOENT;
    }
    const auto type = file_type(st);
    if (type == PB2_FS_REGULAR || (!regular_only && type == PB2_FS_DIRECTORY)) return true;
    errno = EACCES;
    return false;
}

// Leave ordinary entries to VFS recursion. Scan first so a failed rmdir on a
// nonempty directory cannot delete its recovery journal.
template<std::size_t N>
pb2_fs_status_t clear_private_children(Descriptor fd, const char* const (&names)[N], bool retain_lock = false) {
    if (!fd) return wire_status(errno);
    std::unique_ptr<DIR, int(*)(DIR*)> directory(::fdopendir(fd.get()), ::closedir);
    if (!directory) return wire_status(errno);
    const int dir_fd = fd.release();
    for (;;) {
        errno = 0;
        const auto* entry = ::readdir(directory.get());
        if (!entry) {
            if (errno != 0) return wire_status(errno);
            break;
        }
        const std::string_view name(entry->d_name);
        if (name == "." || name == "..") continue;
        if (!(retain_lock && name == ".pb2-record.lock") &&
            std::find(std::begin(names), std::end(names), name) == std::end(names)) return PB2_FS_NOTEMPTY;
        struct stat st {};
        if (::fstatat(dir_fd, entry->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0) return wire_status(errno);
        if (file_type(st) != PB2_FS_REGULAR) return PB2_FS_ACCES;
    }
    bool removed = false;
    for (const char* name : names) {
        if (::unlinkat(dir_fd, name, 0) == 0) removed = true;
        else if (errno != ENOENT) return wire_status(errno);
    }
    return !removed || ::fsync(dir_fd) == 0 ? PB2_FS_OK : wire_status(errno);
}

std::uint64_t multiply_saturating(std::uint64_t a, std::uint64_t b) {
    const auto max = std::numeric_limits<std::uint64_t>::max();
    return b != 0 && a > max / b ? max : a * b;
}

struct Reply {
    pb2_fs_status_t status = PB2_FS_OK;
    std::uint32_t handle = 0;
    std::uint64_t value = 0;
    std::vector<std::uint8_t> data;

    Reply() = default;
    explicit Reply(pb2_fs_status_t s) : status(s) {}
    Reply(std::uint32_t id, std::uint64_t v) : handle(id), value(v) {}

    std::vector<std::uint8_t> encode(std::uint32_t sequence) const {
        std::vector<std::uint8_t> payload(PB2_FS_HEADER_BYTES + data.size());
        pb2_storage_put_u32(payload.data(), sequence);
        pb2_storage_put_u32(payload.data() + 4, status);
        pb2_storage_put_u32(payload.data() + 8, handle);
        pb2_storage_put_u64(payload.data() + 12, value);
        std::copy(data.begin(), data.end(), payload.begin() + PB2_FS_HEADER_BYTES);
        return payload;
    }
};

Reply syscall_error() { return Reply(wire_status(errno)); }

struct OpenHandle {
    Descriptor file;
    std::unique_ptr<DIR, int(*)(DIR*)> directory{nullptr, ::closedir};
    WirePath path;
    bool yielded_virtual_entry = false;

    int fd() const { return directory ? ::dirfd(directory.get()) : file.get(); }
};

struct Request {
    std::uint32_t sequence;
    std::uint32_t generation;
    std::vector<std::uint8_t> payload;
};

} // namespace

class FileService::Impl {
public:
    explicit Impl(const std::string& root, std::uint64_t reserve)
        : root_(open_root(root)), reserve_(reserve), next_handle_(first_handle()), ready_(root_ && next_handle_ != 0) {
        if (ready_) worker_ = std::thread([this] { run(); });
    }

    ~Impl() { stop(); }
    bool valid() const { return ready_; }

    bool submit(std::uint32_t seq, std::uint32_t gen, const std::uint8_t* payload, std::size_t length) {
        if (!ready_ || !payload || length < PB2_FS_HEADER_BYTES || length > PB2_PROTO_MAX_PAYLOAD) return false;
        {
            std::lock_guard lock(mailbox_mutex_);
            if (sealed_ || gen != generation_ || working_ || pending_ || response_) return false;
            pending_.emplace(Request{seq, gen, {payload, payload + length}});
        }
        signal_.notify_one();
        return true;
    }

    bool take_response(std::uint32_t gen, std::vector<std::uint8_t>& output) {
        std::lock_guard lock(mailbox_mutex_);
        if (gen != generation_ || !response_) return false;
        output = std::move(*response_);
        response_.reset();
        return true;
    }

    void reset_link(std::uint32_t gen) {
        {
            std::lock_guard lock(mailbox_mutex_);
            generation_ = gen;
            ++link_revision_;
            pending_.reset();
            response_.reset();
        }
        signal_.notify_one();
    }

    pb2_fs_status_t reserve_recording(const std::string& wire, std::uint64_t allowance) {
        WirePath path;
        if (!parse_path(wire, path) || path.virtual_root || path.relative == ".") return PB2_FS_INVAL;
        std::unique_lock lock(policy_mutex_, std::try_to_lock);
        if (!lock || recording_protected_.load()) return PB2_FS_BUSY;
        const auto dir = safe_open(root_.get(), path.relative, O_RDONLY | O_DIRECTORY);
        if (!dir) return wire_status(errno);
        protected_path_ = std::move(path.relative);
        finalize_allowance_ = allowance;
        live_localization_state_.store(LiveLocalization::Awaiting);
        recording_protected_.store(true);
        return PB2_FS_OK;
    }

    void start_live_localization() noexcept {
        auto expected = LiveLocalization::Awaiting;
        (void)live_localization_state_.compare_exchange_strong(expected, LiveLocalization::Allowed);
    }

    void stop_live_localization() noexcept {
        live_localization_state_.store(LiveLocalization::Closed);
    }

    void unprotect_recording() {
        stop_live_localization();
        recording_protected_.store(false);
    }

    bool has_recording_space(std::uint64_t bytes) const {
        return has_space(bytes, 0);
    }

    bool seal_and_sync() {
        stop();
        return root_ && ::syncfs(root_.get()) == 0;
    }

private:
    static std::uint32_t first_handle() {
        // A daemon restart must not reuse the handle numbers a client still has.
        std::uint32_t seed;
        ssize_t received;
        do { received = ::getrandom(&seed, sizeof(seed), 0); } while (received < 0 && errno == EINTR);
        if (received != static_cast<ssize_t>(sizeof(seed))) return 0;
        return 1 + (seed & 0x7fffffffU);
    }

    static int open_root(const std::string& root) {
        if (root.empty() || root.front() != '/' || root.find_first_not_of('/') == std::string::npos) return -1;
        return ::open(root.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    }

    void stop() {
        {
            std::lock_guard lock(mailbox_mutex_);
            sealed_ = true;
        }
        signal_.notify_one();
        if (worker_.joinable()) worker_.join();
    }

    void run() {
        std::uint64_t handles_revision = 0;
        std::unique_lock lock(mailbox_mutex_);
        while (true) {
            signal_.wait(lock, [&] { return sealed_ || pending_ || handles_revision != link_revision_; });
            if (sealed_ && !pending_) break;
            if (handles_revision != link_revision_) {
                handles_revision = link_revision_;
                lock.unlock();
                handles_.clear();
                lock.lock();
                continue;
            }
            Request current = std::move(*pending_);
            pending_.reset();
            working_ = true;
            lock.unlock();
            auto response = execute(current.payload).encode(current.sequence);
            lock.lock();
            working_ = false;
            if (!sealed_ && handles_revision == link_revision_ && generation_ == current.generation) {
                response_ = std::move(response);
            }
        }
        lock.unlock();
        handles_.clear();
    }

    bool has_space(std::uint64_t bytes, std::uint64_t allowance) const {
        struct statvfs vfs {};
        if (::fstatvfs(root_.get(), &vfs) != 0) return false;
        const auto free = multiply_saturating(vfs.f_bavail, vfs.f_frsize);
        if (free < reserve_ || free - reserve_ < allowance) return false;
        const auto available = free - reserve_ - allowance;
        const auto block = static_cast<std::uint64_t>(vfs.f_frsize);
        return block != 0 && (bytes == 0 || 1 + (bytes - 1) / block <= available / block);
    }

    bool has_export_space(std::uint64_t bytes) const {
        return has_space(bytes, recording_protected_.load() ? finalize_allowance_ : 0);
    }

    bool protected_path(std::string_view path) const {
        return recording_protected_.load() &&
               (same_or_descendant(path, protected_path_) || same_or_descendant(protected_path_, path));
    }

    bool active_localization_path(std::string_view path) const {
        const auto parent_end = path.rfind('/');
        return parent_end != std::string_view::npos && path.substr(0, parent_end) == protected_path_ &&
               localization_run_filename(path.substr(parent_end + 1));
    }

    bool active_localization_sidecar(std::string_view path, std::string_view suffix) const {
        return path.size() > suffix.size() && path.substr(path.size() - suffix.size()) == suffix &&
               active_localization_path(path.substr(0, path.size() - suffix.size()));
    }

    static bool live_localization_path(std::string_view path) {
        const auto basename = path.substr(path.find_last_of('/') + 1);
        constexpr std::string_view current = "localization_run_individual_pb2_linux_tdoa_";
        constexpr std::string_view legacy = "localization_run_individual_pb2_pru1_tdoa_";
        const auto primary = is_temporary(path) ? basename.substr(0, basename.size() - 4) : basename;
        return (primary.substr(0, current.size()) == current || primary.substr(0, legacy.size()) == legacy) &&
               localization_run_filename(primary);
    }

    static bool is_temporary(std::string_view path) {
        return path.size() > 4 && path.substr(path.size() - 4) == ".tmp";
    }

    bool may_store_live_localization(std::string_view path) const {
        return live_localization_state_.load() == LiveLocalization::Allowed && recording_protected_.load() &&
               path.substr(0, path.find_last_of('/')) == protected_path_;
    }

    Reply register_handle(OpenHandle h) {
        if (handles_.size() >= max_handles || next_handle_ == 0) return Reply(PB2_FS_BUSY);
        const auto id = next_handle_++;
        handles_.emplace(id, std::move(h));
        return Reply(id, 0);
    }

    Reply export_info() const {
        struct statvfs vfs {};
        if (::fstatvfs(root_.get(), &vfs) != 0) return syscall_error();
        Reply reply(0, multiply_saturating(vfs.f_blocks, vfs.f_frsize));
        reply.data.resize(sizeof(std::uint64_t));
        pb2_storage_put_u64(reply.data.data(), multiply_saturating(vfs.f_bavail, vfs.f_frsize));
        return reply;
    }

    static Reply stat_reply(int fd) {
        struct stat st {};
        if (::fstat(fd, &st) != 0) return syscall_error();
        const auto type = file_type(st);
        if (type == 0) return Reply(PB2_FS_ACCES);
        Reply reply(type, type == PB2_FS_REGULAR ? static_cast<std::uint64_t>(st.st_size) : 0);
        reply.data.resize(sizeof(std::uint64_t));
        pb2_storage_put_u64(reply.data.data(), static_cast<std::uint64_t>(st.st_mtime));
        return reply;
    }

    Reply open_file(WirePath path, unsigned flags, std::uint32_t mode) {
        constexpr auto rw = PB2_FS_OPEN_READ | PB2_FS_OPEN_WRITE;
        constexpr auto mask = rw | PB2_FS_OPEN_CREATE | PB2_FS_OPEN_EXCL | PB2_FS_OPEN_TRUNC | PB2_FS_OPEN_APPEND;
        if ((flags & ~mask) != 0 || (flags & rw) == 0 ||
            ((flags & PB2_FS_OPEN_EXCL) && !(flags & PB2_FS_OPEN_CREATE))) return Reply(PB2_FS_INVAL);
        const bool write = (flags & PB2_FS_OPEN_WRITE) != 0;
        const bool create = (flags & PB2_FS_OPEN_CREATE) != 0;
        const bool truncate = (flags & PB2_FS_OPEN_TRUNC) != 0;
        if (!write && (truncate || (flags & PB2_FS_OPEN_APPEND))) return Reply(PB2_FS_INVAL);
        if (handles_.size() >= max_handles || next_handle_ == 0) return Reply(PB2_FS_BUSY);
        if ((write || create) && (path.virtual_root || path.relative == ".")) return Reply(PB2_FS_ISDIR);
        if ((write || create) && live_localization_path(path.relative) &&
            (!is_temporary(path.relative) || !may_store_live_localization(path.relative))) {
            return Reply(PB2_FS_BUSY);
        }
        if ((write || create) && protected_path(path.relative) && !active_localization_sidecar(path.relative, ".tmp")) {
            return Reply(PB2_FS_BUSY);
        }
        if (create && !has_export_space(1)) return Reply(PB2_FS_NOSPC);

        int native = O_NONBLOCK | O_NOCTTY;
        native |= write ? ((flags & PB2_FS_OPEN_READ) ? O_RDWR : O_WRONLY) : O_RDONLY;
        if (create) native |= O_CREAT;
        if (flags & PB2_FS_OPEN_EXCL) native |= O_EXCL;
        if (flags & PB2_FS_OPEN_APPEND) native |= O_APPEND;

        // Open without O_TRUNC so validation happens before a destructive change.
        const auto permissions = static_cast<mode_t>((mode == 0 ? 0640 : mode) & 0660U);
        OpenHandle handle;
        handle.path = std::move(path);
        handle.file = safe_open(root_.get(), handle.path.relative, native, create ? permissions : 0);
        if (!handle.file) return syscall_error();
        struct stat st {};
        if (::fstat(handle.fd(), &st) != 0) return syscall_error();
        if (file_type(st) == 0) return Reply(PB2_FS_ACCES);
        if (S_ISDIR(st.st_mode) && (write || create)) return Reply(PB2_FS_ISDIR);
        if (truncate && ::ftruncate(handle.fd(), 0) != 0) return syscall_error();
        if (create) {
            const auto parent = open_parent(root_.get(), handle.path.relative);
            if (!parent.fd || ::fsync(parent.fd.get()) != 0) return syscall_error();
        }
        return register_handle(std::move(handle));
    }

    Reply open_directory(WirePath path) {
        if (handles_.size() >= max_handles || next_handle_ == 0) return Reply(PB2_FS_BUSY);
        auto fd = safe_open(root_.get(), path.relative, O_RDONLY | O_DIRECTORY);
        if (!fd) return syscall_error();
        OpenHandle handle;
        handle.path = std::move(path);
        handle.directory.reset(::fdopendir(fd.get()));
        if (!handle.directory) return syscall_error();
        (void)fd.release();
        return register_handle(std::move(handle));
    }

    static Reply directory_next(OpenHandle& h) {
        if (!h.directory) return Reply(PB2_FS_BADF);
        Reply reply;
        if (h.path.virtual_root) {
            if (!h.yielded_virtual_entry) {
                reply.handle = PB2_FS_DIRECTORY;
                reply.data.assign(mount_directory.begin() + 1, mount_directory.end());
                reply.data.push_back(0);
                h.yielded_virtual_entry = true;
            }
            return reply;
        }
        for (;;) {
            errno = 0;
            const auto* entry = ::readdir(h.directory.get());
            if (!entry) return errno == 0 ? reply : syscall_error();
            const std::string_view name(entry->d_name);
            if (name == "." || name == ".." || private_name(name)) continue;
            struct stat st {};
            if (::fstatat(h.fd(), entry->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
                if (errno == ENOENT) continue;
                return syscall_error();
            }
            const auto type = file_type(st);
            if (type == 0) continue;
            reply.handle = type;
            reply.data.assign(name.begin(), name.end());
            reply.data.push_back(0);
            return reply;
        }
    }

    Reply mutate_path(pb2_fs_op_t op, const WirePath& path, const WirePath& target, std::uint32_t arg) {
        if (path.virtual_root ||
            (op == PB2_FS_RENAME && (target.virtual_root || target.relative == "."))) return Reply(PB2_FS_ACCES);
        bool active_localization_rename = false;
        bool restore_backup = false;
        if (protected_path(path.relative) || (op == PB2_FS_RENAME && protected_path(target.relative))) {
            const bool atomic_replace = op == PB2_FS_RENAME && path.relative == target.relative + ".tmp" &&
                                        active_localization_path(target.relative);
            restore_backup = op == PB2_FS_RENAME && path.relative == target.relative + ".bak" &&
                             active_localization_path(target.relative);
            const bool clean_temp = op == PB2_FS_UNLINK && active_localization_sidecar(path.relative, ".tmp");
            active_localization_rename = atomic_replace || restore_backup;
            if (!active_localization_rename && !clean_temp) return Reply(PB2_FS_BUSY);
        }
        if (path.relative == ".") {
            if (op == PB2_FS_MKDIR) return Reply(PB2_FS_EXIST);
            if (op != PB2_FS_RMDIR) return Reply(PB2_FS_ACCES);
            // Keep the Linux export directory and daemon lock in place. The
            // ESP erases its logical /geolocator tree and recreates it here.
            static constexpr const char* crumbs[]{".pb2-record.latest", ".pb2-record.latest.tmp"};
            return Reply(clear_private_children(safe_open(root_.get(), ".", O_RDONLY | O_DIRECTORY), crumbs, true));
        }
        const auto parent = open_parent(root_.get(), path.relative);
        if (!parent.fd || !directory_entry_allowed(parent, op == PB2_FS_MKDIR, active_localization_rename)) {
            return syscall_error();
        }
        if (op == PB2_FS_RENAME) {
            const auto dest = open_parent(root_.get(), target.relative);
            if (!dest.fd || !directory_entry_allowed(dest, true, active_localization_rename)) return syscall_error();
            const bool live_rename = live_localization_path(target.relative) && !restore_backup;
            if (live_rename && (path.relative != target.relative + ".tmp" ||
                                !may_store_live_localization(target.relative))) return Reply(PB2_FS_BUSY);
            const auto status = restore_backup || live_rename
                ? ::renameat2(parent.fd.get(), parent.name.c_str(), dest.fd.get(), dest.name.c_str(), RENAME_NOREPLACE)
                : ::renameat(parent.fd.get(), parent.name.c_str(), dest.fd.get(), dest.name.c_str());
            if (status != 0) {
                return syscall_error();
            }
            for (auto& item : handles_) {
                auto& handle_path = item.second.path.relative;
                if (same_or_descendant(handle_path, path.relative)) {
                    handle_path = target.relative + handle_path.substr(path.relative.size());
                }
            }
            if (::fsync(dest.fd.get()) != 0) return syscall_error();
        } else if (op == PB2_FS_MKDIR) {
            if (!has_export_space(1)) return Reply(PB2_FS_NOSPC);
            const auto mode = static_cast<mode_t>((arg == 0 ? 0750 : arg) & 0770U);
            if (::mkdirat(parent.fd.get(), parent.name.c_str(), mode) != 0) return syscall_error();
        } else {
            if (op == PB2_FS_RMDIR && session_directory(path.relative)) {
                static constexpr const char* crumbs[]{".pb2-record.state", ".pb2-record.state.tmp", ".pb2-record.metadata"};
                const auto status = clear_private_children(safe_open(root_.get(), path.relative, O_RDONLY | O_DIRECTORY), crumbs);
                if (status != PB2_FS_OK) return Reply(status);
            }
            const int flag = op == PB2_FS_RMDIR ? AT_REMOVEDIR : 0;
            if (::unlinkat(parent.fd.get(), parent.name.c_str(), flag) != 0) return syscall_error();
        }
        return ::fsync(parent.fd.get()) == 0 ? Reply{} : syscall_error();
    }

    Reply file_operation(pb2_fs_op_t op, std::uint32_t id, std::uint64_t offset, std::uint32_t arg,
                         std::string_view data) {
        auto found = handles_.find(id);
        if (found == handles_.end()) return Reply(PB2_FS_BADF);
        auto& entry = found->second;
        const int fd = entry.fd();
        if (op == PB2_FS_CLOSE || op == PB2_FS_CLOSEDIR) {
            if (static_cast<bool>(entry.directory) != (op == PB2_FS_CLOSEDIR)) return Reply(PB2_FS_BADF);
            const int result = entry.directory ? ::closedir(entry.directory.release()) : ::close(entry.file.release());
            const int error = errno;
            handles_.erase(found);
            return result == 0 ? Reply{} : Reply(wire_status(error));
        }
        if (op == PB2_FS_READDIR) return directory_next(entry);
        if (op == PB2_FS_FSTAT) return stat_reply(fd);
        if (op == PB2_FS_FSYNC) return ::fsync(fd) == 0 ? Reply{} : syscall_error();

        struct stat st {};
        if (::fstat(fd, &st) != 0) return syscall_error();
        const auto type = file_type(st);
        // publish_metadata atomically replaces session.json while the ESP may be
        // between USB reads. The already validated fd still owns the old snapshot.
        // Never relax pathname validation, writes or the multiple-link rejection.
        const bool snapshot_read = (op == PB2_FS_READ || op == PB2_FS_READ_AT) &&
                                   S_ISREG(st.st_mode) && st.st_nlink == 0;
        if (type != PB2_FS_REGULAR && !snapshot_read) {
            return Reply(type == PB2_FS_DIRECTORY ? PB2_FS_ISDIR : PB2_FS_ACCES);
        }
        static_assert(sizeof(off_t) >= sizeof(std::int64_t), "PB2 host needs 64-bit file offsets");
        if (op == PB2_FS_SEEK) {
            if (arg > 2) return Reply(PB2_FS_INVAL);
            std::int64_t signed_offset = 0;
            std::memcpy(&signed_offset, &offset, sizeof(offset));
            const auto result = ::lseek(fd, static_cast<off_t>(signed_offset), static_cast<int>(arg));
            return result < 0 ? syscall_error() : Reply(0, static_cast<std::uint64_t>(result));
        }
        if (op == PB2_FS_WRITE || op == PB2_FS_TRUNCATE) {
            if (live_localization_path(entry.path.relative) && !may_store_live_localization(entry.path.relative)) {
                return Reply(PB2_FS_BUSY);
            }
            if (protected_path(entry.path.relative) && !active_localization_sidecar(entry.path.relative, ".tmp")) {
                return Reply(PB2_FS_BUSY);
            }
            if (op == PB2_FS_TRUNCATE) {
                if (offset > static_cast<std::uint64_t>(std::numeric_limits<off_t>::max())) return Reply(PB2_FS_OVERFLOW);
                if (offset > static_cast<std::uint64_t>(st.st_size) && !has_export_space(1)) return Reply(PB2_FS_NOSPC);
                return ::ftruncate(fd, static_cast<off_t>(offset)) == 0 ? Reply{} : syscall_error();
            }
            if (!data.empty() && !has_export_space(data.size())) return Reply(PB2_FS_NOSPC);
            ssize_t n;
            do { n = ::write(fd, data.data(), data.size()); } while (n < 0 && errno == EINTR);
            return n < 0 ? syscall_error() : Reply(0, static_cast<std::uint64_t>(n));
        }
        if (op == PB2_FS_READ || op == PB2_FS_READ_AT) {
            if (arg > PB2_FS_DATA_BYTES) return Reply(PB2_FS_INVAL);
            if (op == PB2_FS_READ_AT && offset > static_cast<std::uint64_t>(std::numeric_limits<off_t>::max())) {
                return Reply(PB2_FS_OVERFLOW);
            }
            Reply reply;
            reply.data.resize(arg);
            ssize_t n;
            do {
                n = op == PB2_FS_READ_AT ? ::pread(fd, reply.data.data(), arg, static_cast<off_t>(offset))
                                         : ::read(fd, reply.data.data(), arg);
            } while (n < 0 && errno == EINTR);
            if (n < 0) return syscall_error();
            reply.value = static_cast<std::uint64_t>(n);
            reply.data.resize(static_cast<std::size_t>(n));
            return reply;
        }
        return Reply(PB2_FS_INVAL);
    }

    Reply execute(const std::vector<std::uint8_t>& payload) {
        const auto op = static_cast<pb2_fs_op_t>(payload[0]);
        const auto flags = payload[1];
        if (payload[2] != 0 || payload[3] != 0 || (op != PB2_FS_OPEN && flags != 0)) return Reply(PB2_FS_INVAL);
        const auto handle = pb2_storage_get_u32(payload.data() + 4);
        const auto offset = pb2_storage_get_u64(payload.data() + 8);
        const auto arg = pb2_storage_get_u32(payload.data() + 16);
        std::string_view data(reinterpret_cast<const char*>(payload.data() + PB2_FS_HEADER_BYTES),
                              payload.size() - PB2_FS_HEADER_BYTES);
        std::unique_lock lock(policy_mutex_, std::defer_lock);
        if (op == PB2_FS_MKDIR || op == PB2_FS_RMDIR || op == PB2_FS_RENAME || op == PB2_FS_UNLINK ||
            op == PB2_FS_WRITE || op == PB2_FS_TRUNCATE ||
            (op == PB2_FS_OPEN && (flags & (PB2_FS_OPEN_WRITE | PB2_FS_OPEN_CREATE)))) lock.lock();
        switch (op) {
        case PB2_FS_INFO:
            return data.empty() ? export_info() : Reply(PB2_FS_INVAL);
        case PB2_FS_OPEN: case PB2_FS_STAT: case PB2_FS_OPENDIR:
        case PB2_FS_MKDIR: case PB2_FS_RMDIR: case PB2_FS_RENAME: case PB2_FS_UNLINK: {
            WirePath path;
            WirePath target;
            if (!split_path(data, path) || (op == PB2_FS_RENAME && !split_path(data, target)) || !data.empty()) {
                return Reply(PB2_FS_ACCES);
            }
            if (op == PB2_FS_STAT) {
                const auto fd = safe_open(root_.get(), path.relative, O_PATH);
                return fd ? stat_reply(fd.get()) : syscall_error();
            }
            if (op == PB2_FS_OPEN) return open_file(std::move(path), flags, arg);
            if (op == PB2_FS_OPENDIR) return open_directory(std::move(path));
            return mutate_path(op, path, target, arg);
        }
        default:
            if (op != PB2_FS_WRITE && !data.empty()) return Reply(PB2_FS_INVAL);
            return file_operation(op, handle, offset, arg, data);
        }
    }

    Descriptor root_;
    const std::uint64_t reserve_;
    std::uint32_t next_handle_;
    const bool ready_;
    std::map<std::uint32_t, OpenHandle> handles_;
    std::mutex policy_mutex_;
    std::atomic<bool> recording_protected_{false};
    std::string protected_path_;
    enum class LiveLocalization { Awaiting, Allowed, Closed };
    std::atomic<LiveLocalization> live_localization_state_{LiveLocalization::Closed};
    std::uint64_t finalize_allowance_ = 0;
    std::mutex mailbox_mutex_;
    std::condition_variable signal_;
    std::uint32_t generation_ = 0;
    std::uint64_t link_revision_ = 0;
    bool sealed_ = false;
    bool working_ = false;
    std::optional<Request> pending_;
    std::optional<std::vector<std::uint8_t>> response_;
    std::thread worker_;
};

FileService::FileService(std::string root, std::uint64_t reserve_bytes)
    : impl_(std::make_unique<Impl>(root, reserve_bytes)) {}
FileService::~FileService() = default;
bool FileService::valid() const noexcept { return impl_->valid(); }
bool FileService::submit(std::uint32_t seq, std::uint32_t gen, const std::uint8_t* data, std::size_t size) {
    return impl_->submit(seq, gen, data, size);
}
bool FileService::take_response(std::uint32_t gen, std::vector<std::uint8_t>& out) {
    return impl_->take_response(gen, out);
}
void FileService::reset_link(std::uint32_t gen) { impl_->reset_link(gen); }
pb2_fs_status_t FileService::reserve_recording(const std::string& path, std::uint64_t allowance) {
    return impl_->reserve_recording(path, allowance);
}
bool FileService::protect_recording(const std::string& path, std::uint64_t allowance) {
    return reserve_recording(path, allowance) == PB2_FS_OK;
}
void FileService::unprotect_recording() { impl_->unprotect_recording(); }
void FileService::start_live_localization() noexcept { impl_->start_live_localization(); }
void FileService::stop_live_localization() noexcept { impl_->stop_live_localization(); }
bool FileService::has_recording_space(std::uint64_t bytes) const { return impl_->has_recording_space(bytes); }
bool FileService::seal_and_sync() { return impl_->seal_and_sync(); }

} // namespace pb2::storage

#include "pb2/archive.hpp"
#include <cmath>
#include <memory>
#include <mutex>
#include <cstdlib>
#include <fcntl.h>
#include <cerrno>
#include <sys/stat.h>
#include <unistd.h>

namespace {
struct File {
    int fd;
    ~File() { if (fd >= 0) close(fd); }
};
constexpr int flags = O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK;

int regular(int dir, const char* name) {
    int fd = openat(dir, name, flags);
    if (fd < 0) return -1;
    struct stat st{};
    if (!fstat(fd, &st) && S_ISREG(st.st_mode)) return fd;
    close(fd);
    errno = EINVAL;
    return -1;
}

// Session-local artifacts have priority. Only an absent file may fall back to the shared scan.
int shared_scan(int object, int session) {
    File ref{regular(session, "scan-ref")};
    char id[12]{};
    if (ref.fd < 0) return -1;
    auto count = read(ref.fd, id, sizeof(id));
    while (count > 8 && (id[count-1] == 10 || id[count-1] == 13 || id[count-1] == ' ')) --count;
    if (count != 8 || id[0] != 'S' || id[1] != 'C') return -1;
    for (int i = 2; i < 8; ++i) if (id[i] < '0' || id[i] > '9') return -1;
    id[8] = 0;
    File scans{openat(object, "scans", flags | O_DIRECTORY)};
    return scans.fd < 0 ? -1 : openat(scans.fd, id, flags | O_DIRECTORY);
}
}

extern "C" char* pb2_archive_run(int, const char*, const char*, const char*, const char*,
                                  std::uint64_t, double, double, std::uint32_t, std::uint64_t, int, int,
                                  void (*)(std::uint32_t, void*), void*);

bool pb2::calculate_archive(int fd, const std::string& object, const std::string& session,
                            const std::string& geometry, const std::string& config,
                            std::uint64_t attempt, double horizontal, double below,
                            std::uint32_t rate, std::uint64_t samples, std::string& result,
                            int object_dir, int session_dir,
                            void (*progress)(std::uint32_t, void*), void* context) {
    // The shared C kernel and the recorder callbacks have one owner per process.
    static std::mutex owner;
    std::unique_lock<std::mutex> lock(owner, std::try_to_lock);
    result.clear();
    if (!lock || !attempt || !samples || !rate || rate > 200000 ||
        !std::isfinite(horizontal) || !std::isfinite(below) || horizontal < 0 || below < 0) return false;
    File shared{session_dir >= 0 ? shared_scan(object_dir, session_dir) : -1};
    const auto artifact = [&](const char* name) {
        if (session_dir < 0) return -1;
        const int fd = regular(session_dir, name);
        return fd < 0 && errno == ENOENT && shared.fd >= 0 ? regular(shared.fd, name) : fd;
    };
    File occupancy{artifact("occupancy-v1.bin")};
    File scan{occupancy.fd >= 0 ? artifact("scan-v1.bin") : -1};
    std::unique_ptr<char, decltype(&std::free)> json(pb2_archive_run(fd, object.c_str(), session.c_str(),
        geometry.c_str(), config.c_str(), attempt, horizontal, below, rate, samples, occupancy.fd, scan.fd, progress, context), std::free);
    if (!json) return false;
    result.assign(json.get());
    return true;
}

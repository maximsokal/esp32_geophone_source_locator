#include "pb2/storage/geoseis_v2_writer.hpp"

#include <cerrno>
#include <chrono>
#include <fstream>
#include <iterator>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <unistd.h>
#include <sys/statvfs.h>
#include <vector>

#define S_CHECK(cond)                                                       \
    do {                                                                    \
        if (!(cond)) {                                                      \
            std::fprintf(stderr, "Storage check failed: %s (%s:%d)\n",      \
                         #cond, __FILE__, __LINE__);                        \
            std::abort();                                                   \
        }                                                                   \
    } while (false)

enum class ReadMode { normal, error, premature_eof, interrupt, short_read };
static ReadMode mode = ReadMode::normal;
static unsigned reads;
extern "C" ssize_t __real_pread(int, void*, size_t, off_t);
extern "C" ssize_t __wrap_pread(int fd, void* out, size_t bytes, off_t offset) {
    ++reads;
    if (offset >= 32768 && mode == ReadMode::error) {
        errno = EIO;
        return -1;
    }
    if (offset >= 32768 && mode == ReadMode::premature_eof) return 0;
    if (mode == ReadMode::interrupt) {
        mode = ReadMode::short_read;
        errno = EINTR;
        return -1;
    }
    if (mode == ReadMode::short_read && bytes > 113) bytes = 113;
    return __real_pread(fd, out, bytes, offset);
}

enum class WriteFault { none, reserve, sync, close, short_then_error };
static WriteFault fault = WriteFault::none;
static bool wrote_prefix;
extern "C" int __real_statvfs(const char*, struct statvfs*);
extern "C" int __real_close(int);
extern "C" int __real_fsync(int);
extern "C" ssize_t __real_write(int, const void*, size_t);
extern "C" int __wrap_statvfs(const char* name, struct statvfs* vfs) {
    if (fault != WriteFault::reserve) return __real_statvfs(name, vfs);
    errno = EIO;
    return -1;
}
extern "C" int __wrap_fsync(int fd) {
    if (fault != WriteFault::sync) return __real_fsync(fd);
    errno = EIO;
    return -1;
}
extern "C" int __wrap_close(int fd) {
    const auto rc = __real_close(fd);
    if (fault != WriteFault::close) return rc;
    errno = EIO;
    return -1;
}
extern "C" ssize_t __wrap_write(int fd, const void* data, size_t bytes) {
    if (fault != WriteFault::short_then_error) return __real_write(fd, data, bytes);
    if (!wrote_prefix && bytes > 11) {
        wrote_prefix = true;
        return __real_write(fd, data, 11);
    }
    errno = EIO;
    return -1;
}

namespace {

void test_durable_failures() {
    char dir[] = "/tmp/pb2-durable-XXXXXX";
    S_CHECK(::mkdtemp(dir));
    pb2::storage::GeoseisWriterConfig cfg{};
    cfg.base_path = std::string(dir) + "/rec";
    cfg.min_free_bytes = 1;
    cfg.enable_chunking = true;
    cfg.max_chunk_bytes = 2500;
    const auto first = cfg.base_path + "_000.bin";
    const auto second = cfg.base_path + "_001.bin";
    for (bool durable : {true, false}) {
        cfg.durable_recording = durable;
        pb2::storage::GeoseisV2Writer writer;
        fault = WriteFault::reserve;
        S_CHECK(!writer.open(cfg));
        fault = WriteFault::none;
        S_CHECK(::access(first.c_str(), F_OK) < 0 && errno == ENOENT);
    }
    cfg.durable_recording = true;
    std::vector<pb2::acquisition::SampleFrame> frames;
    pb2::acquisition::MockAcquisitionSource src({});
    S_CHECK(src.read_frames(512, frames));
    for (auto failure : {WriteFault::sync, WriteFault::close, WriteFault::short_then_error}) {
        cfg.enable_chunking = failure != WriteFault::short_then_error;
        pb2::storage::GeoseisV2Writer writer;
        S_CHECK(writer.open(cfg));
        S_CHECK(writer.write_frames(frames.data(), 256));
        fault = failure;
        S_CHECK(!writer.write_frames(frames.data() + 256, 256));
        fault = WriteFault::none;
        S_CHECK(!writer.close());
        S_CHECK(::access(second.c_str(), F_OK) < 0 && errno == ENOENT);
        const auto path = cfg.enable_chunking ? first : cfg.base_path;
        const auto rep = pb2::storage::recover_geoseis_v2_file(path, true);
        S_CHECK(rep.ok && rep.valid_frames == 256);
        S_CHECK(rep.truncated_bytes == (cfg.enable_chunking ? 0U : 11U));
        fault = WriteFault::sync;
        S_CHECK(!pb2::storage::recover_geoseis_v2_file(path, true).ok);
        S_CHECK(pb2::storage::recover_geoseis_v2_file(path, false).ok);
        fault = WriteFault::close;
        S_CHECK(!pb2::storage::recover_geoseis_v2_file(path, false).ok);
        fault = WriteFault::none;
        S_CHECK(::unlink(path.c_str()) == 0);
    }
    S_CHECK(::rmdir(dir) == 0);
}

void test_geoseis_v2_layout_gaps_and_recovery() {
    const std::string base = "/tmp/pb2_test_geoseis_v2";
    const std::string file0 = base + "_000.bin";
    const std::string file1 = base + "_001.bin";
    ::unlink(file0.c_str());
    ::unlink(file1.c_str());

    pb2::storage::GeoseisWriterConfig cfg{};
    cfg.base_path = base;
    cfg.sample_rate_hz = 200000U;
    cfg.max_chunk_bytes = 2500U; /* force chunk rollover after ~1 block */
    cfg.min_free_bytes = 0U;
    cfg.enable_chunking = true;

    pb2::storage::GeoseisV2Writer writer;
    S_CHECK(writer.open(cfg));

    pb2::acquisition::MockSourceConfig mcfg{};
    mcfg.sample_rate_hz = 200000U;
    mcfg.inject_drop_every_n_frames = 300U;
    pb2::acquisition::MockAcquisitionSource src(mcfg);

    std::vector<pb2::acquisition::SampleFrame> frames;
    S_CHECK(src.read_frames(400, frames));
    S_CHECK(writer.write_frames(frames.data(), frames.size()));
    S_CHECK(writer.flush());
    writer.close();

    S_CHECK(writer.frames_written() == 400ULL);
    S_CHECK(writer.gap_count() >= 1ULL);
    S_CHECK(writer.chunk_index() >= 1U);

    /* O_EXCL: opening existing file without allow_overwrite must fail */
    pb2::storage::GeoseisWriterConfig no_overwrite = cfg;
    no_overwrite.allow_overwrite = false;
    pb2::storage::GeoseisV2Writer dup_writer;
    S_CHECK(!dup_writer.open(no_overwrite));

    /* Inject torn trailing bytes into file0 and verify recovery truncates cleanly */
    const int fd = ::open(file0.c_str(), O_WRONLY | O_APPEND);
    S_CHECK(fd >= 0);
    const std::uint8_t garbage[17] = {0xAA, 0xBB, 0xCC};
    S_CHECK(::write(fd, garbage, sizeof(garbage)) == 17);
    ::close(fd);

    const auto rep = pb2::storage::recover_geoseis_v2_file(file0, true);
    S_CHECK(rep.ok);
    S_CHECK(rep.sample_rate_hz == 200000U);
    S_CHECK(rep.truncated_bytes == 17ULL);
    S_CHECK(rep.valid_frames > 0ULL);

    ::unlink(file0.c_str());
    ::unlink(file1.c_str());
}

void test_geoseis_v2_200k_burst_benchmark() {
    const std::string path = "/tmp/pb2_bench_200k.bin";
    ::unlink(path.c_str());

    pb2::storage::GeoseisWriterConfig cfg{};
    cfg.base_path = path;
    cfg.sample_rate_hz = 200000U;
    cfg.enable_chunking = false;
    cfg.min_free_bytes = 0U;

    pb2::storage::GeoseisV2Writer writer;
    S_CHECK(writer.open(cfg));

    pb2::acquisition::MockSourceConfig mcfg{};
    mcfg.sample_rate_hz = 200000U;
    pb2::acquisition::MockAcquisitionSource src(mcfg);
    std::vector<pb2::acquisition::SampleFrame> batch;
    S_CHECK(src.read_frames(2000, batch));

    const auto t0 = std::chrono::steady_clock::now();
    /* 100 batches * 2000 = 200,000 frames (1.6 MB RAW) */
    for (int i = 0; i < 100; ++i) {
        S_CHECK(writer.write_frames(batch.data(), batch.size()));
    }
    S_CHECK(writer.flush());
    const double sec = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    const auto lat = writer.compute_latency_stats();
    const double mb_s = (static_cast<double>(writer.bytes_written()) / (1024.0 * 1024.0)) / sec;
    std::printf("GEOSEIS1 v2 burst: %llu frames, %.2f MB/s, P50=%.1fus P95=%.1fus P99=%.1fus\n",
                static_cast<unsigned long long>(writer.frames_written()),
                mb_s, lat.p50_us, lat.p95_us, lat.p99_us);

    writer.close();
    reads = 0;
    const auto rep = pb2::storage::recover_geoseis_v2_file(path, false);
    const unsigned full_reads = reads;
    std::fprintf(stderr, "recovery reads=%u blocks=%llu\n", reads,
                 static_cast<unsigned long long>(rep.valid_blocks));
    S_CHECK(rep.ok && rep.valid_frames == 200000ULL && rep.truncated_bytes == 0ULL);
    const auto contents = [&] {
        std::ifstream in(path, std::ios::binary);
        S_CHECK(in.good());
        return std::string(std::istreambuf_iterator<char>(in), {});
    };
    const auto original = contents();
    S_CHECK(original.size() == rep.valid_bytes);
    for (auto fault : {ReadMode::error, ReadMode::premature_eof}) {
        mode = fault;
        const auto failed = pb2::storage::recover_geoseis_v2_file(path, true);
        S_CHECK(contents() == original);
        S_CHECK(!failed.ok);
    }
    mode = ReadMode::interrupt;
    const auto retry = pb2::storage::recover_geoseis_v2_file(path, true);
    S_CHECK(mode == ReadMode::short_read);
    mode = ReadMode::normal;
    S_CHECK(retry.ok && retry.valid_frames == rep.valid_frames && retry.valid_blocks == rep.valid_blocks);
    S_CHECK(contents() == original);
    S_CHECK(full_reads > 0 && full_reads <= original.size() / 16384 + 1);
    ::unlink(path.c_str());
}

} // namespace

int main() {
    test_durable_failures();
    test_geoseis_v2_layout_gaps_and_recovery();
    test_geoseis_v2_200k_burst_benchmark();
    std::printf("pb2_geoseis_v2_tests: PASS\n");
    return 0;
}

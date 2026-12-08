#include "pb2/storage/file_service.hpp"
#include "pb2_storage_wire.h"

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <thread>
#include <vector>

namespace {

#define CHECK(condition) do { if (!(condition)) throw std::runtime_error(#condition); } while (false)

struct Scratch {
    Scratch() {
        char path[] = "/tmp/pb2-file-service-XXXXXX";
        CHECK(::mkdtemp(path) != nullptr);
        root = path;
        std::filesystem::create_directory(root / "geolocator");
    }
    ~Scratch() { std::filesystem::remove_all(root); }
    std::filesystem::path root;
};

std::vector<std::uint8_t> path_bytes(const char* path) {
    return {path, path + std::strlen(path) + 1};
}

class Client {
public:
    explicit Client(const std::filesystem::path& root, std::uint64_t reserve = 0)
        : service(root.string(), reserve) {
        CHECK(service.valid());
        service.reset_link(generation);
    }

    void call(pb2_fs_op_t op, std::uint32_t expected, std::uint32_t handle = 0,
              std::uint64_t offset = 0, std::uint32_t arg = 0,
              const std::vector<std::uint8_t>& body = {}, std::uint8_t flags = 0) {
        std::vector<std::uint8_t> request(PB2_FS_HEADER_BYTES, 0);
        request[0] = op;
        request[1] = flags;
        pb2_storage_put_u32(request.data() + 4, handle);
        pb2_storage_put_u64(request.data() + 8, offset);
        pb2_storage_put_u32(request.data() + 16, arg);
        request.insert(request.end(), body.begin(), body.end());
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        const auto request_seq = ++sequence;
        while (!service.submit(request_seq, generation, request.data(), request.size())) {
            CHECK(std::chrono::steady_clock::now() < deadline);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        while (!service.take_response(generation, response)) {
            CHECK(std::chrono::steady_clock::now() < deadline);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        CHECK(response.size() >= PB2_FS_HEADER_BYTES);
        CHECK(pb2_storage_get_u32(response.data()) == request_seq);
        CHECK(pb2_storage_get_u32(response.data() + 4) == expected);
    }

    std::uint32_t id() const { return pb2_storage_get_u32(response.data() + 8); }
    std::uint64_t value() const { return pb2_storage_get_u64(response.data() + 12); }
    std::string payload() const { return {response.begin() + PB2_FS_HEADER_BYTES, response.end()}; }

    pb2::storage::FileService service;
    std::uint32_t generation = 1;

private:
    std::uint32_t sequence = 0;
    std::vector<std::uint8_t> response;
};

void test_io_and_reconnect(const std::filesystem::path& root) {
    Client c(root);
    c.call(PB2_FS_INFO, PB2_FS_OK);
    CHECK(c.value() > 0);
    CHECK(c.payload().size() == 8);
    c.call(PB2_FS_STAT, PB2_FS_OK, 0, 0, 0, path_bytes("/"));
    CHECK(c.id() == PB2_FS_DIRECTORY);
    c.call(PB2_FS_MKDIR, PB2_FS_OK, 0, 0, 0750, path_bytes("/geolocator/session"));
    const auto samples = path_bytes("/geolocator/session/samples.bin");
    c.call(PB2_FS_OPEN, PB2_FS_OK, 0, 0, 0600, samples,
           PB2_FS_OPEN_READ | PB2_FS_OPEN_WRITE | PB2_FS_OPEN_CREATE | PB2_FS_OPEN_EXCL);
    const auto fd = c.id();
    c.call(PB2_FS_WRITE, PB2_FS_OK, fd, 0, 0, {'a', 'b'});
    CHECK(c.value() == 2);
    constexpr auto high = (std::uint64_t{1} << 32) + 13;
    c.call(PB2_FS_SEEK, PB2_FS_OK, fd, high);
    CHECK(c.value() == high);
    c.call(PB2_FS_WRITE, PB2_FS_OK, fd, 0, 0, {'z'});
    c.call(PB2_FS_FSYNC, PB2_FS_OK, fd);
    c.call(PB2_FS_FSTAT, PB2_FS_OK, fd);
    CHECK(c.value() == high + 1);
    c.call(PB2_FS_READ_AT, PB2_FS_OK, fd, high, 2);
    CHECK(c.value() == 1 && c.payload() == "z");
    c.call(PB2_FS_READ, PB2_FS_OK, fd, 0, 1);
    CHECK(c.value() == 0 && c.payload().empty());
    c.call(PB2_FS_TRUNCATE, PB2_FS_OK, fd, 2);

    CHECK(c.service.reserve_recording("/geolocator/absent") == PB2_FS_NOENT);
    CHECK(c.service.reserve_recording("/geolocator/../system") == PB2_FS_INVAL);
    CHECK(c.service.reserve_recording("/geolocator/session") == PB2_FS_OK);
    CHECK(c.service.reserve_recording("/geolocator/session") == PB2_FS_BUSY);
    c.call(PB2_FS_UNLINK, PB2_FS_BUSY, 0, 0, 0, samples);
    c.call(PB2_FS_WRITE, PB2_FS_BUSY, fd, 0, 0, {'x'});
    auto rename = path_bytes("/geolocator/session");
    const auto renamed_dir = path_bytes("/geolocator/renamed");
    rename.insert(rename.end(), renamed_dir.begin(), renamed_dir.end());
    c.call(PB2_FS_RENAME, PB2_FS_BUSY, 0, 0, 0, rename);

    c.service.reset_link(++c.generation);
    c.call(PB2_FS_READ, PB2_FS_BADF, fd, 0, 1);
    c.call(PB2_FS_UNLINK, PB2_FS_BUSY, 0, 0, 0, samples);
    c.service.unprotect_recording();
    c.call(PB2_FS_RENAME, PB2_FS_OK, 0, 0, 0, rename);
    c.call(PB2_FS_OPENDIR, PB2_FS_OK, 0, 0, 0, renamed_dir);
    const auto directory = c.id();
    c.call(PB2_FS_READDIR, PB2_FS_OK, directory);
    CHECK(c.payload() == std::string("samples.bin\0", 12));
    c.call(PB2_FS_READDIR, PB2_FS_OK, directory);
    CHECK(c.payload().empty());
    c.call(PB2_FS_CLOSEDIR, PB2_FS_OK, directory);
    CHECK(std::filesystem::file_size(root / "renamed" / "samples.bin") == 2);
    std::vector<std::uint8_t> pending(PB2_FS_HEADER_BYTES);
    pending[0] = PB2_FS_MKDIR;
    const auto flushed = path_bytes("/geolocator/flushed-before-shutdown");
    pending.insert(pending.end(), flushed.begin(), flushed.end());
    CHECK(c.service.submit(999, c.generation, pending.data(), pending.size()));
    CHECK(c.service.seal_and_sync());
    CHECK(std::filesystem::is_directory(root / "flushed-before-shutdown"));
    CHECK(!c.service.submit(1000, c.generation, pending.data(), pending.size()));
}

void test_export_boundary(const Scratch& scratch) {
    const auto root = scratch.root / "geolocator";
    const auto system = scratch.root / "system.txt";
    { std::ofstream file(system); file << "unchanged"; }
    std::filesystem::create_symlink(system, root / "symlink");
    std::filesystem::create_hard_link(system, root / "hardlink");
    Client c(root);
    c.call(PB2_FS_STAT, PB2_FS_ACCES, 0, 0, 0, path_bytes("/geolocator/../system.txt"));
    c.call(PB2_FS_OPEN, PB2_FS_ACCES, 0, 0, 0, path_bytes("/geolocator/symlink"), PB2_FS_OPEN_READ);
    c.call(PB2_FS_OPEN, PB2_FS_ACCES, 0, 0, 0, path_bytes("/geolocator/hardlink"), PB2_FS_OPEN_READ);
    c.call(PB2_FS_OPEN, PB2_FS_ACCES, 0, 0, 0, path_bytes("/geolocator/.pb2-record.latest"), PB2_FS_OPEN_READ);
    c.call(PB2_FS_RMDIR, PB2_FS_ACCES, 0, 0, 0, path_bytes("/geolocator"));
    CHECK(std::filesystem::file_size(system) == 9);

    Client reserved(root, UINT64_MAX);
    reserved.call(PB2_FS_MKDIR, PB2_FS_NOSPC, 0, 0, 0750, path_bytes("/geolocator/over-reserve"));
}

} // namespace

int main() {
    try {
        Scratch scratch;
        test_io_and_reconnect(scratch.root / "geolocator");
        test_export_boundary(scratch);
    } catch (const std::exception& error) {
        std::cerr << "PB2 file service test failed: " << error.what() << '\n';
        return 1;
    }
    return 0;
}

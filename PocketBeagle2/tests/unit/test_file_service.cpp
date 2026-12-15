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
        const auto status = pb2_storage_get_u32(response.data() + 4);
        if (status != expected) {
            throw std::runtime_error("opcode " + std::to_string(op) + ": expected status " +
                                     std::to_string(expected) + ", got " + std::to_string(status));
        }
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

void test_read_across_metadata_publish() {
    Scratch scratch;
    const auto root = scratch.root / "geolocator";
    Client c(root);
    const auto path = path_bytes("/geolocator/session.json");
    std::ofstream(root / "session.json") << "recording";
    c.call(PB2_FS_OPEN, PB2_FS_OK, 0, 0, 0, path, PB2_FS_OPEN_READ | PB2_FS_OPEN_WRITE);
    const auto fd = c.id();
    c.call(PB2_FS_READ, PB2_FS_OK, fd, 0, 3);
    CHECK(c.payload() == "rec");
    std::filesystem::create_hard_link(root / "session.json", root / "alias");
    c.call(PB2_FS_READ_AT, PB2_FS_ACCES, fd, 0, 3);
    std::filesystem::remove(root / "alias");
    std::ofstream(root / "session.tmp") << "complete";
    std::filesystem::rename(root / "session.tmp", root / "session.json");
    c.call(PB2_FS_READ_AT, PB2_FS_OK, fd, 0, 3);
    CHECK(c.payload() == "rec");
    c.call(PB2_FS_READ, PB2_FS_OK, fd, 0, 32);
    CHECK(c.payload() == "ording");
    c.call(PB2_FS_WRITE, PB2_FS_ACCES, fd, 0, 0, {'x'});
    c.call(PB2_FS_CLOSE, PB2_FS_OK, fd);
    c.call(PB2_FS_OPEN, PB2_FS_OK, 0, 0, 0, path, PB2_FS_OPEN_READ);
    const auto current = c.id();
    c.call(PB2_FS_READ, PB2_FS_OK, current, 0, 32);
    CHECK(c.payload() == "complete");
    c.call(PB2_FS_CLOSE, PB2_FS_OK, current);
}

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
    c.call(PB2_FS_RMDIR, PB2_FS_NOTEMPTY, 0, 0, 0, path_bytes("/geolocator"));
    CHECK(std::filesystem::file_size(system) == 9);

    Client reserved(root, UINT64_MAX);
    reserved.call(PB2_FS_MKDIR, PB2_FS_NOSPC, 0, 0, 0750, path_bytes("/geolocator/over-reserve"));
}

void erase_tree(Client& c, const std::string& path) {
    const auto name = path_bytes(path.c_str());
    c.call(PB2_FS_STAT, PB2_FS_OK, 0, 0, 0, name);
    if (c.id() == PB2_FS_REGULAR) {
        c.call(PB2_FS_UNLINK, PB2_FS_OK, 0, 0, 0, name);
        return;
    }
    CHECK(c.id() == PB2_FS_DIRECTORY);
    c.call(PB2_FS_OPENDIR, PB2_FS_OK, 0, 0, 0, name);
    const auto directory = c.id();
    for (;;) {
        c.call(PB2_FS_READDIR, PB2_FS_OK, directory);
        const auto child = c.payload();
        if (child.empty()) break;
        CHECK(child.back() == '\0');
        erase_tree(c, path + "/" + child.c_str());
    }
    c.call(PB2_FS_CLOSEDIR, PB2_FS_OK, directory);
    c.call(PB2_FS_RMDIR, PB2_FS_OK, 0, 0, 0, name);
}

void test_erase_recordings() {
    Scratch scratch;
    const auto root = scratch.root / "geolocator";
    const auto outside = scratch.root / "system.txt";
    { std::ofstream file(outside); file << "Linux"; }
    { std::ofstream lock(root / ".pb2-record.lock"); lock << "daemon"; }
    { std::ofstream latest(root / ".pb2-record.latest"); latest << "session"; }
    { std::ofstream latest(root / ".pb2-record.latest.tmp"); latest << "interrupted"; }
    const std::string object = "/objects/OBJ_0007";
    const std::string session = object + "/sessions/S000003";
    const auto dir = root / session.substr(1);
    const auto make_session = [&] {
        std::filesystem::create_directories(dir);
        for (const auto* name : {"samples.bin", ".pb2-record.state", ".pb2-record.state.tmp", ".pb2-record.metadata"}) {
            std::ofstream(dir / name) << "recording";
        }
    };
    make_session();
    Client c(root);
    const auto session_wire = "/geolocator" + session;
    c.call(PB2_FS_RMDIR, PB2_FS_NOTEMPTY, 0, 0, 0, path_bytes(session_wire.c_str()));
    CHECK(std::filesystem::exists(dir / ".pb2-record.state"));
    c.call(PB2_FS_UNLINK, PB2_FS_ACCES, 0, 0, 0, path_bytes((session_wire + "/.pb2-record.state").c_str()));
    erase_tree(c, session_wire);
    CHECK(!std::filesystem::exists(dir));

    make_session();
    erase_tree(c, "/geolocator" + object);
    CHECK(!std::filesystem::exists(root / object.substr(1)));

    make_session();
    erase_tree(c, "/geolocator");
    CHECK(std::filesystem::exists(root / ".pb2-record.lock"));
    CHECK(!std::filesystem::exists(root / ".pb2-record.latest"));
    CHECK(!std::filesystem::exists(root / ".pb2-record.latest.tmp"));
    CHECK(std::filesystem::file_size(outside) == 5);
    c.call(PB2_FS_STAT, PB2_FS_OK, 0, 0, 0, path_bytes("/geolocator"));
    CHECK(c.id() == PB2_FS_DIRECTORY);
    c.call(PB2_FS_MKDIR, PB2_FS_OK, 0, 0, 0750, path_bytes("/geolocator/objects"));

    std::filesystem::create_directories(dir);
    const auto journal = dir / ".pb2-record.state";
    std::filesystem::create_symlink(outside, journal);
    c.call(PB2_FS_RMDIR, PB2_FS_ACCES, 0, 0, 0, path_bytes(session_wire.c_str()));
    CHECK(std::filesystem::is_symlink(journal));
    CHECK(std::filesystem::file_size(outside) == 5);
    std::filesystem::remove(journal);
    std::filesystem::create_hard_link(outside, journal);
    c.call(PB2_FS_RMDIR, PB2_FS_ACCES, 0, 0, 0, path_bytes(session_wire.c_str()));
    CHECK(std::filesystem::hard_link_count(outside) == 2);
}

void test_active_record_localization() {
    Scratch scratch;
    const auto root = scratch.root / "geolocator";
    const std::string session = "/geolocator/objects/OBJ_0007/sessions/S000003";
    const auto dir = root / "objects/OBJ_0007/sessions/S000003";
    std::filesystem::create_directories(dir);
    { std::ofstream samples(dir / "samples.bin"); samples << "active"; }
    { std::ofstream state(dir / ".pb2-record.state"); state << "state"; }
    const std::string file = "localization_run_individual_tdoa_gauss_newton_123456789.json";
    { std::ofstream old_run(dir / file); old_run << "old"; }
    Client c(root);
    CHECK(c.service.reserve_recording(session) == PB2_FS_OK);
    constexpr auto write_flags = PB2_FS_OPEN_WRITE | PB2_FS_OPEN_CREATE | PB2_FS_OPEN_TRUNC;
    const auto final = path_bytes((session + "/" + file).c_str());
    const auto temp = path_bytes((session + "/" + file + ".tmp").c_str());
    c.call(PB2_FS_UNLINK, PB2_FS_NOENT, 0, 0, 0, temp);
    c.call(PB2_FS_OPEN, PB2_FS_OK, 0, 0, 0600, temp, write_flags);
    const auto fd = c.id();
    c.call(PB2_FS_WRITE, PB2_FS_OK, fd, 0, 0, {'n', 'e', 'w'});
    c.call(PB2_FS_FSYNC, PB2_FS_OK, fd);
    c.call(PB2_FS_CLOSE, PB2_FS_OK, fd);

    auto replace = temp;
    const auto wrong_final = path_bytes((session + "/localization_run_joint_joint_fusion_1.json").c_str());
    replace.insert(replace.end(), wrong_final.begin(), wrong_final.end());
    c.call(PB2_FS_RENAME, PB2_FS_BUSY, 0, 0, 0, replace);
    replace = temp;
    replace.insert(replace.end(), final.begin(), final.end());
    c.call(PB2_FS_RENAME, PB2_FS_OK, 0, 0, 0, replace);
    std::ifstream run(dir / file);
    std::string content;
    run >> content;
    CHECK(content == "new");

    const std::string backup_file = "localization_run_joint_joint_fusion_1.json.bak";
    { std::ofstream backup(dir / backup_file); backup << "previous"; }
    auto recover = path_bytes((session + "/" + backup_file).c_str());
    recover.insert(recover.end(), wrong_final.begin(), wrong_final.end());
    c.call(PB2_FS_RENAME, PB2_FS_OK, 0, 0, 0, recover);
    CHECK(std::filesystem::file_size(dir / "localization_run_joint_joint_fusion_1.json") == 8);
    { std::ofstream stale_backup(dir / backup_file); stale_backup << "stale"; }
    c.call(PB2_FS_RENAME, PB2_FS_EXIST, 0, 0, 0, recover);
    CHECK(std::filesystem::file_size(dir / "localization_run_joint_joint_fusion_1.json") == 8);

    std::filesystem::create_directory(dir / (file + ".tmp"));
    std::filesystem::remove(dir / file);
    c.call(PB2_FS_RENAME, PB2_FS_ACCES, 0, 0, 0, replace);
    CHECK(std::filesystem::is_directory(dir / (file + ".tmp")));
    CHECK(!std::filesystem::exists(dir / file));

    c.call(PB2_FS_OPEN, PB2_FS_BUSY, 0, 0, 0600, final, write_flags);
    c.call(PB2_FS_UNLINK, PB2_FS_BUSY, 0, 0, 0, final);
    c.call(PB2_FS_OPEN, PB2_FS_BUSY, 0, 0, 0600, path_bytes((session + "/localization_run_metadata.json.tmp").c_str()), write_flags);
    c.call(PB2_FS_OPEN, PB2_FS_BUSY, 0, 0, 0600, path_bytes((session + "/samples.bin").c_str()), write_flags);
    c.call(PB2_FS_RMDIR, PB2_FS_BUSY, 0, 0, 0, path_bytes(session.c_str()));
    c.call(PB2_FS_RMDIR, PB2_FS_BUSY, 0, 0, 0, path_bytes("/geolocator"));
    CHECK(std::filesystem::file_size(dir / "samples.bin") == 6);
    CHECK(std::filesystem::file_size(dir / ".pb2-record.state") == 5);
}

void test_storage_floors() {
    Scratch scratch;
    const auto root = scratch.root / "geolocator";
    constexpr auto session = "/geolocator/objects/OBJ_0007/sessions/S000003";
    const auto dir = root / "objects/OBJ_0007/sessions/S000003";
    const auto outside = scratch.root / "system.txt";
    std::filesystem::create_directories(dir);
    { std::ofstream file(outside); file << "Linux"; }
    { std::ofstream file(root / "export.txt"); file << "original"; }
    { std::ofstream file(dir / ".pb2-record.state"); file << "active"; }
    const auto name = path_bytes("/geolocator/export.txt");
    {
        Client linux_floor(root, UINT64_MAX);
        CHECK(!linux_floor.service.has_recording_space(1));
        linux_floor.call(PB2_FS_OPEN, PB2_FS_OK, 0, 0, 0, name, PB2_FS_OPEN_WRITE);
        linux_floor.call(PB2_FS_WRITE, PB2_FS_NOSPC, linux_floor.id(), 0, 0, {'x'});
    }

    Client c(root);
    CHECK(c.service.has_recording_space(4096));
    CHECK(c.service.reserve_recording(session, UINT64_MAX) == PB2_FS_OK);
    CHECK(c.service.has_recording_space(4096));
    c.call(PB2_FS_OPEN, PB2_FS_OK, 0, 0, 0, name, PB2_FS_OPEN_WRITE);
    const auto fd = c.id();
    c.call(PB2_FS_WRITE, PB2_FS_NOSPC, fd, 0, 0, {'x'});
    c.call(PB2_FS_CLOSE, PB2_FS_OK, fd);
    CHECK(std::filesystem::file_size(root / "export.txt") == 8);
    c.call(PB2_FS_UNLINK, PB2_FS_OK, 0, 0, 0, name);
    c.call(PB2_FS_OPEN, PB2_FS_NOSPC, 0, 0, 0600,
           path_bytes((std::string(session) + "/localization_run_joint_joint_fusion_1.json.tmp").c_str()),
           PB2_FS_OPEN_WRITE | PB2_FS_OPEN_CREATE | PB2_FS_OPEN_TRUNC);
    c.call(PB2_FS_RMDIR, PB2_FS_BUSY, 0, 0, 0, path_bytes(session));

    { std::ofstream state(dir / ".pb2-record.state.tmp"); state << "finalized"; }
    std::filesystem::rename(dir / ".pb2-record.state.tmp", dir / ".pb2-record.state");
    CHECK(std::filesystem::file_size(dir / ".pb2-record.state") == 9);
    c.service.unprotect_recording();
    erase_tree(c, session);
    CHECK(!std::filesystem::exists(dir));
    CHECK(std::filesystem::file_size(outside) == 5);
}

} // namespace

int main() {
    int status = 0;
    const auto run = [&](const auto& test, const char* name) {
        try {
            test();
        } catch (const std::exception& error) {
            std::cerr << name << ": " << error.what() << '\n';
            status = 1;
        }
    };
    run(test_read_across_metadata_publish, "PB2 atomic metadata replacement");
    run(test_erase_recordings, "PB2 erase recordings");
    run(test_active_record_localization, "PB2 active-record localization");
    run(test_storage_floors, "PB2 storage floors");
    try {
        Scratch scratch;
        test_io_and_reconnect(scratch.root / "geolocator");
        test_export_boundary(scratch);
    } catch (const std::exception& error) {
        std::cerr << "PB2 file service test failed: " << error.what() << '\n';
        status = 1;
    }
    return status;
}

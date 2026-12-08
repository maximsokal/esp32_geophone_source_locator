#pragma once

#include "pb2_storage_wire.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace pb2::storage {

// One in-flight filesystem request, serviced off the USB/acquisition loop.
class FileService {
public:
    static constexpr std::uint64_t default_reserve_bytes = 64ULL * 1024 * 1024;

    explicit FileService(std::string root, std::uint64_t reserve_bytes = default_reserve_bytes);
    ~FileService();

    bool valid() const noexcept;
    bool submit(std::uint32_t sequence, std::uint32_t generation,
                const std::uint8_t* payload, std::size_t length);
    bool take_response(std::uint32_t generation, std::vector<std::uint8_t>& payload);
    void reset_link(std::uint32_t generation);

    pb2_fs_status_t reserve_recording(const std::string& path, std::uint64_t finalize_allowance = 0);
    bool protect_recording(const std::string& path, std::uint64_t finalize_allowance = 0);
    void start_live_localization() noexcept;
    void stop_live_localization() noexcept;
    void unprotect_recording();
    bool has_recording_space(std::uint64_t bytes = 0) const;
    bool seal_and_sync();

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace pb2::storage

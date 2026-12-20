#pragma once
#include <cstdint>
#include <string>

namespace pb2 {
// The caller retains ownership of the descriptor and the immutable session lease.
bool calculate_archive(int samples_fd, const std::string& object_id, const std::string& session_id,
                       const std::string& geometry_json, const std::string& config_json,
                       std::uint64_t computed_at_ms, double search_horizontal_m, double search_below_m,
                       std::uint32_t sample_rate_hz, std::uint64_t samples_written, std::string& result_json,
                       int object_dir = -1, int session_dir = -1,
                       void (*progress)(std::uint32_t, void*) = nullptr, void* context = nullptr);
}

#pragma once

#include <cstdint>
#include <string>

namespace pb2::diagnostics {

struct RuntimeInfo {
    std::string app_version;
    std::string arch;
    std::string os_name;
    std::string board_target;
};

RuntimeInfo collect_runtime_info();

struct CpuTicks {
    std::uint64_t total = 0;
    std::uint64_t idle = 0;
};

std::string linux_load_summary(CpuTicks& previous);

} // namespace pb2::diagnostics

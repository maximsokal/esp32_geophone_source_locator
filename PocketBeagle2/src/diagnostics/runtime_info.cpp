#include "pb2/diagnostics/runtime_info.hpp"
#include "pb2/hardware/pinmap_a0.hpp"

#include <filesystem>
#include <fstream>
#include <sstream>

namespace pb2::diagnostics {

RuntimeInfo collect_runtime_info() {
    RuntimeInfo info{};
    info.app_version = "0.1.0";
    std::string diag;
    const auto rev = pb2::hardware::detect_board_revision(&diag);
    if (rev == pb2::hardware::BoardRevision::RevA1) {
        info.board_target = "PocketBeagle 2 Rev A1 (PB2VA1 / AM6254A)";
    } else if (rev == pb2::hardware::BoardRevision::RevA0Legacy) {
        info.board_target = "PocketBeagle 2 Rev A0 Legacy (AM6232)";
    } else {
        info.board_target = "PocketBeagle 2 Rev A1 (AM6254A) [host/unverified: " + diag + "]";
    }

#if defined(__aarch64__)
    info.arch = "aarch64";
#elif defined(__x86_64__) || defined(_M_X64)
    info.arch = "x86_64";
#else
    info.arch = "unknown";
#endif

#if defined(__linux__)
    info.os_name = "Linux";
#else
    info.os_name = "Non-Linux";
#endif

    return info;
}

std::string linux_load_summary(CpuTicks& previous) {
    std::ifstream stat("/proc/stat");
    std::string name;
    std::uint64_t user, nice, system, idle, iowait, irq, softirq, steal;
    std::string cpu = "na";
    if (stat >> name >> user >> nice >> system >> idle >> iowait >> irq >> softirq >> steal && name == "cpu") {
        const CpuTicks now{user + nice + system + idle + iowait + irq + softirq + steal, idle + iowait};
        if (previous.total != 0U && now.total > previous.total && now.idle >= previous.idle) {
            const auto elapsed = now.total - previous.total;
            const auto idle_ticks = now.idle - previous.idle;
            if (idle_ticks <= elapsed) cpu = std::to_string((elapsed - idle_ticks) * 100U / elapsed);
        }
        previous = now;
    }

    std::ifstream meminfo("/proc/meminfo");
    std::string line, ram = "na";
    std::uint64_t total = 0, available = 0;
    while (std::getline(meminfo, line)) {
        if (line.compare(0, 9, "MemTotal:") == 0) std::istringstream(line.substr(9)) >> total;
        if (line.compare(0, 13, "MemAvailable:") == 0 &&
            (std::istringstream(line.substr(13)) >> available) && total != 0U && available <= total) {
            ram = std::to_string(total - available) + "/" + std::to_string(total);
            break;
        }
    }

    std::string temp = "na";
    int highest = 0;
    bool have_temp = false;
    std::error_code error;
    std::filesystem::directory_iterator it("/sys/class/thermal", error), end;
    for (; !error && it != end; it.increment(error)) {
        if (it->path().filename().string().compare(0, 12, "thermal_zone") != 0) continue;
        int value;
        if (std::ifstream(it->path() / "temp") >> value && (!have_temp || value > highest)) {
            highest = value;
            have_temp = true;
        }
    }
    if (have_temp) temp = std::to_string(highest);
    return "cpu_pct=" + cpu + " ram_kib=" + ram + " thermal_max_mc=" + temp;
}

} // namespace pb2::diagnostics

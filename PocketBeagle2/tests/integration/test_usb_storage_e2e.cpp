#include "pb2/runtime/pipeline.hpp"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <thread>
#include <fcntl.h>
#include <pty.h>
#include <unistd.h>

extern "C" {
#include "pb2_remote_fs.h"
#include "pb2_uart_bridge.h"
}
#include "usb_storage_test_hal.h"

#define CHECK(condition) check((condition), #condition, __LINE__)

namespace {
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
namespace fs = std::filesystem;

void check(bool condition, const char* expression, int line)
{
    if (!condition) {
        std::cerr << line << ": " << expression << '\n';
        std::abort();
    }
}

void plug(const fs::path& device)
{
    int master, slave;
    char name[128];
    CHECK(::openpty(&master, &slave, name, nullptr, nullptr) == 0);
    CHECK(::fcntl(master, F_SETFL, O_NONBLOCK) == 0);
    fs::create_symlink(name, device);
    CHECK(::close(slave) == 0);
    test_usb_attach(master);
}

void unplug(const fs::path& device)
{
    CHECK(fs::remove(device));
    test_usb_attach(-1);
}

template<class Predicate>
bool wait_for(Predicate condition)
{
    const auto until = Clock::now() + 4s;
    while (!condition() && Clock::now() < until) std::this_thread::sleep_for(5ms);
    return condition();
}
}

int main()
{
    char temporary[] = "/tmp/pb2-usb-storage-XXXXXX";
    CHECK(::mkdtemp(temporary) != nullptr);
    const fs::path base(temporary);
    const auto root = base / "geolocator";
    const auto device = base / "esp";
    fs::create_directory(root);
    std::ofstream(root / "before") << "committed";

    pb2::runtime::PipelineConfig config;
    config.storage_root = root;
    config.uart_device = device;
    std::atomic<bool> stop{false};
    auto node = std::async(std::launch::async, [&] {
        return pb2::runtime::RuntimePipeline(config).run_storage_service(stop);
    });
    plug(device);
    CHECK(pb2_uart_bridge_init() == ESP_OK);
    CHECK(pb2_remote_fs_register() == ESP_OK);
    std::thread esp([&] {
        auto last_hello = Clock::now() - 1s;
        while (!stop.load()) {
            const auto now = Clock::now();
            pb2_uart_bridge_tick(std::chrono::duration_cast<std::chrono::milliseconds>(
                now.time_since_epoch()).count());
            pb2_uart_bridge_poll_once();
            if (now - last_hello >= 100ms) {
                pb2_uart_bridge_send_hello();
                last_hello = now;
            }
            pb2_uart_bridge_service_rpc();
            std::this_thread::sleep_for(1ms);
        }
    });
    CHECK(wait_for([] { return pb2_remote_fs_refresh(nullptr, nullptr) == ESP_OK; }));

    test_usb_drop(false, true);
    const auto started = Clock::now();
    auto move = std::async(std::launch::async, [] {
        const int result = test_usb_vfs()->dir->rename("/geolocator/before", "/geolocator/after");
        return std::pair(result, errno);
    });
    CHECK(wait_for([&] { return fs::exists(root / "after"); }));
    unplug(device);
    std::this_thread::sleep_until(started + 1850ms);
    CHECK(move.wait_for(0ms) != std::future_status::ready);
    test_usb_drop(false, false);
    plug(device);
    CHECK(move.wait_for(4s) == std::future_status::ready);
    const auto [result, error] = move.get();
    if (result != 0) std::cerr << "rename result after reconnect: errno=" << error << '\n';
    CHECK(result == 0);
    CHECK(!fs::exists(root / "before"));
    std::ifstream saved(root / "after");
    std::string content;
    CHECK(std::getline(saved, content) && content == "committed");

    /* A receipt lookup cannot execute a request that never reached PB2. */
    test_usb_drop(true, false);
    const auto missing_started = Clock::now();
    auto missing = std::async(std::launch::async, [] {
        const int mkdir_result = test_usb_vfs()->dir->mkdir("/geolocator/never-delivered", 0750);
        return std::pair(mkdir_result, errno);
    });
    std::this_thread::sleep_for(100ms);
    unplug(device);
    std::this_thread::sleep_until(missing_started + 1850ms);
    CHECK(missing.wait_for(0ms) != std::future_status::ready);
    test_usb_drop(false, false);
    plug(device);
    CHECK(missing.wait_for(4s) == std::future_status::ready);
    const auto [missing_result, missing_error] = missing.get();
    CHECK(missing_result == -1 && missing_error == ETIMEDOUT);
    CHECK(!fs::exists(root / "never-delivered"));

    stop = true;
    esp.join();
    CHECK(node.get());
    unplug(device);
    pb2_uart_bridge_deinit();
    fs::remove_all(base);
    return 0;
}

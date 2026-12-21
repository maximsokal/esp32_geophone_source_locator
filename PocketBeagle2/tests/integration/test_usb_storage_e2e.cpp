#include "pb2/runtime/pipeline.hpp"
#include "pb2/cJSON.h"
#include "pb2/transport/uart_transport.hpp"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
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
#include "pb2_storage_wire.h"
#include "pb2_uart_bridge.h"
}
#include "usb_storage_test_hal.h"

#define CHECK(condition) check((condition), #condition, __LINE__)

static std::atomic<bool> received_summary{false};
static std::atomic<bool> received_safe{false};

extern "C" void pb2_test_log_info(const char* tag, const char* format, ...)
{
    if (std::strcmp(tag, "PB2_BRIDGE") != 0) return;
    char line[PB2_PROTO_MAX_PAYLOAD + 32];
    va_list args;
    va_start(args, format);
    std::vsnprintf(line, sizeof(line), format, args);
    va_end(args);
    if (std::strstr(line, "PB2_STATUS SUMMARY pb2_crc=") && std::strstr(line, "ram_kib=")) received_summary = true;
    if (std::strstr(line, "PB2_SHUTDOWN SAFE")) received_safe = true;
}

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

void check_shutdown_after_late_usb(const fs::path& device)
{
    CHECK(pb2_uart_bridge_init() == ESP_OK);
    // Shutdown begins before Linux has enumerated.
    pb2_shutdown_decision_t decision{};
    CHECK(pb2_uart_bridge_request_shutdown_via_task(50U, &decision) == ESP_OK);
    CHECK(!decision.allow_power_cut);

    plug(device);
    pb2::transport::UartTransport peer;
    CHECK(peer.open_device(device.string(), 115200U));
    std::uint32_t peer_boot = 35U;
    std::uint32_t seq = 1U;
    auto send = [&](std::uint8_t type, std::uint32_t session, const std::uint8_t* data, std::uint16_t size,
                    std::uint8_t flags = 0U) {
        CHECK(peer.enqueue_frame({PB2_PROTO_VERSION, type, flags, seq++, peer_boot, session, size}, data));
        CHECK(peer.drain_tx(500U));
    };
    auto next_request = [&] {
        pb2_frame_header_t request{};
        CHECK(wait_for([&] {
            pb2_uart_bridge_poll_once();
            pb2_uart_bridge_service_pending_shutdown_request();
            CHECK(peer.poll_once(0, [&](const pb2_frame_header_t& hdr, const std::uint8_t*) {
                if (hdr.msg_type == PB2_MSG_SHUTDOWN_REQUEST) request = hdr;
            }));
            return request.sequence != 0U;
        }));
        return request;
    };
    send(PB2_MSG_CAPABILITIES, 0U, nullptr, 0U);
    const auto old_request = next_request();
    const pb2_error_payload_t writer_failure{old_request.sequence, PB2_ERROR_SHUTDOWN_FAILED, 1U};
    std::uint8_t error_data[16];
    std::uint16_t error_size = 0U;
    const pb2_error_payload_t unrelated{old_request.sequence, 1U, 1U};
    CHECK(pb2_encode_error(&unrelated, error_data, sizeof(error_data), &error_size) == PB2_PROTO_OK);
    send(PB2_MSG_ERROR, old_request.session_epoch, error_data, error_size);
    pb2_uart_bridge_poll_once();
    pb2_uart_bridge_stats_t stats{};
    pb2_uart_bridge_get_stats(&stats);
    CHECK(!stats.pb2_shutdown_writer_error);

    CHECK(pb2_encode_error(&writer_failure, error_data, sizeof(error_data), &error_size) == PB2_PROTO_OK);
    send(PB2_MSG_ERROR, old_request.session_epoch, error_data, error_size);
    pb2_uart_bridge_poll_once();
    CHECK(pb2_uart_bridge_request_shutdown_via_task(50U, &decision) == ESP_OK);
    CHECK(!decision.allow_power_cut);
    pb2_uart_bridge_get_stats(&stats);
    CHECK(stats.pb2_shutdown_writer_error);

    // The first peer vanished after reporting a writer error. The new boot must
    // receive its own request while the same ESP32 shutdown remains pending.
    peer.close_device();
    unplug(device);
    pb2_uart_bridge_poll_once();
    CHECK(pb2_uart_bridge_request_shutdown_via_task(50U, &decision) == ESP_OK);
    CHECK(!decision.allow_power_cut);
    plug(device);
    CHECK(peer.open_device(device.string(), 115200U));
    ++peer_boot;
    pb2_uart_bridge_set_shutdown_active(false);
    send(PB2_MSG_CAPABILITIES, 0U, nullptr, 0U);
    pb2_uart_bridge_poll_once();
    CHECK(!pb2_uart_bridge_service_pending_shutdown_request());
    pb2_uart_bridge_set_shutdown_active(true);
    const auto request = next_request();
    CHECK(request.sequence != old_request.sequence);

    std::uint8_t receipt[4];
    pb2_storage_put_u32(receipt, request.sequence);
    send(PB2_MSG_SHUTDOWN_READY, request.session_epoch, receipt, sizeof(receipt));
    pb2_uart_bridge_poll_once();
    CHECK(pb2_uart_bridge_request_shutdown_via_task(50U, &decision) == ESP_OK);
    CHECK(!decision.allow_power_cut);

    // Drop SAFE after READY. Diagnostics keep the request identity and
    // never authorize a cut or send a new request on ordinary timeout.
    pb2_uart_bridge_set_shutdown_active(false);
    CHECK(!pb2_uart_bridge_service_pending_shutdown_request());
    CHECK(pb2_uart_bridge_request_shutdown_via_task(0U, &decision) == ESP_OK);
    CHECK(!decision.allow_power_cut);
    pb2_uart_bridge_set_shutdown_active(true);
    CHECK(!pb2_uart_bridge_service_pending_shutdown_request());

    send(PB2_MSG_SHUTDOWN_SAFE, request.session_epoch + 1U, receipt, sizeof(receipt));
    pb2_uart_bridge_poll_once();
    CHECK(pb2_uart_bridge_request_shutdown_via_task(50U, &decision) == ESP_OK);
    CHECK(!decision.allow_power_cut);

    pb2_storage_put_u32(receipt, old_request.sequence);
    send(PB2_MSG_SHUTDOWN_SAFE, request.session_epoch, receipt, sizeof(receipt));
    pb2_uart_bridge_poll_once();
    CHECK(pb2_uart_bridge_request_shutdown_via_task(50U, &decision) == ESP_OK);
    CHECK(!decision.allow_power_cut);

    // A delayed frame from the old boot may not authorize power-off or
    // invalidate the new peer's matching READY and outstanding request.
    --peer_boot;
    pb2_storage_put_u32(receipt, old_request.sequence);
    send(PB2_MSG_SHUTDOWN_SAFE, old_request.session_epoch, receipt, sizeof(receipt));
    pb2_uart_bridge_poll_once();
    CHECK(pb2_uart_bridge_request_shutdown_via_task(50U, &decision) == ESP_OK);
    CHECK(!decision.allow_power_cut);
    ++peer_boot;

    // The request and PB2 boot still match, but ESP32 has moved to a new session.
    const auto replacement_epoch = request.session_epoch + 1U;
    pb2_uart_bridge_set_epochs(0U, replacement_epoch);
    pb2_storage_put_u32(receipt, request.sequence);
    send(PB2_MSG_SHUTDOWN_SAFE, request.session_epoch, receipt, sizeof(receipt));
    pb2_uart_bridge_poll_once();
    CHECK(pb2_uart_bridge_request_shutdown_via_task(0U, &decision) == ESP_OK);
    CHECK(!decision.allow_power_cut);

    const auto replacement = next_request();
    CHECK(replacement.session_epoch == replacement_epoch);
    CHECK(replacement.sequence != request.sequence);
    pb2_storage_put_u32(receipt, replacement.sequence);
    send(PB2_MSG_SHUTDOWN_READY, replacement.session_epoch, receipt, sizeof(receipt));
    pb2_uart_bridge_poll_once();
    CHECK(pb2_uart_bridge_request_shutdown_via_task(0U, &decision) == ESP_OK);
    CHECK(!decision.allow_power_cut);
    send(PB2_MSG_SHUTDOWN_SAFE, replacement.session_epoch, receipt, sizeof(receipt));
    pb2_uart_bridge_poll_once();
    CHECK(pb2_uart_bridge_request_shutdown_via_task(50U, &decision) == ESP_OK);
    CHECK(decision.allow_power_cut);
    CHECK(received_safe.load());
    send(PB2_MSG_SHUTDOWN_SAFE, replacement.session_epoch, receipt, sizeof(receipt));
    pb2_uart_bridge_poll_once();
    CHECK(pb2_uart_bridge_request_shutdown_via_task(0U, &decision) == ESP_OK);
    CHECK(decision.allow_power_cut);
    // A receipt cached before session rotation must not authorize GPIO18.
    pb2_uart_bridge_set_epochs(0U, replacement_epoch + 1U);
    CHECK(pb2_uart_bridge_request_shutdown_via_task(0U, &decision) == ESP_OK);
    CHECK(!decision.allow_power_cut);
    pb2_uart_bridge_set_epochs(0U, replacement_epoch);
    CHECK(pb2_uart_bridge_request_shutdown_via_task(0U, &decision) == ESP_OK);
    CHECK(!decision.allow_power_cut);

    const auto current = next_request();
    CHECK(current.sequence != replacement.sequence);
    pb2_storage_put_u32(receipt, current.sequence);
    send(PB2_MSG_SHUTDOWN_READY, current.session_epoch, receipt, sizeof(receipt));
    send(PB2_MSG_SHUTDOWN_SAFE, current.session_epoch, receipt, sizeof(receipt));
    pb2_uart_bridge_poll_once();
    CHECK(pb2_uart_bridge_request_shutdown_via_task(0U, &decision) == ESP_OK);
    CHECK(decision.allow_power_cut);
    static unsigned off_edges = 0;
    const auto assert_off = []() -> esp_err_t {
        ++off_edges;
        return ESP_OK;
    };

    // Enqueue a new PB2 boot's announcement before it can finish its handshake.
    ++peer_boot;
    const auto* open = reinterpret_cast<const std::uint8_t*>(PB2_STORAGE_LINK_OPEN);
    send(PB2_MSG_STORAGE_STATUS, 0U, open, sizeof(PB2_STORAGE_LINK_OPEN) - 1U,
         PB2_STORAGE_DIAGNOSTICS_V1);
    pb2_uart_bridge_poll_once();
    CHECK(pb2_uart_bridge_commit_shutdown(assert_off) == ESP_ERR_INVALID_STATE);
    CHECK(off_edges == 0);
    CHECK(pb2_uart_bridge_request_shutdown_via_task(0U, &decision) == ESP_OK);
    CHECK(!decision.allow_power_cut);
    CHECK(!pb2_uart_bridge_service_pending_shutdown_request());
    send(PB2_MSG_CAPABILITIES, 0U, nullptr, 0U);
    pb2_uart_bridge_poll_once();
    --peer_boot;
    send(PB2_MSG_SHUTDOWN_SAFE, current.session_epoch, receipt, sizeof(receipt));
    pb2_uart_bridge_poll_once();
    CHECK(pb2_uart_bridge_request_shutdown_via_task(0U, &decision) == ESP_OK);
    CHECK(!decision.allow_power_cut);
    ++peer_boot;
    const auto new_boot_request = next_request();
    CHECK(new_boot_request.sequence != current.sequence);
    pb2_storage_put_u32(receipt, new_boot_request.sequence);
    send(PB2_MSG_SHUTDOWN_READY, new_boot_request.session_epoch, receipt, sizeof(receipt));
    send(PB2_MSG_SHUTDOWN_SAFE, new_boot_request.session_epoch, receipt, sizeof(receipt));
    pb2_uart_bridge_poll_once();
    CHECK(pb2_uart_bridge_commit_shutdown(assert_off) == ESP_OK);
    CHECK(off_edges == 1);
    peer.close_device();
    unplug(device);
    pb2_uart_bridge_deinit();
}

void check_archive(const fs::path& root, const char* session, unsigned rate,
                   const std::atomic<unsigned>& changes, unsigned before)
{
    CHECK(changes == before);
    CHECK(wait_for([] { return pb2_uart_bridge_archive_supported(); }));
    const auto dir = root / "objects/OBJ_0001/sessions" / session;
    fs::create_directories(dir);
    pb2::storage::GeoseisWriterConfig cfg;
    cfg.base_path = dir / "samples.bin";
    cfg.enable_chunking = false;
    cfg.sample_rate_hz = rate;
    pb2::storage::GeoseisV2Writer writer;
    CHECK(writer.open(cfg));
    std::vector<pb2::acquisition::SampleFrame> frames(rate * 3 / 100);
    // Source (0.25, 0.4, 0.3) m in the orthogonal two-metre array below.
    unsigned arrivals[4];
    for (unsigned ch = 0; ch < 4; ++ch) {
        const double distance = std::hypot(.25 - (ch == 1 ? 2 : 0), .4 - (ch == 2 ? 2 : 0), .3 - (ch == 3 ? 2 : 0));
        arrivals[ch] = std::lround((.01 + distance / 340) * rate);
    }
    for (unsigned i = 0; i < frames.size(); ++i) {
        frames[i].source_sample_index = i;
        frames[i].timestamp_us = 5000000U + i * 1000000ULL / rate;
        for (unsigned ch = 0; ch < 4; ++ch)
            frames[i].channels[ch] = i >= arrivals[ch] && i < arrivals[ch] + rate / 2500 ? 1000 : int((i + ch) % 7U) - 3;
    }
    CHECK(writer.write_frames(frames.data(), frames.size()));
    CHECK(writer.flush());
    writer.close();
    std::ofstream(dir / "archive_input_1234.json") << R"({
        "attempt":"1234","object_id":"OBJ_0001","session_id":")" << session << R"(",
        "samples_written":")" << frames.size() << R"(","sample_rate_hz":)" << rate << R"(,"search_horizontal_m":0,"search_below_m":0,
        "geometry":{"geometry":{"anchored":true,"pods":[
            {"computed":true,"leveled":true,"x_mm":0,"y_mm":0,"z_mm":0,"computed_at_ms":1000},
            {"computed":true,"leveled":true,"x_mm":2000,"y_mm":0,"z_mm":0,"computed_at_ms":1000},
            {"computed":true,"leveled":true,"x_mm":0,"y_mm":2000,"z_mm":0,"computed_at_ms":1000},
            {"computed":true,"leveled":true,"x_mm":0,"y_mm":0,"z_mm":2000,"computed_at_ms":1000}]}},
        "config":{"propagation_speed_mps":340,"propagation_speed_uncertainty_mps":20,"timing_uncertainty_us":60,
            "sample_rate_hz":)" << rate << R"(,"noise_window_samples":50,"sta_window_samples":10,"lta_window_samples":100,
            "sta_lta_trigger_ratio":3,"refine_lookback_samples":10,"refine_lookahead_samples":10,
            "refine_amplitude_fraction":0.5,"snr_signal_window_samples":20,"minimum_snr":3,
            "semblance_window_half_span_samples":10}})";
    bool done = false;
    CHECK(pb2_uart_bridge_archive_submit("OBJ_0001", session, 1234) == ESP_OK);
    CHECK(wait_for([&] {
        uint8_t percent = 255;
        CHECK(pb2_uart_bridge_archive_poll_progress("OBJ_0001", session, 1234, &done, &percent) == ESP_OK);
        CHECK(done ? percent == 90 : (percent >= 5 && percent <= 85));
        return done;
    }));
    CHECK(changes == before + 2);
    const auto path = dir / "archive_result_1234.json";
    std::ifstream file(path);
    std::string json;
    CHECK(static_cast<bool>(std::getline(file, json)));
    cJSON* result = cJSON_Parse(json.c_str());
    CHECK(result && cJSON_GetArraySize(cJSON_GetObjectItem(result, "runs")) > 0);
    CHECK(std::string(cJSON_GetStringValue(cJSON_GetObjectItem(result, "attempt"))) == "1234");
    bool located = false;
    cJSON* run;
    cJSON_ArrayForEach(run, cJSON_GetObjectItem(result, "runs")) {
        const auto method = cJSON_GetStringValue(cJSON_GetObjectItem(run, "method_name"));
        if (!method || std::strcmp(method, "tdoa_gauss_newton")) continue;
        CHECK(cJSON_IsTrue(cJSON_GetObjectItem(run, "solved")));
        auto* position = cJSON_GetObjectItem(run, "source_position");
        const auto axis = [&](const char* name) {
            auto* value = cJSON_GetObjectItem(position, name);
            CHECK(cJSON_IsNumber(value));
            return value->valuedouble;
        };
        CHECK(std::hypot(axis("x_m") - .25, axis("y_m") - .4, axis("z_m") - .3) < .2);
        located = true;
    }
    CHECK(located);
    cJSON_Delete(result);
    uint8_t stale = 77;
    CHECK(pb2_uart_bridge_archive_poll_progress("OBJ_0001", session, 1235, &done, &stale) == ESP_FAIL && !done);
    CHECK(stale == 0);
    fs::remove(path);
    CHECK(pb2_uart_bridge_archive_submit("OBJ_0001", session, 1234) == ESP_OK);
    CHECK(pb2_uart_bridge_archive_poll("OBJ_0001", session, 1234, &done) == ESP_OK && done);
    CHECK(!fs::exists(path));
    CHECK(changes == before + 2); // Cached retry, no compute.
    fs::copy_file(dir / "archive_input_1234.json", dir / "archive_input_1235.json");
    CHECK(pb2_uart_bridge_archive_submit("OBJ_0001", session, 1235) == ESP_OK);
    CHECK(wait_for([&] { return pb2_uart_bridge_archive_poll("OBJ_0001", session, 1235, &done) == ESP_FAIL; }));
    CHECK(!fs::exists(dir / "archive_result_1235.json"));
    CHECK(changes == before + 4); // Failed job released the CPU too.
}

// The reply proof has to be based on an ESP32 ACK for a fresh INFO response.
void check_fresh_storage_verification(const fs::path& base, const fs::path& device)
{
    const auto request = base / "storage-verify.request";
    const auto proof = base / "storage-verify.reply";
    const std::string old_nonce = "00000000-0000-0000-0000-000000000001";
    const std::string new_nonce = "00000000-0000-0000-0000-000000000002";
    const auto challenge = [&](const std::string& nonce) { std::ofstream(request) << nonce << ' ' << getpid() << '\n'; };
    const auto proved = [&](const std::string& nonce) {
        std::string actual;
        std::ifstream(proof) >> actual;
        return actual == nonce;
    };
    challenge(old_nonce);
    CHECK(wait_for([&] { return pb2_remote_fs_refresh(nullptr, nullptr) == ESP_OK && wait_for([&] { return proved(old_nonce); }); }));
    std::uint8_t old_wire[128], held_wire[128], decoded[128];
    const auto old_size = test_usb_last_info_ack(old_wire, sizeof(old_wire));
    CHECK(old_size > 1U);
    std::size_t size = 0U;
    CHECK(pb2_cobs_decode(old_wire, old_size - 1U, decoded, sizeof(decoded), &size) == PB2_PROTO_OK);
    pb2_frame_header_t old_header{};
    const std::uint8_t* payload;
    CHECK(pb2_frame_decode(decoded, size, &old_header, &payload) == PB2_PROTO_OK);
    pb2_ack_payload_t old_ack{};
    CHECK(pb2_decode_ack(payload, old_header.payload_len, &old_ack) == PB2_PROTO_OK);

    unplug(device);
    CHECK(wait_for([&] {
        pb2_uart_bridge_stats_t link{};
        pb2_uart_bridge_get_stats(&link);
        return !fs::exists(proof) && !link.peer_connected && !pb2_uart_bridge_archive_supported();
    }));
    challenge(new_nonce);
    test_usb_hold_info_ack(true);
    plug(device);
    std::size_t held_size = 0U;
    CHECK(wait_for([&] {
        if (pb2_remote_fs_refresh(nullptr, nullptr) != ESP_OK) return false;
        held_size = test_usb_last_info_ack(held_wire, sizeof(held_wire));
        return held_size > 1U && (held_size != old_size || std::memcmp(held_wire, old_wire, held_size) != 0);
    }));
    CHECK(pb2_cobs_decode(held_wire, held_size - 1U, decoded, sizeof(decoded), &size) == PB2_PROTO_OK);
    pb2_frame_header_t current{};
    CHECK(pb2_frame_decode(decoded, size, &current, &payload) == PB2_PROTO_OK);
    pb2_ack_payload_t current_ack{};
    CHECK(pb2_decode_ack(payload, current.payload_len, &current_ack) == PB2_PROTO_OK);
    CHECK(current_ack.acked_sequence != old_ack.acked_sequence);

    // Use the currently accepted link header but an old reply reference.
    // This must be rejected even if the decoder accepts the frame sequence.
    std::uint8_t bad_ack[16], wire[128];
    CHECK(pb2_encode_ack(&old_ack, bad_ack, sizeof(bad_ack), &current.payload_len) == PB2_PROTO_OK);
    CHECK(pb2_wire_encode(&current, bad_ack, wire, sizeof(wire), &size) == PB2_PROTO_OK);
    CHECK(test_usb_inject(wire, size));
    std::this_thread::sleep_for(100ms);
    CHECK(!fs::exists(proof));
    test_usb_hold_info_ack(false);
    CHECK(pb2_remote_fs_refresh(nullptr, nullptr) == ESP_OK);
    CHECK(wait_for([&] { return proved(new_nonce); }));
}

void check_remote_contents(const char* path, const std::string& expected)
{
    const auto* vfs = test_usb_vfs();
    const auto file = vfs->open(path, O_RDONLY, 0);
    CHECK(file >= 0);
    char data[32];
    const auto bytes = vfs->read(file, data, sizeof(data));
    CHECK(bytes >= 0 && std::string(data, static_cast<std::size_t>(bytes)) == expected);
    CHECK(vfs->close(file) == 0);
}

void check_link_open(const fs::path& device)
{
    CHECK(pb2_uart_bridge_init() == ESP_OK);
    plug(device);
    pb2::transport::UartTransport peer;
    CHECK(peer.open_device(device.string(), 115200U));
    pb2_uart_bridge_poll_once();
    pb2_uart_bridge_clear_reconnect_hello_flag();
    // Drive the same bridge step as pb2_usb, with no queued INFO or heartbeat.
    std::uint64_t now = 100U;
    auto step = [&] {
        pb2_uart_bridge_tick(now);
        pb2_uart_bridge_poll_once();
        return pb2_uart_bridge_service_hello();
    };
    auto send = [&](const pb2_frame_header_t& hdr, const std::uint8_t* payload) {
        CHECK(peer.enqueue_frame(hdr, payload));
        CHECK(peer.drain_tx(500U));
    };
    constexpr char announcement[] = "LINK_OPEN";
    auto announce = [&](std::uint32_t seq, std::uint32_t boot, std::uint32_t session = 0U) {
        send({PB2_PROTO_VERSION, PB2_MSG_STORAGE_STATUS, PB2_STORAGE_DIAGNOSTICS_V1,
              seq, boot, session, sizeof(announcement) - 1U}, reinterpret_cast<const std::uint8_t*>(announcement));
    };
    auto read_hello = [&](bool expected) {
        pb2_frame_header_t hello{};
        CHECK(peer.poll_once(20, [&](const pb2_frame_header_t& hdr, const std::uint8_t*) {
            CHECK(hdr.msg_type == PB2_MSG_HELLO && hello.version == 0U);
            hello = hdr;
        }));
        CHECK((hello.version != 0U) == expected);
        return hello;
    };
    auto send_ack = [&](std::uint32_t boot, std::uint32_t session, std::uint32_t sequence, std::uint8_t type,
                        std::uint8_t status) {
        const pb2_ack_payload_t ack{sequence, type, status};
        std::uint8_t payload[16]{};
        std::uint16_t size = 0;
        CHECK(pb2_encode_ack(&ack, payload, sizeof(payload), &size) == PB2_PROTO_OK);
        send({PB2_PROTO_VERSION, PB2_MSG_ACK, 0U, 20U, boot, session, size}, payload);
    };
    auto send_capabilities = [&](std::uint32_t boot, std::uint32_t session) {
        const pb2_capabilities_payload_t cap{0xFFU, 115200U, 2U, 4U};
        std::uint8_t payload[16]{};
        std::uint16_t size = 0;
        CHECK(pb2_encode_capabilities(&cap, payload, sizeof(payload), &size) == PB2_PROTO_OK);
        send({PB2_PROTO_VERSION, PB2_MSG_CAPABILITIES, 0U, 19U, boot, session, size}, payload);
    };

    announce(1U, 45U, 3U); // Not a neutral announcement.
    CHECK(!step());
    read_hello(false);
    announce(2U, 45U);
    pb2_uart_bridge_poll_once();
    pb2_uart_bridge_stats_t stats{};
    pb2_uart_bridge_get_stats(&stats);
    CHECK(!stats.peer_connected);
    CHECK(stats.reconnect_pending_hello);

    // Local USB write reports success, but PB2 never receives the first HELLO.
    test_usb_drop(true, false);
    CHECK(!step());
    read_hello(false);
    test_usb_drop(false, false);
    CHECK(pb2_uart_bridge_send_heartbeat(now) == ESP_OK);
    read_hello(false);
    now += PB2_HELLO_INTERVAL_MS;
    CHECK(!step());
    CHECK(pb2_uart_bridge_send_heartbeat(now) == ESP_OK);
    const auto fallback = read_hello(true);
    send_capabilities(45U, fallback.session_epoch);
    send_ack(45U, fallback.session_epoch, fallback.sequence, PB2_MSG_HELLO, 0U);
    CHECK(!step());
    CHECK(!pb2_uart_bridge_archive_supported());
    CHECK(pb2_uart_bridge_archive_submit("OBJ_0001", "S000004", 1234) == ESP_ERR_INVALID_STATE);
    read_hello(true); // The legacy peer-connected transition still resends once.

    announce(4U, 45U); // Delivered only after a newer solicited CAPABILITIES.
    CHECK(!step());
    read_hello(false);

    // Same Linux service reopening its TTY while USB remains enumerated.
    announce(21U, 45U);
    CHECK(!step());
    const auto fresh = read_hello(true);
    announce(21U, 45U);
    announce(20U, 45U);
    CHECK(!step());
    read_hello(false);
    send_ack(45U, fresh.session_epoch, fresh.sequence + 1U, PB2_MSG_HELLO, 0U);
    send_ack(45U, fresh.session_epoch, fresh.sequence, PB2_MSG_PING, 0U);
    send_ack(45U, fresh.session_epoch + 1U, fresh.sequence, PB2_MSG_HELLO, 0U);
    send_ack(45U, fresh.session_epoch, fresh.sequence, PB2_MSG_HELLO, 1U);
    CHECK(!step());
    send_ack(45U, fresh.session_epoch, fresh.sequence, PB2_MSG_HELLO, 0U);
    CHECK(step());
    send_ack(45U, fresh.session_epoch, fresh.sequence, PB2_MSG_HELLO, 0U);
    announce(21U, 45U);
    CHECK(!step());
    read_hello(false);

    // The new PB2 boot changes the RPC generation only on real handshake traffic.
    const auto generation = pb2_uart_bridge_rpc_generation();
    announce(1U, 46U);
    CHECK(!step());
    CHECK(pb2_uart_bridge_rpc_generation() == generation);
    const auto restarted = read_hello(true);
    send_capabilities(46U, restarted.session_epoch);
    send_ack(46U, restarted.session_epoch, restarted.sequence, PB2_MSG_HELLO, 0U);
    CHECK(step());
    CHECK(pb2_uart_bridge_rpc_generation() != generation);
    announce(4U, 45U); // Delayed announcement from the retired boot.
    CHECK(!step());
    read_hello(false);

    announce(21U, 46U);
    CHECK(!step());
    const auto expired = read_hello(true);
    now += PB2_HELLO_INTERVAL_MS;
    send_ack(46U, expired.session_epoch, expired.sequence, PB2_MSG_HELLO, 0U);
    CHECK(!step());
    read_hello(false);
    peer.close_device();
    unplug(device);
    pb2_uart_bridge_deinit();
}
}

int main(int argc, char* argv[])
{
    char temporary[] = "/tmp/pb2-usb-storage-XXXXXX";
    CHECK(::mkdtemp(temporary) != nullptr);
    const fs::path base(temporary);
    const auto root = base / "geolocator";
    const auto device = base / "esp";
    if (argc == 2 && std::strcmp(argv[1], "link-open") == 0) {
        check_link_open(device);
        fs::remove_all(base);
        return 0;
    }
    const bool missing_pru = argc == 2 && std::strcmp(argv[1], "missing-pru") == 0;
    const bool verify_storage = argc == 2 && std::strcmp(argv[1], "verify-storage") == 0;
    if (verify_storage) CHECK(setenv("RUNTIME_DIRECTORY", base.c_str(), 1) == 0);
    fs::create_directory(root);
    std::ofstream(root / "before") << "committed";

    pb2::runtime::PipelineConfig config;
    config.storage_root = root;
    config.uart_device = device;
    std::atomic<unsigned> changes{0};
    config.cpu_ready_marker = base / "ready";
    config.set_cpu_busy = [&](bool busy) {
        const auto edge = changes.fetch_add(1);
        CHECK(busy == (edge % 2 == 0));
        return true;
    };
    if (missing_pru) {
        config.source_kind = pb2::runtime::PipelineSourceKind::PruLiveFile;
        config.pru_path = base / "missing-pru-shared-memory";
    }
    std::atomic<bool> stop{false};
    auto node = std::async(std::launch::async, [&] {
        return pb2::runtime::RuntimePipeline(config).run_storage_service(stop);
    });
    CHECK(pb2_uart_bridge_init() == ESP_OK);
    CHECK(pb2_remote_fs_register() == ESP_OK);
    std::thread esp([&] {
        auto last_heartbeat = Clock::now();
        while (!stop.load()) {
            const auto now = Clock::now();
            const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                now.time_since_epoch()).count();
            pb2_uart_bridge_tick(now_ms);
            pb2_uart_bridge_poll_once();
            pb2_uart_bridge_service_hello();
            if (now - last_heartbeat >= std::chrono::milliseconds(PB2_HELLO_INTERVAL_MS)) {
                pb2_uart_bridge_send_heartbeat(now_ms);
                last_heartbeat = now;
            }
            pb2_uart_bridge_service_rpc();
            if (missing_pru) pb2_uart_bridge_service_pending_shutdown_request();
            std::this_thread::sleep_for(1ms);
        }
    });
    CHECK(pb2_remote_fs_refresh(nullptr, nullptr) != ESP_OK);
    CHECK(!pb2_remote_fs_available());
    plug(device);
    CHECK(wait_for([] { return pb2_remote_fs_refresh(nullptr, nullptr) == ESP_OK; }));
    check_remote_contents("/geolocator/before", "committed");
    CHECK(changes == 1);
    std::ofstream(config.cpu_ready_marker) << "ready";
    CHECK(wait_for([&] { return changes == 2; }));
    CHECK(wait_for([] {
        pb2_uart_bridge_log_diagnostics();
        return received_summary.load();
    }));

    if (missing_pru) {
        // A lost acquisition source does not prevent real PB2 storage service
        // from answering INFO and read requests over USB CDC transport.
        pb2_shutdown_decision_t decision{};
        CHECK(pb2_uart_bridge_request_shutdown_via_task(500U, &decision) == ESP_OK);
        CHECK(!decision.allow_power_cut);
        CHECK(wait_for([] {
            pb2_uart_bridge_stats_t stats{};
            pb2_uart_bridge_get_stats(&stats);
            return stats.pb2_shutdown_writer_error;
        }));
        // The actual Linux worker refuses to make a boot-time shutdown token
        // for the fixture's private /tmp TTY. It sends the correlated error.
        CHECK(!node.get());
        CHECK(changes == 3);
        stop = true;
        esp.join();
        unplug(device);
        pb2_uart_bridge_deinit();
        fs::remove_all(base);
        return 0;
    }

    if (verify_storage) {
        check_fresh_storage_verification(base, device);
        stop = true;
        esp.join();
        CHECK(node.get());
        unplug(device);
        pb2_uart_bridge_deinit();
        fs::remove_all(base);
        return 0;
    }

    check_archive(root, "S000004", 50000, changes, 2);
    check_archive(root, "S000005", 200000, changes, 6);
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
    // The recovered rename confirms the previous receipt. Verify the new
    // link can service a normal RPC before simulating another outage.
    CHECK(wait_for([] { return pb2_remote_fs_refresh(nullptr, nullptr) == ESP_OK; }));
    test_usb_drop(true, false);
    const auto missing_started = Clock::now();
    auto missing = std::async(std::launch::async, [] {
        const int mkdir_result = test_usb_vfs()->dir->mkdir("/geolocator/never-delivered", 0750);
        return std::pair(mkdir_result, errno);
    });
    // Disconnect only once the simulated link actually dropped the first
    // epoch-bound mkdir. A pending, unsent RPC has no receipt to query.
    CHECK(wait_for(test_usb_dropped_mkdir));
    CHECK(missing.wait_for(0ms) != std::future_status::ready);
    unplug(device);
    std::this_thread::sleep_until(missing_started + 1850ms);
    CHECK(missing.wait_for(0ms) != std::future_status::ready);
    test_usb_drop(false, false);
    plug(device);
    CHECK(missing.wait_for(4s) == std::future_status::ready);
    const auto [missing_result, missing_error] = missing.get();
    CHECK(missing_result == -1 && missing_error == ETIMEDOUT);
    CHECK(!fs::exists(root / "never-delivered"));
    CHECK(wait_for([] { return pb2_remote_fs_refresh(nullptr, nullptr) == ESP_OK; }));
    check_remote_contents("/geolocator/after", "committed");

    // Disconnect after the read request is on the wire, with its reply lost.
    const auto* vfs = test_usb_vfs();
    const int fd = vfs->open("/geolocator/after", O_RDONLY, 0);
    CHECK(fd >= 0);
    char prefix[3];
    CHECK(vfs->read(fd, prefix, sizeof(prefix)) == 3 && std::string(prefix, 3) == "com");
    const auto requests = test_usb_read_requests();
    test_usb_drop(false, true);
    char tail[] = "!!!!!!";
    auto interrupted = std::async(std::launch::async, [&] {
        const auto n = vfs->read(fd, tail, 6);
        return std::pair(n, errno);
    });
    CHECK(wait_for([&] { return test_usb_read_requests() > requests; }));
    CHECK(interrupted.wait_for(0ms) != std::future_status::ready);
    unplug(device);
    CHECK(interrupted.wait_for(4s) == std::future_status::ready);
    const auto [bytes, read_error] = interrupted.get();
    CHECK(bytes == -1 && (read_error == EIO || read_error == ETIMEDOUT));
    CHECK(std::string(tail, 6) == "!!!!!!");
    test_usb_drop(false, false);
    plug(device);
    CHECK(wait_for([] { return pb2_remote_fs_refresh(nullptr, nullptr) == ESP_OK; }));
    CHECK(vfs->read(fd, tail, 6) == -1 && errno == EBADF);
    CHECK(vfs->close(fd) == -1 && errno == EBADF);
    check_remote_contents("/geolocator/after", "committed");

    stop = true;
    esp.join();
    CHECK(node.get());
    CHECK(changes == 11);
    unplug(device);
    pb2_uart_bridge_deinit();
    check_shutdown_after_late_usb(device);
    fs::remove_all(base);
    return 0;
}

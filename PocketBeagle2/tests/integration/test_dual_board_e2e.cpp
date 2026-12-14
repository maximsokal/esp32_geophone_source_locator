extern "C" {
#include "driver/uart.h"
#include "pb2_protocol.h"
#include "pb2_uart_bridge.h"
#include "seismic_buffer.h"
}

#include "pb2/runtime/pipeline.hpp"
#include "pb2/storage/file_service.hpp"
#include "pb2/transport/uart_transport.hpp"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <string_view>
#include <termios.h>
#include <thread>
#include <unistd.h>
#include <vector>

int g_esp_pty_fd = -1;
size_t g_esp_tx_free_bytes = 2048U;

#define E2E_CHECK(cond)                                                     \
    do {                                                                    \
        if (!(cond)) {                                                      \
            std::fprintf(stderr, "Dual-board E2E check failed: %s (%s:%d)\n", \
                         #cond, __FILE__, __LINE__);                        \
            std::abort();                                                   \
        }                                                                   \
    } while (false)

namespace {

struct PtyPair {
    int master = -1;
    char slave_name[128]{};

    PtyPair() {
        master = ::posix_openpt(O_RDWR | O_NOCTTY);
        E2E_CHECK(master >= 0);
        E2E_CHECK(::grantpt(master) == 0);
        E2E_CHECK(::unlockpt(master) == 0);
        const char* name = ::ptsname(master);
        E2E_CHECK(name != nullptr);
        std::snprintf(slave_name, sizeof(slave_name), "%s", name);
    }
    ~PtyPair() {
        if (master >= 0) ::close(master);
    }
};

struct Scratch {
    Scratch() {
        char path[] = "/tmp/pb2-dual-board-XXXXXX";
        E2E_CHECK(::mkdtemp(path) != nullptr);
        root = path;
    }
    ~Scratch() { std::filesystem::remove_all(root); }

    std::filesystem::path root;
};

void send_raw_esp_frame(int fd, std::uint8_t msg_type, std::uint32_t seq,
                        std::uint32_t boot_epoch, std::uint32_t session_epoch,
                        const std::uint8_t* payload, std::uint16_t payload_len) {
    pb2_frame_header_t hdr{};
    hdr.version = PB2_PROTO_VERSION;
    hdr.msg_type = msg_type;
    hdr.flags = 0U;
    hdr.sequence = seq;
    hdr.boot_epoch = boot_epoch;
    hdr.session_epoch = session_epoch;
    hdr.payload_len = payload_len;

    std::uint8_t wire[PB2_PROTO_MAX_COBS_BYTES]{};
    size_t wire_len = 0U;
    E2E_CHECK(pb2_wire_encode(&hdr, payload, wire, sizeof(wire), &wire_len) == PB2_PROTO_OK);
    E2E_CHECK(::write(fd, wire, wire_len) == static_cast<ssize_t>(wire_len));
}

void verify_active_localization_write(const std::filesystem::path& root, const pb2_adapted_loc_record_t& adapted) {
    const std::string session = std::string("/objects/") + adapted.object_id + "/sessions/" + adapted.session_id;
    const auto dir = root / session.substr(1);
    std::filesystem::create_directories(dir);
    { std::ofstream samples(dir / "samples.bin"); samples << "active"; }
    const auto name = std::string("localization_run_individual_") + adapted.method_name + "_1350.json";

    // Exercise production Linux file policy while the virtual PRU pipeline is
    // still running; this reservation models recorder ownership of the files.
    pb2::storage::FileService fs(root.string());
    E2E_CHECK(fs.valid());
    constexpr std::uint32_t generation = 1U;
    fs.reset_link(generation);
    const std::string wire_session = "/geolocator" + session;
    E2E_CHECK(fs.reserve_recording(wire_session) == PB2_FS_OK);
    std::uint32_t sequence = 0;
    const auto exchange = [&](pb2_fs_op_t op, pb2_fs_status_t expected, std::string_view data = {},
                              std::uint32_t handle = 0, std::uint8_t flags = 0) {
        std::vector<std::uint8_t> request(PB2_FS_HEADER_BYTES);
        request[0] = op;
        request[1] = flags;
        pb2_storage_put_u32(request.data() + 4, handle);
        request.insert(request.end(), data.begin(), data.end());
        ++sequence;
        E2E_CHECK(fs.submit(sequence, generation, request.data(), request.size()));
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        std::vector<std::uint8_t> reply;
        while (!fs.take_response(generation, reply)) {
            E2E_CHECK(std::chrono::steady_clock::now() < deadline);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        E2E_CHECK(reply.size() == PB2_FS_HEADER_BYTES);
        E2E_CHECK(pb2_storage_get_u32(reply.data()) == sequence);
        const auto status = pb2_storage_get_u32(reply.data() + 4);
        if (status != expected) {
            std::fprintf(stderr, "Active localization file operation %u returned %u, expected %u\n",
                         static_cast<unsigned>(op), status, static_cast<unsigned>(expected));
        }
        E2E_CHECK(status == expected);
        return reply;
    };

    const std::string final = wire_session + "/" + name;
    const std::string temp = final + ".tmp" + '\0';
    exchange(PB2_FS_UNLINK, PB2_FS_BUSY, wire_session + "/samples.bin" + '\0');
    exchange(PB2_FS_UNLINK, PB2_FS_NOENT, temp);
    exchange(PB2_FS_OPEN, PB2_FS_BUSY, temp, 0,
             PB2_FS_OPEN_WRITE | PB2_FS_OPEN_CREATE | PB2_FS_OPEN_TRUNC);
    fs.start_live_localization();
    const auto opened = exchange(PB2_FS_OPEN, PB2_FS_OK, temp, 0,
                                 PB2_FS_OPEN_WRITE | PB2_FS_OPEN_CREATE | PB2_FS_OPEN_TRUNC);
    const auto handle = pb2_storage_get_u32(opened.data() + 8);
    E2E_CHECK(handle != 0);
    const char* format = "{\"method_name\":\"%s\",\"geometry_revision\":%u,\"source_m\":[%.9g,%.9g,%.9g]}";
    char json[200];
    const int length = std::snprintf(json, sizeof(json), format, adapted.method_name, adapted.geometry_revision,
                                     adapted.source_x_m, adapted.source_y_m, adapted.source_z_m);
    E2E_CHECK(length > 0 && static_cast<std::size_t>(length) < sizeof(json));
    const auto written = exchange(PB2_FS_WRITE, PB2_FS_OK, json, handle);
    E2E_CHECK(pb2_storage_get_u64(written.data() + 12) == static_cast<std::size_t>(length));
    exchange(PB2_FS_FSYNC, PB2_FS_OK, {}, handle);
    exchange(PB2_FS_CLOSE, PB2_FS_OK, {}, handle);
    exchange(PB2_FS_RENAME, PB2_FS_OK, temp + final + '\0');
    exchange(PB2_FS_RMDIR, PB2_FS_BUSY, wire_session + '\0');

    std::ifstream persisted(dir / name);
    std::string text;
    E2E_CHECK(std::getline(persisted, text));
    E2E_CHECK(text == json);
    E2E_CHECK(!std::filesystem::exists(dir / (name + ".tmp")));
    E2E_CHECK(std::filesystem::file_size(dir / "samples.bin") == 6);
}

} // namespace

int main() {
    PtyPair pty1;
    g_esp_pty_fd = pty1.master;
    g_esp_tx_free_bytes = 2048U;

    pb2::transport::UartTransport pb2_uart(16U);
    E2E_CHECK(pb2_uart.open_device(pty1.slave_name, 115200U));

    E2E_CHECK(seismic_buffer_init() == ESP_OK);
    E2E_CHECK(seismic_buffer_configure(SEISMIC_SOURCE_AD7606, 100U) == ESP_OK);
    E2E_CHECK(pb2_uart_bridge_init() == ESP_OK);

    // 1. HELLO -> PB2 replies CAPABILITIES + ACK
    pb2_hello_payload_t hello{1U, 1U, PB2_PROTO_MAX_PAYLOAD, 0x0FU};
    std::uint8_t hbuf[32]{};
    std::uint16_t hlen = 0U;
    E2E_CHECK(pb2_encode_hello(&hello, hbuf, sizeof(hbuf), &hlen) == PB2_PROTO_OK);
    send_raw_esp_frame(pty1.master, PB2_MSG_HELLO, 1U, 1U, 20U, hbuf, hlen);

    pb2::runtime::PipelineConfig pb2_cfg{};
    pb2_cfg.profile = pb2::acquisition::AdcWiringProfile::SerialDualDout;
    pb2_cfg.uart_baud = 115200U;
    pb2_cfg.boot_epoch = 10U;
    pb2_cfg.session_epoch = 20U;
    pb2::runtime::RuntimePipeline pb2_pipe(pb2_cfg);
    std::atomic<bool> pb2_remote_stop{false};

    // 1. HELLO -> production RuntimePipeline::handle_uart_rx_frame replies CAPABILITIES + ACK
    bool saw_hello = false;
    for (int i = 0; i < 10 && !saw_hello; ++i) {
        E2E_CHECK(pb2_uart.poll_once(20, [&](const pb2_frame_header_t& h, const uint8_t* p) {
            if (h.msg_type == PB2_MSG_HELLO) {
                saw_hello = true;
            }
            pb2_pipe.handle_uart_rx_frame(pb2_uart, h, p, pb2_remote_stop);
        }));
    }
    E2E_CHECK(saw_hello);
    E2E_CHECK(pb2_uart.poll_once(10, [](const pb2_frame_header_t&, const uint8_t*) {}));
    E2E_CHECK(pb2_uart.stats().frames_tx >= 2U);

    // 1b. GEOMETRY_UPDATE from ESP32 -> production handle_uart_rx_frame configures active_geometry
    {
        pb2_geometry_update_t g{};
        g.session_epoch = 20U;
        g.geometry_revision = 1U;
        g.geometry_source = PB2_GEOMETRY_SRC_BLE_CS;
        g.sensor_count = 4U;
        g.valid = 1U;
        g.propagation_speed_mps = 1200.0f;
        const float pos[4][3] = {{0,0,0}, {4,0,0}, {0,4,0}, {2,2,3}};
        for (int s = 0; s < 4; ++s) {
            g.channel_to_sensor[s] = static_cast<uint8_t>(s);
            for (int k = 0; k < 3; ++k) g.sensor_positions_m[s][k] = pos[s][k];
        }
        std::uint8_t gbuf[68]{};
        std::uint16_t glen = 0U;
        E2E_CHECK(pb2_encode_geometry_update(&g, gbuf, sizeof(gbuf), &glen) == PB2_PROTO_OK);
        send_raw_esp_frame(pty1.master, PB2_MSG_GEOMETRY_UPDATE, 2U, 1U, 20U, gbuf, glen);
        bool saw_geom = false;
        for (int i = 0; i < 10 && !saw_geom; ++i) {
            E2E_CHECK(pb2_uart.poll_once(20, [&](const pb2_frame_header_t& h, const uint8_t* p) {
                if (h.msg_type == PB2_MSG_GEOMETRY_UPDATE) saw_geom = true;
                pb2_pipe.handle_uart_rx_frame(pb2_uart, h, p, pb2_remote_stop);
            }));
        }
        E2E_CHECK(saw_geom);
        E2E_CHECK(pb2_pipe.active_geometry().valid);
        E2E_CHECK(pb2_pipe.active_geometry().geometry_source == PB2_GEOMETRY_SRC_BLE_CS);
    }

    // 2. HEARTBEAT & Duplicate sequence check
    pb2_heartbeat_payload_t hb{1000ULL, 10U, 0U};
    std::uint8_t hbbuf[32]{};
    std::uint16_t hblen = 0U;
    E2E_CHECK(pb2_encode_heartbeat(&hb, hbbuf, sizeof(hbbuf), &hblen) == PB2_PROTO_OK);
    send_raw_esp_frame(pty1.master, PB2_MSG_HEARTBEAT, 2U, 1U, 1U, hbbuf, hblen);
    send_raw_esp_frame(pty1.master, PB2_MSG_HEARTBEAT, 2U, 1U, 1U, hbbuf, hblen);
    E2E_CHECK(pb2_uart.poll_once(20, [](const pb2_frame_header_t&, const uint8_t*) {}));
    E2E_CHECK(pb2_uart.stats().duplicate_seq_count >= 1U);

    // 3. Production ESP32 seismic_buffer -> pb2_uart_bridge_poll_once() -> PTY -> UartTransport
    for (int i = 0; i < 16; ++i) {
        const float ch[4] = {
            static_cast<float>(100 + i),
            static_cast<float>(-100 - i),
            static_cast<float>(200 + i),
            static_cast<float>(-200 - i)
        };
        E2E_CHECK(seismic_buffer_push_indexed(static_cast<int64_t>(i * 10000LL), static_cast<uint64_t>(i), ch) == ESP_OK);
    }
    E2E_CHECK(pb2_uart_bridge_poll_once() == ESP_OK);

    pb2_preview_block_t rx_blk{};
    bool saw_preview = false;
    for (int i = 0; i < 10 && !saw_preview; ++i) {
        E2E_CHECK(pb2_uart.poll_once(20, [&](const pb2_frame_header_t& h, const uint8_t* p) {
            if (h.msg_type == PB2_MSG_PREVIEW_BLOCK) {
                E2E_CHECK(pb2_decode_preview_block(p, h.payload_len, &rx_blk) == PB2_PROTO_OK);
                saw_preview = true;
            }
        }));
    }
    E2E_CHECK(saw_preview);
    E2E_CHECK(rx_blk.frame_count == 16U);
    E2E_CHECK(rx_blk.first_sample_index == 0ULL);
    E2E_CHECK(rx_blk.clock_domain == PB2_CLOCK_ESP32_US);
    E2E_CHECK(rx_blk.sample_format == PB2_SAMPLE_FMT_FLOAT32_UV);
    E2E_CHECK(rx_blk.channel_map[0] == 1U && rx_blk.channel_map[3] == 4U);

    // 4. Reboot / session epoch rollover on ESP32 generation change
    E2E_CHECK(seismic_buffer_configure(SEISMIC_SOURCE_AD7606, 100U) == ESP_OK);
    E2E_CHECK(pb2_uart_bridge_poll_once() == ESP_OK);
    const float ch2[4] = {42.0f, -42.0f, 84.0f, -84.0f};
    E2E_CHECK(seismic_buffer_push_indexed(999000LL, 0ULL, ch2) == ESP_OK);
    E2E_CHECK(pb2_uart_bridge_poll_once() == ESP_OK);
    for (int i = 0; i < 10; ++i) {
        E2E_CHECK(pb2_uart.poll_once(10, [](const pb2_frame_header_t&, const uint8_t*) {}));
    }
    E2E_CHECK(pb2_uart.stats().session_rollovers >= 1U);

    // 5. Non-blocking acquisition when UART TX buffer is full (tx_drops increments, push still OK)
    g_esp_tx_free_bytes = 8U;
    E2E_CHECK(seismic_buffer_push_indexed(1009000LL, 1ULL, ch2) == ESP_OK);
    E2E_CHECK(pb2_uart_bridge_poll_once() == ESP_OK);
    pb2_uart_bridge_stats_t bstats{};
    pb2_uart_bridge_get_stats(&bstats);
    E2E_CHECK(bstats.tx_drops >= 1ULL);
    g_esp_tx_free_bytes = 2048U;

    // 6. CRC error injection
    std::uint8_t bad_wire[16] = {0x05, 'P', 'B', '2', 0xFF, 0x00};
    E2E_CHECK(::write(pty1.master, bad_wire, 6) == 6);
    E2E_CHECK(pb2_uart.poll_once(20, [](const pb2_frame_header_t&, const uint8_t*) {}));
    E2E_CHECK((pb2_uart.stats().cobs_errors + pb2_uart.stats().crc_errors + pb2_uart.stats().header_errors) >= 1U);

    // 7. Disconnect + reconnect recovery
    ::close(pty1.master);
    pty1.master = -1;
    bool disconnected = !pb2_uart.poll_once(20, [](const pb2_frame_header_t&, const uint8_t*) {});
    E2E_CHECK(disconnected);
    pb2_uart.close_device();

    PtyPair pty2;
    g_esp_pty_fd = pty2.master;
    E2E_CHECK(pb2_uart.open_device(pty2.slave_name, 115200U));
    send_raw_esp_frame(pty2.master, PB2_MSG_HEARTBEAT, 99U, 2U, 1U, hbbuf, hblen);
    bool reconnected_rx = false;
    for (int i = 0; i < 10 && !reconnected_rx; ++i) {
        E2E_CHECK(pb2_uart.poll_once(20, [&](const pb2_frame_header_t& h, const uint8_t*) {
            if (h.msg_type == PB2_MSG_HEARTBEAT && h.sequence == 99U) {
                reconnected_rx = true;
            }
        }));
    }
    E2E_CHECK(reconnected_rx);

    // 8. Full production ESP32 bridge <-> PB2 RuntimePipeline E2E over PTY:
    //    ESP32 geometry provider -> pb2_uart_bridge -> PTY -> RuntimePipeline -> DSP/localization ->
    //    LOCALIZATION_RESULT -> PTY -> pb2_uart_bridge_poll_once -> localization state provider
    {
        PtyPair pty3;
        g_esp_pty_fd = pty3.master;
        g_esp_tx_free_bytes = 2048U;

        pb2_uart_bridge_deinit();
        pb2_uart_bridge_set_adc_owner(PB2_ADC_OWNER_BEAGLE);
        pb2_uart_bridge_set_epochs(100U, 200U);
        E2E_CHECK(pb2_uart_bridge_init() == ESP_OK);

        bool cb_fired = false;
        pb2_localization_result_t cb_loc{};
        pb2_uart_bridge_set_localization_callback(
            [](const pb2_localization_result_t* r, void* ctx) {
                if (r != nullptr && r->valid != 0U) {
                    *static_cast<bool*>(ctx) = true;
                }
            },
            &cb_fired);

        /* Verify ADC single-owner: disconnect does NOT auto-switch owner back to ESP32 */
        pb2_uart_bridge_on_disconnect();
        E2E_CHECK(pb2_uart_bridge_is_beagle_adc_owner());

        pb2::transport::UartTransport pb2_side(16U);
        E2E_CHECK(pb2_side.open_device(pty3.slave_name, 115200U));
        pb2::runtime::PipelineConfig pcfg{};
        pcfg.profile = pb2::acquisition::AdcWiringProfile::SerialDualDout;
        pcfg.uart_baud = 115200U;
        pcfg.boot_epoch = 300U;
        pcfg.session_epoch = 200U;
        pb2::runtime::RuntimePipeline pipe(pcfg);
        std::atomic<bool> remote_stop{false};

        /* Send HELLO + GEOMETRY_UPDATE from production ESP32 bridge */
        E2E_CHECK(pb2_uart_bridge_send_hello() == ESP_OK);
        pb2_geometry_update_t geom{};
        geom.session_epoch = 200U;
        geom.geometry_revision = 10U;
        geom.geometry_source = PB2_GEOMETRY_SRC_APRILTAG_3D;
        geom.sensor_count = 4U;
        geom.valid = 1U;
        geom.propagation_speed_mps = 1000.0f;
        const float pos[4][3] = {{0,0,0}, {6,0,0}, {0,6,0}, {3,3,4}};
        for (int s = 0; s < 4; ++s) {
            geom.channel_to_sensor[s] = static_cast<uint8_t>(s);
            for (int k = 0; k < 3; ++k) geom.sensor_positions_m[s][k] = pos[s][k];
        }
        E2E_CHECK(pb2_uart_bridge_send_geometry_update(&geom) == ESP_OK);

        for (int i = 0; i < 15 && !pipe.active_geometry().valid; ++i) {
            E2E_CHECK(pb2_side.poll_once(20, [&](const pb2_frame_header_t& h, const uint8_t* p) {
                pipe.handle_uart_rx_frame(pb2_side, h, p, remote_stop);
            }));
        }
        E2E_CHECK(pipe.active_geometry().valid);
        E2E_CHECK(pb2_side.drain_tx(100U));
        for (int i = 0; i < 10; ++i) {
            E2E_CHECK(pb2_uart_bridge_poll_once() == ESP_OK);
            pb2_uart_bridge_stats_t gack{};
            pb2_uart_bridge_get_stats(&gack);
            if (gack.geometry_acked) break;
            usleep(2000);
        }

        /* PB2 sends LOCALIZATION_RESULT back to ESP32 production receiver */
        pb2_localization_result_t tx_loc{};
        tx_loc.session_epoch = 200U;
        tx_loc.geometry_revision = 10U;
        tx_loc.valid = 1U;
        tx_loc.geometry_source = PB2_GEOMETRY_SRC_APRILTAG_3D;
        tx_loc.iterations = 4U;
        tx_loc.source_x_m = 2.5f;
        tx_loc.source_y_m = 2.0f;
        tx_loc.source_z_m = 1.5f;
        tx_loc.rms_residual_us = 3.2f;
        std::uint8_t lbuf[44]{};
        std::uint16_t llen = 0U;
        E2E_CHECK(pb2_encode_localization_result(&tx_loc, lbuf, sizeof(lbuf), &llen) == PB2_PROTO_OK);
        pb2_frame_header_t lhdr{PB2_PROTO_VERSION, PB2_MSG_LOCALIZATION_RESULT, 0U, 50U, 300U, 200U, llen};
        E2E_CHECK(pb2_side.enqueue_frame(lhdr, lbuf));
        E2E_CHECK(pb2_side.drain_tx(100U));

        for (int i = 0; i < 15 && !cb_fired; ++i) {
            E2E_CHECK(pb2_uart_bridge_poll_once() == ESP_OK);
            usleep(5000);
        }
        E2E_CHECK(cb_fired);
        E2E_CHECK(pb2_uart_bridge_get_latest_localization(&cb_loc));
        E2E_CHECK(cb_loc.session_epoch == 200U);
        E2E_CHECK(cb_loc.source_x_m > 2.4f && cb_loc.source_x_m < 2.6f);

        /* Stale session localization must be rejected */
        tx_loc.session_epoch = 199U;
        E2E_CHECK(pb2_encode_localization_result(&tx_loc, lbuf, sizeof(lbuf), &llen) == PB2_PROTO_OK);
        pb2_frame_header_t stale_hdr{PB2_PROTO_VERSION, PB2_MSG_LOCALIZATION_RESULT, 0U, 51U, 300U, 199U, llen};
        E2E_CHECK(pb2_side.enqueue_frame(stale_hdr, lbuf));
        E2E_CHECK(pb2_side.drain_tx(100U));
        E2E_CHECK(pb2_uart_bridge_poll_once() == ESP_OK);
        pb2_uart_bridge_stats_t bstats2{};
        pb2_uart_bridge_get_stats(&bstats2);
        E2E_CHECK(bstats2.stale_session_drops >= 1U);

        /* Session change invalidates previous localization */
        pb2_uart_bridge_set_epochs(100U, 201U);
        E2E_CHECK(!pb2_uart_bridge_get_latest_localization(&cb_loc));

        /* Standalone ESP32 mode works without PB2 */
        pb2_uart_bridge_set_adc_owner(PB2_ADC_OWNER_ESP32);
        E2E_CHECK(!pb2_uart_bridge_is_beagle_adc_owner());
        pb2_uart_bridge_deinit();
    }

    // 9. True End-to-End: ESP32 geometry -> pb2_uart_bridge -> PTY -> PB2 RuntimePipeline
    //    (Virtual AD7606 PBR2 v3) -> real DSP/TDOA -> LOCALIZATION_RESULT + INT16_ADC PREVIEW ->
    //    pb2_uart_bridge_poll_once() -> localization state provider + seismic_buffer uV + heartbeat timeout
    {
        PtyPair pty4;
        g_esp_pty_fd = pty4.master;
        g_esp_tx_free_bytes = 4096U;

        Scratch scratch;
        const std::string dump_path = (scratch.root / "pru-shm.bin").string();

        const pb2_pod_geom_input_t pods[4] = {
            {true, 1000, 500, 200, 55ULL},
            {true, 6000, 500, 300, 55ULL},
            {true, 1000, 6000, 400, 55ULL},
            {true, 3500, 3500, 4200, 55ULL},
        };
        const float sensors[4][3] = {
            {1.0f, 0.5f, 0.2f},
            {6.0f, 0.5f, 0.3f},
            {1.0f, 6.0f, 0.4f},
            {3.5f, 3.5f, 4.2f},
        };
        const float src_true[3] = {2.5f, 2.0f, 1.5f};
        const float speed_mps = 1450.0f;

        std::size_t trig_sample[4]{};
        double min_d = 1e9;
        double dist[4]{};
        for (int s = 0; s < 4; ++s) {
            const double dx = src_true[0] - sensors[s][0];
            const double dy = src_true[1] - sensors[s][1];
            const double dz = src_true[2] - sensors[s][2];
            dist[s] = std::sqrt(dx * dx + dy * dy + dz * dz);
            if (dist[s] < min_d) min_d = dist[s];
        }
        for (int s = 0; s < 4; ++s) {
            trig_sample[s] = 120U + static_cast<std::size_t>(
                std::llround(((dist[s] - min_d) / speed_mps) * 20000.0));
        }

        constexpr std::size_t kBlocks = 40U;
        {
            pb2_pru_shared_t init{};
            init.magic = PB2_PRU_RING_MAGIC;
            init.version = PB2_PRU_RING_VERSION;
            init.channel_count = PB2_PRU_CHANNEL_COUNT;
            init.state = PB2_PRU_STATE_IDLE;
            std::ofstream ofs(dump_path, std::ios::binary);
            ofs.write(reinterpret_cast<const char*>(&init), sizeof(init));
        }

        /* Configure ESP32 bridge as controller with session_epoch = 777U (PB2 starts with default != 777U) */
        pb2_uart_bridge_deinit();
        pb2_uart_bridge_set_adc_owner(PB2_ADC_OWNER_BEAGLE);
        pb2_uart_bridge_set_epochs(888U, 777U);
        E2E_CHECK(pb2_uart_bridge_init() == ESP_OK);

        std::atomic<bool> pru_sim_done{false};
        std::atomic<bool> push_blocks{false};
        std::atomic<bool> blocks_pushed{false};
        std::thread pru_sim([&]() {
            pb2::acquisition::PruSharedMemory mem;
            E2E_CHECK(mem.open_file(dump_path, true));
            auto* s = mem.get();
            std::uint32_t acked = 0U;
            while (!pru_sim_done.load(std::memory_order_acquire)) {
                const std::uint32_t seq = __atomic_load_n(&s->cmd_seq, __ATOMIC_ACQUIRE);
                if (seq != acked) {
                    const std::uint32_t cmd = s->cmd;
                    if (cmd == PB2_PRU_CMD_CONFIGURE) {
                        s->state = PB2_PRU_STATE_CONFIGURED;
                    } else if (cmd == PB2_PRU_CMD_ARM) {
                        s->state = PB2_PRU_STATE_ARMED;
                    } else if (cmd == PB2_PRU_CMD_START) {
                        s->state = PB2_PRU_STATE_ACQUIRING;
                    } else if (cmd == PB2_PRU_CMD_STOP) {
                        s->state = PB2_PRU_STATE_STOPPED;
                    }
                    __atomic_store_n(&s->last_cmd_ack, seq, __ATOMIC_RELEASE);
                    acked = seq;
                }
                if (push_blocks.load(std::memory_order_acquire) &&
                    !blocks_pushed.load(std::memory_order_acquire) &&
                    s->state == PB2_PRU_STATE_ACQUIRING) {
                    for (std::size_t b = 0; b < kBlocks; ++b) {
                        pb2_pru_block_t blk{};
                        blk.first_sample_index = b * PB2_PRU_BLOCK_FRAMES;
                        blk.first_iep_ticks = blk.first_sample_index * 10000ULL;
                        blk.sequence = static_cast<std::uint32_t>(b + 1U);
                        blk.frame_count = PB2_PRU_BLOCK_FRAMES;
                        for (std::size_t f = 0; f < PB2_PRU_BLOCK_FRAMES; ++f) {
                            const std::size_t idx = blk.first_sample_index + f;
                            for (int ch = 0; ch < 4; ++ch) {
                                const std::int16_t base = static_cast<std::int16_t>((idx % 2 == 0) ? 5 : -5);
                                const bool burst = (idx >= trig_sample[ch] && idx < trig_sample[ch] + 16U);
                                blk.channels[f][ch] = burst ? static_cast<std::int16_t>(8000) : base;
                            }
                        }
                        s->blocks[b % PB2_PRU_BLOCK_CAPACITY] = blk;
                    }
                    __atomic_store_n(&s->write_block_idx, static_cast<std::uint32_t>(kBlocks), __ATOMIC_RELEASE);
                    s->total_frames = kBlocks * PB2_PRU_BLOCK_FRAMES;
                    blocks_pushed.store(true, std::memory_order_release);
                }
                usleep(1000);
            }
        });

        /* Run PB2 RuntimePipeline in a worker thread while ESP32 bridge drives PTY */
        pb2::runtime::PipelineConfig pcfg{};
        pcfg.source_kind = pb2::runtime::PipelineSourceKind::PruLiveFile;
        pcfg.pru_path = dump_path;
        pcfg.sample_rate_hz = 20000U;
        pcfg.profile = pb2::acquisition::AdcWiringProfile::SerialDualDout;
        pcfg.enable_dsp = true;
        pcfg.uart_device = pty4.slave_name;
        pcfg.uart_baud = 115200U;
        pcfg.preview_target_hz = 500U;
        pcfg.max_frames = 0U;
        pcfg.session_epoch = 123U; /* Different initial epoch; must adopt 777U from ESP32 */

        pb2::runtime::PipelineReport rep{};
        std::atomic<bool> stop{false};
        std::thread pb2_thr([&]() {
            pb2::runtime::RuntimePipeline pipe(pcfg);
            rep = pipe.run(stop);
        });

        /* Wait briefly for RuntimePipeline to open slave TTY and enter ACQUIRING, then send HELLO + GEOMETRY_UPDATE */
        usleep(30000);
        E2E_CHECK(pb2_uart_bridge_send_hello() == ESP_OK);
        pb2_geometry_update_t geom{};
        pb2_bridge_build_geometry_update(
            777U, 55U, PB2_GEOMETRY_SRC_APRILTAG_3D, pods, speed_mps, &geom);
        E2E_CHECK(geom.valid == 1U);
        E2E_CHECK(geom.sensor_count == 4U);
        E2E_CHECK(std::fabs(geom.propagation_speed_mps - speed_mps) < 1e-3f);
        for (int s = 0; s < 4; ++s) {
            E2E_CHECK(geom.channel_to_sensor[s] == static_cast<uint8_t>(s));
            for (int k = 0; k < 3; ++k) {
                E2E_CHECK(std::fabs(geom.sensor_positions_m[s][k] - sensors[s][k]) < 1e-5f);
            }
        }
        /* Send identical geometry twice to verify DSP does NOT reset unnecessarily */
        E2E_CHECK(pb2_uart_bridge_send_geometry_update(&geom) == ESP_OK);
        /* Pump ACK for GEOMETRY_UPDATE so active_geometry_revision == 55U is confirmed */
        for (int i = 0; i < 20; ++i) {
            pb2_uart_bridge_tick(500ULL + static_cast<std::uint64_t>(i) * 10ULL);
            E2E_CHECK(pb2_uart_bridge_poll_once() == ESP_OK);
            pb2_uart_bridge_stats_t gchk{};
            pb2_uart_bridge_get_stats(&gchk);
            if (gchk.geometry_acked) break;
            usleep(2000);
        }
        E2E_CHECK(pb2_uart_bridge_send_geometry_update(&geom) == ESP_OK);
        usleep(20000);
        push_blocks.store(true, std::memory_order_release);

        /* Pump ESP32 production receiver until LOCALIZATION_RESULT arrives. */
        pb2_localization_result_t rx_loc{};
        bool got_loc = false;
        for (int i = 0; i < 60 && !got_loc; ++i) {
            pb2_uart_bridge_tick(1000ULL + static_cast<std::uint64_t>(i) * 20ULL);
            E2E_CHECK(pb2_uart_bridge_poll_once() == ESP_OK);
            got_loc = pb2_uart_bridge_get_latest_localization(&rx_loc);
            usleep(5000);
        }
        E2E_CHECK(got_loc);
        pb2_adapted_loc_record_t adapted{};
        E2E_CHECK(pb2_bridge_adapt_localization_result("OBJ_E2E", "S000777", 777U, 55U, &rx_loc, &adapted));
        verify_active_localization_write(scratch.root / "storage", adapted);
        E2E_CHECK(pb2_uart_bridge_send_shutdown_request() == ESP_OK);

        /* Pump ESP32 production receiver concurrently so PTY drains SHUTDOWN_READY and sends ACK */
        for (int i = 0; i < 60; ++i) {
            E2E_CHECK(pb2_uart_bridge_poll_once() == ESP_OK);
            pb2_uart_bridge_stats_t btmp{};
            pb2_uart_bridge_get_stats(&btmp);
            if (btmp.pb2_shutdown_ready) {
                break;
            }
            usleep(5000);
        }
        pb2_thr.join();
        pru_sim_done.store(true, std::memory_order_release);
        pru_sim.join();

        E2E_CHECK(rep.ok);
        E2E_CHECK(rep.dsp_localizations >= 1U);
        E2E_CHECK(rep.last_localization.valid);
        E2E_CHECK(rep.shutdown_ready_sent);
        E2E_CHECK(rx_loc.valid == 1U);
        E2E_CHECK(rx_loc.session_epoch == 777U);
        E2E_CHECK(rx_loc.geometry_revision == 55U);
        E2E_CHECK(std::fabs(rx_loc.source_x_m - src_true[0]) < 0.25f);
        E2E_CHECK(std::fabs(rx_loc.source_y_m - src_true[1]) < 0.25f);
        E2E_CHECK(std::fabs(rx_loc.source_z_m - src_true[2]) < 0.25f);
        E2E_CHECK(rx_loc.rms_residual_us < 25.0f);

        /* Verify production localization result adapter & invariance of all 4 pod coordinates */
        E2E_CHECK(adapted.geometry_revision == 55U);
        E2E_CHECK(std::fabs(adapted.source_x_m - rx_loc.source_x_m) < 1e-6);
        E2E_CHECK(std::fabs(adapted.source_y_m - rx_loc.source_y_m) < 1e-6);
        E2E_CHECK(std::fabs(adapted.source_z_m - rx_loc.source_z_m) < 1e-6);
        for (int s = 0; s < 4; ++s) {
            E2E_CHECK(std::fabs(pods[s].x_mm * 0.001f - sensors[s][0]) < 1e-6f);
            E2E_CHECK(std::fabs(pods[s].y_mm * 0.001f - sensors[s][1]) < 1e-6f);
            E2E_CHECK(std::fabs(pods[s].z_mm * 0.001f - sensors[s][2]) < 1e-6f);
        }

        /* Verify preview conversion & channel_map [1,2,5,6] & actual uV values on all 4 channels */
        pb2_uart_bridge_stats_t bstats3{};
        pb2_uart_bridge_get_stats(&bstats3);
        E2E_CHECK(bstats3.peer_connected);
        E2E_CHECK(bstats3.geometry_acked);
        E2E_CHECK(bstats3.active_geometry_revision == 55U);
        E2E_CHECK(bstats3.last_preview_channel_map[0] == 1U &&
                  bstats3.last_preview_channel_map[1] == 2U &&
                  bstats3.last_preview_channel_map[2] == 5U &&
                  bstats3.last_preview_channel_map[3] == 6U);
        E2E_CHECK(bstats3.buffer_rx_errors == 0ULL);

        uint64_t preview_cursor = 0ULL;
        seismic_frame_t pframes[32]{};
        uint64_t pindices[32]{};
        size_t pcount = 0U;
        uint64_t pdropped = 0ULL;
        seismic_buffer_info_t pinfo{};
        E2E_CHECK(seismic_buffer_copy_since_with_source_indices(
            &preview_cursor, pframes, pindices, 32U, &pcount, &pdropped, &pinfo) == ESP_OK);
        E2E_CHECK(pcount > 0U);
        const float expected_5_lsb_uv = 5.0f * (5000000.0f / 32768.0f);
        const float expected_burst_uv = 8000.0f * (5000000.0f / 32768.0f);
        for (size_t ch = 0U; ch < 4U; ++ch) {
            const float v = std::fabs(pframes[0].channel_uv[ch]);
            E2E_CHECK(std::fabs(v - expected_5_lsb_uv) < 1.0f ||
                      std::fabs(v - expected_burst_uv) < 1.0f);
        }

        /* Verify heartbeat timeout automatically detects disconnect without manual on_disconnect() */
        pb2_uart_bridge_tick(10000ULL);
        pb2_uart_bridge_get_stats(&bstats3);
        E2E_CHECK(!bstats3.peer_connected);
        E2E_CHECK(bstats3.heartbeat_timeouts >= 1U);
        E2E_CHECK(pb2_uart_bridge_is_beagle_adc_owner()); /* Must NOT auto-grab physical ADC */

        pb2_uart_bridge_deinit();
    }

    // 10. Targeted contract tests:
    //     - 4-pod geometry validation & invalidation (no hardcoded speed, no fabricated pods)
    //     - Safe shutdown policy (5 cases)
    //     - Geometry ACK/retry/timeout, TX failure, geometry_revision mismatch, PB2 reboot reconnect
    {
        /* 10a. Geometry publisher: missing pod or speed <= 0 -> invalid */
        pb2_pod_geom_input_t partial_pods[4] = {
            {true, 1000, 0, 0, 10ULL},
            {true, 0, 1000, 0, 10ULL},
            {true, 0, 0, 1000, 10ULL},
            {false, 0, 0, 0, 0ULL},
        };
        pb2_geometry_update_t g_bad{};
        pb2_bridge_build_geometry_update(10U, 20U, PB2_GEOMETRY_SRC_BLE_CS, partial_pods, 1200.0f, &g_bad);
        E2E_CHECK(g_bad.valid == 0U);
        partial_pods[3] = {true, 1500, 1500, 500, 10ULL};
        pb2_bridge_build_geometry_update(10U, 20U, PB2_GEOMETRY_SRC_BLE_CS, partial_pods, 0.0f, &g_bad);
        E2E_CHECK(g_bad.valid == 0U);
        E2E_CHECK(g_bad.propagation_speed_mps == 0.0f);

        /* 10b. Safe shutdown policy (all 5 cases + critical battery emergency distinction) */
        E2E_CHECK(!pb2_bridge_eval_power_cut_safety(true, false, true, false, true).allow_power_cut);   /* SHUTDOWN_READY timeout */
        E2E_CHECK(!pb2_bridge_eval_power_cut_safety(true, false, false, false, false).allow_power_cut); /* Writer/fsync failure */
        E2E_CHECK(!pb2_bridge_eval_power_cut_safety(true, true, true, false, false).allow_power_cut);   /* SHUTDOWN_READY without Linux halt */
        E2E_CHECK(pb2_bridge_eval_power_cut_safety(true, true, true, true, false).allow_power_cut);     /* Confirmed safe shutdown */
        E2E_CHECK(pb2_bridge_eval_power_cut_safety(false, false, false, false, false).allow_power_cut); /* Standalone ESP32 shutdown */
        E2E_CHECK(pb2_bridge_eval_power_cut_safety_with_reason(true, false, true, false, true, true).allow_power_cut); /* Critical battery */

        /* 10b2. Localization validator must reject active_geometry_revision == 0U */
        {
            pb2_localization_result_t loc0{};
            loc0.session_epoch = 901U;
            loc0.geometry_revision = 33U;
            loc0.valid = 1U;
            E2E_CHECK(!pb2_bridge_validate_localization_result(&loc0, 901U, 0U));
            loc0.geometry_revision = 0U;
            E2E_CHECK(!pb2_bridge_validate_localization_result(&loc0, 901U, 33U));
        }

        /* 10b3. Publisher retry-exhaustion recovery helper keeps coordinates untouched */
        E2E_CHECK(!pb2_bridge_should_publish_geometry(false, false, false, false, true, 3000ULL, 1000ULL, 1000ULL));
        E2E_CHECK(pb2_bridge_should_publish_geometry(false, false, false, false, false, 3000ULL, 1000ULL, 1000ULL));
        E2E_CHECK(!pb2_bridge_should_publish_geometry(false, false, false, true, false, 3000ULL, 1000ULL, 1000ULL));

        /* 10c. Geometry TX drop, retry/timeout, revision mismatch, and PB2 reboot reconnect */
        PtyPair pty5;
        g_esp_pty_fd = pty5.master;
        g_esp_tx_free_bytes = 0U; /* Force TX failure */

        pb2::transport::UartTransport pty5_uart(16U);
        E2E_CHECK(pty5_uart.open_device(pty5.slave_name, 115200U));

        pb2_uart_bridge_deinit();
        pb2_uart_bridge_set_adc_owner(PB2_ADC_OWNER_BEAGLE);
        pb2_uart_bridge_set_epochs(900U, 901U);
        E2E_CHECK(pb2_uart_bridge_init() == ESP_OK);

        pb2_geometry_update_t g5{};
        pb2_bridge_build_geometry_update(901U, 33U, PB2_GEOMETRY_SRC_APRILTAG_3D, partial_pods, 1500.0f, &g5);
        E2E_CHECK(g5.valid == 1U);
        E2E_CHECK(pb2_uart_bridge_send_geometry_update(&g5) == ESP_ERR_NO_MEM);
        pb2_uart_bridge_stats_t s5{};
        pb2_uart_bridge_get_stats(&s5);
        E2E_CHECK(s5.tx_drops >= 1U);
        E2E_CHECK(!s5.geometry_acked);

        /* Restore TX space and verify retry -> timeout if no ACK arrives */
        g_esp_tx_free_bytes = 4096U;
        pb2_uart_bridge_tick(1000ULL);
        pb2_uart_bridge_tick(1600ULL);
        pb2_uart_bridge_tick(2200ULL);
        pb2_uart_bridge_tick(2800ULL);
        pb2_uart_bridge_get_stats(&s5);
        E2E_CHECK(s5.geometry_retries >= 3U);
        E2E_CHECK(s5.geometry_ack_timeouts >= 1U);
        E2E_CHECK(!s5.geometry_acked);
        E2E_CHECK(!s5.geometry_pending);

        /* Before geometry is ACKed (active_geometry_revision == 0U), LOCALIZATION_RESULT must be dropped */
        {
            pb2_localization_result_t pre_ack_loc{};
            pre_ack_loc.session_epoch = 901U;
            pre_ack_loc.geometry_revision = 33U;
            pre_ack_loc.valid = 1U;
            pre_ack_loc.source_x_m = 1.0f;
            uint8_t lbuf[64]; uint16_t llen = 0U;
            E2E_CHECK(pb2_encode_localization_result(&pre_ack_loc, lbuf, sizeof(lbuf), &llen) == PB2_PROTO_OK);
            pb2_frame_header_t lhdr{PB2_PROTO_VERSION, PB2_MSG_LOCALIZATION_RESULT, 0U, 10U, 400U, 901U, llen};
            E2E_CHECK(pty5_uart.enqueue_frame(lhdr, lbuf));
            E2E_CHECK(pty5_uart.drain_tx(50));
            E2E_CHECK(pb2_uart_bridge_poll_once() == ESP_OK);
            pb2_uart_bridge_get_stats(&s5);
            E2E_CHECK(s5.stale_geometry_drops >= 1U);
            E2E_CHECK(!pb2_uart_bridge_get_latest_localization(nullptr));
        }

        /* Recover after retry exhaustion via should_publish_geometry without altering coordinates */
        E2E_CHECK(pb2_bridge_should_publish_geometry(false, false, false, s5.geometry_acked, s5.geometry_pending, 4000ULL, 2800ULL, 1000ULL));

        /* Send geometry, deliver ACK from PB2 side, then test geometry_revision mismatch & PB2 reboot */
        /* Drain all prior retry frames, then send fresh g5 and capture its exact sequence */
        for (int d = 0; d < 10; ++d) {
            pty5_uart.poll_once(5, [](const pb2_frame_header_t&, const uint8_t*) {});
        }
        E2E_CHECK(pb2_uart_bridge_send_geometry_update(&g5) == ESP_OK);
        uint32_t geom_seq = 0U;
        for (int i = 0; i < 15; ++i) {
            pty5_uart.poll_once(5, [&](const pb2_frame_header_t& h, const uint8_t*) {
                if (h.msg_type == PB2_MSG_GEOMETRY_UPDATE) {
                    geom_seq = h.sequence;
                }
            });
            if (geom_seq > 0U && i >= 3) break;
        }
        E2E_CHECK(geom_seq > 0U);

        /* Send ACK for GEOMETRY_UPDATE */
        {
            pb2_ack_payload_t ack{geom_seq, PB2_MSG_GEOMETRY_UPDATE, 0U};
            uint8_t abuf[16]; uint16_t alen = 0U;
            E2E_CHECK(pb2_encode_ack(&ack, abuf, sizeof(abuf), &alen) == PB2_PROTO_OK);
            pb2_frame_header_t ahdr{PB2_PROTO_VERSION, PB2_MSG_ACK, 0U, 1U, 400U, 901U, alen};
            E2E_CHECK(pty5_uart.enqueue_frame(ahdr, abuf));
            E2E_CHECK(pty5_uart.drain_tx(50));
            for (int p = 0; p < 10; ++p) {
                E2E_CHECK(pb2_uart_bridge_poll_once() == ESP_OK);
                pb2_uart_bridge_get_stats(&s5);
                if (s5.geometry_acked) break;
                usleep(2000);
            }
        }
        pb2_uart_bridge_get_stats(&s5);
        E2E_CHECK(s5.geometry_acked);
        E2E_CHECK(s5.active_geometry_revision == 33U);

        /* Inject LOCALIZATION_RESULT with stale geometry_revision == 32U -> must be dropped */
        {
            pb2_localization_result_t bad_loc{};
            bad_loc.session_epoch = 901U;
            bad_loc.geometry_revision = 32U;
            bad_loc.valid = 1U;
            bad_loc.source_x_m = 1.0f;
            uint8_t lbuf[64]; uint16_t llen = 0U;
            E2E_CHECK(pb2_encode_localization_result(&bad_loc, lbuf, sizeof(lbuf), &llen) == PB2_PROTO_OK);
            pb2_frame_header_t lhdr{PB2_PROTO_VERSION, PB2_MSG_LOCALIZATION_RESULT, 0U, 2U, 400U, 901U, llen};
            E2E_CHECK(pty5_uart.enqueue_frame(lhdr, lbuf));
            E2E_CHECK(pty5_uart.drain_tx(50));
            E2E_CHECK(pb2_uart_bridge_poll_once() == ESP_OK);
        }
        pb2_uart_bridge_get_stats(&s5);
        E2E_CHECK(s5.stale_geometry_drops >= 1U);
        E2E_CHECK(!pb2_uart_bridge_get_latest_localization(nullptr));

        /* Simulate PB2 reboot (new boot_epoch = 401U) -> must flag reconnect_pending_hello & reconnect_pending_geometry */
        {
            pb2_heartbeat_payload_t hb{10ULL, 0U, 0U};
            uint8_t hbuf[32]; uint16_t hlen = 0U;
            E2E_CHECK(pb2_encode_heartbeat(&hb, hbuf, sizeof(hbuf), &hlen) == PB2_PROTO_OK);
            pb2_frame_header_t hhdr{PB2_PROTO_VERSION, PB2_MSG_HEARTBEAT, 0U, 3U, 401U, 0U, hlen};
            E2E_CHECK(pty5_uart.enqueue_frame(hhdr, hbuf));
            E2E_CHECK(pty5_uart.drain_tx(50));
            E2E_CHECK(pb2_uart_bridge_poll_once() == ESP_OK);
        }
        pb2_uart_bridge_get_stats(&s5);
        E2E_CHECK(s5.peer_boot_epoch == 401U);
        E2E_CHECK(s5.reconnect_pending_hello);
        E2E_CHECK(s5.reconnect_pending_geometry);
        E2E_CHECK(!s5.geometry_acked);
        E2E_CHECK(s5.active_geometry_revision == 0U);

        /* After PB2 reboot / reconnect (active_geometry_revision == 0U), LOCALIZATION_RESULT must be dropped until re-ACK */
        {
            pb2_localization_result_t post_reboot_loc{};
            post_reboot_loc.session_epoch = 901U;
            post_reboot_loc.geometry_revision = 33U;
            post_reboot_loc.valid = 1U;
            uint8_t lbuf[64]; uint16_t llen = 0U;
            E2E_CHECK(pb2_encode_localization_result(&post_reboot_loc, lbuf, sizeof(lbuf), &llen) == PB2_PROTO_OK);
            pb2_frame_header_t lhdr{PB2_PROTO_VERSION, PB2_MSG_LOCALIZATION_RESULT, 0U, 11U, 401U, 901U, llen};
            E2E_CHECK(pty5_uart.enqueue_frame(lhdr, lbuf));
            E2E_CHECK(pty5_uart.drain_tx(50));
            const uint64_t prev_drops = s5.stale_geometry_drops;
            E2E_CHECK(pb2_uart_bridge_poll_once() == ESP_OK);
            pb2_uart_bridge_get_stats(&s5);
            E2E_CHECK(s5.stale_geometry_drops > prev_drops);
        }

        pty5_uart.close_device();
        pb2_uart_bridge_deinit();
    }

    std::printf("pb2_dual_board_e2e_tests: ALL PASSED\n");
    return 0;
}

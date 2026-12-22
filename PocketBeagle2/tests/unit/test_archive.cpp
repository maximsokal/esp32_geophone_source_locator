#include "pb2/archive.hpp"
#include "pb2/storage/geoseis_v2_writer.hpp"
#include "pb2/cJSON.h"
#include <cassert>
#include <cerrno>
#include <cstdio>
#include <fstream>
#include <filesystem>
#include <cmath>
#include <fcntl.h>
#include <unistd.h>

// Count only reads on the pinned sample descriptor, excluding optional scan data.
static int measured_fd = -1;
static std::size_t calls, transferred;
enum class ReadMode { regular, interrupted, partial, failed };
static ReadMode read_mode = ReadMode::regular;
extern "C" ssize_t __real_pread64(int, void*, size_t, off64_t);
extern "C" ssize_t __wrap_pread64(int fd, void* out, size_t size, off64_t offset) {
    if (fd == measured_fd) {
        if (read_mode == ReadMode::interrupted) {
            read_mode = ReadMode::partial;
            errno = EINTR;
            return -1;
        }
        if (read_mode == ReadMode::partial && size > 127) size = 127;
        if (read_mode == ReadMode::failed) {
            errno = EIO;
            return -1;
        }
    }
    const auto n = __real_pread64(fd, out, size, offset);
    if (fd == measured_fd && n > 0) {
        ++calls;
        transferred += static_cast<std::size_t>(n);
    }
    return n;
}

extern "C" void check_archive_import(const char *text);

static constexpr auto geometry = R"({"geometry":{"geometry_source":0,"anchored":true,"pods":[
{"computed":true,"leveled":true,"x_mm":0,"y_mm":0,"z_mm":0,"computed_at_ms":1000},
{"computed":true,"leveled":true,"x_mm":2000,"y_mm":0,"z_mm":0,"computed_at_ms":1000},
{"computed":true,"leveled":true,"x_mm":0,"y_mm":2000,"z_mm":0,"computed_at_ms":1000},
{"computed":true,"leveled":true,"x_mm":0,"y_mm":0,"z_mm":2000,"computed_at_ms":1000}]}})";
static constexpr auto settings = R"({"propagation_speed_mps":340,"propagation_speed_uncertainty_mps":20,
"timing_uncertainty_us":60,"sample_rate_hz":50000,"noise_window_samples":200,
"sta_window_samples":50,"lta_window_samples":200,"sta_lta_trigger_ratio":3,
"refine_lookback_samples":50,"refine_lookahead_samples":50,"refine_amplitude_fraction":0.5,
"snr_signal_window_samples":20,"minimum_snr":3,"semblance_window_half_span_samples":10})";

static constexpr auto concrete = R"({"propagation_speed_mps":4000,"propagation_speed_uncertainty_mps":500,
"timing_uncertainty_us":10,"sample_rate_hz":500,"noise_window_samples":50,
"sta_window_samples":10,"lta_window_samples":100,"sta_lta_trigger_ratio":3,
"refine_lookback_samples":10,"refine_lookahead_samples":10,"refine_amplitude_fraction":0.5,
"snr_signal_window_samples":20,"minimum_snr":3,"semblance_window_half_span_samples":10})";

static void check(unsigned rate, const char* output, bool late = false, bool clutter = false) {
    char path[] = "/tmp/pb2-archive-XXXXXX";
    int fd = mkstemp(path);
    assert(fd >= 0);
    pb2::storage::GeoseisWriterConfig cfg;
    cfg.sample_rate_hz = rate;
    cfg.base_path = path;
    cfg.allow_overwrite = true;
    cfg.enable_chunking = false;
    pb2::storage::GeoseisV2Writer writer;
    assert(writer.open(cfg));
    unlink(path);
    // Match the length and rate of S000008 in the second clutter case. The waveforms are synthetic.
    const auto clutter_frames = rate == 200000 ? 1877360U : rate * 9;
    std::vector<pb2::acquisition::SampleFrame> frames(clutter ? clutter_frames : late ? rate * 11 : rate / 10);
    for (unsigned ch = 0; ch < 4; ++ch) {
        const double distance = std::hypot(.25-(ch==1?2:0),.4-(ch==2?2:0),.3-(ch==3?2:0));
        const unsigned arrival = std::lround(((clutter ? 4.25 : late ? 10.5 : .01) + distance/(clutter ? 4000 : 340))*rate);
        unsigned seed = 0x9e3779b9U ^ (ch*0x85ebca6bU+1);
        for (unsigned i = 0; i < frames.size(); ++i) {
            seed ^= seed << 13;
            seed ^= seed >> 17;
            seed ^= seed << 5;
            auto& frame = frames[i];
            frame.source_sample_index = i;
            frame.timestamp_us = 5000000 + i*1000000ULL/rate;
            const unsigned early = rate/2 + ch * rate/3, trailing = 6*rate + ch * rate/3;
            const bool unrelated = clutter && ((i >= early && i < early + rate/50) ||
                                                (i >= trailing && i < trailing + rate/50));
            frame.channels[ch] = unrelated ? 13000 :
                i >= arrival && i < arrival+rate/(clutter ? 50 : 2500) ? 10000 : int(seed%401)-200;
        }
    }
    assert(writer.write_frames(frames.data(),frames.size()));
    writer.close();
    std::string json;
    struct Progress { unsigned last = 0; bool scanning = false; bool solving = false; } progress;
    const auto report = [](std::uint32_t value, void *ctx) {
        auto& p = *static_cast<Progress*>(ctx);
        assert(value >= p.last && value < 100);
        p.scanning |= value > 5 && value < 40;
        p.solving |= value > 40 && value < 85;
        p.last = value;
    };
    auto run = [&](unsigned hz, unsigned n) {
        progress = {};
        return pb2::calculate_archive(fd,"OBJ_0001","S000001",geometry,clutter ? concrete : settings,44000,0,0,hz,n,json,-1,-1,report,&progress);
    };
    measured_fd = fd;
    calls = transferred = 0;
    assert(run(rate,frames.size()));
    measured_fd = -1;
    if (late || clutter) {
        const auto bytes = static_cast<std::size_t>(lseek(fd,0,SEEK_END));
        std::fprintf(stderr,"PB2 archive hz=%u frames=%zu file=%zu reads=%zu transferred=%zu\n",
                     rate, frames.size(), bytes, calls, transferred);
        assert(calls > 0 && calls <= bytes / 8192 + 2);
        assert(transferred >= bytes && transferred <= bytes + bytes / 4);
    }
    if (clutter) assert(progress.scanning && progress.solving && progress.last == 85);
    if (rate == 200000 && output && !late) std::ofstream(output) << json;
    check_archive_import(json.c_str());
    auto root = cJSON_Parse(json.c_str());
    auto runs = cJSON_GetObjectItem(root,"runs");
    assert(cJSON_GetArraySize(runs)==13);
    assert(cJSON_GetObjectItem(cJSON_GetObjectItem(root,"summary"),"methods_persisted")->valueint == 13);
    assert(cJSON_GetArraySize(cJSON_GetObjectItem(cJSON_GetObjectItem(root,"picks"),"channels"))==4);
    bool found = false;
    cJSON *record;
    cJSON_ArrayForEach(record,runs) {
        if (std::string(cJSON_GetObjectItem(record,"method_name")->valuestring) != "tdoa_gauss_newton") continue;
        assert(cJSON_IsTrue(cJSON_GetObjectItem(record,"solved")));
        auto pos = cJSON_GetObjectItem(record,"source_position");
        auto value = [&](const char* key){return cJSON_GetObjectItem(pos,key)->valuedouble;};
        assert(std::hypot(value("x_m")-.25,value("y_m")-.4,value("z_m")-.3) < .2);
        found = true;
    }
    assert(found);
    cJSON_Delete(root);
    auto fast_settings = [] {
        std::string fast = settings;
        fast.replace(fast.find(":340"),4,":4000");
        fast.replace(fast.find(":60"),3,":2000");
        return fast;
    };
    if (late) {
        assert(pb2::calculate_archive(fd,"OBJ_0001","S000001",geometry,fast_settings(),44000,0,0,rate,frames.size(),json));
        const auto result = cJSON_Parse(json.c_str());
        assert(result);
        auto channels = cJSON_GetObjectItem(cJSON_GetObjectItem(result,"picks"),"channels");
        const auto first = cJSON_GetArrayItem(channels,0);
        assert(first && std::string(cJSON_GetObjectItem(first,"status")->valuestring) == "rejected_inconsistent");
        assert(cJSON_GetObjectItem(first,"arrival_sample_index")->valueint > 10 * static_cast<int>(rate));
        assert(cJSON_GetObjectItem(first,"arrival_time_s")->valuedouble > 10.0);
        cJSON_Delete(result);
    }
    if (rate == 50000) {
        auto verify = [&](const std::string& input, const std::string& cfg, bool expected, const char* why) {
            assert(pb2::calculate_archive(fd,"OBJ_0001","S000001",input, cfg,44000,0,0,rate,frames.size(),json));
            auto result = cJSON_Parse(json.c_str());
            assert(result);
            const auto count = cJSON_GetObjectItem(cJSON_GetObjectItem(result,"summary"),"methods_solved");
            assert(count && (count->valueint > 0) == expected);
            if (!expected) {
                cJSON *run;
                cJSON_ArrayForEach(run,cJSON_GetObjectItem(result,"runs")) {
                    assert(cJSON_IsFalse(cJSON_GetObjectItem(run,"solved")));
                    assert(!cJSON_GetObjectItem(run,"source_position"));
                }
                const auto summary = cJSON_GetObjectItem(result,"summary");
                assert(cJSON_IsFalse(cJSON_GetObjectItem(summary,"successful")));
                assert(std::string(cJSON_GetObjectItem(summary,"reason_summary")->valuestring).find(why) != std::string::npos);
            }
            cJSON_Delete(result);
        };
        auto ranged = [](int mm) {
            return R"({"session_id":"S000001","cs_pairs":{"pairs":[{"node_a":1,"node_b":2,"valid":true,"distance_mm":)"
                + std::to_string(mm) + "}]}, " + std::string(geometry).substr(1);
        };
        verify(ranged(2750),settings,true,"");
        verify(ranged(2751),settings,false,"Channel Sounding");
        auto mainRange = ranged(2751);
        mainRange.replace(mainRange.find("\"node_a\":1"),10,"\"node_a\":0");
        mainRange.replace(mainRange.find("\"anchored\":true"),15,"\"anchored\":false");
        verify(mainRange,settings,false,"Channel Sounding");
        mainRange.insert(mainRange.find("\"anchored\""),R"("provenance":{"topology_mode":"remote_only"},)");
        verify(mainRange,settings,true,"");
        std::string wire = geometry;
        wire.insert(wire.find("\"computed\""),"\"residual_mm\":751,");
        verify(wire,settings,false,"Channel Sounding");
        auto manual = ranged(3000);
        manual.replace(manual.find("\"geometry_source\":0"),19,R"("provenance":{"ranging_source":"MANUAL_CAL"})");
        verify(manual,settings,true,"");
        // A wide matching window groups all four, but only the last
        // three are compatible at 4000 m/s. A tighter layout rules out
        // even that triple without changing the recorded waveform.
        const auto fast = fast_settings();
        verify(geometry,fast,true,"");
        assert(json.find("inconsistent") != std::string::npos);
        std::string compact = manual;
        for (auto pos = compact.find(":2000"); pos != std::string::npos; pos = compact.find(":2000"))
            compact.replace(pos,5,":500");
        verify(compact,fast,false,"arrival delays");
        namespace fs = std::filesystem;
        char dir[] = "/tmp/pb2-scan-XXXXXX";
        assert(mkdtemp(dir));
        const fs::path base(dir), shared = base/"scans"/"SC000001", local = base/"sessions"/"S000001";
        fs::create_directories(shared);
        fs::create_directories(local);
        std::ofstream(local/"scan-ref") << "SC000001\n";
        std::ofstream(shared/"scan-v1.bin") << "123456789";
        const std::string header = R"({"schema":2,"frame_id":"scan-crc32:cbf43926","voxel_size_m":0.5,"below_surface_m":1,"free_count":0,"occupied_count":0,"created_at_ms":234567,"registration":{"source":"test","frame":"project_z_up","geometry_computed_at_ms":1000,"residual_m":0.01,"threshold_m":0.05,"sensor_to_scan":[1,0,0,0,0,1,0,0,0,0,1,0,0,0,0,1]}})";
        // CRC32 computed independently with zlib; the scan is the standard CRC32 check vector.
        const std::uint32_t fields[] = {static_cast<std::uint32_t>(header.size()),0,0xaa37705aU};
        std::ofstream(shared/"occupancy-v1.bin",std::ios::binary)
            .write("GOCCUPY1",8).write(reinterpret_cast<const char*>(fields),sizeof(fields)) << header;
        int obj = open(dir,O_RDONLY|O_DIRECTORY), session = open(local.c_str(),O_RDONLY|O_DIRECTORY);
        assert(obj >= 0 && session >= 0);
        auto constrained = [&](std::string geom) {
            assert(pb2::calculate_archive(fd,"OBJ_0001","S000001",geom,settings,44000,0,0,rate,frames.size(),json,obj,session));
            return json.find(R"("scan_constraint_applied":true)") != std::string::npos;
        };
        assert(constrained(geometry));
        std::string tags = geometry;
        tags.replace(tags.find(":0,"),3,R"(:2,"main_scan_mm":[0,0,0],"scan_frame_id":"scan-crc32:cbf43926",)");
        assert(constrained(tags));
        tags.replace(tags.find("cbf43926"),8,"00000000");
        assert(!constrained(tags));
        std::ofstream(local/"scan-v1.bin") << "another scan";
        assert(!constrained(geometry));
        fs::remove(local/"scan-v1.bin");
        fs::create_symlink(shared/"scan-v1.bin",local/"scan-v1.bin");
        assert(!constrained(geometry));
        close(obj);
        close(session);
        fs::remove_all(base);
    }
    if (!late && !clutter) {
        // Check each level independently. A valid first value can mask a second key.
        const auto reject_duplicate = [&](const std::string& input) {
            assert(!pb2::calculate_archive(fd,"OBJ_0001","S000001",input,settings,44000,0,0,rate,frames.size(),json));
            assert(json.empty());
        };
        std::string ambiguous = geometry;
        ambiguous.insert(ambiguous.size()-1, ",\"geometry\":{}");
        reject_duplicate(ambiguous);
        ambiguous = geometry;
        ambiguous.insert(ambiguous.size()-2, ",\"pods\":[]");
        reject_duplicate(ambiguous);
        ambiguous = geometry;
        ambiguous.insert(ambiguous.rfind("\"z_mm\""), "\"z_mm\":3000,");
        reject_duplicate(ambiguous);
        // A corrupt fourth sensor must not silently turn a 3D job into a planar job.
        std::string invalid = geometry;
        const std::string z = "\"z_mm\":2000";
        invalid.replace(invalid.find(z), z.size(), "\"z_mm\":null");
        assert(!pb2::calculate_archive(fd,"OBJ_0001","S000001",invalid,settings,44000,0,0,rate,frames.size(),json));
        assert(json.empty());
        invalid.replace(invalid.rfind("true,\"leveled\""), 4, "false");
        assert(pb2::calculate_archive(fd,"OBJ_0001","S000001",invalid,settings,44000,0,0,rate,frames.size(),json));
        assert(!json.empty());
    }
    if (rate == 50000 && !clutter) {
        // Reuse this exact descriptor and size across attempts. A populated
        // buffer from the first attempt must never hide a subsequent I/O error.
        measured_fd = fd;
        read_mode = ReadMode::failed;
        assert(!run(rate,frames.size()) && json.empty());
        read_mode = ReadMode::interrupted;
        assert(run(rate,frames.size()) && read_mode == ReadMode::partial);
        check_archive_import(json.c_str());
        read_mode = ReadMode::regular;
        measured_fd = -1;
    }
    assert(!run(rate-1,frames.size()) && json.empty());
    assert(!run(rate,frames.size()-1) && json.empty());
    const auto size = lseek(fd,0,SEEK_END);
    assert(size > 81 && ftruncate(fd,size-1)==0);
    assert(!run(rate,frames.size()) && json.empty());
    assert(ftruncate(fd,80)==0);
    assert(!run(rate,frames.size()) && json.empty());
    close(fd);
}

// Four known positions, but G2 supplied no arrival. Do not compact G3/G4 into G2/G3.
static void check_planar(unsigned mask, bool collinear = false) {
    char path[] = "/tmp/pb2-xy-XXXXXX";
    const int fd = mkstemp(path);
    assert(fd >= 0);
    pb2::storage::GeoseisWriterConfig cfg;
    cfg.sample_rate_hz = 50000;
    cfg.base_path = path;
    cfg.allow_overwrite = true;
    cfg.enable_chunking = false;
    pb2::storage::GeoseisV2Writer writer;
    assert(writer.open(cfg));
    unlink(path);
    std::string layout = R"({"geometry":{"geometry_source":0,"anchored":true,"pods":[
        {"computed":true,"leveled":true,"x_mm":0,"y_mm":0,"z_mm":0,"computed_at_ms":1000},
        {"computed":true,"leveled":true,"x_mm":0,"y_mm":0,"z_mm":2000,"computed_at_ms":1000},
        {"computed":true,"leveled":true,"x_mm":2000,"y_mm":0,"z_mm":0,"computed_at_ms":1000},
        {"computed":true,"leveled":true,"x_mm":0,"y_mm":2000,"z_mm":0,"computed_at_ms":1000}]}})";
    const auto move = [&](std::string from, std::string to) {
        layout.replace(layout.find(from), from.size(), to);
    };
    if (mask == 15) move(R"("x_mm":0,"y_mm":0,"z_mm":2000)", R"("x_mm":2000,"y_mm":2000,"z_mm":0)");
    if (collinear) move(R"("x_mm":0,"y_mm":2000,"z_mm":0)", R"("x_mm":4000,"y_mm":0,"z_mm":0)");
    std::vector<pb2::acquisition::SampleFrame> frames(5000);
    for (unsigned i = 0; i < frames.size(); ++i) {
        frames[i].source_sample_index = i;
        frames[i].timestamp_us = 5000000ULL + i*20;
        for (unsigned ch = 0; ch < 4; ++ch) {
            const double x = ch==2 || ch==1 ? 2 : collinear && ch==3 ? 4 : 0;
            const double y = ch==1 || (ch==3 && !collinear) ? 2 : 0;
            const double d = std::hypot(.25-x, .4-y);
            const unsigned onset = 500 + std::lround(d*50000/340);
            frames[i].channels[ch] = !(mask & (1U<<ch)) ? 0 :
                i >= onset && i < onset+20 ? 10000 : int(i%9)-4;
        }
    }
    assert(writer.write_frames(frames.data(), frames.size()));
    writer.close();
    std::string json;
    assert(pb2::calculate_archive(fd,"OBJ_0001","S000001",layout.c_str(),settings,44000,0,0,50000,frames.size(),json));
    close(fd);
    auto root = cJSON_Parse(json.c_str());
    assert(cJSON_GetArraySize(cJSON_GetObjectItem(root,"runs")) == 13);
    const bool expect_xy = !collinear && (mask == 13 || mask == 15);
    const auto summary = cJSON_GetObjectItem(root,"summary");
    const auto successful = cJSON_GetObjectItem(summary,"successful");
    assert(cJSON_IsBool(successful) && static_cast<bool>(cJSON_IsTrue(successful)) == expect_xy);
    bool xy = false, joint = false;
    cJSON *record;
    cJSON_ArrayForEach(record, cJSON_GetObjectItem(root,"runs")) {
        if (!cJSON_IsTrue(cJSON_GetObjectItem(record,"solved"))) continue;
        assert(expect_xy);
        assert(std::string(cJSON_GetObjectItem(record,"dimensionality")->valuestring) == "planar_2d");
        assert(cJSON_GetObjectItem(record,"channel_mask_used")->valueint == static_cast<int>(mask));
        const std::string method(cJSON_GetObjectItem(record,"method_name")->valuestring);
        if (method != "robust_tdoa" && method != "joint_fusion") continue;
        auto pos = cJSON_GetObjectItem(record,"source_position");
        assert(std::hypot(cJSON_GetObjectItem(pos,"x_m")->valuedouble-.25,
                          cJSON_GetObjectItem(pos,"y_m")->valuedouble-.4) < .1);
        if (method == "joint_fusion") joint = true;
        else xy = true;
    }
    assert(xy == expect_xy && joint == expect_xy);
    cJSON_Delete(root);
}

enum class Scene { burst, missing, repeated, unrelated, noise, gap, late, spike, slow, tetrahedron, echo, double_hit, conflict, late_g4, wrong_shape };

// Same recording, timing and exact positions. Only the coordinate provenance changes.
static void check_enclosure(int fd, unsigned hz, size_t count) {
    const char* precise = R"({"material":"concrete","propagation_speed_mps":4000,"propagation_speed_uncertainty_mps":500,
"velocity_range":{"v_min_mps":3000,"v_max_mps":4800,"vp_vs_min":1.55,"vp_vs_max":1.8,"source":"preset"},
"timing_uncertainty_us":1,"sample_rate_hz":500,"noise_window_samples":50,"sta_window_samples":10,
"lta_window_samples":100,"sta_lta_trigger_ratio":3,"refine_lookback_samples":10,"refine_lookahead_samples":10,
"refine_amplitude_fraction":0.5,"snr_signal_window_samples":20,"minimum_snr":3,"semblance_window_half_span_samples":10,
"s_pick_enabled":false,"time_budget_s":60})";
    for (int source : {0,1}) {
        const std::string layout = R"({"geometry":{"geometry_source":)" + std::to_string(source) + R"(,"anchored":true,"pods":[
{"computed":true,"leveled":true,"x_mm":2000,"y_mm":2000,"z_mm":2000,"computed_at_ms":1000},
{"computed":true,"leveled":true,"x_mm":-2000,"y_mm":-2000,"z_mm":2000,"computed_at_ms":1000},
{"computed":true,"leveled":true,"x_mm":2000,"y_mm":-2000,"z_mm":-2000,"computed_at_ms":1000},
{"computed":true,"leveled":true,"x_mm":-2000,"y_mm":2000,"z_mm":-2000,"computed_at_ms":1000}]}})";
        std::string json;
        assert(pb2::calculate_archive(fd,"OBJ_0001","S000001",layout.c_str(),precise,44000,5,5,hz,count,json));
        auto root = cJSON_Parse(json.c_str());
        assert(root);
        cJSON *run;
        bool checked = false;
        cJSON_ArrayForEach(run,cJSON_GetObjectItem(root,"runs")) {
            if (std::string(cJSON_GetObjectItem(run,"kind")->valuestring)!="joint_fusion") continue;
            assert(cJSON_IsTrue(cJSON_GetObjectItem(run,"solved")));
            auto search = cJSON_GetObjectItem(run,"search");
            auto axis = cJSON_GetObjectItem(search,"sensor_axis_mm");
            auto within = cJSON_GetObjectItem(search,"within_2m3");
            assert(cJSON_IsNumber(axis) && axis->valueint == (source ? 150 : 500));
            assert(source ? cJSON_IsTrue(within) : cJSON_IsFalse(within));
            auto point = cJSON_GetObjectItem(run,"source_position");
            for (const char *key : {"x_m","y_m","z_m"}) {
                auto coord = cJSON_GetObjectItem(point,key);
                assert(cJSON_IsNumber(coord) && std::abs(coord->valuedouble) < .15);
            }
            checked = true;
        }
        assert(checked);
        cJSON_Delete(root);

        // Same noncoplanar tetrahedron, but timing no longer resolves depth.
        std::string coarse = precise;
        coarse.replace(coarse.find(":1,"), 3, ":2000,");
        assert(pb2::calculate_archive(fd,"OBJ_0001","S000001",layout,coarse,44000,5,5,hz,count,json));
        root = cJSON_Parse(json.c_str());
        assert(root);
        // At 2 ms even range is unobservable. An XY attempt is not a fix.
        assert(cJSON_IsFalse(cJSON_GetObjectItem(cJSON_GetObjectItem(root,"summary"),"successful")));
        cJSON_ArrayForEach(run,cJSON_GetObjectItem(root,"runs")) {
            if (std::string(cJSON_GetObjectItem(run,"method_name")->valuestring) == "joint_fusion") {
                assert(cJSON_IsFalse(cJSON_GetObjectItem(run,"solved")));
                assert(!cJSON_GetObjectItem(run,"source_position"));
            }
        }
        cJSON_Delete(root);

        // Keep equal distances with a shallower non-coplanar array. A
        // 1 m change in depth now changes delays less than 2 sigma (120 us),
        // while a 1 m horizontal move changes them by over 300 us.
        std::string shallow = layout;
        for (const auto sign : {"", "-"}) {
            const std::string prefix = std::string("\"z_mm\":") + sign;
            size_t at;
            while ((at = shallow.find(prefix+"2000")) != std::string::npos)
                shallow.replace(at+prefix.size(),4,"300");
        }
        std::string moderate = precise;
        moderate.replace(moderate.find(":1,"),3,":60,");
        assert(pb2::calculate_archive(fd,"OBJ_0001","S000001",shallow,moderate,44000,5,5,hz,count,json));
        root = cJSON_Parse(json.c_str());
        assert(root);
        int planar = 0;
        cJSON_ArrayForEach(run,cJSON_GetObjectItem(root,"runs")) {
            const std::string method = cJSON_GetObjectItem(run,"method_name")->valuestring;
            if (method != "joint_fusion" && method != "robust_tdoa") continue;
            assert(cJSON_IsTrue(cJSON_GetObjectItem(run,"solved")));
            assert(std::string(cJSON_GetObjectItem(run,"dimensionality")->valuestring) == "planar_2d");
            auto search = cJSON_GetObjectItem(run,"search");
            assert(std::string(cJSON_GetObjectItem(search,"depth")->valuestring) == "not_computed_planar");
            assert(!cJSON_IsTrue(cJSON_GetObjectItem(search,"within_2m3")));
            auto point = cJSON_GetObjectItem(run,"source_position");
            assert(std::hypot(cJSON_GetObjectItem(point,"x_m")->valuedouble,
                              cJSON_GetObjectItem(point,"y_m")->valuedouble) < .15);
            ++planar;
        }
        assert(planar == 2);
        cJSON_Delete(root);
    }
}

static void check_burst(unsigned hz, Scene scene) {
    char path[] = "/tmp/pb2-burst-XXXXXX";
    const int fd = mkstemp(path);
    assert(fd >= 0);
    pb2::storage::GeoseisWriterConfig cfg;
    cfg.sample_rate_hz = hz;
    cfg.base_path = path;
    cfg.allow_overwrite = true;
    cfg.enable_chunking = false;
    pb2::storage::GeoseisV2Writer writer;
    assert(writer.open(cfg));
    unlink(path);
    const unsigned start = (scene==Scene::late ? 10U : 0U)*hz;
    std::vector<pb2::acquisition::SampleFrame> frames(start+hz);
    unsigned onset[4]{};
    for (unsigned ch = 0; ch < 4; ++ch) {
        double d = scene == Scene::tetrahedron ? std::sqrt(12.0) : std::hypot(.25-(ch==1?2:0), .4-(ch==2?2:0), .3-(ch==3?2:0));
        onset[ch] = start + hz/2 + std::lround(hz*d/4000);
        unsigned seed = 73+ch;
        for (unsigned i = 0; i < frames.size(); ++i) {
            auto& f = frames[i];
            f.source_sample_index = i + (scene==Scene::gap && i>=hz/2 ? hz/20 : 0);
            f.timestamp_us = 5000000 + f.source_sample_index*1000000ULL/hz;
            seed = 1664525U*seed + 1013904223U;
            int value = int((seed>>16)%101)-50 + int(800*std::sin(37.7*i/hz+ch));
            auto wave = [=](unsigned start) {
                const double t = (double(i)-start)/hz/(scene==Scene::slow ? 8 : 1);
                return t>=0 && t<.006 ? int(9000*std::sin(2*3.141592653589793*750*t)*std::exp(-900*t)) : 0;
            };
            if (scene != Scene::noise) value += wave(start+hz/10+ch*hz/15);
            if (scene != Scene::noise && scene != Scene::unrelated && !(scene==Scene::missing && ch==3))
                value += wave(onset[ch]);
            if (scene == Scene::repeated) value += wave(onset[ch]+hz/4);
            if (scene == Scene::spike) value = int(seed%101)-50 + (i==onset[ch] ? 11000 : 0);
            if (scene == Scene::echo || scene == Scene::double_hit ||
                scene == Scene::conflict || scene == Scene::late_g4 || scene == Scene::wrong_shape) {
                const bool delayed = (scene == Scene::conflict && ch == 1) || (scene == Scene::late_g4 && ch == 3);
                const unsigned arrival = onset[ch] + (delayed ? hz/50 : 0);
                auto limited = [=](unsigned at) {
                    return i < at || i >= at + hz/50 ? 0 : int(std::min(12000.0, 24000000.0*(i-at)/hz));
                };
                value = int((seed>>16)%101)-50 + limited(arrival);
                if (scene == Scene::wrong_shape && ch == 0 && i >= arrival && i < arrival + hz/50) {
                    value = int(10000*std::sin(2*3.141592653589793*3000*(i-arrival)/hz));
                }
                if (ch == 3 || scene == Scene::double_hit) value += limited(arrival + 3*hz/10);
            }
            f.channels[ch] = value;
        }
    }
    assert(writer.write_frames(frames.data(),frames.size()));
    writer.close();
    if (scene == Scene::tetrahedron) {
        check_enclosure(fd,hz,frames.size());
        close(fd);
        return;
    }
    std::string json;
    assert(pb2::calculate_archive(fd,"OBJ_0001","S000001",geometry,concrete,44000,0,0,hz,frames.size(),json));
    close(fd);
    auto root = cJSON_Parse(json.c_str());
    assert(root);
    if (scene == Scene::echo || scene == Scene::double_hit ||
        scene == Scene::conflict || scene == Scene::late_g4 || scene == Scene::wrong_shape) {
        auto channels = cJSON_GetObjectItem(cJSON_GetObjectItem(root,"picks"),"channels");
        for (int i=0; i<4; ++i) {
            auto pick = cJSON_GetArrayItem(channels,i);
            auto status = cJSON_GetObjectItem(pick,"status")->valuestring;
            const double index = cJSON_GetObjectItem(pick,"arrival_sample_index")->valuedouble;
            std::fprintf(stderr,"limited scene=%d G%d %s %.0f\n",int(scene),i+1,status,index);
            if (scene == Scene::echo) {
                assert(std::string(status)=="accepted" && std::abs(index-onset[i])<=3);
            } else if (scene == Scene::conflict) {
                // Independent burst recovery still supports the G1/G3/G4 triple.
                assert((std::string(status)=="accepted") == (i!=1));
            } else if (scene == Scene::double_hit || i==3) {
                assert(std::string(status)=="rejected_ambiguous");
            }
        }
        cJSON_Delete(root);
        return;
    }
    const bool valid = scene==Scene::burst || scene==Scene::missing || scene==Scene::late || scene==Scene::slow;
    std::fprintf(stderr,"scene=%d hz=%u\n",int(scene),hz);
    const auto summary = cJSON_GetObjectItem(root,"summary");
    assert(cJSON_IsTrue(cJSON_GetObjectItem(summary,"successful")) == valid);
    if (valid) {
        auto channels = cJSON_GetObjectItem(cJSON_GetObjectItem(root,"picks"),"channels");
        cJSON *run;
        bool checked = false;
        cJSON_ArrayForEach(run,cJSON_GetObjectItem(root,"runs")) {
            if (std::string(cJSON_GetObjectItem(run,"method_name")->valuestring)!="robust_tdoa") continue;
            assert(cJSON_IsTrue(cJSON_GetObjectItem(run,"solved")));
            auto point = cJSON_GetObjectItem(run,"source_position");
            double dz = scene==Scene::missing ? 0 : cJSON_GetObjectItem(point,"z_m")->valuedouble-.3;
            double error = std::hypot(cJSON_GetObjectItem(point,"x_m")->valuedouble-.25,
                                      cJSON_GetObjectItem(point,"y_m")->valuedouble-.4,dz);
            std::fprintf(stderr,"robust error_m=%.4f\n",error);
            assert(error < .15);
            checked = true;
        }
        assert(checked);
        for (int i=0; i<4; ++i) {
            auto pick = cJSON_GetArrayItem(channels,i);
            const bool accepted = std::string(cJSON_GetObjectItem(pick,"status")->valuestring)=="accepted";
            assert(accepted == (i<3 || scene!=Scene::missing));
            if (!accepted) continue;
            double error = (cJSON_GetObjectItem(pick,"arrival_sample_index")->valuedouble-onset[i])*1e6/hz;
            std::fprintf(stderr,"burst hz=%u G%d error_us=%.1f\n",hz,i+1,error);
            assert(std::abs(error)<=100);
        }
    } else {
        assert(cJSON_GetObjectItem(summary,"methods_solved")->valueint==0);
    }
    cJSON_Delete(root);
}

int main(int argc, char** argv) {
    if (argc == 2 && std::string(argv[1]) == "--enclosure") {
        check_burst(200000,Scene::tetrahedron);
        return 0;
    }
    for (auto scene : {Scene::echo,Scene::double_hit,Scene::conflict,Scene::late_g4,Scene::wrong_shape}) check_burst(200000,scene);
    for (auto scene : {Scene::burst,Scene::missing,Scene::repeated,Scene::unrelated,Scene::noise,Scene::gap,Scene::spike,Scene::slow})
        for (unsigned rate : {50000U,200000U}) check_burst(rate,scene);
    check_burst(50000,Scene::late);
    if (argc == 2 && std::string(argv[1]) == "--burst") return 0;
    check_burst(200000,Scene::tetrahedron);
    check_planar(13);
    check_planar(5);
    check_planar(15);
    check_planar(13, true);
    if (argc == 2 && std::string(argv[1]) == "--planar") return 0;
    for (auto rate : {5000U,50000U,100000U,200000U}) check(rate,argc>1 ? argv[1] : nullptr);
    check(200000,nullptr,true);
    check(100000,nullptr,false,true);
    check(200000,nullptr,false,true);
}

#include "pb2/archive.hpp"
#include "pb2/storage/geoseis_v2_writer.hpp"
#include "pb2/cJSON.h"
#include <cassert>
#include <fstream>
#include <filesystem>
#include <cmath>
#include <fcntl.h>
#include <unistd.h>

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
    assert(run(rate,frames.size()));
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
    if (rate == 50000) {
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
    assert(!run(rate-1,frames.size()) && json.empty());
    assert(!run(rate,frames.size()-1) && json.empty());
    const auto size = lseek(fd,0,SEEK_END);
    assert(size > 81 && ftruncate(fd,size-1)==0);
    assert(!run(rate,frames.size()) && json.empty());
    assert(ftruncate(fd,80)==0);
    assert(!run(rate,frames.size()) && json.empty());
    close(fd);
}

int main(int argc, char** argv) {
    for (auto rate : {5000U,50000U,100000U,200000U}) check(rate,argc>1 ? argv[1] : nullptr);
    check(200000,nullptr,true);
    check(100000,nullptr,false,true);
    check(200000,nullptr,false,true);
}

# Same C localization sources as the device. cJSON is the ESP-IDF v5.5.4 distribution.
add_library(pb2_archive STATIC
    src/archive/archive.cpp
    src/archive/kernel.c
    src/archive/cJSON.c
    "${CMAKE_CURRENT_SOURCE_DIR}/../components/localization_calculate/localization_calculate.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/../components/localization_calculate/localization_search_volume.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/../components/localization_calculate/localization_search_passes.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/../components/localization_calculate/localization_search_refine.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/../components/localization_calculate/localization_channel_health.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/../components/localization_calculate/localization_calculate_policy.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/../components/localization/localization_dimensionality_policy.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/../components/localization/localization_event_bridge.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/../components/localization/localization_propagation_model.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/../components/localization_traveltime_inversion/localization_traveltime_inversion.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/../components/localization_semblance/localization_semblance.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/../components/localization_energy_baseline/localization_energy_baseline.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/../components/localization_velocity_free/localization_vf_math.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/../components/localization_velocity_free/localization_tdcas.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/../components/localization_velocity_free/localization_psafuvs.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/../components/localization_velocity_free/localization_suea.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/../components/localization_extended/localization_ext_fit.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/../components/localization_extended/localization_eikonal.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/../components/localization_extended/localization_bayes.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/../components/localization_extended/localization_psp.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/../components/localization_extended/localization_robust.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/../components/localization_extended/localization_xcorr_tdoa.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/../components/localization_comparison/localization_comparison.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/../components/localization_results/localization_event_run_record.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/../components/scan_occupancy/scan_occupancy.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/../components/seismic_dsp/seismic_dsp.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/../components/localization_job/localization_config.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/../components/localization_results/localization_run_record_json.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/../components/localization_results/localization_pick_record.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/../components/object_store/object_store_geometry_json.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/../components/seismic_recorder/seismic_recorder_samples.c"
)
target_include_directories(pb2_archive PRIVATE
    include
    include/pb2
    src/archive/compat
    "${CMAKE_CURRENT_SOURCE_DIR}/../components/json_number/include"
    "${CMAKE_CURRENT_SOURCE_DIR}/../components/localization_calculate/include"
    "${CMAKE_CURRENT_SOURCE_DIR}/../components/localization/include"
    "${CMAKE_CURRENT_SOURCE_DIR}/../components/localization_extended/include"
    "${CMAKE_CURRENT_SOURCE_DIR}/../components/localization_extended"
    "${CMAKE_CURRENT_SOURCE_DIR}/../components/localization_velocity_free/include"
    "${CMAKE_CURRENT_SOURCE_DIR}/../components/localization_traveltime_inversion/include"
    "${CMAKE_CURRENT_SOURCE_DIR}/../components/localization_semblance/include"
    "${CMAKE_CURRENT_SOURCE_DIR}/../components/localization_energy_baseline/include"
    "${CMAKE_CURRENT_SOURCE_DIR}/../components/localization_comparison/include"
    "${CMAKE_CURRENT_SOURCE_DIR}/../components/localization_results/include"
    "${CMAKE_CURRENT_SOURCE_DIR}/../components/geophone_events/include"
    "${CMAKE_CURRENT_SOURCE_DIR}/../components/scan_occupancy/include"
    "${CMAKE_CURRENT_SOURCE_DIR}/../components/seismic_dsp/include"
    "${CMAKE_CURRENT_SOURCE_DIR}/../components/seismic_recorder/include"
    "${CMAKE_CURRENT_SOURCE_DIR}/../components/seismic_buffer/include"
    "${CMAKE_CURRENT_SOURCE_DIR}/../components/object_store/include"
    "${CMAKE_CURRENT_SOURCE_DIR}/../components/object_format/include"
    "${CMAKE_CURRENT_SOURCE_DIR}/../components/localization_run_store/include"
    "${CMAKE_CURRENT_SOURCE_DIR}/../components/storage_manager/include"
    "${CMAKE_CURRENT_SOURCE_DIR}/../components/localization_job/include"
    "${CMAKE_CURRENT_SOURCE_DIR}/../components/seismic_recorder"
    "${CMAKE_CURRENT_SOURCE_DIR}/../components/seismic_acquisition/include"
)
target_compile_definitions(pb2_archive PRIVATE
    storage_manager_operation_begin=pb2_archive_storage_begin
    storage_manager_operation_end=pb2_archive_storage_end
    _FILE_OFFSET_BITS=64 CONFIG_LOCALIZATION_ANALYSIS_PSRAM_BUDGET_KB=98304)
target_compile_options(pb2_archive PRIVATE -ffunction-sections -fdata-sections)
target_link_libraries(pb2_archive PRIVATE pb2_shared_math m)
target_link_libraries(pb2_core PUBLIC pb2_archive)
if(PB2_BUILD_TESTS)
    add_executable(pb2_archive_tests tests/unit/test_archive.cpp src/storage/geoseis_v2_writer.cpp)
    target_include_directories(pb2_archive_tests PRIVATE include)
    target_compile_options(pb2_archive_tests PRIVATE -UNDEBUG)
    target_link_libraries(pb2_archive_tests PRIVATE pb2_archive)
    add_test(NAME pb2_archive_tests COMMAND pb2_archive_tests)
endif()

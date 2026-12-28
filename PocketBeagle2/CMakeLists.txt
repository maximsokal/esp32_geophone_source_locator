cmake_minimum_required(VERSION 3.21)

project(pb2_locator
    VERSION 0.1.0
    DESCRIPTION "PocketBeagle 2 Rev A0 seismic acquisition, DSP, and host-offload node"
    LANGUAGES C CXX
)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(PB2_BUILD_TESTS "Build PocketBeagle2 unit and PTY integration tests" ON)
option(PB2_STATIC_NODE "Build a standalone Linux node for Debian deployment" OFF)

set(PB2_SHARED_PROTO_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../components/pb2_protocol")

add_library(pb2_protocol STATIC
    "${PB2_SHARED_PROTO_DIR}/pb2_cobs.c"
    "${PB2_SHARED_PROTO_DIR}/pb2_crc32c.c"
    "${PB2_SHARED_PROTO_DIR}/pb2_protocol.c"
)

target_include_directories(pb2_protocol
    PUBLIC
        "${PB2_SHARED_PROTO_DIR}/include"
)

target_compile_options(pb2_protocol PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)

add_library(pb2_core STATIC
    src/acquisition/mock_source.cpp
    src/acquisition/pru_ring_consumer.cpp
    src/diagnostics/runtime_info.cpp
    src/hardware/pinmap_a0.cpp
    src/power/shutdown_fsm.cpp
    src/runtime/pipeline.cpp
    src/runtime/storage_service.cpp
    src/storage/file_service.cpp
    src/storage/geoseis_v2_writer.cpp
    src/transport/uart_transport.cpp
)

set(PB2_EVENTS_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../components/geophone_events")
set(PB2_LOC_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../components/localization")

add_library(pb2_shared_math STATIC
    "${PB2_EVENTS_DIR}/geophone_event_energy_trigger.c"
    "${PB2_EVENTS_DIR}/geophone_event_sta_lta.c"
    "${PB2_EVENTS_DIR}/geophone_event_arrival_refine.c"
    "${PB2_EVENTS_DIR}/geophone_event_cross_correlation.c"
    "${PB2_EVENTS_DIR}/geophone_event_quality.c"
    "${PB2_EVENTS_DIR}/geophone_event_pick.c"
    "${PB2_EVENTS_DIR}/geophone_event_secondary_pick.c"
    "${PB2_LOC_DIR}/localization.c"
)

target_include_directories(pb2_shared_math
    PUBLIC
        "${PB2_EVENTS_DIR}/include"
        "${PB2_LOC_DIR}/include"
        "${PB2_LOC_DIR}/tests/stubs"
)

target_link_libraries(pb2_shared_math PRIVATE m)

target_include_directories(pb2_core
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/include
        ${CMAKE_CURRENT_SOURCE_DIR}/pru/include
)

target_link_libraries(pb2_core
    PUBLIC
        pb2_protocol
        pb2_shared_math
)

include(src/archive/archive.cmake)
if(PB2_BUILD_TESTS)
    target_link_options(pb2_archive_tests PRIVATE "-Wl,--wrap=pread64")
    target_sources(pb2_archive_tests PRIVATE tests/unit/archive_import.c
        "${CMAKE_CURRENT_SOURCE_DIR}/../components/localization_job/localization_pb2_import.c")
    target_include_directories(pb2_archive_tests PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/../components/localization_job"
        $<TARGET_PROPERTY:pb2_archive,INCLUDE_DIRECTORIES>)
endif()
# The paired USB integration binary contains both ESP and PB2 implementations.
# Keep the PB2 result sink separate from the ESP's persisted run store.
target_compile_definitions(pb2_archive PRIVATE
    localization_run_store_write=pb2_archive_store_write
    localization_run_store_write_picks=pb2_archive_store_write_picks)

target_compile_options(pb2_core PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)

add_executable(pb2_node
    src/main.cpp
)

target_link_libraries(pb2_node PRIVATE pb2_core)
if(PB2_STATIC_NODE)
    target_link_options(pb2_node PRIVATE -static)
endif()

target_compile_options(pb2_node PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)

if(PB2_BUILD_TESTS)
    enable_testing()

    add_executable(pb2_unit_tests
        tests/unit/test_mock_source.cpp
    )
    target_link_libraries(pb2_unit_tests PRIVATE pb2_core)
    target_compile_options(pb2_unit_tests PRIVATE -Wall -Wextra -Wpedantic -Werror)
    add_test(NAME pb2_unit_tests COMMAND pb2_unit_tests)

    add_executable(pb2_protocol_c_tests
        "${PB2_SHARED_PROTO_DIR}/tests/pb2_protocol_test.c"
    )
    target_link_libraries(pb2_protocol_c_tests PRIVATE pb2_protocol m)
    target_compile_options(pb2_protocol_c_tests PRIVATE -Wall -Wextra -Wpedantic -Werror)
    add_test(NAME pb2_protocol_c_tests COMMAND pb2_protocol_c_tests)

    add_executable(pb2_pty_tests
        tests/integration/test_pty_transport.cpp
    )
    target_link_libraries(pb2_pty_tests PRIVATE pb2_core)
    target_compile_options(pb2_pty_tests PRIVATE -Wall -Wextra -Wpedantic -Werror)
    add_test(NAME pb2_pty_tests COMMAND pb2_pty_tests)

    add_executable(pb2_phase3_4_tests
        tests/unit/test_phase3_4.cpp
    )
    target_link_libraries(pb2_phase3_4_tests PRIVATE pb2_core)
    target_compile_options(pb2_phase3_4_tests PRIVATE -Wall -Wextra -Wpedantic -Werror)
    add_test(NAME pb2_phase3_4_tests COMMAND pb2_phase3_4_tests)

    add_executable(pb2_geoseis_v2_tests
        tests/unit/test_geoseis_v2.cpp
    )
    target_link_libraries(pb2_geoseis_v2_tests PRIVATE pb2_core)
    target_link_options(pb2_geoseis_v2_tests PRIVATE "-Wl,--wrap=pread" "-Wl,--wrap=statvfs"
        "-Wl,--wrap=fsync" "-Wl,--wrap=close" "-Wl,--wrap=write")
    target_compile_options(pb2_geoseis_v2_tests PRIVATE -Wall -Wextra -Wpedantic -Werror)
    add_test(NAME pb2_geoseis_v2_tests COMMAND pb2_geoseis_v2_tests)

    add_executable(pb2_file_service_tests tests/unit/test_file_service.cpp)
    target_link_libraries(pb2_file_service_tests PRIVATE pb2_core)
    target_compile_options(pb2_file_service_tests PRIVATE -Wall -Wextra -Wpedantic -Werror)
    add_test(NAME pb2_file_service_tests COMMAND pb2_file_service_tests)

    add_executable(pb2_shared_math_tests
        tests/unit/test_shared_math.cpp
    )
    target_link_libraries(pb2_shared_math_tests PRIVATE pb2_shared_math)
    target_compile_options(pb2_shared_math_tests PRIVATE -Wall -Wextra -Wpedantic -Werror)
    add_test(NAME pb2_shared_math_tests COMMAND pb2_shared_math_tests)

    add_executable(pb2_pipeline_tests
        tests/unit/test_pipeline.cpp
    )
    target_link_libraries(pb2_pipeline_tests PRIVATE pb2_core)
    target_link_options(pb2_pipeline_tests PRIVATE "-Wl,--wrap=fsync" "-Wl,--wrap=close")
    target_compile_options(pb2_pipeline_tests PRIVATE -Wall -Wextra -Wpedantic -Werror)
    add_test(NAME pb2_pipeline_tests COMMAND pb2_pipeline_tests)

    add_executable(pb2_storage_runtime_tests tests/integration/test_storage_runtime.cpp)
    target_link_libraries(pb2_storage_runtime_tests PRIVATE pb2_core)
    target_compile_options(pb2_storage_runtime_tests PRIVATE -Wall -Wextra -Wpedantic -Werror)
    target_link_options(pb2_storage_runtime_tests PRIVATE "-Wl,--wrap=open" "-Wl,--wrap=__open_2" "-Wl,--wrap=close")
    add_test(NAME pb2_record_close_error COMMAND pb2_storage_runtime_tests close-error)
    add_test(NAME pb2_storage_runtime_tests COMMAND pb2_storage_runtime_tests)
    add_dependencies(pb2_storage_runtime_tests pb2_node)
    add_test(NAME pb2_idle_hotplug COMMAND pb2_storage_runtime_tests idle-hotplug $<TARGET_FILE:pb2_node>)
    add_test(NAME pb2_storage_link_open COMMAND pb2_storage_runtime_tests link-open)
    add_test(NAME pb2_record_adc_contract COMMAND pb2_storage_runtime_tests adc-contract)
    add_test(NAME pb2_record_calibration COMMAND pb2_storage_runtime_tests calibration)
    add_test(NAME pb2_record_200k COMMAND pb2_storage_runtime_tests rate-200k)
    add_test(NAME pb2_preview_recovery COMMAND pb2_storage_runtime_tests preview-recovery)
    add_test(NAME pb2_preview_retries COMMAND pb2_storage_runtime_tests preview-retries)
    add_test(NAME pb2_record_first_block COMMAND pb2_storage_runtime_tests first-block)
    add_test(NAME pb2_record_slow_disk COMMAND pb2_storage_runtime_tests slow-disk)
    set_tests_properties(pb2_storage_runtime_tests pb2_idle_hotplug PROPERTIES TIMEOUT 30)
    set_tests_properties(pb2_record_adc_contract pb2_record_first_block pb2_record_slow_disk PROPERTIES TIMEOUT 10)

    add_executable(pb2_calibration_audit_tests tests/integration/test_calibration_audit.cpp)
    target_link_libraries(pb2_calibration_audit_tests PRIVATE pb2_core)
    target_compile_options(pb2_calibration_audit_tests PRIVATE -Wall -Wextra -Wpedantic -Werror)
    add_test(NAME pb2_calibration_audit_tests COMMAND pb2_calibration_audit_tests)
    set_tests_properties(pb2_calibration_audit_tests PROPERTIES TIMEOUT 30)

    add_executable(pb2_dual_board_e2e_tests
        tests/integration/test_dual_board_e2e.cpp
        "${CMAKE_CURRENT_SOURCE_DIR}/../components/pb2_uart_bridge/pb2_uart_bridge.c"
        "${CMAKE_CURRENT_SOURCE_DIR}/../components/pb2_uart_bridge/pb2_bridge_policy.c"
        "${CMAKE_CURRENT_SOURCE_DIR}/../components/seismic_buffer/seismic_buffer.c"
    )
    target_include_directories(pb2_dual_board_e2e_tests PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/integration/esp_pty_stub"
        "${CMAKE_CURRENT_SOURCE_DIR}/../components/pb2_uart_bridge/include"
        "${CMAKE_CURRENT_SOURCE_DIR}/../components/seismic_buffer/include"
        "${CMAKE_CURRENT_SOURCE_DIR}/../components/seismic_buffer/tests/stubs"
    )
    target_link_libraries(pb2_dual_board_e2e_tests PRIVATE pb2_core)
    target_compile_options(pb2_dual_board_e2e_tests PRIVATE -Wall -Wextra -Wpedantic)
    add_test(NAME pb2_dual_board_e2e_tests COMMAND pb2_dual_board_e2e_tests)

    set(PB2_ESP_COMPONENTS "${CMAKE_CURRENT_SOURCE_DIR}/../components")
    add_executable(pb2_usb_storage_e2e_tests
        tests/integration/test_usb_storage_e2e.cpp
        tests/integration/esp_usb_stub/usb_storage_test_hal.c
        "${PB2_ESP_COMPONENTS}/pb2_uart_bridge/pb2_uart_bridge.c"
        "${PB2_ESP_COMPONENTS}/pb2_uart_bridge/pb2_bridge_policy.c"
        "${PB2_ESP_COMPONENTS}/pb2_remote_fs/pb2_remote_fs.c"
    )
    target_include_directories(pb2_usb_storage_e2e_tests PRIVATE
        tests/integration/esp_usb_stub
        tests/integration/esp_pty_stub
        ../tests/host/stubs/pb2_remote_fs
        "${PB2_ESP_COMPONENTS}/pb2_uart_bridge/include"
        "${PB2_ESP_COMPONENTS}/pb2_remote_fs/include"
        "${PB2_ESP_COMPONENTS}/seismic_acquisition/include"
        "${PB2_ESP_COMPONENTS}/seismic_buffer/include"
    )
    target_compile_definitions(pb2_usb_storage_e2e_tests PRIVATE ESP_PLATFORM=1 PB2_USB_TEST_CAPTURE_LOGS=1)
    target_link_libraries(pb2_usb_storage_e2e_tests PRIVATE pb2_core)
    # Compile the production conversion with the driver's host platform headers.
    # Unused SPI functions are discarded, not linked to a fake ADC converter.
    add_library(pb2_adc_conversion OBJECT "${PB2_ESP_COMPONENTS}/ad7606_driver/ad7606_driver.c")
    target_include_directories(pb2_adc_conversion PRIVATE
        "${PB2_ESP_COMPONENTS}/ad7606_driver/tests/stubs"
        "${PB2_ESP_COMPONENTS}/ad7606_driver/include")
    target_compile_definitions(pb2_adc_conversion PRIVATE AD7606_DRIVER_HOST_TEST=1)
    target_compile_options(pb2_adc_conversion PRIVATE -ffunction-sections -fdata-sections)
    add_library(pb2_preview_http OBJECT
        ../tests/host/web_seismic_api_time_span_test.c
        ../components/web_server/web_seismic_api.c
        ../components/web_server/web_json_writer.c)
    target_compile_definitions(pb2_preview_http PRIVATE PB2_USB_REAL_PREVIEW=1
        CONFIG_PB2_REMOTE_STORAGE=1 CONFIG_PB2_ADC_OWNER_BEAGLE=1)
    target_include_directories(pb2_preview_http PRIVATE
        ../tests/host/stubs/seismic_api ../tests/host/stubs/seismic_pipeline
        ../tests/host/stubs/ui_measurement_span ../components/seismic_buffer/include
        ../components/seismic_recorder ../components/seismic_recorder/include
        ../components/object_store/include ../components/object_format/include
        ../components/storage_manager/include ../components/web_server)
    add_executable(pb2_usb_preview_e2e_tests
        ../components/ui/ui_measurement_trace.c
        ../components/seismic_buffer/seismic_envelope.c
        tests/integration/test_usb_preview_e2e.cpp
        tests/integration/esp_usb_stub/usb_storage_test_hal.c
        "${PB2_ESP_COMPONENTS}/pb2_uart_bridge/pb2_uart_bridge.c"
        "${PB2_ESP_COMPONENTS}/pb2_uart_bridge/pb2_bridge_policy.c"
        "${PB2_ESP_COMPONENTS}/seismic_buffer/seismic_buffer.c")
    target_include_directories(pb2_usb_preview_e2e_tests PRIVATE ../components/ui
        $<TARGET_PROPERTY:pb2_usb_storage_e2e_tests,INCLUDE_DIRECTORIES>)
    target_compile_definitions(pb2_usb_preview_e2e_tests PRIVATE ESP_PLATFORM=1 PB2_USB_REAL_PREVIEW=1)
    target_link_options(pb2_usb_preview_e2e_tests PRIVATE -Wl,--gc-sections)
    target_link_libraries(pb2_usb_preview_e2e_tests PRIVATE pb2_adc_conversion pb2_preview_http pb2_core)
    add_test(NAME pb2_usb_preview_e2e_tests COMMAND pb2_usb_preview_e2e_tests)
    add_test(NAME pb2_usb_storage_e2e_tests COMMAND pb2_usb_storage_e2e_tests)
    add_test(NAME pb2_usb_link_open COMMAND pb2_usb_storage_e2e_tests link-open)
    add_test(NAME pb2_usb_missing_pru COMMAND pb2_usb_storage_e2e_tests missing-pru)
    add_test(NAME pb2_usb_verify_storage COMMAND pb2_usb_storage_e2e_tests verify-storage)
    set_tests_properties(pb2_usb_storage_e2e_tests pb2_usb_missing_pru pb2_usb_verify_storage PROPERTIES TIMEOUT 15)

    add_executable(pb2_usb_live_localization_tests
        tests/integration/test_usb_live_localization.cpp
        tests/integration/esp_usb_stub/usb_storage_test_hal.c
        "${CMAKE_CURRENT_SOURCE_DIR}/../main/app_pb2_live_localization.c"
        "${PB2_ESP_COMPONENTS}/localization_run_store/localization_run_store.c"
        "${PB2_ESP_COMPONENTS}/localization_results/localization_run_record_json.c"
        "${PB2_ESP_COMPONENTS}/object_format/object_format.c"
        "${PB2_ESP_COMPONENTS}/pb2_uart_bridge/pb2_uart_bridge.c"
        "${PB2_ESP_COMPONENTS}/pb2_uart_bridge/pb2_bridge_policy.c"
        "${PB2_ESP_COMPONENTS}/pb2_remote_fs/pb2_remote_fs.c"
    )
    target_include_directories(pb2_usb_live_localization_tests PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/include/pb2"
        tests/integration/esp_usb_stub
        tests/integration/esp_pty_stub
        ../tests/host/stubs/pb2_remote_fs
        "${PB2_ESP_COMPONENTS}/pb2_uart_bridge/include"
        "${PB2_ESP_COMPONENTS}/pb2_remote_fs/include"
        "${PB2_ESP_COMPONENTS}/seismic_acquisition/include"
        "${PB2_ESP_COMPONENTS}/seismic_buffer/include"
        "${CMAKE_CURRENT_SOURCE_DIR}/../main"
        "${PB2_ESP_COMPONENTS}/localization_run_store/include"
        "${PB2_ESP_COMPONENTS}/localization_results/include"
        "${PB2_ESP_COMPONENTS}/localization_calculate/include"
        "${PB2_ESP_COMPONENTS}/localization_velocity_free/include"
        "${PB2_ESP_COMPONENTS}/seismic_recorder/include"
        "${PB2_ESP_COMPONENTS}/storage_manager/include"
        "${PB2_ESP_COMPONENTS}/object_store/include"
        "${PB2_ESP_COMPONENTS}/object_format/include"
        "${PB2_ESP_COMPONENTS}/power_control/include"
        "${PB2_ESP_COMPONENTS}/json_number/include"
        "${CMAKE_CURRENT_SOURCE_DIR}/../tests/host/stubs/object_store_profile"
    )
    target_compile_definitions(pb2_usb_live_localization_tests PRIVATE ESP_PLATFORM=1)
    target_compile_options(pb2_usb_live_localization_tests PRIVATE -ffunction-sections -fdata-sections)
    target_link_options(pb2_usb_live_localization_tests PRIVATE -Wl,--gc-sections
        -Wl,--wrap=opendir -Wl,--wrap=readdir -Wl,--wrap=closedir)
    target_link_libraries(pb2_usb_live_localization_tests PRIVATE pb2_core)
    add_test(NAME pb2_usb_live_localization_tests COMMAND pb2_usb_live_localization_tests)
    set_tests_properties(pb2_usb_live_localization_tests PROPERTIES TIMEOUT 15)

    # Run with captures generated by tests/python/capture_pru_preview.py --record.
    add_executable(pb2_usb_record_replay
        tests/integration/test_usb_record_replay.cpp
        tests/integration/esp_usb_stub/usb_storage_test_hal.c
        "${PB2_ESP_COMPONENTS}/seismic_recorder/seismic_recorder_start_policy.c"
        "${PB2_ESP_COMPONENTS}/pb2_uart_bridge/pb2_uart_bridge.c"
        "${PB2_ESP_COMPONENTS}/pb2_uart_bridge/pb2_bridge_policy.c"
        "${PB2_ESP_COMPONENTS}/pb2_remote_fs/pb2_remote_fs.c"
    )
    target_include_directories(pb2_usb_record_replay PRIVATE
        $<TARGET_PROPERTY:pb2_usb_live_localization_tests,INCLUDE_DIRECTORIES>
        "${PB2_ESP_COMPONENTS}/seismic_recorder"
        "${PB2_ESP_COMPONENTS}/seismic_recorder/tests/stubs")
    target_compile_definitions(pb2_usb_record_replay PRIVATE ESP_PLATFORM=1 CONFIG_PB2_REMOTE_STORAGE=1)
    target_compile_options(pb2_usb_record_replay PRIVATE -ffunction-sections -fdata-sections)
    target_link_options(pb2_usb_record_replay PRIVATE -Wl,--gc-sections)
    target_link_libraries(pb2_usb_record_replay PRIVATE pb2_core)

endif()

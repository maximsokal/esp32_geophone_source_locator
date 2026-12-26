idf_component_register(
    SRCS
        "workflow_core.c"
        "workflow_service.c"
        "geo_cal_engine.c"
        "geo_cal_timing.c"
        "geo_cal_service.c"

    INCLUDE_DIRS
        "include"

    PRIV_REQUIRES
        board_config
        power_control
        sensor_bus
        seismic_buffer

    REQUIRES
        app_config
        device_status
        esp_timer
        freertos
        heap
        json
        localization
        localization_job
        main_barometer
        measurement_service
        nrf_topology_service
        object_service
        object_store
        ranging_radio_pause
        recording_gate
        seismic_recorder
        log
)

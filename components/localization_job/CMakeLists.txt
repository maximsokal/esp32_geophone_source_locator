idf_component_register(
    SRCS
        "localization_job_state.c"
        "localization_job.c"
        "localization_pb2.c"
        "localization_pb2_import.c"
        "localization_config.c"
        "localization_material_presets.c"

    INCLUDE_DIRS
        "include"

    PRIV_REQUIRES pb2_uart_bridge storage_manager
    REQUIRES
        app_config
        esp_timer
        freertos
        heap
        json
        localization_calculate
        localization_run_store
        log
        seismic_recorder
        seismic_test_generator
)

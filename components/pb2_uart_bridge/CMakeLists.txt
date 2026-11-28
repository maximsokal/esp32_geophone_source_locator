idf_component_register(
    SRCS
        "pb2_uart_bridge.c"
        "pb2_bridge_policy.c"

    INCLUDE_DIRS
        "include"

    REQUIRES
        driver
        freertos
        ad7606_driver
        seismic_acquisition
        seismic_buffer
        pb2_protocol
)

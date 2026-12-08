idf_component_register(
    SRCS "pb2_debug_bridge.c" "pb2_debug_stream.c" "pb2_debug_bench_gate.c"
    INCLUDE_DIRS "include"
    PRIV_REQUIRES esp_driver_uart esp_driver_usb_serial_jtag esp_driver_gpio esp_rom freertos heap
)

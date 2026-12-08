idf_component_register(SRCS "pb2_remote_fs.c" INCLUDE_DIRS "include"
    REQUIRES esp_common
    PRIV_REQUIRES pb2_uart_bridge freertos heap vfs)

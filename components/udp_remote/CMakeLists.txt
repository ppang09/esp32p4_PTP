idf_component_register(
    SRCS "udp_remote.c"
    INCLUDE_DIRS "include"
    REQUIRES freertos lwip mbedtls esp_timer
)

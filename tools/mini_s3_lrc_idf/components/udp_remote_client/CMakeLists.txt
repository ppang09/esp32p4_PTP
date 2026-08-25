idf_component_register(SRCS "udp_remote_client.c" "udp_remote_protocol.c"
    INCLUDE_DIRS "include"
    REQUIRES app_config esp_timer freertos lwip mbedtls nvs_flash wifi_manager)

idf_component_register(SRCS "remote_command.c" INCLUDE_DIRS "include"
    REQUIRES app_config ble_hid_lrc nvs_flash udp_remote_client)

idf_component_register(
    SRCS "app_main.c"
    INCLUDE_DIRS "."
    REQUIRES
        app_config
        app_state
        battery_monitor
        ble_hid_lrc
        button_input
        nvs_flash
        oled_ui
        power_manager
        remote_command
        status_led
        udp_remote_client
        wifi_manager
)

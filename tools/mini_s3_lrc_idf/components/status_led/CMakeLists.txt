idf_component_register(
    SRCS "status_led.c"
    INCLUDE_DIRS "include"
    REQUIRES app_config app_state esp_driver_rmt freertos remote_command wifi_manager
)

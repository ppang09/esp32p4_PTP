idf_component_register(
    SRCS "oled_ui.c" "font_5x7.c"
    INCLUDE_DIRS "include"
    REQUIRES app_config app_state esp_driver_i2c esp_timer freertos remote_command wifi_manager
)

idf_component_register(
    SRCS "battery_monitor.c"
    INCLUDE_DIRS "include"
    REQUIRES app_config app_state esp_adc esp_timer freertos
)

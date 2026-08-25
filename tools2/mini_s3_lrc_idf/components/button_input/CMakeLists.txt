idf_component_register(
    SRCS "button_input.c"
    INCLUDE_DIRS "include"
    REQUIRES app_config esp_driver_gpio esp_timer freertos
)

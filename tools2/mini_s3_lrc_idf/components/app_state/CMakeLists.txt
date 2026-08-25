idf_component_register(
    SRCS "app_state.c"
    INCLUDE_DIRS "include"
    REQUIRES app_config esp_timer freertos nvs_flash
)

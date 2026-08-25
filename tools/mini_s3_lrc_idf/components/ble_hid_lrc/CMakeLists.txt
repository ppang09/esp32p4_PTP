idf_component_register(
    SRCS "ble_hid_lrc.c"
    INCLUDE_DIRS "include"
    REQUIRES app_config app_state bt freertos nvs_flash
    PRIV_REQUIRES esp_pm
)

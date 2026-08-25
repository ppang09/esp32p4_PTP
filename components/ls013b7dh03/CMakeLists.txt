if(CONFIG_LS013B7DH03_ENABLE)
    idf_component_register(
        SRCS "ls013b7dh03.c"
        INCLUDE_DIRS "include"
        PRIV_REQUIRES esp_driver_spi esp_driver_gpio esp_timer freertos
    )
else()
    # Keep the public header available to the headless UI stubs without
    # compiling hardware code whose pin choices intentionally do not exist.
    idf_component_register(INCLUDE_DIRS "include")
endif()

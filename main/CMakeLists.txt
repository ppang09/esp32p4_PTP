idf_component_register(
    SRCS "main.c" "tether_config.c" "tether_provision.c" "ptp_transport.c" "ptp_object.c" "canon_eos.c" "canon_ptp_host.c"
         "transfer_queue.c" "wifi_station.c" "image_sender.c" "display_ui.c"
    INCLUDE_DIRS "."
    PRIV_REQUIRES usb esp_app_format esp_driver_gpio esp_driver_uart esp_timer esp_wifi nvs_flash esp_event esp_netif lwip ls013b7dh03 udp_remote image_ownership_rust
)

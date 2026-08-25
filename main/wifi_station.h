#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

esp_err_t tether_wifi_init(void);
esp_err_t tether_wifi_connect_start(void);
esp_err_t tether_wifi_disconnect_stop(void);
bool tether_wifi_connected(void);
bool tether_wifi_wait_connected(uint32_t timeout_ms);
bool tether_wifi_started(void);
bool tether_wifi_ready(void);
void tether_wifi_get_ip(char *buffer, size_t buffer_size);
esp_err_t tether_wifi_set_transfer_mode(bool active);
void tether_wifi_notify_ptp_ready(bool ready);
void tether_wifi_notify_transfer_activity(void);

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#define TETHER_WIFI_SCAN_MAX_RESULTS 32U

typedef struct {
    char ssid[33];
    int8_t rssi;
    uint8_t auth_mode;
    uint8_t channel;
} tether_wifi_ap_t;

esp_err_t tether_wifi_init(void);
esp_err_t tether_wifi_apply_credentials(const char *ssid, const char *password);
esp_err_t tether_wifi_scan(tether_wifi_ap_t *results,
                           size_t capacity,
                           size_t *result_count);
esp_err_t tether_wifi_connect_start(void);
esp_err_t tether_wifi_disconnect_stop(void);
bool tether_wifi_connected(void);
bool tether_wifi_wait_connected(uint32_t timeout_ms);
bool tether_wifi_started(void);
bool tether_wifi_ready(void);
void tether_wifi_get_ip(char *buffer, size_t buffer_size);
void tether_wifi_get_ssid(char *buffer, size_t buffer_size);
uint8_t tether_wifi_last_disconnect_reason(void);
esp_err_t tether_wifi_set_transfer_mode(bool active);
void tether_wifi_notify_ptp_ready(bool ready);
void tether_wifi_notify_transfer_activity(void);

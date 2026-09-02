#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define TETHER_CONFIG_VERSION 1U
#define TETHER_WIFI_SSID_MAX 32U
#define TETHER_WIFI_PASSWORD_MAX 64U
#define TETHER_RECEIVER_IPV4_MAX 15U
#define TETHER_AUTH_TOKEN_MAX 64U
#define TETHER_DEVICE_ID_MAX 63U

typedef struct {
    uint32_t config_version;
    char wifi_ssid[TETHER_WIFI_SSID_MAX + 1U];
    char wifi_password[TETHER_WIFI_PASSWORD_MAX + 1U];
    char receiver_ipv4[TETHER_RECEIVER_IPV4_MAX + 1U];
    uint16_t receiver_port;
    char tether_auth_token[TETHER_AUTH_TOKEN_MAX + 1U];
    char device_id[TETHER_DEVICE_ID_MAX + 1U];
    bool provisioning_complete;
} tether_runtime_config_t;

esp_err_t tether_config_init(void);
esp_err_t tether_config_snapshot(tether_runtime_config_t *snapshot);

bool tether_config_wifi_ready(const tether_runtime_config_t *config);
bool tether_config_receiver_ready(const tether_runtime_config_t *config);
bool tether_config_wait_receiver_ready(uint32_t timeout_ms);

esp_err_t tether_config_set_wifi(const char *ssid, const char *password);
esp_err_t tether_config_set_receiver(const char *ipv4,
                                     uint16_t port,
                                     const char *device_id);
esp_err_t tether_config_set_auth_token(const char *token);
esp_err_t tether_config_set_provisioning_complete(bool complete);
esp_err_t tether_config_reset_provisioning(void);

#ifdef __cplusplus
}
#endif

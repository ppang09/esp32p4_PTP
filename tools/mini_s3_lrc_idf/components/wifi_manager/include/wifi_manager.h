#pragma once

#include <stdbool.h>
#include "esp_err.h"
#include "freertos/FreeRTOS.h"

typedef void (*wifi_manager_status_cb_t)(bool connected, void *ctx);

void wifi_manager_set_status_callback(wifi_manager_status_cb_t cb, void *ctx);
esp_err_t wifi_manager_init(void);
esp_err_t wifi_manager_stop(void);
bool wifi_manager_is_connected(void);
bool wifi_manager_wait_connected(TickType_t timeout);
const char *wifi_manager_ip(void);

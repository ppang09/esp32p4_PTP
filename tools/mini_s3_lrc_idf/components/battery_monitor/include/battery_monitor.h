#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*battery_monitor_update_cb_t)(float voltage, int percent, void *ctx);

esp_err_t battery_monitor_init(battery_monitor_update_cb_t cb, void *ctx);
esp_err_t battery_monitor_sample_now(void);
int battery_monitor_percent_from_voltage(float voltage);

#ifdef __cplusplus
}
#endif

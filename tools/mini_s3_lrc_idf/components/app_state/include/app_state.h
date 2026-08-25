#pragma once

#include <stdbool.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    bool ble_connected;
    bool pairing_open;
    bool fast_adv_active;
    bool oled_on;

    int aperture_index;
    int battery_percent;
    float battery_voltage;

    char last_button[16];
    char last_event[40];
} app_state_t;

esp_err_t app_state_init(void);
void app_state_get(app_state_t *out);

int app_state_get_aperture_index(void);
const char *app_state_get_aperture_label(void);
const char *app_state_aperture_label_for_index(int index);
int app_state_aperture_count(void);
bool app_state_adjust_aperture(int delta, int *new_index);
void app_state_set_aperture_index(int index, bool save_delayed);

void app_state_set_ble_connected(bool connected);
void app_state_set_pairing_open(bool pairing_open);
void app_state_set_fast_adv_active(bool fast_adv_active);
void app_state_set_oled_on(bool oled_on);
void app_state_set_battery(float voltage, int percent);
void app_state_set_status_text(const char *button, const char *event);

#ifdef __cplusplus
}
#endif

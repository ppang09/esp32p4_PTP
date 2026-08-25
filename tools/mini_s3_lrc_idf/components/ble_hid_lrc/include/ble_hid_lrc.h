#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    BLE_HID_LRC_EVENT_CONNECTED = 0,
    BLE_HID_LRC_EVENT_DISCONNECTED,
    BLE_HID_LRC_EVENT_PAIRING_CHANGED,
    BLE_HID_LRC_EVENT_ADV_CHANGED,
    BLE_HID_LRC_EVENT_BONDED,
} ble_hid_lrc_event_id_t;

typedef struct {
    ble_hid_lrc_event_id_t id;
    bool connected;
    bool pairing_open;
    bool fast_adv_active;
    int reason;
} ble_hid_lrc_event_t;

typedef void (*ble_hid_lrc_event_cb_t)(const ble_hid_lrc_event_t *event,
                                       void *ctx);

esp_err_t ble_hid_lrc_init(ble_hid_lrc_event_cb_t cb, void *ctx);
esp_err_t ble_hid_lrc_send_key(uint8_t keycode);
esp_err_t ble_hid_lrc_update_battery_level(int percent);
esp_err_t ble_hid_lrc_open_pairing_window(void);
bool ble_hid_lrc_is_connected(void);

#ifdef __cplusplus
}
#endif

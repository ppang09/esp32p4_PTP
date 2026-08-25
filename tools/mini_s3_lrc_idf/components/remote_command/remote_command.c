#include "remote_command.h"

#include "app_config.h"
#include "ble_hid_lrc.h"
#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"
#include "udp_remote_client.h"

static const char *TAG = "REMOTE_MODE";
static remote_mode_t s_mode;

esp_err_t remote_command_init(void)
{
#if CONFIG_REMOTE_MODE_DEFAULT_BLE
    s_mode = REMOTE_MODE_BLE_HID;
#else
    s_mode = REMOTE_MODE_UDP;
#endif
    nvs_handle_t nvs = 0;
    if (nvs_open("remote_mode", NVS_READONLY, &nvs) == ESP_OK) {
        uint8_t saved;
        if (nvs_get_u8(nvs, "mode", &saved) == ESP_OK && saved <= REMOTE_MODE_BLE_HID)
            s_mode = (remote_mode_t)saved;
        nvs_close(nvs);
    }
#if !CONFIG_REMOTE_BLE_HID_ENABLE
    if (s_mode == REMOTE_MODE_BLE_HID) s_mode = REMOTE_MODE_UDP;
#endif
    ESP_LOGI(TAG, "loaded mode=%s", remote_mode_name(s_mode));
    return ESP_OK;
}

remote_mode_t remote_command_get_mode(void) { return s_mode; }

esp_err_t remote_command_submit(remote_command_type_t command)
{
    if (s_mode == REMOTE_MODE_UDP) return udp_remote_client_submit(command);
#if CONFIG_REMOTE_BLE_HID_ENABLE
    uint8_t key = command == REMOTE_COMMAND_APERTURE_UP ? APP_HID_KEY_F10 :
                  command == REMOTE_COMMAND_APERTURE_DOWN ? APP_HID_KEY_F11 :
                  command == REMOTE_COMMAND_SHOOT ? APP_HID_KEY_F12 : 0;
    return key ? ble_hid_lrc_send_key(key) : ESP_ERR_INVALID_ARG;
#else
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

esp_err_t remote_command_switch_mode(void)
{
    remote_mode_t next = s_mode == REMOTE_MODE_UDP ? REMOTE_MODE_BLE_HID : REMOTE_MODE_UDP;
#if !CONFIG_REMOTE_BLE_HID_ENABLE
    if (next == REMOTE_MODE_BLE_HID) return ESP_ERR_NOT_SUPPORTED;
#endif
    nvs_handle_t nvs = 0;
    esp_err_t err = nvs_open("remote_mode", NVS_READWRITE, &nvs);
    if (err == ESP_OK) err = nvs_set_u8(nvs, "mode", (uint8_t)next);
    if (err == ESP_OK) err = nvs_commit(nvs);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "switching %s -> %s by restart", remote_mode_name(s_mode), remote_mode_name(next));
    }
    if (nvs) nvs_close(nvs);
    if (err != ESP_OK) return err;
    vTaskDelay(pdMS_TO_TICKS(150));
    esp_restart();
    return ESP_OK;
}

const char *remote_command_name(remote_command_type_t command)
{
    switch (command) {
    case REMOTE_COMMAND_APERTURE_UP: return "APERTURE_UP";
    case REMOTE_COMMAND_APERTURE_DOWN: return "APERTURE_DOWN";
    case REMOTE_COMMAND_SHOOT: return "SHOOT";
    default: return "NONE";
    }
}
const char *remote_mode_name(remote_mode_t mode) { return mode == REMOTE_MODE_UDP ? "UDP" : "BLE HID"; }

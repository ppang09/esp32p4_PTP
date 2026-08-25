#include <stdio.h>

#include "app_config.h"
#include "app_state.h"
#include "battery_monitor.h"
#include "ble_hid_lrc.h"
#include "button_input.h"
#include "esp_check.h"
#include "esp_log.h"
#include "nvs_flash.h"
#include "oled_ui.h"
#include "power_manager.h"
#include "remote_command.h"
#include "status_led.h"
#include "udp_remote_client.h"
#include "wifi_manager.h"

static const char *TAG = "main";

static void refresh_outputs(bool wake_oled)
{
#if CONFIG_REMOTE_OLED_ENABLE
    oled_ui_request_refresh(wake_oled);
#endif
#if CONFIG_REMOTE_WS2812_ENABLE
    status_led_update_from_state();
#endif
}

static void set_status_and_refresh(const char *button, const char *event, bool wake_oled)
{
    app_state_set_status_text(button, event);
#if CONFIG_REMOTE_OLED_ENABLE
    if (wake_oled) oled_ui_notify_user_activity(); else refresh_outputs(false);
#else
    refresh_outputs(false);
#endif
}

static void submit_command(remote_command_type_t command)
{
    const char *name = remote_command_name(command);
    ESP_LOGI("REMOTE_INPUT", "%s pressed button_tick=%lu", name,
             (unsigned long)xTaskGetTickCount());
    esp_err_t err = remote_command_submit(command);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "command submit failed: %s", esp_err_to_name(err));
        set_status_and_refresh(name, err == ESP_ERR_NO_MEM ? "QUEUE FULL" : "NOT READY", true);
        return;
    }
    if (remote_command_get_mode() == REMOTE_MODE_BLE_HID) {
        if (command == REMOTE_COMMAND_APERTURE_UP) (void)app_state_adjust_aperture(1, NULL);
        if (command == REMOTE_COMMAND_APERTURE_DOWN) (void)app_state_adjust_aperture(-1, NULL);
        set_status_and_refresh(name, "SENT", true);
    } else {
        /*
         * Protocol v1 ACK confirms queue acceptance but does not contain the
         * camera's resulting aperture. Keep the displayed value responsive by
         * advancing the local estimate once, when the physical command is
         * successfully queued. Retries reuse the same job and never reach this
         * path again.
         */
        if (command == REMOTE_COMMAND_APERTURE_UP) (void)app_state_adjust_aperture(1, NULL);
        if (command == REMOTE_COMMAND_APERTURE_DOWN) (void)app_state_adjust_aperture(-1, NULL);
        set_status_and_refresh(name, "QUEUED", true);
    }
}

static void handle_pair_release(void)
{
    set_status_and_refresh("PAIR", "Pairing 60s", true);
    esp_err_t err = ble_hid_lrc_open_pairing_window();
    if (err != ESP_OK) ESP_LOGW(TAG, "Failed to open pairing window: %s", esp_err_to_name(err));
    refresh_outputs(false);
}

static void button_task(void *arg)
{
    (void)arg;
    button_event_t event;
    while (true) {
        if (!button_input_get_event(&event, portMAX_DELAY)) continue;
        if (event.type == BTN_EVENT_LONG_PRESS) {
            ESP_LOGI(TAG, "%s long press held=%ums", button_input_name(event.button), (unsigned)event.held_ms);
            if (event.button == BTN_PAIR) {
                set_status_and_refresh("MODE", "SWITCHING", true);
                esp_err_t err = remote_command_switch_mode();
                if (err != ESP_OK) set_status_and_refresh("MODE", "SWITCH FAILED", true);
            }
            continue;
        }
        if (event.button == BTN_PAIR && event.type == BTN_EVENT_RELEASE &&
            remote_command_get_mode() == REMOTE_MODE_BLE_HID &&
            event.held_ms < CONFIG_REMOTE_MODE_LONG_PRESS_MS) {
            handle_pair_release();
            continue;
        }
        if (event.type != BTN_EVENT_PRESS) continue;
        switch (event.button) {
        case BTN_UP: submit_command(REMOTE_COMMAND_APERTURE_UP); break;
        case BTN_DOWN: submit_command(REMOTE_COMMAND_APERTURE_DOWN); break;
        case BTN_SHOOT: submit_command(REMOTE_COMMAND_SHOOT); break;
        default: break;
        }
    }
}

static void udp_event_cb(const udp_remote_event_t *event, void *ctx)
{
    (void)ctx;
    if (event->id == UDP_REMOTE_EVENT_CONFIGURED) {
        char text[40];
        snprintf(text, sizeof(text), "P4 %s", event->target_ip);
        set_status_and_refresh("CONFIG", text, true);
        return;
    }
    const char *name = remote_command_name(event->command);
    char text[40];
    switch (event->id) {
    case UDP_REMOTE_EVENT_SENDING:
        snprintf(text, sizeof(text), "SENDING %u/%d", event->attempt, CONFIG_UDP_REMOTE_MAX_RETRIES); break;
    case UDP_REMOTE_EVENT_ACCEPTED:
        snprintf(text, sizeof(text), "ACCEPTED");
        break;
    case UDP_REMOTE_EVENT_DUPLICATE:
        snprintf(text, sizeof(text), "DUPLICATE OK");
        break;
    case UDP_REMOTE_EVENT_EXPIRED: snprintf(text, sizeof(text), "EXPIRED"); break;
    case UDP_REMOTE_EVENT_QUEUE_FULL: snprintf(text, sizeof(text), "QUEUE FULL"); break;
    case UDP_REMOTE_EVENT_FAILED: snprintf(text, sizeof(text), "NO ACK"); break;
    default: return;
    }
    set_status_and_refresh(name, text, true);
}

static void wifi_status_cb(bool connected, void *ctx)
{
    (void)ctx;
    app_state_set_status_text("WIFI", connected ? "CONNECTED" : "CONNECTING");
    refresh_outputs(false);
}

static void battery_update_cb(float voltage, int percent, void *ctx)
{
    (void)ctx;
    ESP_LOGI(TAG, "Battery update %.2fV %d%%", voltage, percent);
    if (remote_command_get_mode() == REMOTE_MODE_BLE_HID) (void)ble_hid_lrc_update_battery_level(percent);
    refresh_outputs(false);
}

static void ble_event_cb(const ble_hid_lrc_event_t *event, void *ctx)
{
    (void)ctx;
    switch (event->id) {
    case BLE_HID_LRC_EVENT_CONNECTED: set_status_and_refresh("BLE", "Connected", false); break;
    case BLE_HID_LRC_EVENT_DISCONNECTED: set_status_and_refresh("BLE", "Disconnected", false); break;
    case BLE_HID_LRC_EVENT_BONDED: set_status_and_refresh("BLE", "Paired", false); break;
    case BLE_HID_LRC_EVENT_PAIRING_CHANGED:
        if (!event->pairing_open) set_status_and_refresh("PAIR", "Pairing closed", false);
        break;
    default: refresh_outputs(false); break;
    }
}

static esp_err_t init_nvs(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "NVS init needs erase: %s", esp_err_to_name(err));
        ESP_RETURN_ON_ERROR(nvs_flash_erase(), TAG, "nvs erase");
        err = nvs_flash_init();
    }
    return err;
}

void app_main(void)
{
    ESP_ERROR_CHECK(init_nvs());
    ESP_ERROR_CHECK(power_manager_init());
    ESP_ERROR_CHECK(app_state_init());
    ESP_ERROR_CHECK(remote_command_init());

#if CONFIG_REMOTE_WS2812_ENABLE
    esp_err_t err = status_led_init();
    if (err != ESP_OK) ESP_LOGW(TAG, "Status LED disabled: %s", esp_err_to_name(err));
#else
    esp_err_t err = ESP_OK;
#endif
#if CONFIG_REMOTE_BATTERY_ENABLE
    err = battery_monitor_init(battery_update_cb, NULL);
    if (err != ESP_OK) ESP_LOGW(TAG, "Battery monitor disabled: %s", esp_err_to_name(err));
#endif
#if CONFIG_REMOTE_OLED_ENABLE
    err = oled_ui_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "OLED init failed: %s", esp_err_to_name(err));
#if CONFIG_REMOTE_WS2812_ENABLE
        status_led_set_fatal_error(true);
#endif
    }
#endif

    if (remote_command_get_mode() == REMOTE_MODE_UDP) {
        wifi_manager_set_status_callback(wifi_status_cb, NULL);
        err = wifi_manager_init();
        if (err == ESP_OK) err = udp_remote_client_init(udp_event_cb, NULL);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "UDP mode unavailable: %s", esp_err_to_name(err));
            set_status_and_refresh("UDP", "CONFIG ERROR", true);
        }
    } else {
#if CONFIG_REMOTE_BLE_HID_ENABLE
        ESP_ERROR_CHECK(ble_hid_lrc_init(ble_event_cb, NULL));
#endif
    }
    ESP_ERROR_CHECK(button_input_init());
    BaseType_t ok = xTaskCreate(button_task, "remote_input", 4096, NULL, 6, NULL);
    ESP_ERROR_CHECK(ok == pdPASS ? ESP_OK : ESP_ERR_NO_MEM);
    ESP_LOGI(TAG, "%s ready mode=%s", APP_DEVICE_NAME, remote_mode_name(remote_command_get_mode()));
}

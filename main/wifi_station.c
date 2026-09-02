#include "wifi_station.h"

#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "freertos/timers.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "transfer_queue.h"
#include "image_sender.h"
#include "tether_config.h"

static const char *TAG = "TETHER_WIFI";
#define WIFI_CONNECTED_BIT BIT0
#define WIFI_FAIL_BIT      BIT1

#ifndef CONFIG_TETHER_WIFI_AUTO_STOP
#define CONFIG_TETHER_WIFI_AUTO_STOP 1
#endif
#ifndef CONFIG_TETHER_WIFI_IDLE_STOP_TIMEOUT_MS
#define CONFIG_TETHER_WIFI_IDLE_STOP_TIMEOUT_MS 30000
#endif
#ifndef CONFIG_TETHER_WIFI_LISTEN_INTERVAL
#define CONFIG_TETHER_WIFI_LISTEN_INTERVAL 3
#endif

static EventGroupHandle_t s_wifi_events;
static TaskHandle_t s_reconnect_task;
static TaskHandle_t s_manager_task;
static TimerHandle_t s_reconnect_timer;
static portMUX_TYPE s_state_lock = portMUX_INITIALIZER_UNLOCKED;
static uint32_t s_retry_count;
static TickType_t s_last_activity_tick;
static bool s_initialized;
static bool s_started;
static bool s_connected;
static bool s_ptp_ready;
static bool s_stop_requested;
static bool s_reconnect_timer_armed;
static bool s_reconnect_request_pending;
static bool s_credentials_configured;
static uint8_t s_last_disconnect_reason;
static wifi_ps_type_t s_ps_mode = WIFI_PS_NONE;
static char s_ip_address[16] = "-";
static char s_ssid[33] = "";

static const char *wifi_disconnect_reason_name(uint8_t reason)
{
    switch (reason) {
    case WIFI_REASON_BEACON_TIMEOUT: return "beacon timeout";
    case WIFI_REASON_NO_AP_FOUND: return "AP not found";
    case WIFI_REASON_AUTH_FAIL: return "authentication failed";
    case WIFI_REASON_ASSOC_FAIL: return "association failed";
    case WIFI_REASON_HANDSHAKE_TIMEOUT: return "WPA handshake timeout";
    case WIFI_REASON_CONNECTION_FAIL: return "connection failed";
    case WIFI_REASON_AP_TSF_RESET: return "AP TSF reset";
    case WIFI_REASON_ROAMING: return "roaming";
    case WIFI_REASON_ASSOC_COMEBACK_TIME_TOO_LONG: return "association comeback timeout";
    case WIFI_REASON_SA_QUERY_TIMEOUT: return "SA query timeout";
    case WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY: return "no AP with compatible security";
    case WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD: return "AP below auth-mode threshold";
    case WIFI_REASON_NO_AP_FOUND_IN_RSSI_THRESHOLD: return "AP below RSSI threshold";
    default: return "see ESP-IDF wifi_err_reason_t";
    }
}

static uint32_t wifi_reconnect_delay_ms(uint32_t retry_count)
{
    static const uint32_t delays_ms[] = { 1000, 2000, 4000, 8000, 16000, 30000 };
    const size_t index = retry_count == 0 ? 0 : retry_count - 1;
    return delays_ms[index < sizeof(delays_ms) / sizeof(delays_ms[0]) ? index :
                     sizeof(delays_ms) / sizeof(delays_ms[0]) - 1];
}

static void wifi_note_activity(void)
{
    taskENTER_CRITICAL(&s_state_lock);
    s_last_activity_tick = xTaskGetTickCount();
    taskEXIT_CRITICAL(&s_state_lock);
    if (s_manager_task) {
        xTaskNotifyGive(s_manager_task);
    }
}

static void wifi_request_reconnect_now(void)
{
    bool notify = false;
    taskENTER_CRITICAL(&s_state_lock);
    if (s_started && s_credentials_configured && !s_stop_requested &&
        !s_reconnect_timer_armed && !s_reconnect_request_pending) {
        s_reconnect_request_pending = true;
        notify = true;
    }
    taskEXIT_CRITICAL(&s_state_lock);
    if (notify && s_reconnect_task) {
        xTaskNotifyGive(s_reconnect_task);
    }
}

static void wifi_schedule_reconnect(uint32_t delay_ms)
{
    bool schedule = false;
    taskENTER_CRITICAL(&s_state_lock);
    if (s_started && s_credentials_configured && !s_stop_requested &&
        !s_reconnect_timer_armed && !s_reconnect_request_pending) {
        s_reconnect_timer_armed = true;
        schedule = true;
    }
    taskEXIT_CRITICAL(&s_state_lock);
    if (!schedule || !s_reconnect_timer) {
        return;
    }
    if (xTimerChangePeriod(s_reconnect_timer, pdMS_TO_TICKS(delay_ms), 0) != pdPASS) {
        taskENTER_CRITICAL(&s_state_lock);
        s_reconnect_timer_armed = false;
        taskEXIT_CRITICAL(&s_state_lock);
        ESP_LOGW(TAG, "Could not schedule Wi-Fi reconnect timer");
    }
}

static void wifi_reconnect_timer_cb(TimerHandle_t timer)
{
    (void)timer;
    bool notify = false;
    taskENTER_CRITICAL(&s_state_lock);
    if (s_reconnect_timer_armed) {
        s_reconnect_timer_armed = false;
        if (s_started && !s_stop_requested && !s_reconnect_request_pending) {
            s_reconnect_request_pending = true;
            notify = true;
        }
    }
    taskEXIT_CRITICAL(&s_state_lock);
    if (notify && s_reconnect_task) {
        xTaskNotifyGive(s_reconnect_task);
    }
}

static uint32_t wifi_record_failed_attempt(void)
{
    uint32_t delay_ms;
    taskENTER_CRITICAL(&s_state_lock);
    s_retry_count++;
    delay_ms = wifi_reconnect_delay_ms(s_retry_count);
    taskEXIT_CRITICAL(&s_state_lock);
    return delay_ms;
}

static void wifi_reset_reconnect_state(void)
{
    taskENTER_CRITICAL(&s_state_lock);
    s_retry_count = 0;
    s_reconnect_timer_armed = false;
    s_reconnect_request_pending = false;
    taskEXIT_CRITICAL(&s_state_lock);
    if (s_reconnect_timer) {
        xTimerStop(s_reconnect_timer, 0);
    }
}

static void wifi_reconnect_task(void *arg)
{
    (void)arg;
    while (true) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        taskENTER_CRITICAL(&s_state_lock);
        const bool connect_allowed = s_started && s_credentials_configured &&
                                     !s_stop_requested;
        s_reconnect_request_pending = false;
        taskEXIT_CRITICAL(&s_state_lock);
        if (!connect_allowed || tether_wifi_connected()) {
            continue;
        }
        esp_err_t err = esp_wifi_connect();
        if (err != ESP_OK) {
            const uint32_t delay_ms = wifi_record_failed_attempt();
            ESP_LOGW(TAG, "Wi-Fi reconnect request failed: %s; retry in %lus",
                     esp_err_to_name(err), (unsigned long)(delay_ms / 1000));
            wifi_schedule_reconnect(delay_ms);
        }
    }
}

static void wifi_manager_task(void *arg)
{
    (void)arg;
    while (true) {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000));
#if CONFIG_TETHER_WIFI_AUTO_STOP
        const TickType_t now = xTaskGetTickCount();
        bool stop_due = false;
        taskENTER_CRITICAL(&s_state_lock);
        stop_due = s_started && !s_ptp_ready &&
                   (TickType_t)(now - s_last_activity_tick) >=
                       pdMS_TO_TICKS(CONFIG_TETHER_WIFI_IDLE_STOP_TIMEOUT_MS);
        taskEXIT_CRITICAL(&s_state_lock);
        if (stop_due && transfer_queue_empty() && !image_sender_busy()) {
            ESP_LOGI(TAG, "Wi-Fi auto-stop in idle state");
            tether_wifi_disconnect_stop();
        }
#endif
    }
}

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        ESP_LOGI(TAG, "Wi-Fi station started");
        (void)tether_wifi_set_transfer_mode(false);
        wifi_request_reconnect_now();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        const wifi_event_sta_disconnected_t *event = data;
        bool stopping;
        taskENTER_CRITICAL(&s_state_lock);
        s_connected = false;
        s_last_disconnect_reason = event ? event->reason : 0;
        strlcpy(s_ip_address, "-", sizeof(s_ip_address));
        stopping = s_stop_requested;
        taskEXIT_CRITICAL(&s_state_lock);
        xEventGroupClearBits(s_wifi_events, WIFI_CONNECTED_BIT);
        if (stopping) {
            return;
        }
        xEventGroupSetBits(s_wifi_events, WIFI_FAIL_BIT);
        const uint32_t delay_ms = wifi_record_failed_attempt();
        uint32_t retry_count;
        taskENTER_CRITICAL(&s_state_lock);
        retry_count = s_retry_count;
        taskEXIT_CRITICAL(&s_state_lock);
        /* Preserve the reason distinction without flooding logs during a
         * prolonged AP outage. */
        if (retry_count <= 5U || (retry_count % 5U) == 0U) {
            if (event) {
                ESP_LOGW(TAG, "Wi-Fi disconnected: reason=%u (%s) rssi=%d retry=%lu; reconnect in %lus",
                         (unsigned)event->reason, wifi_disconnect_reason_name(event->reason),
                         (int)event->rssi, (unsigned long)retry_count,
                         (unsigned long)(delay_ms / 1000));
            } else {
                ESP_LOGW(TAG, "Wi-Fi disconnected: no reason data, retry=%lu; reconnect in %lus",
                         (unsigned long)retry_count, (unsigned long)(delay_ms / 1000));
            }
        }
        wifi_schedule_reconnect(delay_ms);
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *event = data;
        wifi_reset_reconnect_state();
        taskENTER_CRITICAL(&s_state_lock);
        s_connected = true;
        if (event) {
            snprintf(s_ip_address, sizeof(s_ip_address), IPSTR, IP2STR(&event->ip_info.ip));
        } else {
            strlcpy(s_ip_address, "-", sizeof(s_ip_address));
        }
        taskEXIT_CRITICAL(&s_state_lock);
        xEventGroupClearBits(s_wifi_events, WIFI_FAIL_BIT);
        xEventGroupSetBits(s_wifi_events, WIFI_CONNECTED_BIT);
        if (event) {
            ESP_LOGI(TAG, "Wi-Fi connected; address=" IPSTR, IP2STR(&event->ip_info.ip));
        } else {
            ESP_LOGI(TAG, "Wi-Fi connected and DHCP address acquired");
        }
        tether_wifi_set_transfer_mode(false);
    }
}

esp_err_t tether_wifi_init(void)
{
    if (s_initialized) {
        return ESP_OK;
    }
    esp_err_t err;
    err = esp_netif_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "network interface initialization failed: %s", esp_err_to_name(err));
        return err;
    }
    err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "default event loop creation failed: %s", esp_err_to_name(err));
        return err;
    }
    if (!esp_netif_create_default_wifi_sta()) {
        ESP_LOGE(TAG, "default Wi-Fi station interface allocation failed");
        return ESP_ERR_NO_MEM;
    }
    wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    err = esp_wifi_init(&init_cfg);
    if (err != ESP_OK) {
        /* ESP-Hosted transport errors must not abort the USB/PTP capture path. */
        ESP_LOGE(TAG, "Wi-Fi driver/ESP-Hosted initialization failed: %s", esp_err_to_name(err));
        return err;
    }

    s_wifi_events = xEventGroupCreate();
    if (!s_wifi_events) {
        err = ESP_ERR_NO_MEM;
        goto fail;
    }
    s_reconnect_timer = xTimerCreate("wifi_reconnect", pdMS_TO_TICKS(1000), pdFALSE,
                                     NULL, wifi_reconnect_timer_cb);
    if (!s_reconnect_timer) {
        err = ESP_ERR_NO_MEM;
        goto fail;
    }
    err = esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Wi-Fi event handler registration failed: %s", esp_err_to_name(err));
        goto fail;
    }
    bool wifi_handler_registered = true;
    bool ip_handler_registered = false;
    err = esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "IP event handler registration failed: %s", esp_err_to_name(err));
        goto fail_registered;
    }
    ip_handler_registered = true;

    err = esp_wifi_set_mode(WIFI_MODE_STA);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Wi-Fi station mode configuration failed: %s", esp_err_to_name(err));
        goto fail_registered;
    }
    tether_runtime_config_t runtime_config = {0};
    if (tether_config_snapshot(&runtime_config) == ESP_OK &&
        tether_config_wifi_ready(&runtime_config)) {
        wifi_config_t config = {0};
        memcpy(config.sta.ssid, runtime_config.wifi_ssid,
               strlen(runtime_config.wifi_ssid));
        memcpy(config.sta.password, runtime_config.wifi_password,
               strlen(runtime_config.wifi_password));
        config.sta.threshold.authmode = runtime_config.wifi_password[0] == '\0' ?
                                        WIFI_AUTH_OPEN : WIFI_AUTH_WPA2_PSK;
        config.sta.listen_interval = CONFIG_TETHER_WIFI_LISTEN_INTERVAL;
        err = esp_wifi_set_config(WIFI_IF_STA, &config);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Wi-Fi station configuration failed: %s",
                     esp_err_to_name(err));
            goto fail_registered;
        }
        s_credentials_configured = true;
        strlcpy(s_ssid, runtime_config.wifi_ssid, sizeof(s_ssid));
    }
    if (xTaskCreatePinnedToCore(wifi_reconnect_task, "wifi_reconnect", 3072, NULL, 4,
                                &s_reconnect_task, 0) != pdPASS) {
        err = ESP_ERR_NO_MEM;
        goto fail_registered;
    }
    if (xTaskCreatePinnedToCore(wifi_manager_task, "wifi_manager", 3072, NULL, 3,
                                &s_manager_task, 0) != pdPASS) {
        err = ESP_ERR_NO_MEM;
        goto fail_registered;
    }

    taskENTER_CRITICAL(&s_state_lock);
    s_initialized = true;
    s_last_activity_tick = xTaskGetTickCount();
    taskEXIT_CRITICAL(&s_state_lock);
    ESP_LOGI(TAG, "Wi-Fi driver initialized (listen interval=%d; AP DTIM affects savings)",
             CONFIG_TETHER_WIFI_LISTEN_INTERVAL);
    if (!s_credentials_configured) {
        ESP_LOGI(TAG, "Wi-Fi credentials not provisioned; waiting for USB setup");
    }
    return ESP_OK;

fail_registered:
    if (s_manager_task) {
        vTaskDelete(s_manager_task);
        s_manager_task = NULL;
    }
    if (s_reconnect_task) {
        vTaskDelete(s_reconnect_task);
        s_reconnect_task = NULL;
    }
    if (ip_handler_registered) {
        (void)esp_event_handler_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler);
    }
    if (wifi_handler_registered) {
        (void)esp_event_handler_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler);
    }
fail:
    if (s_reconnect_timer) {
        (void)xTimerDelete(s_reconnect_timer, 0);
        s_reconnect_timer = NULL;
    }
    if (s_wifi_events) {
        vEventGroupDelete(s_wifi_events);
        s_wifi_events = NULL;
    }
    (void)esp_wifi_deinit();
    return err;
}

esp_err_t tether_wifi_apply_credentials(const char *ssid, const char *password)
{
    if (!ssid || !password || ssid[0] == '\0' || strlen(ssid) > 32U ||
        strlen(password) > 64U) {
        return ESP_ERR_INVALID_ARG;
    }
    taskENTER_CRITICAL(&s_state_lock);
    const bool initialized = s_initialized;
    const bool started = s_started;
    taskEXIT_CRITICAL(&s_state_lock);
    if (!initialized) {
        return ESP_ERR_INVALID_STATE;
    }

    wifi_config_t config = {0};
    memcpy(config.sta.ssid, ssid, strlen(ssid));
    memcpy(config.sta.password, password, strlen(password));
    config.sta.threshold.authmode = password[0] == '\0' ?
                                    WIFI_AUTH_OPEN : WIFI_AUTH_WPA2_PSK;
    config.sta.listen_interval = CONFIG_TETHER_WIFI_LISTEN_INTERVAL;
    esp_err_t err = esp_wifi_set_config(WIFI_IF_STA, &config);
    if (err != ESP_OK) {
        return err;
    }
    taskENTER_CRITICAL(&s_state_lock);
    s_credentials_configured = true;
    s_connected = false;
    s_last_disconnect_reason = 0;
    strlcpy(s_ssid, ssid, sizeof(s_ssid));
    strlcpy(s_ip_address, "-", sizeof(s_ip_address));
    taskEXIT_CRITICAL(&s_state_lock);
    xEventGroupClearBits(s_wifi_events, WIFI_CONNECTED_BIT | WIFI_FAIL_BIT);
    wifi_reset_reconnect_state();
    if (started) {
        (void)esp_wifi_disconnect();
    }
    return tether_wifi_connect_start();
}

static int wifi_ap_compare(const void *left, const void *right)
{
    const tether_wifi_ap_t *a = left;
    const tether_wifi_ap_t *b = right;
    return (b->rssi > a->rssi) - (b->rssi < a->rssi);
}

esp_err_t tether_wifi_scan(tether_wifi_ap_t *results,
                           size_t capacity,
                           size_t *result_count)
{
    if (!results || !result_count || capacity == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    *result_count = 0;
    if (!tether_wifi_ready()) {
        return ESP_ERR_INVALID_STATE;
    }
    taskENTER_CRITICAL(&s_state_lock);
    bool start_needed = !s_started;
    if (start_needed) {
        s_started = true;
        s_stop_requested = false;
    }
    taskEXIT_CRITICAL(&s_state_lock);
    if (start_needed) {
        esp_err_t start_err = esp_wifi_start();
        if (start_err != ESP_OK && start_err != ESP_ERR_INVALID_STATE) {
            taskENTER_CRITICAL(&s_state_lock);
            s_started = false;
            taskEXIT_CRITICAL(&s_state_lock);
            return start_err;
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    }

    const wifi_scan_config_t scan_config = {
        .show_hidden = true,
        .scan_type = WIFI_SCAN_TYPE_ACTIVE,
    };
    esp_err_t err = esp_wifi_scan_start(&scan_config, true);
    if (err != ESP_OK) {
        return err;
    }
    uint16_t count = 0;
    err = esp_wifi_scan_get_ap_num(&count);
    if (err != ESP_OK || count == 0) {
        return err;
    }
    if (count > TETHER_WIFI_SCAN_MAX_RESULTS) {
        count = TETHER_WIFI_SCAN_MAX_RESULTS;
    }
    wifi_ap_record_t records[TETHER_WIFI_SCAN_MAX_RESULTS] = {0};
    err = esp_wifi_scan_get_ap_records(&count, records);
    if (err != ESP_OK) {
        return err;
    }
    for (uint16_t i = 0; i < count && *result_count < capacity; i++) {
        if (records[i].ssid[0] == '\0') {
            continue;
        }
        size_t existing = *result_count;
        for (size_t j = 0; j < *result_count; j++) {
            if (strcmp(results[j].ssid, (const char *)records[i].ssid) == 0) {
                existing = j;
                break;
            }
        }
        if (existing < *result_count) {
            if (records[i].rssi > results[existing].rssi) {
                results[existing].rssi = records[i].rssi;
                results[existing].auth_mode = (uint8_t)records[i].authmode;
                results[existing].channel = records[i].primary;
            }
            continue;
        }
        tether_wifi_ap_t *result = &results[(*result_count)++];
        strlcpy(result->ssid, (const char *)records[i].ssid, sizeof(result->ssid));
        result->rssi = records[i].rssi;
        result->auth_mode = (uint8_t)records[i].authmode;
        result->channel = records[i].primary;
    }
    qsort(results, *result_count, sizeof(results[0]), wifi_ap_compare);
    return ESP_OK;
}

esp_err_t tether_wifi_connect_start(void)
{
    bool start_needed = false;
    taskENTER_CRITICAL(&s_state_lock);
    if (!s_initialized || !s_credentials_configured) {
        taskEXIT_CRITICAL(&s_state_lock);
        return ESP_ERR_INVALID_STATE;
    }
    s_stop_requested = false;
    if (!s_started) {
        s_started = true;
        start_needed = true;
    }
    taskEXIT_CRITICAL(&s_state_lock);

    wifi_note_activity();
    if (start_needed) {
        ESP_LOGI(TAG, "Wi-Fi start requested");
        const esp_err_t err = esp_wifi_start();
        if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
            taskENTER_CRITICAL(&s_state_lock);
            s_started = false;
            taskEXIT_CRITICAL(&s_state_lock);
            return err;
        }
    }
    tether_wifi_set_transfer_mode(false);
    wifi_request_reconnect_now();
    return ESP_OK;
}

esp_err_t tether_wifi_disconnect_stop(void)
{
    if (!transfer_queue_empty() || image_sender_busy()) {
        return ESP_ERR_INVALID_STATE;
    }
    taskENTER_CRITICAL(&s_state_lock);
    if (!s_initialized || !s_started) {
        taskEXIT_CRITICAL(&s_state_lock);
        return ESP_OK;
    }
    s_stop_requested = true;
    s_started = false;
    s_connected = false;
    strlcpy(s_ip_address, "-", sizeof(s_ip_address));
    s_ps_mode = WIFI_PS_NONE;
    taskEXIT_CRITICAL(&s_state_lock);
    wifi_reset_reconnect_state();
    xEventGroupClearBits(s_wifi_events, WIFI_CONNECTED_BIT | WIFI_FAIL_BIT);
    (void)esp_wifi_disconnect();
    const esp_err_t err = esp_wifi_stop();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "Wi-Fi stop failed: %s", esp_err_to_name(err));
        return err;
    }
    ESP_LOGI(TAG, "Wi-Fi stopped");
    return ESP_OK;
}

bool tether_wifi_connected(void)
{
    return s_wifi_events && (xEventGroupGetBits(s_wifi_events) & WIFI_CONNECTED_BIT) != 0;
}

bool tether_wifi_wait_connected(uint32_t timeout_ms)
{
    if (!s_wifi_events) {
        return false;
    }
    const TickType_t timeout_ticks =
        timeout_ms == UINT32_MAX ? portMAX_DELAY : pdMS_TO_TICKS(timeout_ms);
    const EventBits_t bits = xEventGroupWaitBits(
        s_wifi_events, WIFI_CONNECTED_BIT, pdFALSE, pdTRUE, timeout_ticks);
    return (bits & WIFI_CONNECTED_BIT) != 0;
}

bool tether_wifi_started(void)
{
    bool started;
    taskENTER_CRITICAL(&s_state_lock);
    started = s_started;
    taskEXIT_CRITICAL(&s_state_lock);
    return started;
}

bool tether_wifi_ready(void)
{
    bool initialized;
    taskENTER_CRITICAL(&s_state_lock);
    initialized = s_initialized;
    taskEXIT_CRITICAL(&s_state_lock);
    return initialized;
}

void tether_wifi_get_ip(char *buffer, size_t buffer_size)
{
    if (!buffer || buffer_size == 0) {
        return;
    }
    taskENTER_CRITICAL(&s_state_lock);
    strlcpy(buffer, s_ip_address, buffer_size);
    taskEXIT_CRITICAL(&s_state_lock);
}

void tether_wifi_get_ssid(char *buffer, size_t buffer_size)
{
    if (!buffer || buffer_size == 0) {
        return;
    }
    taskENTER_CRITICAL(&s_state_lock);
    strlcpy(buffer, s_ssid, buffer_size);
    taskEXIT_CRITICAL(&s_state_lock);
}

uint8_t tether_wifi_last_disconnect_reason(void)
{
    uint8_t reason;
    taskENTER_CRITICAL(&s_state_lock);
    reason = s_last_disconnect_reason;
    taskEXIT_CRITICAL(&s_state_lock);
    return reason;
}

esp_err_t tether_wifi_set_transfer_mode(bool active)
{
    const wifi_ps_type_t wanted = active ? WIFI_PS_NONE : WIFI_PS_MAX_MODEM;
    taskENTER_CRITICAL(&s_state_lock);
    const bool should_apply = s_started && s_ps_mode != wanted;
    taskEXIT_CRITICAL(&s_state_lock);
    if (!should_apply) {
        return ESP_OK;
    }
    const esp_err_t err = esp_wifi_set_ps(wanted);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Wi-Fi power-save change failed: %s", esp_err_to_name(err));
        return err;
    }
    taskENTER_CRITICAL(&s_state_lock);
    s_ps_mode = wanted;
    taskEXIT_CRITICAL(&s_state_lock);
    ESP_LOGI(TAG, "%s", active ? "Wi-Fi entering transfer mode" : "Wi-Fi entering idle power save");
    return ESP_OK;
}

void tether_wifi_notify_ptp_ready(bool ready)
{
    taskENTER_CRITICAL(&s_state_lock);
    s_ptp_ready = ready;
    s_last_activity_tick = xTaskGetTickCount();
    taskEXIT_CRITICAL(&s_state_lock);
    if (s_manager_task) {
        xTaskNotifyGive(s_manager_task);
    }
}

void tether_wifi_notify_transfer_activity(void)
{
    wifi_note_activity();
}

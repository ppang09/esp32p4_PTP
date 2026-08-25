#include "wifi_manager.h"

#include <stdio.h>
#include <string.h>
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/event_groups.h"
#include "sdkconfig.h"

#define CONNECTED_BIT BIT0
static const char *TAG = "REMOTE_WIFI";
static EventGroupHandle_t s_events;
static esp_timer_handle_t s_reconnect_timer;
static esp_netif_t *s_sta;
static bool s_started;
static unsigned s_failures;
static char s_ip[16] = "-";
static wifi_manager_status_cb_t s_status_cb;
static void *s_status_cb_ctx;

static void notify_status(bool connected)
{
    if (s_status_cb) {
        s_status_cb(connected, s_status_cb_ctx);
    }
}

static void reconnect_timer_cb(void *arg)
{
    (void)arg;
    if (s_started) {
        esp_err_t err = esp_wifi_connect();
        if (err != ESP_OK) ESP_LOGW(TAG, "reconnect failed: %s", esp_err_to_name(err));
    }
}

static void schedule_reconnect(void)
{
    unsigned shift = s_failures > 5 ? 5 : s_failures;
    uint32_t delay_ms = 500U << shift;
    if (delay_ms > 30000U) delay_ms = 30000U;
    s_failures++;
    (void)esp_timer_stop(s_reconnect_timer);
    esp_err_t err = esp_timer_start_once(s_reconnect_timer, delay_ms * 1000ULL);
    if (err != ESP_OK) ESP_LOGW(TAG, "cannot arm reconnect: %s", esp_err_to_name(err));
    ESP_LOGW(TAG, "reconnect scheduled in %lums", (unsigned long)delay_ms);
}

static void event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        notify_status(false);
        schedule_reconnect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t *event = data;
        xEventGroupClearBits(s_events, CONNECTED_BIT);
        snprintf(s_ip, sizeof(s_ip), "-");
        int8_t rssi = 0;
        wifi_ap_record_t ap;
        if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) rssi = ap.rssi;
        ESP_LOGW(TAG, "disconnected reason=%d rssi=%d", event ? event->reason : -1, rssi);
        notify_status(false);
        if (s_started) schedule_reconnect();
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event = data;
        snprintf(s_ip, sizeof(s_ip), IPSTR, IP2STR(&event->ip_info.ip));
        s_failures = 0;
        (void)esp_timer_stop(s_reconnect_timer);
        xEventGroupSetBits(s_events, CONNECTED_BIT);
        wifi_ap_record_t ap;
        int rssi = esp_wifi_sta_get_ap_info(&ap) == ESP_OK ? ap.rssi : 0;
        ESP_LOGI(TAG, "connected ip=%s rssi=%d", s_ip, rssi);
        notify_status(true);
    }
}

void wifi_manager_set_status_callback(wifi_manager_status_cb_t cb, void *ctx)
{
    s_status_cb = cb;
    s_status_cb_ctx = ctx;
}

esp_err_t wifi_manager_init(void)
{
    if (CONFIG_REMOTE_WIFI_SSID[0] == '\0') return ESP_ERR_INVALID_ARG;
    s_events = xEventGroupCreate();
    if (!s_events) return ESP_ERR_NO_MEM;
    const esp_timer_create_args_t args = {.callback = reconnect_timer_cb, .name = "wifi_retry"};
    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_timer_create(&args, &s_reconnect_timer));
    esp_err_t err = esp_netif_init();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) return err;
    err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) return err;
    s_sta = esp_netif_create_default_wifi_sta();
    if (!s_sta) return ESP_FAIL;
    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    if ((err = esp_wifi_init(&init)) != ESP_OK) return err;
    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, event_handler, NULL));
    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, event_handler, NULL));
    wifi_config_t cfg = {0};
    snprintf((char *)cfg.sta.ssid, sizeof(cfg.sta.ssid), "%s", CONFIG_REMOTE_WIFI_SSID);
    snprintf((char *)cfg.sta.password, sizeof(cfg.sta.password), "%s", CONFIG_REMOTE_WIFI_PASSWORD);
    cfg.sta.threshold.authmode = strlen(CONFIG_REMOTE_WIFI_PASSWORD) ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    cfg.sta.pmf_cfg.capable = true;
    if ((err = esp_wifi_set_mode(WIFI_MODE_STA)) != ESP_OK ||
        (err = esp_wifi_set_config(WIFI_IF_STA, &cfg)) != ESP_OK) return err;
    s_started = true;
    if ((err = esp_wifi_start()) != ESP_OK) { s_started = false; return err; }
#if CONFIG_REMOTE_WIFI_POWER_SAVE
    (void)esp_wifi_set_ps(WIFI_PS_MIN_MODEM);
#else
    (void)esp_wifi_set_ps(WIFI_PS_NONE);
#endif
    return ESP_OK;
}

esp_err_t wifi_manager_stop(void)
{
    s_started = false;
    if (s_reconnect_timer) (void)esp_timer_stop(s_reconnect_timer);
    if (s_events) xEventGroupClearBits(s_events, CONNECTED_BIT);
    (void)esp_wifi_disconnect();
    return esp_wifi_stop();
}

bool wifi_manager_is_connected(void)
{
    return s_events && (xEventGroupGetBits(s_events) & CONNECTED_BIT);
}
bool wifi_manager_wait_connected(TickType_t timeout)
{
    return s_events && (xEventGroupWaitBits(s_events, CONNECTED_BIT, pdFALSE, pdTRUE, timeout) & CONNECTED_BIT);
}
const char *wifi_manager_ip(void) { return s_ip; }

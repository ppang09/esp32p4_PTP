#include "tether_config.h"

#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "esp_mac.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "nvs.h"
#include "nvs_flash.h"

static const char *TAG = "TETHER_CFG";
static const char *NVS_NAMESPACE = "tether_cfg";
static const char *NVS_BLOB_KEY = "cfg";

#define RECEIVER_READY_BIT BIT0

static SemaphoreHandle_t s_config_mutex;
static EventGroupHandle_t s_config_events;
static tether_runtime_config_t s_config;
static bool s_initialized;

static bool bounded_string_valid(const char *value, size_t capacity)
{
    return value && memchr(value, '\0', capacity) != NULL;
}

bool tether_config_wifi_ready(const tether_runtime_config_t *config)
{
    return config && config->wifi_ssid[0] != '\0';
}

bool tether_config_receiver_ready(const tether_runtime_config_t *config)
{
    return config && config->receiver_ipv4[0] != '\0' &&
           config->receiver_port != 0 && config->device_id[0] != '\0' &&
           config->tether_auth_token[0] != '\0' &&
           strcmp(config->tether_auth_token, "change-me") != 0;
}

static void update_ready_bit_locked(void)
{
    if (!s_config_events) {
        return;
    }
    if (tether_config_receiver_ready(&s_config)) {
        xEventGroupSetBits(s_config_events, RECEIVER_READY_BIT);
    } else {
        xEventGroupClearBits(s_config_events, RECEIVER_READY_BIT);
    }
}

static void fill_stable_device_id(tether_runtime_config_t *config)
{
    if (!config || config->device_id[0] != '\0') {
        return;
    }
    uint8_t mac[6] = {0};
    if (esp_read_mac(mac, ESP_MAC_BASE) == ESP_OK) {
        snprintf(config->device_id, sizeof(config->device_id),
                 "esp32p4-%02x%02x%02x", mac[3], mac[4], mac[5]);
    } else {
        strlcpy(config->device_id, "esp32p4-canon", sizeof(config->device_id));
    }
}

static bool config_blob_valid(const tether_runtime_config_t *config)
{
    return config && config->config_version == TETHER_CONFIG_VERSION &&
           bounded_string_valid(config->wifi_ssid, sizeof(config->wifi_ssid)) &&
           bounded_string_valid(config->wifi_password, sizeof(config->wifi_password)) &&
           bounded_string_valid(config->receiver_ipv4, sizeof(config->receiver_ipv4)) &&
           bounded_string_valid(config->tether_auth_token, sizeof(config->tether_auth_token)) &&
           bounded_string_valid(config->device_id, sizeof(config->device_id));
}

static esp_err_t persist_locked(void)
{
    nvs_handle_t handle = 0;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_blob(handle, NVS_BLOB_KEY, &s_config, sizeof(s_config));
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);
    if (err == ESP_OK) {
        update_ready_bit_locked();
    }
    return err;
}

static esp_err_t load_blob(tether_runtime_config_t *config)
{
    nvs_handle_t handle = 0;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READONLY, &handle);
    if (err != ESP_OK) {
        return err;
    }
    size_t length = sizeof(*config);
    err = nvs_get_blob(handle, NVS_BLOB_KEY, config, &length);
    nvs_close(handle);
    if (err == ESP_OK && length != sizeof(*config)) {
        return ESP_ERR_INVALID_SIZE;
    }
    return err;
}

static esp_err_t initialize_nvs(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "NVS requires recovery; erasing partition once before retry");
        err = nvs_flash_erase();
        if (err == ESP_OK) {
            err = nvs_flash_init();
        }
    }
    return err;
}

esp_err_t tether_config_init(void)
{
    if (s_initialized) {
        return ESP_OK;
    }
    esp_err_t err = initialize_nvs();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "NVS initialization failed: %s", esp_err_to_name(err));
        return err;
    }
    s_config_mutex = xSemaphoreCreateMutex();
    s_config_events = xEventGroupCreate();
    if (!s_config_mutex || !s_config_events) {
        return ESP_ERR_NO_MEM;
    }

    tether_runtime_config_t loaded = {0};
    err = load_blob(&loaded);
    const bool have_blob = err == ESP_OK && config_blob_valid(&loaded);
    if (have_blob) {
        s_config = loaded;
    } else {
        memset(&s_config, 0, sizeof(s_config));
        s_config.config_version = TETHER_CONFIG_VERSION;
        fill_stable_device_id(&s_config);
#if defined(CONFIG_TETHER_USE_KCONFIG_FALLBACK) && CONFIG_TETHER_USE_KCONFIG_FALLBACK
        strlcpy(s_config.wifi_ssid, CONFIG_TETHER_WIFI_SSID,
                sizeof(s_config.wifi_ssid));
        strlcpy(s_config.wifi_password, CONFIG_TETHER_WIFI_PASSWORD,
                sizeof(s_config.wifi_password));
        strlcpy(s_config.receiver_ipv4, CONFIG_TETHER_SERVER_IP,
                sizeof(s_config.receiver_ipv4));
        s_config.receiver_port = CONFIG_TETHER_SERVER_PORT;
        strlcpy(s_config.tether_auth_token, CONFIG_TETHER_AUTH_TOKEN,
                sizeof(s_config.tether_auth_token));
        if (CONFIG_TETHER_DEVICE_ID[0] != '\0') {
            strlcpy(s_config.device_id, CONFIG_TETHER_DEVICE_ID,
                    sizeof(s_config.device_id));
        }
        s_config.provisioning_complete =
            tether_config_wifi_ready(&s_config) &&
            tether_config_receiver_ready(&s_config);
#endif
        err = persist_locked();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "initial runtime configuration save failed: %s",
                     esp_err_to_name(err));
            return err;
        }
    }
    update_ready_bit_locked();
    s_initialized = true;
    ESP_LOGI(TAG, "runtime config ready: wifi=%u receiver=%u complete=%u",
             tether_config_wifi_ready(&s_config) ? 1U : 0U,
             tether_config_receiver_ready(&s_config) ? 1U : 0U,
             s_config.provisioning_complete ? 1U : 0U);
    return ESP_OK;
}

esp_err_t tether_config_snapshot(tether_runtime_config_t *snapshot)
{
    if (!snapshot || !s_initialized || !s_config_mutex) {
        return ESP_ERR_INVALID_STATE;
    }
    if (xSemaphoreTake(s_config_mutex, portMAX_DELAY) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    *snapshot = s_config;
    xSemaphoreGive(s_config_mutex);
    return ESP_OK;
}

bool tether_config_wait_receiver_ready(uint32_t timeout_ms)
{
    if (!s_config_events) {
        return false;
    }
    const TickType_t ticks = timeout_ms == UINT32_MAX ? portMAX_DELAY :
                             pdMS_TO_TICKS(timeout_ms);
    return (xEventGroupWaitBits(s_config_events, RECEIVER_READY_BIT,
                                pdFALSE, pdTRUE, ticks) & RECEIVER_READY_BIT) != 0;
}

static esp_err_t lock_and_persist(void)
{
    esp_err_t err = persist_locked();
    xSemaphoreGive(s_config_mutex);
    return err;
}

esp_err_t tether_config_set_wifi(const char *ssid, const char *password)
{
    if (!s_initialized || !ssid || !password || strlen(ssid) > TETHER_WIFI_SSID_MAX ||
        strlen(password) > TETHER_WIFI_PASSWORD_MAX || ssid[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }
    xSemaphoreTake(s_config_mutex, portMAX_DELAY);
    strlcpy(s_config.wifi_ssid, ssid, sizeof(s_config.wifi_ssid));
    strlcpy(s_config.wifi_password, password, sizeof(s_config.wifi_password));
    s_config.provisioning_complete = false;
    return lock_and_persist();
}

esp_err_t tether_config_set_receiver(const char *ipv4,
                                     uint16_t port,
                                     const char *device_id)
{
    if (!s_initialized || !ipv4 || !device_id || strlen(ipv4) > TETHER_RECEIVER_IPV4_MAX ||
        strlen(device_id) > TETHER_DEVICE_ID_MAX || ipv4[0] == '\0' ||
        device_id[0] == '\0' || port == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    xSemaphoreTake(s_config_mutex, portMAX_DELAY);
    strlcpy(s_config.receiver_ipv4, ipv4, sizeof(s_config.receiver_ipv4));
    s_config.receiver_port = port;
    strlcpy(s_config.device_id, device_id, sizeof(s_config.device_id));
    s_config.provisioning_complete = false;
    return lock_and_persist();
}

esp_err_t tether_config_set_auth_token(const char *token)
{
    if (!s_initialized || !token || token[0] == '\0' ||
        strlen(token) > TETHER_AUTH_TOKEN_MAX || strcmp(token, "change-me") == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    xSemaphoreTake(s_config_mutex, portMAX_DELAY);
    strlcpy(s_config.tether_auth_token, token, sizeof(s_config.tether_auth_token));
    s_config.provisioning_complete = false;
    return lock_and_persist();
}

esp_err_t tether_config_set_provisioning_complete(bool complete)
{
    if (!s_initialized) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_config_mutex, portMAX_DELAY);
    if (complete && (!tether_config_wifi_ready(&s_config) ||
                     !tether_config_receiver_ready(&s_config))) {
        xSemaphoreGive(s_config_mutex);
        return ESP_ERR_INVALID_STATE;
    }
    s_config.provisioning_complete = complete;
    return lock_and_persist();
}

esp_err_t tether_config_reset_provisioning(void)
{
    if (!s_initialized) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_config_mutex, portMAX_DELAY);
    nvs_handle_t handle = 0;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle);
    if (err == ESP_OK) {
        err = nvs_erase_all(handle);
        if (err == ESP_OK) {
            err = nvs_commit(handle);
        }
        nvs_close(handle);
    }
    if (err == ESP_OK) {
        memset(&s_config, 0, sizeof(s_config));
        s_config.config_version = TETHER_CONFIG_VERSION;
        fill_stable_device_id(&s_config);
        err = persist_locked();
    }
    update_ready_bit_locked();
    xSemaphoreGive(s_config_mutex);
    return err;
}

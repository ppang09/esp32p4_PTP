#include "app_state.h"

#include <string.h>
#include <stdio.h>

#include "app_config.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"

static const char *TAG = "app_state";
static const char *NVS_NAMESPACE = "cfg";
static const char *NVS_APERTURE_KEY = "ap";
static const char *NVS_APERTURE_SCHEMA_KEY = "ap_ver";

#define APERTURE_SCHEMA_VERSION 2
#define APERTURE_SCHEMA_V2_INSERT_INDEX 2

static const char *s_apertures[] = {
    "f/5",
    "f/5.6",
    "f/6.3",
    "f/7.1",
    "f/8",
    "f/9",
    "f/10",
    "f/11",
};

static app_state_t s_state = {
    .ble_connected = false,
    .pairing_open = false,
    .fast_adv_active = false,
    .oled_on = true,
    .aperture_index = APP_APERTURE_DEFAULT_INDEX,
    .battery_percent = 0,
    .battery_voltage = 0.0f,
    .last_button = "-",
    .last_event = "Waiting...",
};

static SemaphoreHandle_t s_mutex;
static esp_timer_handle_t s_save_timer;
static TaskHandle_t s_save_task;
static bool s_aperture_dirty;

static int clamp_aperture(int index)
{
    const int max_index = (int)(sizeof(s_apertures) / sizeof(s_apertures[0])) - 1;

    if (index < 0) {
        return 0;
    }
    if (index > max_index) {
        return max_index;
    }
    return index;
}

static void lock_state(void)
{
    xSemaphoreTake(s_mutex, portMAX_DELAY);
}

static void unlock_state(void)
{
    xSemaphoreGive(s_mutex);
}

static esp_err_t save_aperture_to_nvs(int index)
{
    nvs_handle_t nvs;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &nvs);
    if (err != ESP_OK) {
        return err;
    }

    err = nvs_set_i32(nvs, NVS_APERTURE_KEY, index);
    if (err == ESP_OK) {
        err = nvs_set_i32(nvs, NVS_APERTURE_SCHEMA_KEY,
                          APERTURE_SCHEMA_VERSION);
    }
    if (err == ESP_OK) {
        err = nvs_commit(nvs);
    }

    nvs_close(nvs);
    return err;
}

static int load_aperture_from_nvs(void)
{
    nvs_handle_t nvs;
    int32_t index = APP_APERTURE_DEFAULT_INDEX;

    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &nvs);
    if (err == ESP_OK) {
        const esp_err_t index_err = nvs_get_i32(nvs, NVS_APERTURE_KEY, &index);
        if (index_err == ESP_OK) {
            int32_t schema_version = 1;
            (void)nvs_get_i32(nvs, NVS_APERTURE_SCHEMA_KEY, &schema_version);

            /* Schema v2 inserts f/6.3 at index 2. Preserve the displayed
             * aperture selected by firmware that stored the old index. */
            if (schema_version < APERTURE_SCHEMA_VERSION) {
                if (index >= APERTURE_SCHEMA_V2_INSERT_INDEX) {
                    index++;
                }
                esp_err_t migration_err = nvs_set_i32(
                    nvs, NVS_APERTURE_KEY, clamp_aperture((int)index));
                if (migration_err == ESP_OK) {
                    migration_err = nvs_set_i32(nvs, NVS_APERTURE_SCHEMA_KEY,
                                                APERTURE_SCHEMA_VERSION);
                }
                if (migration_err == ESP_OK) {
                    migration_err = nvs_commit(nvs);
                }
                if (migration_err != ESP_OK) {
                    ESP_LOGW(TAG, "Aperture index migration failed: %s",
                             esp_err_to_name(migration_err));
                }
            }
        }
        nvs_close(nvs);
    }

    return clamp_aperture((int)index);
}

static void aperture_save_timer_cb(void *arg)
{
    (void)arg;
    if (s_save_task) {
        xTaskNotifyGive(s_save_task);
    }
}

static void aperture_save_task(void *arg)
{
    (void)arg;

    while (true) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);

        lock_state();
        const bool dirty = s_aperture_dirty;
        const int index = s_state.aperture_index;
        s_aperture_dirty = false;
        unlock_state();

        if (!dirty) {
            continue;
        }

        esp_err_t err = save_aperture_to_nvs(index);
        if (err == ESP_OK) {
            ESP_LOGI(TAG, "Saved aperture index=%d value=%s", index,
                     app_state_aperture_label_for_index(index));
        } else {
            ESP_LOGW(TAG, "Failed to save aperture index=%d: %s", index,
                     esp_err_to_name(err));
        }
    }
}

static void schedule_aperture_save(void)
{
    if (!s_save_timer) {
        return;
    }

    (void)esp_timer_stop(s_save_timer);
    esp_err_t err = esp_timer_start_once(s_save_timer, APP_APERTURE_SAVE_DELAY_US);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Failed to arm aperture save timer: %s", esp_err_to_name(err));
    }
}

esp_err_t app_state_init(void)
{
    s_mutex = xSemaphoreCreateMutex();
    ESP_RETURN_ON_FALSE(s_mutex != NULL, ESP_ERR_NO_MEM, TAG, "mutex alloc failed");

    s_state.aperture_index = load_aperture_from_nvs();
    ESP_LOGI(TAG, "Loaded aperture index=%d value=%s", s_state.aperture_index,
             app_state_get_aperture_label());

    const esp_timer_create_args_t timer_args = {
        .callback = aperture_save_timer_cb,
        .name = "ap_save",
    };
    ESP_RETURN_ON_ERROR(esp_timer_create(&timer_args, &s_save_timer), TAG,
                        "create aperture save timer");

    BaseType_t ok = xTaskCreate(aperture_save_task, "ap_save", 3072, NULL, 4,
                                &s_save_task);
    ESP_RETURN_ON_FALSE(ok == pdPASS, ESP_ERR_NO_MEM, TAG, "save task alloc failed");

    return ESP_OK;
}

void app_state_get(app_state_t *out)
{
    if (!out || !s_mutex) {
        return;
    }

    lock_state();
    *out = s_state;
    unlock_state();
}

int app_state_get_aperture_index(void)
{
    if (!s_mutex) {
        return APP_APERTURE_DEFAULT_INDEX;
    }

    lock_state();
    const int index = s_state.aperture_index;
    unlock_state();
    return index;
}

const char *app_state_aperture_label_for_index(int index)
{
    return s_apertures[clamp_aperture(index)];
}

const char *app_state_get_aperture_label(void)
{
    return app_state_aperture_label_for_index(app_state_get_aperture_index());
}

int app_state_aperture_count(void)
{
    return (int)(sizeof(s_apertures) / sizeof(s_apertures[0]));
}

bool app_state_adjust_aperture(int delta, int *new_index)
{
    bool changed = false;

    lock_state();
    const int old_index = s_state.aperture_index;
    const int next_index = clamp_aperture(old_index + delta);

    if (next_index != old_index) {
        s_state.aperture_index = next_index;
        s_aperture_dirty = true;
        changed = true;
    }

    if (new_index) {
        *new_index = s_state.aperture_index;
    }
    unlock_state();

    if (changed) {
        schedule_aperture_save();
    }

    return changed;
}

void app_state_set_aperture_index(int index, bool save_delayed)
{
    lock_state();
    s_state.aperture_index = clamp_aperture(index);
    if (save_delayed) {
        s_aperture_dirty = true;
    }
    unlock_state();

    if (save_delayed) {
        schedule_aperture_save();
    }
}

void app_state_set_ble_connected(bool connected)
{
    lock_state();
    s_state.ble_connected = connected;
    unlock_state();
}

void app_state_set_pairing_open(bool pairing_open)
{
    lock_state();
    s_state.pairing_open = pairing_open;
    unlock_state();
}

void app_state_set_fast_adv_active(bool fast_adv_active)
{
    lock_state();
    s_state.fast_adv_active = fast_adv_active;
    unlock_state();
}

void app_state_set_oled_on(bool oled_on)
{
    lock_state();
    s_state.oled_on = oled_on;
    unlock_state();
}

void app_state_set_battery(float voltage, int percent)
{
    if (percent < 0) {
        percent = 0;
    } else if (percent > 100) {
        percent = 100;
    }

    lock_state();
    s_state.battery_voltage = voltage;
    s_state.battery_percent = percent;
    unlock_state();
}

void app_state_set_status_text(const char *button, const char *event)
{
    lock_state();
    if (button) {
        snprintf(s_state.last_button, sizeof(s_state.last_button), "%s", button);
    }
    if (event) {
        snprintf(s_state.last_event, sizeof(s_state.last_event), "%s", event);
    }
    unlock_state();
}

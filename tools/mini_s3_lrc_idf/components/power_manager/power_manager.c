#include "power_manager.h"

#include "app_config.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_pm.h"

static const char *TAG = "power";

esp_err_t power_manager_init(void)
{
#if CONFIG_PM_ENABLE
    esp_pm_config_t pm_config = {
        .max_freq_mhz = APP_CPU_MAX_MHZ,
        .min_freq_mhz = APP_CPU_MIN_MHZ,
        .light_sleep_enable = true,
    };

    esp_err_t err = esp_pm_configure(&pm_config);
    if (err != ESP_OK && APP_CPU_MIN_MHZ < 40) {
        ESP_LOGW(TAG, "min_freq=%d MHz rejected (%s), retrying with 40 MHz",
                 APP_CPU_MIN_MHZ, esp_err_to_name(err));
        pm_config.min_freq_mhz = 40;
        err = esp_pm_configure(&pm_config);
    }

    ESP_RETURN_ON_ERROR(err, TAG, "esp_pm_configure");
    ESP_LOGI(TAG, "PM enabled max=%d MHz min=%d MHz light_sleep=on",
             pm_config.max_freq_mhz, pm_config.min_freq_mhz);
    return ESP_OK;
#else
    ESP_LOGW(TAG, "CONFIG_PM_ENABLE is disabled; power manager skipped");
    return ESP_OK;
#endif
}

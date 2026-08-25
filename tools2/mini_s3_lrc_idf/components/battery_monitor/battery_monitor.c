#include "battery_monitor.h"

#include <math.h>

#include "app_config.h"
#include "app_state.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_rom_sys.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "battery";

#define VBAT_ADC_UNIT       ADC_UNIT_1
#define VBAT_ADC_CHANNEL    ADC_CHANNEL_2
#define VBAT_ADC_ATTEN      ADC_ATTEN_DB_12

static adc_oneshot_unit_handle_t s_adc_unit;
static adc_cali_handle_t s_cali_handle;
static bool s_cali_enabled;
static esp_timer_handle_t s_timer;
static TaskHandle_t s_task;
static battery_monitor_update_cb_t s_cb;
static void *s_cb_ctx;
static float s_filtered_vbat = NAN;
static int s_last_percent = -1;

int battery_monitor_percent_from_voltage(float v)
{
    typedef struct {
        float v;
        int pct;
    } point_t;

    static const point_t table[] = {
        {4.20f, 100},
        {4.15f, 97},
        {4.10f, 94},
        {4.05f, 90},
        {4.00f, 86},
        {3.95f, 82},
        {3.90f, 78},
        {3.85f, 72},
        {3.80f, 66},
        {3.75f, 60},
        {3.70f, 54},
        {3.65f, 48},
        {3.60f, 42},
        {3.55f, 36},
        {3.50f, 30},
        {3.45f, 24},
        {3.40f, 18},
        {3.35f, 12},
        {3.30f, 6},
        {3.25f, 3},
        {3.20f, 0},
    };

    const int count = (int)(sizeof(table) / sizeof(table[0]));
    if (v >= table[0].v) {
        return table[0].pct;
    }
    if (v <= table[count - 1].v) {
        return table[count - 1].pct;
    }

    for (int i = 0; i < count - 1; ++i) {
        if (v <= table[i].v && v >= table[i + 1].v) {
            const float t = (v - table[i + 1].v) / (table[i].v - table[i + 1].v);
            return (int)(table[i + 1].pct +
                         t * (table[i].pct - table[i + 1].pct) + 0.5f);
        }
    }

    return 0;
}

static esp_err_t init_calibration(void)
{
#if ADC_CALI_SCHEME_CURVE_FITTING_SUPPORTED
    adc_cali_curve_fitting_config_t cali_config = {
        .unit_id = VBAT_ADC_UNIT,
        .chan = VBAT_ADC_CHANNEL,
        .atten = VBAT_ADC_ATTEN,
        .bitwidth = ADC_BITWIDTH_12,
    };
    esp_err_t err = adc_cali_create_scheme_curve_fitting(&cali_config,
                                                         &s_cali_handle);
    if (err == ESP_OK) {
        s_cali_enabled = true;
        ESP_LOGI(TAG, "ADC curve fitting calibration enabled");
        return ESP_OK;
    }
#endif

#if ADC_CALI_SCHEME_LINE_FITTING_SUPPORTED
    adc_cali_line_fitting_config_t cali_config = {
        .unit_id = VBAT_ADC_UNIT,
        .atten = VBAT_ADC_ATTEN,
        .bitwidth = ADC_BITWIDTH_12,
    };
    esp_err_t err = adc_cali_create_scheme_line_fitting(&cali_config,
                                                        &s_cali_handle);
    if (err == ESP_OK) {
        s_cali_enabled = true;
        ESP_LOGI(TAG, "ADC line fitting calibration enabled");
        return ESP_OK;
    }
#endif

    ESP_LOGW(TAG, "ADC calibration unavailable; using raw estimate");
    s_cali_enabled = false;
    return ESP_OK;
}

static esp_err_t read_adc_mv(int *mv_out)
{
    int raw = 0;
    int mv = 0;
    int acc_mv = 0;

    ESP_RETURN_ON_ERROR(adc_oneshot_read(s_adc_unit, VBAT_ADC_CHANNEL, &raw),
                        TAG, "dummy adc read");
    esp_rom_delay_us(200);

    for (int i = 0; i < APP_BATTERY_SAMPLE_COUNT; ++i) {
        ESP_RETURN_ON_ERROR(adc_oneshot_read(s_adc_unit, VBAT_ADC_CHANNEL,
                                             &raw),
                            TAG, "adc read");
        if (s_cali_enabled) {
            ESP_RETURN_ON_ERROR(adc_cali_raw_to_voltage(s_cali_handle, raw, &mv),
                                TAG, "adc calibration");
        } else {
            mv = (raw * 3300) / 4095;
        }
        acc_mv += mv;
        esp_rom_delay_us(200);
    }

    *mv_out = acc_mv / APP_BATTERY_SAMPLE_COUNT;
    return ESP_OK;
}

static esp_err_t measure_once(float *voltage_out, int *percent_out)
{
    int vadc_mv = 0;
    ESP_RETURN_ON_ERROR(read_adc_mv(&vadc_mv), TAG, "read adc");

    const float vadc = vadc_mv / 1000.0f;
    float vbat = vadc * (APP_R1_TOP_OHMS + APP_R2_BOTTOM_OHMS) /
                 APP_R2_BOTTOM_OHMS;
    vbat = vbat * APP_CAL_V_GAIN + APP_CAL_V_OFFSET;

    if (isnan(s_filtered_vbat)) {
        s_filtered_vbat = vbat;
    } else {
        s_filtered_vbat = s_filtered_vbat +
                          APP_VBAT_FILTER_ALPHA * (vbat - s_filtered_vbat);
    }

    const int percent = battery_monitor_percent_from_voltage(s_filtered_vbat);
    app_state_set_battery(s_filtered_vbat, percent);

    if (voltage_out) {
        *voltage_out = s_filtered_vbat;
    }
    if (percent_out) {
        *percent_out = percent;
    }

    ESP_LOGI(TAG, "adc=%dmV vbat=%.2fV percent=%d%%", vadc_mv,
             s_filtered_vbat, percent);
    return ESP_OK;
}

static void notify_update(float voltage, int percent)
{
    const bool changed = percent != s_last_percent;
    s_last_percent = percent;

    if (s_cb && changed) {
        s_cb(voltage, percent, s_cb_ctx);
    }
}

esp_err_t battery_monitor_sample_now(void)
{
    float voltage = 0.0f;
    int percent = 0;
    ESP_RETURN_ON_ERROR(measure_once(&voltage, &percent), TAG, "measure now");
    notify_update(voltage, percent);
    return ESP_OK;
}

static void timer_cb(void *arg)
{
    (void)arg;
    if (s_task) {
        xTaskNotifyGive(s_task);
    }
}

static void battery_task(void *arg)
{
    (void)arg;

    while (true) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        esp_err_t err = battery_monitor_sample_now();
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Battery sample failed: %s", esp_err_to_name(err));
        }
    }
}

esp_err_t battery_monitor_init(battery_monitor_update_cb_t cb, void *ctx)
{
    s_cb = cb;
    s_cb_ctx = ctx;

    adc_oneshot_unit_init_cfg_t unit_config = {
        .unit_id = VBAT_ADC_UNIT,
    };
    ESP_RETURN_ON_ERROR(adc_oneshot_new_unit(&unit_config, &s_adc_unit), TAG,
                        "adc unit");

    adc_oneshot_chan_cfg_t chan_config = {
        .atten = VBAT_ADC_ATTEN,
        .bitwidth = ADC_BITWIDTH_12,
    };
    ESP_RETURN_ON_ERROR(adc_oneshot_config_channel(s_adc_unit,
                                                   VBAT_ADC_CHANNEL,
                                                   &chan_config),
                        TAG, "adc channel");

    ESP_RETURN_ON_ERROR(init_calibration(), TAG, "adc calibration");

    ESP_RETURN_ON_ERROR(battery_monitor_sample_now(), TAG, "initial sample");

    BaseType_t ok = xTaskCreate(battery_task, "battery", 3072, NULL, 4, &s_task);
    ESP_RETURN_ON_FALSE(ok == pdPASS, ESP_ERR_NO_MEM, TAG, "task alloc");

    const esp_timer_create_args_t timer_args = {
        .callback = timer_cb,
        .name = "battery",
    };
    ESP_RETURN_ON_ERROR(esp_timer_create(&timer_args, &s_timer), TAG,
                        "timer create");
    ESP_RETURN_ON_ERROR(esp_timer_start_periodic(
                            s_timer,
                            APP_BATTERY_UPDATE_INTERVAL_MS * 1000ULL),
                        TAG, "timer start");

    ESP_LOGI(TAG, "Battery monitor started interval=%dms",
             APP_BATTERY_UPDATE_INTERVAL_MS);
    return ESP_OK;
}

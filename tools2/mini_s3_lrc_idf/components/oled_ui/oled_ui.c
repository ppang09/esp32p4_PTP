#include "oled_ui.h"

#include <stdio.h>
#include <string.h>

#include "app_config.h"
#include "app_state.h"
#include "driver/i2c_master.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "remote_command.h"
#include "wifi_manager.h"

#define SSD1306_DISPLAYOFF          0xAE
#define SSD1306_DISPLAYON           0xAF
#define SSD1306_SETCONTRAST         0x81
#define SSD1306_MEMORYMODE          0x20
#define SSD1306_COLUMNADDR          0x21
#define SSD1306_PAGEADDR            0x22
#define SSD1306_SETSTARTLINE        0x40
#define SSD1306_SEGREMAP            0xA1
#define SSD1306_NORMALDISPLAY       0xA6
#define SSD1306_SETMULTIPLEX        0xA8
#define SSD1306_COMSCANDEC          0xC8
#define SSD1306_SETDISPLAYOFFSET    0xD3
#define SSD1306_SETDISPLAYCLOCKDIV  0xD5
#define SSD1306_SETPRECHARGE        0xD9
#define SSD1306_SETCOMPINS          0xDA
#define SSD1306_SETVCOMDETECT       0xDB
#define SSD1306_CHARGEPUMP          0x8D

typedef enum {
    OLED_EVT_REFRESH,
    OLED_EVT_USER_ACTIVITY,
    OLED_EVT_SLEEP,
} oled_event_id_t;

typedef struct {
    oled_event_id_t id;
    bool wake_display;
} oled_event_t;

extern const uint8_t *font5x7_get(char c);

static const char *TAG = "oled";
static i2c_master_bus_handle_t s_i2c_bus;
static i2c_master_dev_handle_t s_oled;
static QueueHandle_t s_queue;
static esp_timer_handle_t s_sleep_timer;
static uint8_t s_fb[(APP_OLED_WIDTH * APP_OLED_HEIGHT) / 8];
static bool s_display_on = true;
static uint32_t s_i2c_freq_hz = APP_I2C_FREQ_HZ;

static esp_err_t oled_try_init_at_speed(uint32_t freq_hz);

static esp_err_t oled_tx(const uint8_t *data, size_t len)
{
    esp_err_t err = ESP_OK;

    for (int attempt = 0; attempt < 3; ++attempt) {
        err = i2c_master_transmit(s_oled, data, len, APP_I2C_XFER_TIMEOUT_MS);
        if (err == ESP_OK) {
            return ESP_OK;
        }

        esp_rom_delay_us(1000);
    }

    return err;
}

static esp_err_t oled_write_cmd(uint8_t cmd)
{
    uint8_t data[2] = {0x00, cmd};
    return oled_tx(data, sizeof(data));
}

static esp_err_t oled_write_cmd2(uint8_t cmd, uint8_t arg)
{
    uint8_t data[3] = {0x00, cmd, arg};
    return oled_tx(data, sizeof(data));
}

static esp_err_t oled_write_data(const uint8_t *data, size_t len)
{
    uint8_t chunk[1 + APP_OLED_WIDTH];
    chunk[0] = 0x40;

    while (len > 0) {
        const size_t n = len > APP_OLED_WIDTH ? APP_OLED_WIDTH : len;
        memcpy(&chunk[1], data, n);
        esp_err_t err = oled_tx(chunk, n + 1);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "I2C data write failed at freq=%lu Hz: %s",
                     (unsigned long)s_i2c_freq_hz, esp_err_to_name(err));
            return err;
        }
        data += n;
        len -= n;
    }

    return ESP_OK;
}

static esp_err_t oled_flush(void)
{
    ESP_RETURN_ON_ERROR(oled_write_cmd(SSD1306_COLUMNADDR), TAG, "col addr");
    ESP_RETURN_ON_ERROR(oled_write_cmd(0), TAG, "col start");
    ESP_RETURN_ON_ERROR(oled_write_cmd(APP_OLED_WIDTH - 1), TAG, "col end");
    ESP_RETURN_ON_ERROR(oled_write_cmd(SSD1306_PAGEADDR), TAG, "page addr");
    ESP_RETURN_ON_ERROR(oled_write_cmd(0), TAG, "page start");
    ESP_RETURN_ON_ERROR(oled_write_cmd((APP_OLED_HEIGHT / 8) - 1), TAG, "page end");
    return oled_write_data(s_fb, sizeof(s_fb));
}

static void fb_clear(void)
{
    memset(s_fb, 0, sizeof(s_fb));
}

static void fb_pixel(int x, int y, bool on)
{
    if (x < 0 || x >= APP_OLED_WIDTH || y < 0 || y >= APP_OLED_HEIGHT) {
        return;
    }

    uint8_t *byte = &s_fb[x + (y / 8) * APP_OLED_WIDTH];
    const uint8_t mask = 1U << (y & 7);
    if (on) {
        *byte |= mask;
    } else {
        *byte &= (uint8_t)~mask;
    }
}

static void fb_fill_rect(int x, int y, int w, int h)
{
    for (int yy = 0; yy < h; ++yy) {
        for (int xx = 0; xx < w; ++xx) {
            fb_pixel(x + xx, y + yy, true);
        }
    }
}

static void fb_char(int x, int y, char c, int scale)
{
    const uint8_t *glyph = font5x7_get(c);

    for (int col = 0; col < 5; ++col) {
        for (int row = 0; row < 7; ++row) {
            if (glyph[col] & (1U << row)) {
                fb_fill_rect(x + col * scale, y + row * scale, scale, scale);
            }
        }
    }
}

static void fb_text(int x, int y, const char *text, int scale)
{
    while (*text) {
        fb_char(x, y, *text, scale);
        x += 6 * scale;
        ++text;
    }
}

static esp_err_t oled_draw_state(void)
{
    app_state_t state;
    app_state_get(&state);

    char percent[8];
    snprintf(percent, sizeof(percent), "%d%%", state.battery_percent);

    fb_clear();
    if (remote_command_get_mode() == REMOTE_MODE_UDP) {
        if (wifi_manager_is_connected()) {
            const char *aperture = app_state_aperture_label_for_index(state.aperture_index);
            fb_text(0, 14, aperture, 3);
            const int percent_x = APP_OLED_WIDTH - ((int)strlen(percent) * 6);
            fb_text(percent_x, 4, percent, 1);
        } else {
            fb_text(0, 8, "UDP REMOTE", 2);
            fb_text(0, 38, "WIFI: CONNECTING", 1);
        }
    } else {
        fb_text(0, 4, app_state_aperture_label_for_index(state.aperture_index), 3);
        fb_text(92, 4, percent, 1);
        fb_text(0, 42, state.last_button, 2);
    }

    return oled_flush();
}

static esp_err_t oled_hw_on(void)
{
    if (!s_oled) {
        return ESP_ERR_INVALID_STATE;
    }

    ESP_RETURN_ON_ERROR(oled_write_cmd2(SSD1306_SETCONTRAST, APP_OLED_CONTRAST),
                        TAG, "contrast");
    ESP_RETURN_ON_ERROR(oled_write_cmd(SSD1306_DISPLAYON), TAG, "display on");
    s_display_on = true;
    app_state_set_oled_on(true);
    return ESP_OK;
}

static esp_err_t oled_hw_off(void)
{
    if (!s_oled) {
        return ESP_ERR_INVALID_STATE;
    }

    fb_clear();
    (void)oled_flush();
    ESP_RETURN_ON_ERROR(oled_write_cmd(SSD1306_DISPLAYOFF), TAG, "display off");
    s_display_on = false;
    app_state_set_oled_on(false);
    ESP_LOGI(TAG, "Display off by inactivity timeout");
    return ESP_OK;
}

static void queue_event(oled_event_id_t id, bool wake_display)
{
    if (!s_queue) {
        return;
    }

    oled_event_t event = {
        .id = id,
        .wake_display = wake_display,
    };
    (void)xQueueSend(s_queue, &event, 0);
}

static void sleep_timer_cb(void *arg)
{
    (void)arg;
    queue_event(OLED_EVT_SLEEP, false);
}

static void arm_sleep_timer(void)
{
    if (!s_sleep_timer) {
        return;
    }
    (void)esp_timer_stop(s_sleep_timer);
    (void)esp_timer_start_once(s_sleep_timer,
                               APP_OLED_SLEEP_TIMEOUT_MS * 1000ULL);
}

static void oled_task(void *arg)
{
    (void)arg;
    oled_event_t event;

    while (true) {
        if (xQueueReceive(s_queue, &event, portMAX_DELAY) != pdTRUE) {
            continue;
        }

        switch (event.id) {
        case OLED_EVT_USER_ACTIVITY:
            if (!s_display_on) {
                (void)oled_hw_on();
            }
            arm_sleep_timer();
            (void)oled_draw_state();
            break;

        case OLED_EVT_REFRESH:
            if (event.wake_display && !s_display_on) {
                (void)oled_hw_on();
                arm_sleep_timer();
            }
            if (s_display_on) {
                (void)oled_draw_state();
            }
            break;

        case OLED_EVT_SLEEP:
            if (s_display_on) {
                (void)oled_hw_off();
            }
            break;
        }
    }
}

static esp_err_t oled_hw_init(void)
{
    i2c_master_bus_config_t bus_config = {
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .i2c_port = I2C_NUM_0,
        .sda_io_num = APP_I2C_SDA_PIN,
        .scl_io_num = APP_I2C_SCL_PIN,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    ESP_RETURN_ON_ERROR(i2c_new_master_bus(&bus_config, &s_i2c_bus), TAG,
                        "i2c_new_master_bus");

    esp_err_t err = oled_try_init_at_speed(APP_I2C_FREQ_HZ);
    if (err == ESP_OK) {
        return ESP_OK;
    }

    ESP_LOGW(TAG, "OLED init failed at %d Hz: %s",
             APP_I2C_FREQ_HZ, esp_err_to_name(err));

#if APP_I2C_FALLBACK_FREQ_HZ != APP_I2C_FREQ_HZ
    ESP_LOGW(TAG, "Retrying OLED init at fallback %d Hz",
             APP_I2C_FALLBACK_FREQ_HZ);
    err = oled_try_init_at_speed(APP_I2C_FALLBACK_FREQ_HZ);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "OLED initialized with fallback I2C speed %d Hz",
                 APP_I2C_FALLBACK_FREQ_HZ);
        return ESP_OK;
    }
#endif

    return err;
}

static esp_err_t oled_add_device(uint32_t freq_hz)
{
    if (s_oled) {
        (void)i2c_master_bus_rm_device(s_oled);
        s_oled = NULL;
    }

    i2c_device_config_t dev_config = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = APP_OLED_ADDR,
        .scl_speed_hz = freq_hz,
    };

    ESP_RETURN_ON_ERROR(i2c_master_bus_add_device(s_i2c_bus, &dev_config, &s_oled),
                        TAG, "i2c add oled");

    s_i2c_freq_hz = freq_hz;
    return ESP_OK;
}

static esp_err_t oled_try_init_at_speed(uint32_t freq_hz)
{
    ESP_RETURN_ON_ERROR(oled_add_device(freq_hz), TAG, "oled add device");

    esp_err_t err = i2c_master_probe(s_i2c_bus, APP_OLED_ADDR,
                                     APP_I2C_XFER_TIMEOUT_MS);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "OLED probe failed at 0x%02X freq=%lu Hz: %s",
                 APP_OLED_ADDR, (unsigned long)freq_hz, esp_err_to_name(err));
        return err;
    }

    ESP_LOGI(TAG, "OLED found at 0x%02X freq=%lu Hz", APP_OLED_ADDR,
             (unsigned long)freq_hz);

    vTaskDelay(pdMS_TO_TICKS(50));

    ESP_RETURN_ON_ERROR(oled_write_cmd(SSD1306_DISPLAYOFF), TAG, "display off");
    ESP_RETURN_ON_ERROR(oled_write_cmd2(SSD1306_SETDISPLAYCLOCKDIV, 0x80), TAG, "clk");
    ESP_RETURN_ON_ERROR(oled_write_cmd2(SSD1306_SETMULTIPLEX, APP_OLED_HEIGHT - 1), TAG, "mux");
    ESP_RETURN_ON_ERROR(oled_write_cmd2(SSD1306_SETDISPLAYOFFSET, 0x00), TAG, "offset");
    ESP_RETURN_ON_ERROR(oled_write_cmd(SSD1306_SETSTARTLINE | 0x00), TAG, "start");
    ESP_RETURN_ON_ERROR(oled_write_cmd2(SSD1306_CHARGEPUMP, 0x14), TAG, "pump");
    ESP_RETURN_ON_ERROR(oled_write_cmd2(SSD1306_MEMORYMODE, 0x00), TAG, "mem");
    ESP_RETURN_ON_ERROR(oled_write_cmd(SSD1306_SEGREMAP), TAG, "seg");
    ESP_RETURN_ON_ERROR(oled_write_cmd(SSD1306_COMSCANDEC), TAG, "comscan");
    ESP_RETURN_ON_ERROR(oled_write_cmd2(SSD1306_SETCOMPINS, 0x12), TAG, "compins");
    ESP_RETURN_ON_ERROR(oled_write_cmd2(SSD1306_SETCONTRAST, APP_OLED_CONTRAST), TAG, "contrast");
    ESP_RETURN_ON_ERROR(oled_write_cmd2(SSD1306_SETPRECHARGE, 0xF1), TAG, "precharge");
    ESP_RETURN_ON_ERROR(oled_write_cmd2(SSD1306_SETVCOMDETECT, 0x40), TAG, "vcom");
    ESP_RETURN_ON_ERROR(oled_write_cmd(0xA4), TAG, "resume ram");
    ESP_RETURN_ON_ERROR(oled_write_cmd(SSD1306_NORMALDISPLAY), TAG, "normal");
    vTaskDelay(pdMS_TO_TICKS(20));
    fb_clear();
    ESP_RETURN_ON_ERROR(oled_flush(), TAG, "flush");
    return oled_hw_on();
}

esp_err_t oled_ui_init(void)
{
    s_queue = xQueueCreate(8, sizeof(oled_event_t));
    ESP_RETURN_ON_FALSE(s_queue != NULL, ESP_ERR_NO_MEM, TAG, "queue alloc");

    const esp_timer_create_args_t sleep_args = {
        .callback = sleep_timer_cb,
        .name = "oled_sleep",
    };
    ESP_RETURN_ON_ERROR(esp_timer_create(&sleep_args, &s_sleep_timer), TAG,
                        "sleep timer");

    ESP_RETURN_ON_ERROR(oled_hw_init(), TAG, "oled hw init");

    BaseType_t ok = xTaskCreate(oled_task, "oled_ui", 3072, NULL, 4, NULL);
    ESP_RETURN_ON_FALSE(ok == pdPASS, ESP_ERR_NO_MEM, TAG, "task alloc");

    ESP_RETURN_ON_ERROR(oled_draw_state(), TAG, "draw state");
    arm_sleep_timer();

    ESP_LOGI(TAG, "SSD1306 initialized addr=0x%02X", APP_OLED_ADDR);
    return ESP_OK;
}

void oled_ui_notify_user_activity(void)
{
    queue_event(OLED_EVT_USER_ACTIVITY, true);
}

void oled_ui_request_refresh(bool wake_display)
{
    queue_event(OLED_EVT_REFRESH, wake_display);
}

void oled_ui_display_off(void)
{
    queue_event(OLED_EVT_SLEEP, false);
}

void oled_ui_display_on(void)
{
    queue_event(OLED_EVT_REFRESH, true);
}

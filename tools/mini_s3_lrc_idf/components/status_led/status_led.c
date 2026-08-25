#include "status_led.h"

#include <stdlib.h>
#include <string.h>

#include "app_config.h"
#include "app_state.h"
#include "driver/rmt_encoder.h"
#include "driver/rmt_tx.h"
#include "esp_check.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/timers.h"
#include "remote_command.h"
#include "wifi_manager.h"

#define WS2812_RMT_RESOLUTION_HZ 10000000
#define WS2812_T0H_TICKS         3
#define WS2812_T0L_TICKS         9
#define WS2812_T1H_TICKS         9
#define WS2812_T1L_TICKS         3
#define WS2812_RESET_TICKS       500
#define LED_BLINK_PERIOD_MS      500
#define LED_IDLE_HEARTBEAT_MS    10000
#define LED_IDLE_PULSE_MS        50

typedef struct {
    rmt_encoder_t base;
    rmt_encoder_t *bytes_encoder;
    rmt_encoder_t *copy_encoder;
    int state;
    rmt_symbol_word_t reset_code;
} ws2812_encoder_t;

typedef enum {
    LED_MODE_OFF,
    LED_MODE_CONNECTED_IDLE,
    LED_MODE_ORANGE_BLINK,
    LED_MODE_RED_BLINK,
} led_mode_t;

static const char *TAG = "led";
static rmt_channel_handle_t s_channel;
static rmt_encoder_handle_t s_encoder;
static TimerHandle_t s_blink_timer;
static TimerHandle_t s_idle_timer;
static TimerHandle_t s_idle_pulse_timer;
static led_mode_t s_mode = LED_MODE_OFF;
static bool s_blink_on;
static bool s_fatal_error;
static bool s_initialized;

static size_t ws2812_encode(rmt_encoder_t *encoder, rmt_channel_handle_t channel,
                            const void *primary_data, size_t data_size,
                            rmt_encode_state_t *ret_state)
{
    ws2812_encoder_t *ws = (ws2812_encoder_t *)encoder;
    rmt_encode_state_t session_state = RMT_ENCODING_RESET;
    rmt_encode_state_t state = RMT_ENCODING_RESET;
    size_t encoded_symbols = 0;

    if (ws->state == 0) {
        encoded_symbols += ws->bytes_encoder->encode(ws->bytes_encoder, channel,
                                                     primary_data, data_size,
                                                     &session_state);
        if (session_state & RMT_ENCODING_COMPLETE) {
            ws->state = 1;
        }
        if (session_state & RMT_ENCODING_MEM_FULL) {
            state |= RMT_ENCODING_MEM_FULL;
            *ret_state = state;
            return encoded_symbols;
        }
    }

    if (ws->state == 1) {
        encoded_symbols += ws->copy_encoder->encode(ws->copy_encoder, channel,
                                                    &ws->reset_code,
                                                    sizeof(ws->reset_code),
                                                    &session_state);
        if (session_state & RMT_ENCODING_COMPLETE) {
            ws->state = 0;
            state |= RMT_ENCODING_COMPLETE;
        }
        if (session_state & RMT_ENCODING_MEM_FULL) {
            state |= RMT_ENCODING_MEM_FULL;
        }
    }

    *ret_state = state;
    return encoded_symbols;
}

static esp_err_t ws2812_del_encoder(rmt_encoder_t *encoder)
{
    ws2812_encoder_t *ws = (ws2812_encoder_t *)encoder;
    if (ws->bytes_encoder) {
        rmt_del_encoder(ws->bytes_encoder);
    }
    if (ws->copy_encoder) {
        rmt_del_encoder(ws->copy_encoder);
    }
    free(ws);
    return ESP_OK;
}

static esp_err_t ws2812_reset_encoder(rmt_encoder_t *encoder)
{
    ws2812_encoder_t *ws = (ws2812_encoder_t *)encoder;
    rmt_encoder_reset(ws->bytes_encoder);
    rmt_encoder_reset(ws->copy_encoder);
    ws->state = 0;
    return ESP_OK;
}

static esp_err_t ws2812_new_encoder(rmt_encoder_handle_t *ret_encoder)
{
    esp_err_t ret = ESP_OK;
    ws2812_encoder_t *ws = calloc(1, sizeof(ws2812_encoder_t));
    ESP_RETURN_ON_FALSE(ws != NULL, ESP_ERR_NO_MEM, TAG, "encoder alloc");

    ws->base.encode = ws2812_encode;
    ws->base.del = ws2812_del_encoder;
    ws->base.reset = ws2812_reset_encoder;

    rmt_bytes_encoder_config_t bytes_config = {
        .bit0 = {
            .level0 = 1,
            .duration0 = WS2812_T0H_TICKS,
            .level1 = 0,
            .duration1 = WS2812_T0L_TICKS,
        },
        .bit1 = {
            .level0 = 1,
            .duration0 = WS2812_T1H_TICKS,
            .level1 = 0,
            .duration1 = WS2812_T1L_TICKS,
        },
        .flags.msb_first = 1,
    };
    ESP_GOTO_ON_ERROR(rmt_new_bytes_encoder(&bytes_config, &ws->bytes_encoder),
                      fail, TAG, "bytes encoder");

    rmt_copy_encoder_config_t copy_config = {};
    ESP_GOTO_ON_ERROR(rmt_new_copy_encoder(&copy_config, &ws->copy_encoder),
                      fail, TAG, "copy encoder");

    ws->reset_code = (rmt_symbol_word_t) {
        .level0 = 0,
        .duration0 = WS2812_RESET_TICKS,
        .level1 = 0,
        .duration1 = WS2812_RESET_TICKS,
    };

    *ret_encoder = &ws->base;
    return ESP_OK;

fail:
    if (ws->bytes_encoder) {
        rmt_del_encoder(ws->bytes_encoder);
    }
    if (ws->copy_encoder) {
        rmt_del_encoder(ws->copy_encoder);
    }
    free(ws);
    return ret;
}

static void led_write_rgb(uint8_t r, uint8_t g, uint8_t b)
{
    if (!s_channel || !s_encoder) {
        return;
    }

    uint8_t grb[3] = {g, r, b};
    rmt_transmit_config_t tx_config = {
        .loop_count = 0,
    };

    esp_err_t err = rmt_transmit(s_channel, s_encoder, grb, sizeof(grb),
                                 &tx_config);
    if (err == ESP_OK) {
        err = rmt_tx_wait_all_done(s_channel, 100);
    }

    if (err != ESP_OK) {
        ESP_LOGW(TAG, "RMT LED write failed: %s", esp_err_to_name(err));
    }
}

static void led_apply_current_phase(void)
{
    if (s_mode == LED_MODE_ORANGE_BLINK && s_blink_on) {
        led_write_rgb(26, 12, 0);
    } else if (s_mode == LED_MODE_RED_BLINK && s_blink_on) {
        led_write_rgb(255, 0, 0);
    } else {
        led_write_rgb(0, 0, 0);
    }
}

static void blink_timer_cb(TimerHandle_t timer)
{
    (void)timer;
    s_blink_on = !s_blink_on;
    led_apply_current_phase();
}

static void idle_pulse_timer_cb(TimerHandle_t timer)
{
    (void)timer;

    if (s_mode == LED_MODE_CONNECTED_IDLE) {
        led_write_rgb(0, 0, 0);
    }
}

static void idle_timer_cb(TimerHandle_t timer)
{
    (void)timer;

    if (s_mode != LED_MODE_CONNECTED_IDLE) {
        return;
    }

    led_write_rgb(8, 0, 0);
    (void)xTimerStart(s_idle_pulse_timer, 0);
}

static void led_set_mode(led_mode_t mode)
{
    if (!s_initialized) {
        return;
    }

    if (mode == s_mode) {
        return;
    }

    s_mode = mode;
    s_blink_on = true;

    (void)xTimerStop(s_blink_timer, 0);
    (void)xTimerStop(s_idle_timer, 0);
    (void)xTimerStop(s_idle_pulse_timer, 0);

    if (mode == LED_MODE_ORANGE_BLINK || mode == LED_MODE_RED_BLINK) {
        (void)xTimerStart(s_blink_timer, 0);
    } else if (mode == LED_MODE_CONNECTED_IDLE) {
        (void)xTimerStart(s_idle_timer, 0);
    }

    led_apply_current_phase();
}

esp_err_t status_led_init(void)
{
    rmt_tx_channel_config_t tx_config = {
        .gpio_num = APP_LED_PIN,
        .clk_src = RMT_CLK_SRC_DEFAULT,
        .resolution_hz = WS2812_RMT_RESOLUTION_HZ,
        .mem_block_symbols = 64,
        .trans_queue_depth = 4,
    };
    ESP_RETURN_ON_ERROR(rmt_new_tx_channel(&tx_config, &s_channel), TAG,
                        "rmt channel");
    ESP_RETURN_ON_ERROR(ws2812_new_encoder(&s_encoder), TAG, "encoder");
    ESP_RETURN_ON_ERROR(rmt_enable(s_channel), TAG, "rmt enable");

    s_blink_timer = xTimerCreate("led_blink", pdMS_TO_TICKS(LED_BLINK_PERIOD_MS),
                                 pdTRUE, NULL, blink_timer_cb);
    ESP_RETURN_ON_FALSE(s_blink_timer != NULL, ESP_ERR_NO_MEM, TAG,
                        "blink timer alloc");

    s_idle_timer = xTimerCreate("led_idle", pdMS_TO_TICKS(LED_IDLE_HEARTBEAT_MS),
                                pdTRUE, NULL, idle_timer_cb);
    ESP_RETURN_ON_FALSE(s_idle_timer != NULL, ESP_ERR_NO_MEM, TAG,
                        "idle timer alloc");

    s_idle_pulse_timer = xTimerCreate("led_idle_pulse",
                                      pdMS_TO_TICKS(LED_IDLE_PULSE_MS), pdFALSE,
                                      NULL, idle_pulse_timer_cb);
    ESP_RETURN_ON_FALSE(s_idle_pulse_timer != NULL, ESP_ERR_NO_MEM, TAG,
                        "idle pulse timer alloc");

    led_write_rgb(0, 0, 0);
    s_initialized = true;
    ESP_LOGI(TAG, "WS2812 status LED initialized pin=%d", APP_LED_PIN);
    return ESP_OK;
}

void status_led_update_from_state(void)
{
    if (!s_initialized) {
        return;
    }

    if (remote_command_get_mode() == REMOTE_MODE_UDP) {
        led_set_mode(wifi_manager_is_connected() ? LED_MODE_OFF
                                                 : LED_MODE_ORANGE_BLINK);
        return;
    }

    app_state_t state;
    app_state_get(&state);

    if (s_fatal_error || state.battery_percent <= APP_LOW_BATT_PCT) {
        led_set_mode(LED_MODE_RED_BLINK);
    } else if (state.pairing_open || !state.ble_connected) {
        led_set_mode(LED_MODE_ORANGE_BLINK);
    } else if (state.ble_connected) {
        led_set_mode(LED_MODE_CONNECTED_IDLE);
    } else {
        led_set_mode(LED_MODE_OFF);
    }
}

void status_led_set_fatal_error(bool enabled)
{
    s_fatal_error = enabled;
    status_led_update_from_state();
}

#include "button_input.h"

#include "app_config.h"
#include "driver/gpio.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/queue.h"
#include "freertos/timers.h"

static const char *TAG = "button";

typedef struct {
    button_id_t id;
    gpio_num_t pin;
    const char *name;
    int stable_level;
    int64_t pressed_at_us;
    TimerHandle_t debounce_timer;
    TimerHandle_t long_timer;
} button_ctx_t;

static button_ctx_t s_buttons[BTN_COUNT] = {
    {.id = BTN_UP, .pin = APP_UP_PIN, .name = "UP"},
    {.id = BTN_DOWN, .pin = APP_DOWN_PIN, .name = "DOWN"},
    {.id = BTN_SHOOT, .pin = APP_SHOOT_PIN, .name = "SHOOT"},
    {.id = BTN_PAIR, .pin = APP_PAIR_PIN, .name = "PAIR"},
};

static QueueHandle_t s_event_queue;

static void post_event(button_ctx_t *button, button_event_type_t type, int level,
                       uint32_t held_ms)
{
    button_event_t event = {
        .button = button->id,
        .type = type,
        .level = level,
        .held_ms = held_ms,
    };

    if (xQueueSend(s_event_queue, &event, 0) != pdTRUE) {
        ESP_LOGW(TAG, "Event queue full, dropping %s event=%d", button->name, type);
    }
}

static void long_timer_cb(TimerHandle_t timer)
{
    button_ctx_t *button = (button_ctx_t *)pvTimerGetTimerID(timer);
    if (!button || button->stable_level != 0) {
        return;
    }

    const int64_t now_us = esp_timer_get_time();
    const uint32_t held_ms = (uint32_t)((now_us - button->pressed_at_us) / 1000);
    ESP_LOGI(TAG, "%s long press held=%ums", button->name, (unsigned)held_ms);
    post_event(button, BTN_EVENT_LONG_PRESS, 0, held_ms);
}

static void debounce_timer_cb(TimerHandle_t timer)
{
    button_ctx_t *button = (button_ctx_t *)pvTimerGetTimerID(timer);
    if (!button) {
        return;
    }

    const int level = gpio_get_level(button->pin);
    if (level == button->stable_level) {
        return;
    }

    button->stable_level = level;
    const int64_t now_us = esp_timer_get_time();

    if (level == 0) {
        button->pressed_at_us = now_us;
        (void)xTimerStop(button->long_timer, 0);
        (void)xTimerChangePeriod(button->long_timer,
                                 pdMS_TO_TICKS(APP_BUTTON_LONG_PRESS_MS), 0);
        (void)xTimerStart(button->long_timer, 0);
        ESP_LOGI(TAG, "%s pressed", button->name);
        post_event(button, BTN_EVENT_PRESS, level, 0);
    } else {
        const uint32_t held_ms = button->pressed_at_us > 0
            ? (uint32_t)((now_us - button->pressed_at_us) / 1000)
            : 0;
        (void)xTimerStop(button->long_timer, 0);
        ESP_LOGI(TAG, "%s released held=%ums", button->name, (unsigned)held_ms);
        post_event(button, BTN_EVENT_RELEASE, level, held_ms);
    }
}

static void IRAM_ATTR gpio_isr_handler(void *arg)
{
    button_ctx_t *button = (button_ctx_t *)arg;
    BaseType_t high_task_woken = pdFALSE;

    xTimerResetFromISR(button->debounce_timer, &high_task_woken);

    if (high_task_woken == pdTRUE) {
        portYIELD_FROM_ISR();
    }
}

esp_err_t button_input_init(void)
{
    s_event_queue = xQueueCreate(12, sizeof(button_event_t));
    ESP_RETURN_ON_FALSE(s_event_queue != NULL, ESP_ERR_NO_MEM, TAG,
                        "event queue alloc failed");

    gpio_config_t io_conf = {
        .pin_bit_mask = (1ULL << APP_UP_PIN) | (1ULL << APP_DOWN_PIN) |
                        (1ULL << APP_SHOOT_PIN) | (1ULL << APP_PAIR_PIN),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_ANYEDGE,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&io_conf), TAG, "gpio_config");

    esp_err_t err = gpio_install_isr_service(0);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_RETURN_ON_ERROR(err, TAG, "gpio_install_isr_service");
    }

    for (int i = 0; i < BTN_COUNT; ++i) {
        button_ctx_t *button = &s_buttons[i];
        button->stable_level = gpio_get_level(button->pin);
        button->pressed_at_us = button->stable_level == 0 ? esp_timer_get_time() : 0;

        button->debounce_timer = xTimerCreate(button->name,
                                              pdMS_TO_TICKS(APP_BUTTON_DEBOUNCE_MS),
                                              pdFALSE, button, debounce_timer_cb);
        ESP_RETURN_ON_FALSE(button->debounce_timer != NULL, ESP_ERR_NO_MEM, TAG,
                            "debounce timer alloc failed");

        button->long_timer = xTimerCreate("btn_long",
                                          pdMS_TO_TICKS(APP_BUTTON_LONG_PRESS_MS),
                                          pdFALSE, button, long_timer_cb);
        ESP_RETURN_ON_FALSE(button->long_timer != NULL, ESP_ERR_NO_MEM, TAG,
                            "long timer alloc failed");

        ESP_RETURN_ON_ERROR(gpio_isr_handler_add(button->pin, gpio_isr_handler,
                                                 button),
                            TAG, "gpio_isr_handler_add");
        ESP_LOGI(TAG, "%s initialized pin=%d level=%d", button->name,
                 (int)button->pin, button->stable_level);
    }

    return ESP_OK;
}

bool button_input_get_event(button_event_t *event, TickType_t timeout_ticks)
{
    if (!event || !s_event_queue) {
        return false;
    }

    return xQueueReceive(s_event_queue, event, timeout_ticks) == pdTRUE;
}

const char *button_input_name(button_id_t button)
{
    if (button < 0 || button >= BTN_COUNT) {
        return "?";
    }

    return s_buttons[button].name;
}

#pragma once

#include <stdint.h>

#include "esp_err.h"
#include "freertos/FreeRTOS.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    BTN_UP = 0,
    BTN_DOWN,
    BTN_SHOOT,
    BTN_PAIR,
    BTN_COUNT,
} button_id_t;

typedef enum {
    BTN_EVENT_PRESS = 0,
    BTN_EVENT_RELEASE,
    BTN_EVENT_LONG_PRESS,
} button_event_type_t;

typedef struct {
    button_id_t button;
    button_event_type_t type;
    int level;
    uint32_t held_ms;
} button_event_t;

esp_err_t button_input_init(void);
bool button_input_get_event(button_event_t *event, TickType_t timeout_ticks);
const char *button_input_name(button_id_t button);

#ifdef __cplusplus
}
#endif

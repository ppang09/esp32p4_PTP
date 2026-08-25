#pragma once

#include <stdbool.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t oled_ui_init(void);
void oled_ui_notify_user_activity(void);
void oled_ui_request_refresh(bool wake_display);
void oled_ui_display_off(void);
void oled_ui_display_on(void);

#ifdef __cplusplus
}
#endif

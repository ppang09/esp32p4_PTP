#pragma once

#include <stdbool.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif


esp_err_t status_led_init(void);
void status_led_update_from_state(void);
void status_led_set_fatal_error(bool enabled);

#ifdef __cplusplus
}
#endif

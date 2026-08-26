#pragma once

#include "esp_err.h"

esp_err_t image_sender_start(void);
bool image_sender_busy(void);

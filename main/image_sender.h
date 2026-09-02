#pragma once

#include "esp_err.h"

typedef enum {
    IMAGE_SENDER_PROBE_SUCCESS = 0,
    IMAGE_SENDER_PROBE_NOT_CONFIGURED,
    IMAGE_SENDER_PROBE_WIFI_UNAVAILABLE,
    IMAGE_SENDER_PROBE_INVALID_ADDRESS,
    IMAGE_SENDER_PROBE_SOCKET_FAILED,
    IMAGE_SENDER_PROBE_TIMEOUT,
    IMAGE_SENDER_PROBE_AUTH_REJECTED,
    IMAGE_SENDER_PROBE_IO_ERROR,
} image_sender_probe_result_t;

esp_err_t image_sender_start(void);
bool image_sender_busy(void);
esp_err_t image_sender_probe_receiver(image_sender_probe_result_t *result);

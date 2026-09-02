#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

typedef enum {
    DISPLAY_UI_FILE_RECEIVED = 0,
    DISPLAY_UI_FILE_SENDING,
    DISPLAY_UI_FILE_SENT,
    DISPLAY_UI_FILE_ERROR,
} display_ui_file_state_t;

typedef enum {
    DISPLAY_UI_TRANSFER_JPEG = 0,
    DISPLAY_UI_TRANSFER_RAW,
} display_ui_transfer_format_t;

esp_err_t display_ui_start(void);
display_ui_transfer_format_t display_ui_get_transfer_format(void);
bool display_ui_transfer_format_matches_filename(const char *filename);
void display_ui_notify_file(const char *filename,
                            uint64_t size,
                            display_ui_file_state_t state);

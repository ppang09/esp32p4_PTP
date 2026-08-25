#pragma once

typedef enum {
    REMOTE_MODE_UDP = 0,
    REMOTE_MODE_BLE_HID = 1,
} remote_mode_t;

typedef enum {
    REMOTE_COMMAND_NONE = 0,
    REMOTE_COMMAND_APERTURE_UP = 1,
    REMOTE_COMMAND_APERTURE_DOWN = 2,
    REMOTE_COMMAND_SHOOT = 3,
} remote_command_type_t;

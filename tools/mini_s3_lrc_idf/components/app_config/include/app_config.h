#pragma once

#include <stdint.h>
#include "sdkconfig.h"

#define APP_DEVICE_NAME                 "MiniS3 LRC"
#define APP_MANUFACTURER_NAME           "MiniS3"

#define APP_UP_PIN                      CONFIG_REMOTE_GPIO_UP
#define APP_DOWN_PIN                    CONFIG_REMOTE_GPIO_DOWN
#define APP_SHOOT_PIN                   CONFIG_REMOTE_GPIO_SHOOT
#define APP_PAIR_PIN                    CONFIG_REMOTE_GPIO_MODE

#define APP_VBAT_PIN                    CONFIG_REMOTE_GPIO_VBAT
#define APP_VBAT_ADC_UNIT_NUM           1
#define APP_VBAT_ADC_CHANNEL_NUM        2

#define APP_I2C_SDA_PIN                 CONFIG_REMOTE_GPIO_OLED_SDA
#define APP_I2C_SCL_PIN                 CONFIG_REMOTE_GPIO_OLED_SCL
#define APP_I2C_FREQ_HZ                 400000
#define APP_I2C_FALLBACK_FREQ_HZ        100000
#define APP_I2C_XFER_TIMEOUT_MS         1000
#define APP_OLED_ADDR                   0x3C
#define APP_OLED_WIDTH                  128
#define APP_OLED_HEIGHT                 64
#define APP_OLED_CONTRAST               0x40
#define APP_OLED_SLEEP_TIMEOUT_MS       3000

#define APP_LED_PIN                     CONFIG_REMOTE_GPIO_WS2812
#define APP_LED_COUNT                   1
#define APP_LOW_BATT_PCT                15

#define APP_HID_REPORT_ID_KEYBOARD      1
#define APP_HID_KEY_F10                 0x43
#define APP_HID_KEY_F11                 0x44
#define APP_HID_KEY_F12                 0x45
#define APP_HID_APPEARANCE_KEYBOARD     0x03C1

#define APP_ADV_FAST_MIN_INTERVAL       160
#define APP_ADV_FAST_MAX_INTERVAL       240
#define APP_ADV_SLOW_MIN_INTERVAL       4000
#define APP_ADV_SLOW_MAX_INTERVAL       5600
#define APP_BOOT_FAST_ADV_MS            30000
#define APP_PAIRING_WINDOW_MS           60000
#define APP_CONNECTED_LOW_POWER_DELAY_MS 60000

#define APP_CONN_INTERVAL_MIN           80
#define APP_CONN_INTERVAL_MAX           460
#define APP_CONN_SLAVE_LATENCY          9
#define APP_CONN_SUPERVISION_TIMEOUT    1000

#define APP_USE_FALLBACK_CONN_PARAMS    0
#define APP_CONN_FALLBACK_INTERVAL_MIN  24
#define APP_CONN_FALLBACK_INTERVAL_MAX  40
#define APP_CONN_FALLBACK_LATENCY       4
#define APP_CONN_FALLBACK_TIMEOUT       400

#define APP_BUTTON_DEBOUNCE_MS          CONFIG_REMOTE_BUTTON_DEBOUNCE_MS
#define APP_BUTTON_LONG_PRESS_MS        CONFIG_REMOTE_MODE_LONG_PRESS_MS

#define APP_BATTERY_UPDATE_INTERVAL_MS  600000
#define APP_BATTERY_SAMPLE_COUNT        12
#define APP_R1_TOP_OHMS                 100000.0f
#define APP_R2_BOTTOM_OHMS              200000.0f
#define APP_CAL_V_GAIN                  1.19f
#define APP_CAL_V_OFFSET                0.00f
#define APP_VBAT_FILTER_ALPHA           0.30f

#define APP_CPU_MAX_MHZ                 80
#define APP_CPU_MIN_MHZ                 10

#define APP_APERTURE_DEFAULT_INDEX      5
#define APP_APERTURE_SAVE_DELAY_US      2500000

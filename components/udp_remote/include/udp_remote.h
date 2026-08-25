#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    UDP_REMOTE_CMD_NONE = 0,
    UDP_REMOTE_CMD_APERTURE_UP = 1,
    UDP_REMOTE_CMD_APERTURE_DOWN = 2,
    UDP_REMOTE_CMD_SHOOT = 3,
} udp_remote_command_type_t;

typedef struct {
    udp_remote_command_type_t type;
    uint32_t sequence;
    uint32_t sender_id;
    int8_t rssi;
    uint32_t received_tick;
} udp_remote_command_t;

typedef struct {
    uint32_t packets_received;
    uint32_t packets_accepted;
    uint32_t packets_rejected;
    uint32_t duplicate_packets;
    uint32_t queue_full_drops;
    uint32_t auth_failures;
} udp_remote_stats_t;

esp_err_t udp_remote_start(void);
esp_err_t udp_remote_stop(void);

bool udp_remote_receive(udp_remote_command_t *command, uint32_t timeout_ms);
void udp_remote_set_wakeup_task(TaskHandle_t task);
bool udp_remote_is_running(void);
void udp_remote_get_stats(udp_remote_stats_t *stats);

const char *udp_remote_command_name(udp_remote_command_type_t type);

#ifdef __cplusplus
}
#endif

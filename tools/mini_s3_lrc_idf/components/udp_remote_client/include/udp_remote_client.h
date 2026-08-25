#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "remote_types.h"

typedef enum {
    UDP_REMOTE_EVENT_QUEUED,
    UDP_REMOTE_EVENT_SENDING,
    UDP_REMOTE_EVENT_ACCEPTED,
    UDP_REMOTE_EVENT_DUPLICATE,
    UDP_REMOTE_EVENT_FAILED,
    UDP_REMOTE_EVENT_EXPIRED,
    UDP_REMOTE_EVENT_QUEUE_FULL,
    UDP_REMOTE_EVENT_CONFIGURED,
} udp_remote_event_id_t;

typedef struct {
    udp_remote_event_id_t id;
    remote_command_type_t command;
    uint32_t sequence;
    unsigned attempt;
    int detail;
    char target_ip[16];
} udp_remote_event_t;

typedef void (*udp_remote_event_cb_t)(const udp_remote_event_t *event, void *ctx);

esp_err_t udp_remote_client_init(udp_remote_event_cb_t cb, void *ctx);
esp_err_t udp_remote_client_submit(remote_command_type_t command);
bool udp_remote_client_has_target(void);
void udp_remote_client_get_target(char *buffer, size_t buffer_size, uint16_t *port);
void udp_remote_client_stop(void);

#pragma once

#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define UDP_REMOTE_PROTOCOL_VERSION 1U
#define UDP_REMOTE_COMMAND_PACKET_SIZE 36U
#define UDP_REMOTE_ACK_PACKET_SIZE 32U
#define UDP_REMOTE_AUTH_TAG_SIZE 16U
#define UDP_REMOTE_AUTH_INPUT_SIZE (UDP_REMOTE_COMMAND_PACKET_SIZE - UDP_REMOTE_AUTH_TAG_SIZE)
#define UDP_REMOTE_ACK_AUTH_INPUT_SIZE (UDP_REMOTE_ACK_PACKET_SIZE - UDP_REMOTE_AUTH_TAG_SIZE)

typedef enum {
    UDP_REMOTE_ACK_ACCEPTED = 0,
    UDP_REMOTE_ACK_DUPLICATE = 1,
    UDP_REMOTE_ACK_INVALID_PACKET = 2,
    UDP_REMOTE_ACK_AUTH_FAILED = 3,
    UDP_REMOTE_ACK_QUEUE_FULL = 4,
    UDP_REMOTE_ACK_REMOTE_DISABLED = 5,
} udp_remote_ack_result_t;

typedef struct {
    uint8_t command;
    uint16_t flags;
    uint32_t sender_id;
    uint32_t sequence;
    uint32_t timestamp;
    uint8_t auth_tag[UDP_REMOTE_AUTH_TAG_SIZE];
} udp_remote_packet_t;

esp_err_t udp_remote_protocol_decode_command(const uint8_t *data,
                                              size_t length,
                                              udp_remote_packet_t *packet);

esp_err_t udp_remote_protocol_encode_ack(uint8_t *data,
                                         size_t capacity,
                                         udp_remote_ack_result_t result,
                                         uint8_t command,
                                         uint32_t sender_id,
                                         uint32_t sequence,
                                         const char *auth_key);

esp_err_t udp_remote_protocol_auth_tag(const uint8_t *data,
                                       size_t length,
                                       const char *auth_key,
                                       uint8_t tag[UDP_REMOTE_AUTH_TAG_SIZE]);

#ifdef __cplusplus
}
#endif

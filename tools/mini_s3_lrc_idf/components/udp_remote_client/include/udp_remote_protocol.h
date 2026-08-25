#pragma once

#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "remote_types.h"

#define UDP_REMOTE_PACKET_SIZE 36U
#define UDP_REMOTE_PACKET_AUTH_OFFSET 20U
#define UDP_REMOTE_ACK_SIZE 32U
#define UDP_REMOTE_ACK_AUTH_OFFSET 16U
#define UDP_REMOTE_AUTH_TAG_SIZE 16U
#define UDP_REMOTE_CONFIG_PACKET_SIZE 36U
#define UDP_REMOTE_CONFIG_AUTH_OFFSET 20U

typedef enum {
    UDP_REMOTE_CONFIG_APPLIED = 0,
    UDP_REMOTE_CONFIG_STORAGE_FAILED = 1,
    UDP_REMOTE_CONFIG_INVALID_TARGET = 2,
} udp_remote_config_result_t;

typedef struct {
    uint16_t target_port;
    uint32_t sender_id;
    uint32_t target_ipv4;
    uint32_t nonce;
} udp_remote_config_fields_t;

typedef enum {
    UDP_REMOTE_ACK_ACCEPTED = 0,
    UDP_REMOTE_ACK_DUPLICATE = 1,
    UDP_REMOTE_ACK_INVALID_PACKET = 2,
    UDP_REMOTE_ACK_AUTH_FAILED = 3,
    UDP_REMOTE_ACK_QUEUE_FULL = 4,
    UDP_REMOTE_ACK_REMOTE_DISABLED = 5,
} udp_remote_ack_result_t;

typedef struct {
    remote_command_type_t command;
    uint16_t flags;
    uint32_t sender_id;
    uint32_t sequence;
    uint32_t timestamp_ms;
} udp_remote_packet_fields_t;

typedef struct {
    udp_remote_ack_result_t result;
    remote_command_type_t command;
    uint32_t sender_id;
    uint32_t sequence;
} udp_remote_ack_fields_t;

esp_err_t udp_remote_packet_encode(uint8_t *output, size_t output_size,
                                   const udp_remote_packet_fields_t *fields,
                                   const uint8_t *auth_key,
                                   size_t auth_key_length);
esp_err_t udp_remote_ack_decode_and_verify(const uint8_t *input, size_t input_size,
                                           uint32_t expected_sender_id,
                                           uint32_t expected_sequence,
                                           remote_command_type_t expected_command,
                                           const uint8_t *auth_key,
                                           size_t auth_key_length,
                                           udp_remote_ack_fields_t *out);
esp_err_t udp_remote_config_decode_and_verify(const uint8_t *input, size_t input_size,
                                              uint32_t expected_sender_id,
                                              const uint8_t *auth_key,
                                              size_t auth_key_length,
                                              udp_remote_config_fields_t *out);
esp_err_t udp_remote_config_ack_encode(uint8_t *output, size_t output_size,
                                       udp_remote_config_result_t result,
                                       const udp_remote_config_fields_t *fields,
                                       const uint8_t *auth_key,
                                       size_t auth_key_length);

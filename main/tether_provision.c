#include "tether_provision.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "driver/uart.h"
#include "esp_app_desc.h"
#include "esp_crc.h"
#include "esp_log.h"
#include "esp_wifi_types.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"
#include "image_sender.h"
#include "tether_config.h"
#include "wifi_station.h"

#define PROVISION_MAGIC "P4PV"
#define PROVISION_VERSION 1U
#define PROVISION_HEADER_SIZE 16U
#define PROVISION_CRC_SIZE 4U
#define PROVISION_MAX_PAYLOAD 2048U
#define PROVISION_RX_CAPACITY (PROVISION_HEADER_SIZE + PROVISION_MAX_PAYLOAD + PROVISION_CRC_SIZE)
#define PROVISION_RESPONSE_BIT 0x80U

#ifndef CONFIG_TETHER_PROVISION_TASK_STACK_SIZE
#define CONFIG_TETHER_PROVISION_TASK_STACK_SIZE 8192
#endif

#ifndef MIN
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#endif

enum {
    PROVISION_HELLO = 0x01,
    PROVISION_GET_STATUS = 0x02,
    PROVISION_WIFI_SCAN = 0x03,
    PROVISION_SET_WIFI = 0x04,
    PROVISION_APPLY_WIFI = 0x05,
    PROVISION_SET_RECEIVER = 0x06,
    PROVISION_SET_AUTH = 0x07,
    PROVISION_TEST_RECEIVER = 0x08,
    PROVISION_GET_REMOTE_INFO = 0x09,
    PROVISION_RESET = 0x0a,
    PROVISION_SET_COMPLETE = 0x0b,
};

typedef enum {
    PROVISION_OK = 0,
    PROVISION_ERR_INVALID_MESSAGE = 1,
    PROVISION_ERR_INVALID_PAYLOAD = 2,
    PROVISION_ERR_STORAGE = 3,
    PROVISION_ERR_WIFI_SCAN = 4,
    PROVISION_ERR_WIFI_AUTH = 5,
    PROVISION_ERR_DHCP_TIMEOUT = 6,
    PROVISION_ERR_RECEIVER_NOT_CONFIGURED = 7,
    PROVISION_ERR_SOCKET = 8,
    PROVISION_ERR_TCP_TIMEOUT = 9,
    PROVISION_ERR_AUTH_REJECTED = 10,
    PROVISION_ERR_UNSUPPORTED = 11,
    PROVISION_ERR_INTERNAL = 12,
    PROVISION_ERR_NOT_READY = 13,
    PROVISION_ERR_REMOTE_UNAVAILABLE = 14,
} provision_error_t;

typedef struct {
    uint8_t data[PROVISION_MAX_PAYLOAD];
    size_t length;
} payload_builder_t;

static const char *TAG = "TETHER_PROVISION";
static TaskHandle_t s_task;
static uint8_t s_rx_buffer[PROVISION_RX_CAPACITY];
/* Only the provisioning task dispatches responses. Keep the large wire and
 * response buffers out of its stack so nested handlers cannot overflow it. */
static uint8_t s_tx_buffer[PROVISION_RX_CAPACITY];
static payload_builder_t s_response_payload;
static size_t s_rx_length;

static uint16_t be16_read(const uint8_t *data)
{
    return ((uint16_t)data[0] << 8) | data[1];
}

static uint32_t be32_read(const uint8_t *data)
{
    return ((uint32_t)data[0] << 24) | ((uint32_t)data[1] << 16) |
           ((uint32_t)data[2] << 8) | data[3];
}

static void be16_write(uint8_t *data, uint16_t value)
{
    data[0] = (uint8_t)(value >> 8);
    data[1] = (uint8_t)value;
}

static void be32_write(uint8_t *data, uint32_t value)
{
    data[0] = (uint8_t)(value >> 24);
    data[1] = (uint8_t)(value >> 16);
    data[2] = (uint8_t)(value >> 8);
    data[3] = (uint8_t)value;
}

static bool builder_append(payload_builder_t *builder,
                           const void *data,
                           size_t length)
{
    if (!builder || (length > 0 && !data) ||
        length > sizeof(builder->data) - builder->length) {
        return false;
    }
    if (length > 0) {
        memcpy(&builder->data[builder->length], data, length);
        builder->length += length;
    }
    return true;
}

static bool builder_u8(payload_builder_t *builder, uint8_t value)
{
    return builder_append(builder, &value, sizeof(value));
}

static bool builder_u16(payload_builder_t *builder, uint16_t value)
{
    uint8_t data[2];
    be16_write(data, value);
    return builder_append(builder, data, sizeof(data));
}

static bool builder_u32(payload_builder_t *builder, uint32_t value)
{
    uint8_t data[4];
    be32_write(data, value);
    return builder_append(builder, data, sizeof(data));
}

static bool builder_string(payload_builder_t *builder, const char *value)
{
    const size_t length = value ? strlen(value) : 0;
    return length <= UINT8_MAX && builder_u8(builder, (uint8_t)length) &&
           builder_append(builder, value, length);
}

static esp_err_t send_frame(uint8_t type,
                            uint32_t request_id,
                            const uint8_t *payload,
                            size_t payload_length)
{
    if (payload_length > PROVISION_MAX_PAYLOAD) {
        return ESP_ERR_INVALID_SIZE;
    }
    memcpy(s_tx_buffer, PROVISION_MAGIC, 4);
    s_tx_buffer[4] = PROVISION_VERSION;
    s_tx_buffer[5] = type;
    s_tx_buffer[6] = 0;
    s_tx_buffer[7] = 0;
    be32_write(&s_tx_buffer[8], request_id);
    be32_write(&s_tx_buffer[12], (uint32_t)payload_length);
    if (payload_length > 0) {
        memcpy(&s_tx_buffer[PROVISION_HEADER_SIZE], payload, payload_length);
    }
    const size_t crc_offset = PROVISION_HEADER_SIZE + payload_length;
    const uint32_t crc = esp_crc32_le(0, s_tx_buffer, crc_offset);
    be32_write(&s_tx_buffer[crc_offset], crc);
    const size_t frame_length = crc_offset + PROVISION_CRC_SIZE;
    const int written = uart_write_bytes(CONFIG_ESP_CONSOLE_UART_NUM,
                                         s_tx_buffer, frame_length);
    return written == (int)frame_length ? ESP_OK : ESP_FAIL;
}

static void send_response(uint8_t request_type,
                          uint32_t request_id,
                          provision_error_t status,
                          const char *message,
                          const payload_builder_t *body)
{
    payload_builder_t *response = &s_response_payload;
    response->length = 0;
    const size_t message_length = message ? strlen(message) : 0;
    if (message_length > UINT8_MAX || !builder_u16(response, (uint16_t)status) ||
        !builder_u8(response, (uint8_t)message_length) ||
        !builder_append(response, message, message_length) ||
        (body && !builder_append(response, body->data, body->length))) {
        response->length = 0;
        (void)builder_u16(response, PROVISION_ERR_INTERNAL);
        (void)builder_u8(response, 0);
    }
    if (send_frame(request_type | PROVISION_RESPONSE_BIT, request_id,
                   response->data, response->length) != ESP_OK) {
        ESP_LOGW(TAG, "response write failed type=0x%02x id=%lu",
                 request_type, (unsigned long)request_id);
    }
}

static void handle_hello(uint8_t type, uint32_t request_id)
{
    tether_runtime_config_t config = {0};
    if (tether_config_snapshot(&config) != ESP_OK) {
        send_response(type, request_id, PROVISION_ERR_STORAGE,
                      "runtime config unavailable", NULL);
        return;
    }
    uint8_t flags = 0;
    if (config.provisioning_complete) flags |= BIT0;
    if (tether_config_wifi_ready(&config)) flags |= BIT1;
    if (tether_config_receiver_ready(&config)) flags |= BIT2;
    payload_builder_t body = {0};
    const esp_app_desc_t *app = esp_app_get_description();
    (void)builder_u8(&body, flags);
    (void)builder_string(&body, config.device_id);
    (void)builder_string(&body, app ? app->version : "unknown");
    (void)builder_string(&body, "Waveshare ESP32-P4-WIFI6");
    send_response(type, request_id, PROVISION_OK, "ok", &body);
}

static void handle_status(uint8_t type, uint32_t request_id)
{
    tether_runtime_config_t config = {0};
    if (tether_config_snapshot(&config) != ESP_OK) {
        send_response(type, request_id, PROVISION_ERR_STORAGE,
                      "runtime config unavailable", NULL);
        return;
    }
    uint8_t flags = 0;
    if (config.provisioning_complete) flags |= BIT0;
    if (tether_config_wifi_ready(&config)) flags |= BIT1;
    if (tether_wifi_connected()) flags |= BIT2;
    if (tether_config_receiver_ready(&config)) flags |= BIT3;
    char ip[16];
    char ssid[33];
    tether_wifi_get_ip(ip, sizeof(ip));
    tether_wifi_get_ssid(ssid, sizeof(ssid));
    payload_builder_t body = {0};
    (void)builder_u8(&body, flags);
    (void)builder_u8(&body, tether_wifi_last_disconnect_reason());
    (void)builder_string(&body, tether_wifi_connected() ? ip : "");
    (void)builder_string(&body, ssid);
    send_response(type, request_id, PROVISION_OK, "ok", &body);
}

static void handle_wifi_scan(uint8_t type, uint32_t request_id)
{
    tether_wifi_ap_t results[TETHER_WIFI_SCAN_MAX_RESULTS] = {0};
    size_t count = 0;
    const esp_err_t err = tether_wifi_scan(results, TETHER_WIFI_SCAN_MAX_RESULTS,
                                           &count);
    if (err != ESP_OK) {
        send_response(type, request_id, PROVISION_ERR_WIFI_SCAN,
                      esp_err_to_name(err), NULL);
        return;
    }
    payload_builder_t body = {0};
    if (!builder_u8(&body, (uint8_t)count)) {
        send_response(type, request_id, PROVISION_ERR_INTERNAL,
                      "scan result overflow", NULL);
        return;
    }
    for (size_t i = 0; i < count; i++) {
        if (!builder_string(&body, results[i].ssid) ||
            !builder_u8(&body, (uint8_t)results[i].rssi) ||
            !builder_u8(&body, results[i].auth_mode) ||
            !builder_u8(&body, results[i].channel)) {
            send_response(type, request_id, PROVISION_ERR_INTERNAL,
                          "scan result overflow", NULL);
            return;
        }
    }
    send_response(type, request_id, PROVISION_OK, "ok", &body);
}

static bool parse_two_strings(const uint8_t *payload,
                              size_t payload_length,
                              char *first,
                              size_t first_capacity,
                              char *second,
                              size_t second_capacity)
{
    if (!payload || payload_length < 2 || !first || !second) {
        return false;
    }
    const size_t first_length = payload[0];
    const size_t second_length = payload[1];
    if (first_length >= first_capacity || second_length >= second_capacity ||
        payload_length != 2U + first_length + second_length) {
        return false;
    }
    memcpy(first, &payload[2], first_length);
    first[first_length] = '\0';
    memcpy(second, &payload[2 + first_length], second_length);
    second[second_length] = '\0';
    return true;
}

static void handle_set_wifi(uint8_t type,
                            uint32_t request_id,
                            const uint8_t *payload,
                            size_t payload_length)
{
    char ssid[TETHER_WIFI_SSID_MAX + 1U];
    char password[TETHER_WIFI_PASSWORD_MAX + 1U];
    if (!parse_two_strings(payload, payload_length, ssid, sizeof(ssid),
                           password, sizeof(password)) || ssid[0] == '\0') {
        send_response(type, request_id, PROVISION_ERR_INVALID_PAYLOAD,
                      "invalid Wi-Fi credentials", NULL);
        return;
    }
    const esp_err_t err = tether_config_set_wifi(ssid, password);
    memset(password, 0, sizeof(password));
    send_response(type, request_id,
                  err == ESP_OK ? PROVISION_OK : PROVISION_ERR_STORAGE,
                  err == ESP_OK ? "saved" : esp_err_to_name(err), NULL);
}

static void handle_apply_wifi(uint8_t type, uint32_t request_id)
{
    tether_runtime_config_t config = {0};
    if (tether_config_snapshot(&config) != ESP_OK ||
        !tether_config_wifi_ready(&config)) {
        send_response(type, request_id, PROVISION_ERR_NOT_READY,
                      "Wi-Fi credentials not configured", NULL);
        return;
    }
    esp_err_t err = tether_wifi_apply_credentials(config.wifi_ssid,
                                                   config.wifi_password);
    memset(config.wifi_password, 0, sizeof(config.wifi_password));
    if (err != ESP_OK) {
        send_response(type, request_id, PROVISION_ERR_WIFI_AUTH,
                      esp_err_to_name(err), NULL);
        return;
    }
    if (!tether_wifi_wait_connected(20000)) {
        const uint8_t reason = tether_wifi_last_disconnect_reason();
        const bool auth_failure = reason == WIFI_REASON_AUTH_FAIL ||
                                  reason == WIFI_REASON_HANDSHAKE_TIMEOUT;
        send_response(type, request_id,
                      auth_failure ? PROVISION_ERR_WIFI_AUTH :
                                     PROVISION_ERR_DHCP_TIMEOUT,
                      auth_failure ? "Wi-Fi authentication failed" :
                                     "DHCP/association timeout", NULL);
        return;
    }
    char ip[16];
    tether_wifi_get_ip(ip, sizeof(ip));
    payload_builder_t body = {0};
    (void)builder_string(&body, ip);
    send_response(type, request_id, PROVISION_OK, "connected", &body);
}

static void handle_set_receiver(uint8_t type,
                                uint32_t request_id,
                                const uint8_t *payload,
                                size_t payload_length)
{
    if (!payload || payload_length < 4) {
        send_response(type, request_id, PROVISION_ERR_INVALID_PAYLOAD,
                      "receiver payload too short", NULL);
        return;
    }
    const size_t ip_length = payload[0];
    const size_t device_length = payload[1];
    const uint16_t port = be16_read(&payload[2]);
    if (ip_length == 0 || ip_length > TETHER_RECEIVER_IPV4_MAX ||
        device_length == 0 || device_length > TETHER_DEVICE_ID_MAX ||
        payload_length != 4U + ip_length + device_length || port == 0) {
        send_response(type, request_id, PROVISION_ERR_INVALID_PAYLOAD,
                      "invalid receiver endpoint", NULL);
        return;
    }
    char ip[TETHER_RECEIVER_IPV4_MAX + 1U];
    char device_id[TETHER_DEVICE_ID_MAX + 1U];
    memcpy(ip, &payload[4], ip_length);
    ip[ip_length] = '\0';
    memcpy(device_id, &payload[4 + ip_length], device_length);
    device_id[device_length] = '\0';
    struct in_addr address;
    if (inet_pton(AF_INET, ip, &address) != 1) {
        send_response(type, request_id, PROVISION_ERR_INVALID_PAYLOAD,
                      "receiver IPv4 is invalid", NULL);
        return;
    }
    const esp_err_t err = tether_config_set_receiver(ip, port, device_id);
    send_response(type, request_id,
                  err == ESP_OK ? PROVISION_OK : PROVISION_ERR_STORAGE,
                  err == ESP_OK ? "saved" : esp_err_to_name(err), NULL);
}

static void handle_set_auth(uint8_t type,
                            uint32_t request_id,
                            const uint8_t *payload,
                            size_t payload_length)
{
    if (!payload || payload_length < 2 || payload[0] == 0 ||
        payload[0] > TETHER_AUTH_TOKEN_MAX ||
        payload_length != 1U + payload[0]) {
        send_response(type, request_id, PROVISION_ERR_INVALID_PAYLOAD,
                      "invalid auth token", NULL);
        return;
    }
    char token[TETHER_AUTH_TOKEN_MAX + 1U];
    memcpy(token, &payload[1], payload[0]);
    token[payload[0]] = '\0';
    const esp_err_t err = tether_config_set_auth_token(token);
    memset(token, 0, sizeof(token));
    send_response(type, request_id,
                  err == ESP_OK ? PROVISION_OK : PROVISION_ERR_STORAGE,
                  err == ESP_OK ? "saved" : esp_err_to_name(err), NULL);
}

static void handle_receiver_probe(uint8_t type, uint32_t request_id)
{
    image_sender_probe_result_t result = IMAGE_SENDER_PROBE_NOT_CONFIGURED;
    const esp_err_t err = image_sender_probe_receiver(&result);
    if (err == ESP_OK && result == IMAGE_SENDER_PROBE_SUCCESS) {
        send_response(type, request_id, PROVISION_OK, "authenticated", NULL);
        return;
    }
    provision_error_t status = PROVISION_ERR_SOCKET;
    const char *message = "receiver socket failed";
    switch (result) {
    case IMAGE_SENDER_PROBE_NOT_CONFIGURED:
        status = PROVISION_ERR_RECEIVER_NOT_CONFIGURED;
        message = "receiver not configured";
        break;
    case IMAGE_SENDER_PROBE_WIFI_UNAVAILABLE:
        status = PROVISION_ERR_NOT_READY;
        message = "Wi-Fi unavailable";
        break;
    case IMAGE_SENDER_PROBE_INVALID_ADDRESS:
        status = PROVISION_ERR_INVALID_PAYLOAD;
        message = "receiver IPv4 invalid";
        break;
    case IMAGE_SENDER_PROBE_TIMEOUT:
        status = PROVISION_ERR_TCP_TIMEOUT;
        message = "receiver TCP timeout";
        break;
    case IMAGE_SENDER_PROBE_AUTH_REJECTED:
        status = PROVISION_ERR_AUTH_REJECTED;
        message = "receiver authentication rejected";
        break;
    case IMAGE_SENDER_PROBE_IO_ERROR:
        status = PROVISION_ERR_INTERNAL;
        message = "receiver protocol I/O failed";
        break;
    default:
        break;
    }
    send_response(type, request_id, status, message, NULL);
}

static void handle_remote_info(uint8_t type, uint32_t request_id)
{
    payload_builder_t body = {0};
#if CONFIG_UDP_REMOTE_ENABLE
    const char *key = CONFIG_UDP_REMOTE_AUTH_KEY;
    const bool key_available = key[0] != '\0' && strlen(key) >= 16 &&
                               strcmp(key, "change-me") != 0 &&
                               strcmp(key, "not-configured") != 0;
    (void)builder_u8(&body, 1);
    (void)builder_u16(&body, CONFIG_UDP_REMOTE_PORT);
#if CONFIG_UDP_REMOTE_ALLOW_ANY_SENDER
    (void)builder_u32(&body, 0);
#else
    (void)builder_u32(&body, (uint32_t)CONFIG_UDP_REMOTE_ALLOWED_SENDER_ID);
#endif
    (void)builder_u8(&body, key_available ? 1U : 0U);
    (void)builder_string(&body, key_available ? key : "");
    send_response(type, request_id,
                  key_available ? PROVISION_OK : PROVISION_ERR_REMOTE_UNAVAILABLE,
                  key_available ? "available" : "remote key unavailable", &body);
#else
    (void)builder_u8(&body, 0);
    (void)builder_u16(&body, 0);
    (void)builder_u32(&body, 0);
    (void)builder_u8(&body, 0);
    (void)builder_string(&body, "");
    send_response(type, request_id, PROVISION_ERR_REMOTE_UNAVAILABLE,
                  "UDP remote disabled", &body);
#endif
}

static void dispatch_frame(uint8_t type,
                           uint32_t request_id,
                           const uint8_t *payload,
                           size_t payload_length)
{
    switch (type) {
    case PROVISION_HELLO:
        handle_hello(type, request_id);
        break;
    case PROVISION_GET_STATUS:
        handle_status(type, request_id);
        break;
    case PROVISION_WIFI_SCAN:
        handle_wifi_scan(type, request_id);
        break;
    case PROVISION_SET_WIFI:
        handle_set_wifi(type, request_id, payload, payload_length);
        break;
    case PROVISION_APPLY_WIFI:
        handle_apply_wifi(type, request_id);
        break;
    case PROVISION_SET_RECEIVER:
        handle_set_receiver(type, request_id, payload, payload_length);
        break;
    case PROVISION_SET_AUTH:
        handle_set_auth(type, request_id, payload, payload_length);
        break;
    case PROVISION_TEST_RECEIVER:
        handle_receiver_probe(type, request_id);
        break;
    case PROVISION_GET_REMOTE_INFO:
        handle_remote_info(type, request_id);
        break;
    case PROVISION_RESET: {
        const esp_err_t err = tether_config_reset_provisioning();
        send_response(type, request_id,
                      err == ESP_OK ? PROVISION_OK : PROVISION_ERR_STORAGE,
                      err == ESP_OK ? "reset" : esp_err_to_name(err), NULL);
        break;
    }
    case PROVISION_SET_COMPLETE: {
        const bool complete = payload_length == 1 && payload[0] == 1;
        const esp_err_t err = complete ?
            tether_config_set_provisioning_complete(true) : ESP_ERR_INVALID_ARG;
        send_response(type, request_id,
                      err == ESP_OK ? PROVISION_OK : PROVISION_ERR_NOT_READY,
                      err == ESP_OK ? "complete" : "required checks incomplete", NULL);
        break;
    }
    default:
        send_response(type, request_id, PROVISION_ERR_UNSUPPORTED,
                      "unsupported request", NULL);
        break;
    }
}

static int find_magic(const uint8_t *buffer, size_t length)
{
    if (!buffer || length < 4) {
        return -1;
    }
    for (size_t i = 0; i + 4 <= length; i++) {
        if (memcmp(&buffer[i], PROVISION_MAGIC, 4) == 0) {
            return (int)i;
        }
    }
    return -1;
}

static void consume_bytes(size_t count)
{
    if (count >= s_rx_length) {
        s_rx_length = 0;
        return;
    }
    memmove(s_rx_buffer, &s_rx_buffer[count], s_rx_length - count);
    s_rx_length -= count;
}

static void process_rx_buffer(void)
{
    for (;;) {
        const int magic = find_magic(s_rx_buffer, s_rx_length);
        if (magic < 0) {
            if (s_rx_length > 3) {
                memmove(s_rx_buffer, &s_rx_buffer[s_rx_length - 3], 3);
                s_rx_length = 3;
            }
            return;
        }
        if (magic > 0) {
            consume_bytes((size_t)magic);
        }
        if (s_rx_length < PROVISION_HEADER_SIZE) {
            return;
        }
        if (s_rx_buffer[4] != PROVISION_VERSION || s_rx_buffer[6] != 0 ||
            s_rx_buffer[7] != 0) {
            consume_bytes(1);
            continue;
        }
        const uint32_t payload_length = be32_read(&s_rx_buffer[12]);
        if (payload_length > PROVISION_MAX_PAYLOAD) {
            consume_bytes(1);
            continue;
        }
        const size_t frame_length = PROVISION_HEADER_SIZE + payload_length +
                                    PROVISION_CRC_SIZE;
        if (s_rx_length < frame_length) {
            return;
        }
        const size_t crc_offset = frame_length - PROVISION_CRC_SIZE;
        const uint32_t expected_crc = be32_read(&s_rx_buffer[crc_offset]);
        const uint32_t actual_crc = esp_crc32_le(0, s_rx_buffer, crc_offset);
        if (expected_crc != actual_crc) {
            consume_bytes(1);
            continue;
        }
        const uint8_t type = s_rx_buffer[5];
        const uint32_t request_id = be32_read(&s_rx_buffer[8]);
        dispatch_frame(type, request_id, &s_rx_buffer[PROVISION_HEADER_SIZE],
                       payload_length);
        consume_bytes(frame_length);
    }
}

static void provisioning_task(void *arg)
{
    (void)arg;
    uint8_t input[128];
    for (;;) {
        const int received = uart_read_bytes(CONFIG_ESP_CONSOLE_UART_NUM,
                                             input, sizeof(input),
                                             pdMS_TO_TICKS(100));
        if (received <= 0) {
            continue;
        }
        size_t offset = 0;
        while (offset < (size_t)received) {
            size_t available = sizeof(s_rx_buffer) - s_rx_length;
            if (available == 0) {
                consume_bytes(s_rx_length > 3 ? s_rx_length - 3 : 1);
                available = sizeof(s_rx_buffer) - s_rx_length;
            }
            const size_t copy = MIN(available, (size_t)received - offset);
            memcpy(&s_rx_buffer[s_rx_length], &input[offset], copy);
            s_rx_length += copy;
            offset += copy;
            process_rx_buffer();
        }
    }
}

esp_err_t tether_provision_start(void)
{
    if (s_task) {
        return ESP_OK;
    }
    const uart_port_t port = (uart_port_t)CONFIG_ESP_CONSOLE_UART_NUM;
    esp_err_t err = uart_driver_install(port, 4096, 0, 0, NULL, 0);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "console UART RX driver install failed: %s",
                 esp_err_to_name(err));
        return err;
    }
    if (xTaskCreatePinnedToCore(provisioning_task, "tether_provision",
                                CONFIG_TETHER_PROVISION_TASK_STACK_SIZE,
                                NULL, 4, &s_task, 0) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "USB-UART provisioning ready on existing console UART %d",
             CONFIG_ESP_CONSOLE_UART_NUM);
    return ESP_OK;
}

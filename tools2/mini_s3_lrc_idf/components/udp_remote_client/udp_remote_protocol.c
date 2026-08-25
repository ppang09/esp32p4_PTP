#include "udp_remote_protocol.h"

#include <stdbool.h>
#include <string.h>
#include "psa/crypto.h"

static void put_u16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static uint16_t get_u16(const uint8_t *p) { return ((uint16_t)p[0] << 8) | p[1]; }
static void put_u32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}
static uint32_t get_u32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | p[3];
}

static bool constant_time_equal(const uint8_t *a, const uint8_t *b, size_t length)
{
    uint8_t difference = 0;
    for (size_t i = 0; i < length; ++i) difference |= a[i] ^ b[i];
    return difference == 0;
}

static esp_err_t hmac_sha256(const uint8_t *key, size_t key_len,
                             const uint8_t *data, size_t data_len,
                             uint8_t output[32])
{
    const psa_algorithm_t algorithm = PSA_ALG_HMAC(PSA_ALG_SHA_256);
    psa_key_attributes_t attributes = PSA_KEY_ATTRIBUTES_INIT;
    psa_key_id_t key_id = 0;
    size_t output_length = 0;

    if (psa_crypto_init() != PSA_SUCCESS) {
        return ESP_FAIL;
    }

    psa_set_key_usage_flags(&attributes, PSA_KEY_USAGE_SIGN_MESSAGE);
    psa_set_key_algorithm(&attributes, algorithm);
    psa_set_key_type(&attributes, PSA_KEY_TYPE_HMAC);
    psa_set_key_bits(&attributes, key_len * 8U);

    psa_status_t status = psa_import_key(&attributes, key, key_len, &key_id);
    if (status == PSA_SUCCESS) {
        status = psa_mac_compute(key_id, algorithm, data, data_len,
                                 output, 32, &output_length);
    }

    if (key_id != 0) {
        (void)psa_destroy_key(key_id);
    }
    psa_reset_key_attributes(&attributes);

    if (status != PSA_SUCCESS || output_length != 32) {
        memset(output, 0, 32);
        return ESP_FAIL;
    }
    return ESP_OK;
}

esp_err_t udp_remote_packet_encode(uint8_t *output, size_t output_size,
                                   const udp_remote_packet_fields_t *fields,
                                   const uint8_t *auth_key, size_t auth_key_length)
{
    if (!output || !fields || !auth_key || auth_key_length == 0 ||
        output_size < UDP_REMOTE_PACKET_SIZE || fields->command < 1 ||
        fields->command > 3) return ESP_ERR_INVALID_ARG;
    memset(output, 0, UDP_REMOTE_PACKET_SIZE);
    memcpy(output, "P4RC", 4); output[4] = 1; output[5] = (uint8_t)fields->command;
    put_u16(&output[6], fields->flags); put_u32(&output[8], fields->sender_id);
    put_u32(&output[12], fields->sequence); put_u32(&output[16], fields->timestamp_ms);
    uint8_t mac[32];
    esp_err_t err = hmac_sha256(auth_key, auth_key_length, output,
                                UDP_REMOTE_PACKET_AUTH_OFFSET, mac);
    if (err == ESP_OK) memcpy(&output[UDP_REMOTE_PACKET_AUTH_OFFSET], mac,
                              UDP_REMOTE_AUTH_TAG_SIZE);
    memset(mac, 0, sizeof(mac));
    return err;
}

esp_err_t udp_remote_ack_decode_and_verify(const uint8_t *input, size_t input_size,
                                           uint32_t expected_sender_id,
                                           uint32_t expected_sequence,
                                           remote_command_type_t expected_command,
                                           const uint8_t *auth_key, size_t auth_key_length,
                                           udp_remote_ack_fields_t *out)
{
    if (!input || !auth_key || !out || auth_key_length == 0) return ESP_ERR_INVALID_ARG;
    if (input_size != UDP_REMOTE_ACK_SIZE) return ESP_ERR_INVALID_SIZE;
    if (memcmp(input, "P4RA", 4) != 0 || input[4] != 1) return ESP_ERR_INVALID_RESPONSE;
    if (input[5] > UDP_REMOTE_ACK_REMOTE_DISABLED || input[6] < 1 || input[6] > 3 ||
        input[7] != 0) return ESP_ERR_INVALID_RESPONSE;
    const uint32_t sender = get_u32(&input[8]);
    const uint32_t sequence = get_u32(&input[12]);
    if (sender != expected_sender_id || sequence != expected_sequence ||
        input[6] != (uint8_t)expected_command) return ESP_ERR_INVALID_RESPONSE;
    uint8_t mac[32];
    esp_err_t err = hmac_sha256(auth_key, auth_key_length, input,
                                UDP_REMOTE_ACK_AUTH_OFFSET, mac);
    if (err != ESP_OK) return err;
    const int mismatch = memcmp(mac, &input[UDP_REMOTE_ACK_AUTH_OFFSET],
                                UDP_REMOTE_AUTH_TAG_SIZE);
    memset(mac, 0, sizeof(mac));
    if (mismatch) return ESP_ERR_INVALID_CRC;
    out->result = (udp_remote_ack_result_t)input[5]; out->command = (remote_command_type_t)input[6];
    out->sender_id = sender; out->sequence = sequence;
    return ESP_OK;
}

esp_err_t udp_remote_config_decode_and_verify(const uint8_t *input, size_t input_size,
                                              uint32_t expected_sender_id,
                                              const uint8_t *auth_key,
                                              size_t auth_key_length,
                                              udp_remote_config_fields_t *out)
{
    if (!input || !auth_key || !out || auth_key_length == 0) return ESP_ERR_INVALID_ARG;
    if (input_size != UDP_REMOTE_CONFIG_PACKET_SIZE) return ESP_ERR_INVALID_SIZE;
    if (memcmp(input, "S3CF", 4) != 0 || input[4] != 1 || input[5] != 1)
        return ESP_ERR_INVALID_RESPONSE;
    const uint16_t target_port = get_u16(&input[6]);
    const uint32_t sender_id = get_u32(&input[8]);
    if (target_port == 0 || sender_id != expected_sender_id)
        return ESP_ERR_INVALID_RESPONSE;
    uint8_t mac[32];
    esp_err_t err = hmac_sha256(auth_key, auth_key_length, input,
                                UDP_REMOTE_CONFIG_AUTH_OFFSET, mac);
    if (err != ESP_OK) return err;
    const bool valid = constant_time_equal(mac, &input[UDP_REMOTE_CONFIG_AUTH_OFFSET],
                                           UDP_REMOTE_AUTH_TAG_SIZE);
    memset(mac, 0, sizeof(mac));
    if (!valid) return ESP_ERR_INVALID_CRC;
    out->target_port = target_port;
    out->sender_id = sender_id;
    out->target_ipv4 = get_u32(&input[12]);
    out->nonce = get_u32(&input[16]);
    return ESP_OK;
}

esp_err_t udp_remote_config_ack_encode(uint8_t *output, size_t output_size,
                                       udp_remote_config_result_t result,
                                       const udp_remote_config_fields_t *fields,
                                       const uint8_t *auth_key,
                                       size_t auth_key_length)
{
    if (!output || !fields || !auth_key || auth_key_length == 0 ||
        output_size < UDP_REMOTE_CONFIG_PACKET_SIZE ||
        result > UDP_REMOTE_CONFIG_INVALID_TARGET) return ESP_ERR_INVALID_ARG;
    memset(output, 0, UDP_REMOTE_CONFIG_PACKET_SIZE);
    memcpy(output, "S3CA", 4);
    output[4] = 1;
    output[5] = (uint8_t)result;
    put_u16(&output[6], fields->target_port);
    put_u32(&output[8], fields->sender_id);
    put_u32(&output[12], fields->target_ipv4);
    put_u32(&output[16], fields->nonce);
    uint8_t mac[32];
    esp_err_t err = hmac_sha256(auth_key, auth_key_length, output,
                                UDP_REMOTE_CONFIG_AUTH_OFFSET, mac);
    if (err == ESP_OK) memcpy(&output[UDP_REMOTE_CONFIG_AUTH_OFFSET], mac,
                              UDP_REMOTE_AUTH_TAG_SIZE);
    memset(mac, 0, sizeof(mac));
    return err;
}

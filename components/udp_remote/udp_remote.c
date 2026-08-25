#include "udp_remote.h"
#include "udp_remote_protocol.h"

#include <errno.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"
#include "psa/crypto.h"

#define UDP_REMOTE_RX_BUFFER_SIZE 128U
#define UDP_REMOTE_SOCKET_TIMEOUT_MS 750U
#define UDP_REMOTE_RETRY_DELAY_MS 1000U

static uint16_t be16_read(const uint8_t *p)
{
    return ((uint16_t)p[0] << 8) | (uint16_t)p[1];
}

static uint32_t be32_read(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static void be32_write(uint8_t *p, uint32_t value)
{
    p[0] = (uint8_t)(value >> 24);
    p[1] = (uint8_t)(value >> 16);
    p[2] = (uint8_t)(value >> 8);
    p[3] = (uint8_t)value;
}

esp_err_t udp_remote_protocol_auth_tag(const uint8_t *data,
                                       size_t length,
                                       const char *auth_key,
                                       uint8_t tag[UDP_REMOTE_AUTH_TAG_SIZE])
{
    if (!data || !auth_key || !tag || auth_key[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }
    const size_t key_length = strlen(auth_key);
    psa_key_attributes_t attributes = PSA_KEY_ATTRIBUTES_INIT;
    psa_key_id_t key_id = 0;
    uint8_t digest[32] = {0};
    size_t digest_length = 0;

    psa_status_t status = psa_crypto_init();
    if (status == PSA_SUCCESS) {
        psa_set_key_usage_flags(&attributes, PSA_KEY_USAGE_SIGN_MESSAGE);
        psa_set_key_algorithm(&attributes, PSA_ALG_HMAC(PSA_ALG_SHA_256));
        psa_set_key_type(&attributes, PSA_KEY_TYPE_HMAC);
        psa_set_key_bits(&attributes, key_length * 8U);
        status = psa_import_key(&attributes, (const uint8_t *)auth_key,
                                key_length, &key_id);
    }
    if (status == PSA_SUCCESS) {
        status = psa_mac_compute(key_id, PSA_ALG_HMAC(PSA_ALG_SHA_256),
                                 data, length, digest, sizeof(digest),
                                 &digest_length);
    }
    if (key_id != 0) {
        (void)psa_destroy_key(key_id);
    }
    psa_reset_key_attributes(&attributes);

    if (status != PSA_SUCCESS || digest_length != sizeof(digest)) {
        memset(digest, 0, sizeof(digest));
        return ESP_FAIL;
    }
    memcpy(tag, digest, UDP_REMOTE_AUTH_TAG_SIZE);
    memset(digest, 0, sizeof(digest));
    return ESP_OK;
}

esp_err_t udp_remote_protocol_decode_command(const uint8_t *data,
                                              size_t length,
                                              udp_remote_packet_t *packet)
{
    if (!data || !packet) {
        return ESP_ERR_INVALID_ARG;
    }
    if (length != UDP_REMOTE_COMMAND_PACKET_SIZE || memcmp(data, "P4RC", 4) != 0 ||
        data[4] != UDP_REMOTE_PROTOCOL_VERSION) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    if (data[5] < UDP_REMOTE_CMD_APERTURE_UP || data[5] > UDP_REMOTE_CMD_SHOOT ||
        be16_read(&data[6]) != 0) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    packet->command = data[5];
    packet->flags = be16_read(&data[6]);
    packet->sender_id = be32_read(&data[8]);
    packet->sequence = be32_read(&data[12]);
    packet->timestamp = be32_read(&data[16]);
    memcpy(packet->auth_tag, &data[20], UDP_REMOTE_AUTH_TAG_SIZE);
    return ESP_OK;
}

esp_err_t udp_remote_protocol_encode_ack(uint8_t *data,
                                         size_t capacity,
                                         udp_remote_ack_result_t result,
                                         uint8_t command,
                                         uint32_t sender_id,
                                         uint32_t sequence,
                                         const char *auth_key)
{
    if (!data || capacity < UDP_REMOTE_ACK_PACKET_SIZE || result > UDP_REMOTE_ACK_REMOTE_DISABLED) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(data, 0, UDP_REMOTE_ACK_PACKET_SIZE);
    memcpy(data, "P4RA", 4);
    data[4] = UDP_REMOTE_PROTOCOL_VERSION;
    data[5] = (uint8_t)result;
    data[6] = command;
    be32_write(&data[8], sender_id);
    be32_write(&data[12], sequence);
    return udp_remote_protocol_auth_tag(data, UDP_REMOTE_ACK_AUTH_INPUT_SIZE,
                                        auth_key, &data[16]);
}

const char *udp_remote_command_name(udp_remote_command_type_t type)
{
    switch (type) {
    case UDP_REMOTE_CMD_APERTURE_UP: return "APERTURE_UP";
    case UDP_REMOTE_CMD_APERTURE_DOWN: return "APERTURE_DOWN";
    case UDP_REMOTE_CMD_SHOOT: return "SHOOT";
    default: return "NONE";
    }
}

#ifdef CONFIG_UDP_REMOTE_ENABLE

static const char *TAG = "UDP_REMOTE";

typedef struct {
    uint32_t sender_id;
    uint32_t sequence;
    bool valid;
} duplicate_entry_t;

static QueueHandle_t s_command_queue;
static SemaphoreHandle_t s_stopped_sem;
static TaskHandle_t s_task;
static TaskHandle_t s_wakeup_task;
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static duplicate_entry_t s_history[CONFIG_UDP_REMOTE_DUPLICATE_HISTORY];
static size_t s_history_next;
static udp_remote_stats_t s_stats;
static bool s_running;
static bool s_stop_requested;

static bool constant_time_equal(const uint8_t *a, const uint8_t *b, size_t length)
{
    uint8_t difference = 0;
    for (size_t i = 0; i < length; i++) {
        difference |= a[i] ^ b[i];
    }
    return difference == 0;
}

static bool duplicate_seen(uint32_t sender_id, uint32_t sequence)
{
    for (size_t i = 0; i < CONFIG_UDP_REMOTE_DUPLICATE_HISTORY; i++) {
        if (s_history[i].valid && s_history[i].sender_id == sender_id &&
            s_history[i].sequence == sequence) {
            return true;
        }
    }
    return false;
}

static void duplicate_remember(uint32_t sender_id, uint32_t sequence)
{
    s_history[s_history_next].sender_id = sender_id;
    s_history[s_history_next].sequence = sequence;
    s_history[s_history_next].valid = true;
    s_history_next = (s_history_next + 1U) % CONFIG_UDP_REMOTE_DUPLICATE_HISTORY;
}

static void stats_increment(uint32_t *field)
{
    taskENTER_CRITICAL(&s_lock);
    (*field)++;
    taskEXIT_CRITICAL(&s_lock);
}

static void send_ack(int sock, const struct sockaddr_in *peer,
                     udp_remote_ack_result_t result, uint8_t command,
                     uint32_t sender_id, uint32_t sequence)
{
    uint8_t ack[UDP_REMOTE_ACK_PACKET_SIZE];
    if (udp_remote_protocol_encode_ack(ack, sizeof(ack), result, command,
                                       sender_id, sequence,
                                       CONFIG_UDP_REMOTE_AUTH_KEY) != ESP_OK) {
        return;
    }
    const int sent = sendto(sock, ack, sizeof(ack), 0,
                            (const struct sockaddr *)peer, sizeof(*peer));
    if (sent != (int)sizeof(ack)) {
        ESP_LOGW(TAG, "ACK send failed: errno=%d", errno);
    }
}

static bool stop_requested(void)
{
    bool stop;
    taskENTER_CRITICAL(&s_lock);
    stop = s_stop_requested;
    taskEXIT_CRITICAL(&s_lock);
    return stop;
}

static void process_packet(int sock, const uint8_t *data, size_t length,
                           const struct sockaddr_in *peer)
{
    udp_remote_packet_t packet = {0};
    stats_increment(&s_stats.packets_received);

    const esp_err_t decode_err = udp_remote_protocol_decode_command(data, length, &packet);
    if (decode_err != ESP_OK) {
        stats_increment(&s_stats.packets_rejected);
        if (length == UDP_REMOTE_COMMAND_PACKET_SIZE) {
            const uint8_t command = data[5];
            const uint32_t sender_id = be32_read(&data[8]);
            const uint32_t sequence = be32_read(&data[12]);
            send_ack(sock, peer, UDP_REMOTE_ACK_INVALID_PACKET, command, sender_id, sequence);
        }
#ifdef CONFIG_UDP_REMOTE_VERBOSE_LOG
        {
            ESP_LOGW(TAG, "rejected packet from addr=%08lx port=%u length=%u reason=%s",
                     (unsigned long)ntohl(peer->sin_addr.s_addr), ntohs(peer->sin_port), (unsigned)length,
                     esp_err_to_name(decode_err));
        }
#endif
        return;
    }

    uint8_t expected_tag[UDP_REMOTE_AUTH_TAG_SIZE];
    const bool auth_ok = udp_remote_protocol_auth_tag(data, UDP_REMOTE_AUTH_INPUT_SIZE,
                                                       CONFIG_UDP_REMOTE_AUTH_KEY,
                                                       expected_tag) == ESP_OK &&
                         constant_time_equal(expected_tag, packet.auth_tag, sizeof(expected_tag));
    memset(expected_tag, 0, sizeof(expected_tag));
    if (!auth_ok) {
        stats_increment(&s_stats.auth_failures);
        stats_increment(&s_stats.packets_rejected);
#ifdef CONFIG_UDP_REMOTE_ACK_AUTH_FAILURE
        send_ack(sock, peer, UDP_REMOTE_ACK_AUTH_FAILED, packet.command,
                 packet.sender_id, packet.sequence);
#endif
        ESP_LOGW(TAG, "authentication failed from addr=%08lx port=%u sender=%08lx",
                 (unsigned long)ntohl(peer->sin_addr.s_addr), ntohs(peer->sin_port),
                 (unsigned long)packet.sender_id);
        return;
    }

#ifndef CONFIG_UDP_REMOTE_ALLOW_ANY_SENDER
    if (packet.sender_id != (uint32_t)CONFIG_UDP_REMOTE_ALLOWED_SENDER_ID) {
        stats_increment(&s_stats.packets_rejected);
        send_ack(sock, peer, UDP_REMOTE_ACK_INVALID_PACKET, packet.command,
                 packet.sender_id, packet.sequence);
        ESP_LOGW(TAG, "sender not allowed: sender=%08lx seq=%lu",
                 (unsigned long)packet.sender_id, (unsigned long)packet.sequence);
        return;
    }
#endif

    if (duplicate_seen(packet.sender_id, packet.sequence)) {
        stats_increment(&s_stats.duplicate_packets);
        send_ack(sock, peer, UDP_REMOTE_ACK_DUPLICATE, packet.command,
                 packet.sender_id, packet.sequence);
#ifdef CONFIG_UDP_REMOTE_VERBOSE_LOG
        {
            ESP_LOGI(TAG, "duplicate sender=%08lx seq=%lu",
                     (unsigned long)packet.sender_id, (unsigned long)packet.sequence);
        }
#endif
        return;
    }

    const udp_remote_command_t command = {
        .type = (udp_remote_command_type_t)packet.command,
        .sequence = packet.sequence,
        .sender_id = packet.sender_id,
        .rssi = INT8_MIN,
        .received_tick = (uint32_t)xTaskGetTickCount(),
    };
    if (xQueueSend(s_command_queue, &command, 0) != pdTRUE) {
        stats_increment(&s_stats.queue_full_drops);
        stats_increment(&s_stats.packets_rejected);
        send_ack(sock, peer, UDP_REMOTE_ACK_QUEUE_FULL, packet.command,
                 packet.sender_id, packet.sequence);
        ESP_LOGW(TAG, "queue full sender=%08lx seq=%lu command=%s",
                 (unsigned long)packet.sender_id, (unsigned long)packet.sequence,
                 udp_remote_command_name(command.type));
        return;
    }

    duplicate_remember(packet.sender_id, packet.sequence);
    stats_increment(&s_stats.packets_accepted);

    TaskHandle_t wakeup_task;
    taskENTER_CRITICAL(&s_lock);
    wakeup_task = s_wakeup_task;
    taskEXIT_CRITICAL(&s_lock);
    if (wakeup_task) {
        xTaskNotifyGive(wakeup_task);
    }

    send_ack(sock, peer, UDP_REMOTE_ACK_ACCEPTED, packet.command,
             packet.sender_id, packet.sequence);
#ifdef CONFIG_UDP_REMOTE_VERBOSE_LOG
    {
        ESP_LOGI(TAG, "accepted addr=%08lx port=%u sender=%08lx seq=%lu command=%s",
                 (unsigned long)ntohl(peer->sin_addr.s_addr), ntohs(peer->sin_port),
                 (unsigned long)packet.sender_id, (unsigned long)packet.sequence,
                 udp_remote_command_name(command.type));
    }
#endif
}

static int create_socket(void)
{
    const int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) {
        ESP_LOGW(TAG, "socket creation failed: errno=%d", errno);
        return -1;
    }
    const struct timeval timeout = {
        .tv_sec = 0,
        .tv_usec = UDP_REMOTE_SOCKET_TIMEOUT_MS * 1000,
    };
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));

    const struct sockaddr_in address = {
        .sin_family = AF_INET,
        .sin_port = htons(CONFIG_UDP_REMOTE_PORT),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };
    if (bind(sock, (const struct sockaddr *)&address, sizeof(address)) != 0) {
        ESP_LOGW(TAG, "bind UDP port %d failed: errno=%d", CONFIG_UDP_REMOTE_PORT, errno);
        close(sock);
        return -1;
    }
    ESP_LOGI(TAG, "listening on UDP port %d", CONFIG_UDP_REMOTE_PORT);
    return sock;
}

static void udp_remote_task(void *arg)
{
    (void)arg;
    uint8_t buffer[UDP_REMOTE_RX_BUFFER_SIZE];
    int sock = -1;

    while (!stop_requested()) {
        if (sock < 0) {
            sock = create_socket();
            if (sock < 0) {
                vTaskDelay(pdMS_TO_TICKS(UDP_REMOTE_RETRY_DELAY_MS));
                continue;
            }
        }

        struct sockaddr_in peer = {0};
        socklen_t peer_length = sizeof(peer);
        const int received = recvfrom(sock, buffer, sizeof(buffer), 0,
                                      (struct sockaddr *)&peer, &peer_length);
        if (received > 0) {
            process_packet(sock, buffer, (size_t)received, &peer);
        } else if (received < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
            ESP_LOGW(TAG, "recvfrom failed: errno=%d; recreating socket", errno);
            close(sock);
            sock = -1;
            vTaskDelay(pdMS_TO_TICKS(UDP_REMOTE_RETRY_DELAY_MS));
        }
    }

    if (sock >= 0) {
        close(sock);
    }
    taskENTER_CRITICAL(&s_lock);
    s_running = false;
    s_task = NULL;
    taskEXIT_CRITICAL(&s_lock);
    xSemaphoreGive(s_stopped_sem);
    vTaskDelete(NULL);
}

static bool auth_key_is_safe(void)
{
    const char *key = CONFIG_UDP_REMOTE_AUTH_KEY;
    return key[0] != '\0' && strcmp(key, "change-me") != 0 &&
           strcmp(key, "not-configured") != 0 && strlen(key) >= 16;
}

esp_err_t udp_remote_start(void)
{
    if (!auth_key_is_safe()) {
        ESP_LOGE(TAG, "refusing to start: configure a unique HMAC key of at least 16 characters");
        return ESP_ERR_INVALID_ARG;
    }
    taskENTER_CRITICAL(&s_lock);
    const bool already_running = s_running;
    taskEXIT_CRITICAL(&s_lock);
    if (already_running) {
        return ESP_OK;
    }

    if (!s_command_queue) {
        s_command_queue = xQueueCreate(CONFIG_UDP_REMOTE_QUEUE_LENGTH,
                                       sizeof(udp_remote_command_t));
    }
    if (!s_stopped_sem) {
        s_stopped_sem = xSemaphoreCreateBinary();
    }
    if (!s_command_queue || !s_stopped_sem) {
        return ESP_ERR_NO_MEM;
    }
    xQueueReset(s_command_queue);
    memset(s_history, 0, sizeof(s_history));
    memset(&s_stats, 0, sizeof(s_stats));
    s_history_next = 0;

    taskENTER_CRITICAL(&s_lock);
    s_stop_requested = false;
    s_running = true;
    taskEXIT_CRITICAL(&s_lock);
    if (xTaskCreatePinnedToCore(udp_remote_task, "udp_remote",
                                CONFIG_UDP_REMOTE_TASK_STACK_SIZE, NULL,
                                CONFIG_UDP_REMOTE_TASK_PRIORITY, &s_task,
                                CONFIG_UDP_REMOTE_TASK_CORE) != pdPASS) {
        taskENTER_CRITICAL(&s_lock);
        s_running = false;
        s_task = NULL;
        taskEXIT_CRITICAL(&s_lock);
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

esp_err_t udp_remote_stop(void)
{
    taskENTER_CRITICAL(&s_lock);
    const bool running = s_running;
    s_stop_requested = true;
    taskEXIT_CRITICAL(&s_lock);
    if (!running) {
        return ESP_OK;
    }
    return xSemaphoreTake(s_stopped_sem, pdMS_TO_TICKS(2000)) == pdTRUE ?
           ESP_OK : ESP_ERR_TIMEOUT;
}

bool udp_remote_receive(udp_remote_command_t *command, uint32_t timeout_ms)
{
    if (!command || !s_command_queue) {
        return false;
    }
    return xQueueReceive(s_command_queue, command, pdMS_TO_TICKS(timeout_ms)) == pdTRUE;
}

void udp_remote_set_wakeup_task(TaskHandle_t task)
{
    taskENTER_CRITICAL(&s_lock);
    s_wakeup_task = task;
    taskEXIT_CRITICAL(&s_lock);
}

bool udp_remote_is_running(void)
{
    bool running;
    taskENTER_CRITICAL(&s_lock);
    running = s_running;
    taskEXIT_CRITICAL(&s_lock);
    return running;
}

void udp_remote_get_stats(udp_remote_stats_t *stats)
{
    if (!stats) {
        return;
    }
    taskENTER_CRITICAL(&s_lock);
    *stats = s_stats;
    taskEXIT_CRITICAL(&s_lock);
}

#else

esp_err_t udp_remote_start(void)
{
    return ESP_ERR_NOT_SUPPORTED;
}

esp_err_t udp_remote_stop(void)
{
    return ESP_OK;
}

bool udp_remote_receive(udp_remote_command_t *command, uint32_t timeout_ms)
{
    (void)command;
    (void)timeout_ms;
    return false;
}

void udp_remote_set_wakeup_task(TaskHandle_t task)
{
    (void)task;
}

bool udp_remote_is_running(void)
{
    return false;
}

void udp_remote_get_stats(udp_remote_stats_t *stats)
{
    if (stats) {
        memset(stats, 0, sizeof(*stats));
    }
}

#endif

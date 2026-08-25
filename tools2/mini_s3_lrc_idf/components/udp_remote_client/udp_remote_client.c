#include "udp_remote_client.h"

#include <errno.h>
#include <stdbool.h>
#include <string.h>
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"
#include "nvs.h"
#include "sdkconfig.h"
#include "udp_remote_protocol.h"
#include "wifi_manager.h"

#define TARGET_NVS_NAMESPACE "udp_remote"
#define TARGET_NVS_IP_KEY "target_ip"
#define TARGET_NVS_PORT_KEY "target_port"
#define CONFIG_SOCKET_TIMEOUT_MS 500
#define CONFIG_ACK_REPEAT_COUNT 3
#define CONFIG_ACK_REPEAT_INTERVAL_MS 20

typedef struct {
    remote_command_type_t command;
    uint32_t sequence;
    TickType_t created_tick;
} remote_tx_job_t;

static const char *TAG = "UDP_CLIENT";
static QueueHandle_t s_queue;
static TaskHandle_t s_task;
static TaskHandle_t s_config_task;
static udp_remote_event_cb_t s_cb;
static void *s_cb_ctx;
static struct sockaddr_in s_target;
static bool s_target_valid;
static portMUX_TYPE s_target_lock = portMUX_INITIALIZER_UNLOCKED;
static uint32_t s_sender_id;
static uint32_t s_sequence;
static portMUX_TYPE s_sequence_lock = portMUX_INITIALIZER_UNLOCKED;
static volatile bool s_running;

static void emit(udp_remote_event_id_t id, const remote_tx_job_t *job,
                 unsigned attempt, int detail)
{
    if (!s_cb) return;
    udp_remote_event_t event = {.id = id, .command = job->command,
        .sequence = job->sequence, .attempt = attempt, .detail = detail};
    s_cb(&event, s_cb_ctx);
}

static void emit_configured(const char *target_ip)
{
    if (!s_cb) return;
    udp_remote_event_t event = {.id = UDP_REMOTE_EVENT_CONFIGURED};
    strlcpy(event.target_ip, target_ip, sizeof(event.target_ip));
    s_cb(&event, s_cb_ctx);
}

static bool target_snapshot(struct sockaddr_in *target)
{
    bool valid;
    portENTER_CRITICAL(&s_target_lock);
    valid = s_target_valid;
    if (valid && target) *target = s_target;
    portEXIT_CRITICAL(&s_target_lock);
    return valid;
}

static bool target_ipv4_valid(uint32_t address)
{
    const uint8_t first_octet = (uint8_t)(address >> 24);
    return address != 0 && address != UINT32_MAX && first_octet != 0 &&
           first_octet != 127 && first_octet < 224;
}

static esp_err_t target_apply(const char *ip_address, uint16_t port, bool persist)
{
    struct sockaddr_in target = {.sin_family = AF_INET, .sin_port = htons(port)};
    if (!ip_address || port == 0 ||
        inet_pton(AF_INET, ip_address, &target.sin_addr) != 1 ||
        !target_ipv4_valid(ntohl(target.sin_addr.s_addr))) {
        return ESP_ERR_INVALID_ARG;
    }

    struct sockaddr_in current_target = {0};
    const bool unchanged = target_snapshot(&current_target) &&
                           current_target.sin_family == target.sin_family &&
                           current_target.sin_port == target.sin_port &&
                           current_target.sin_addr.s_addr == target.sin_addr.s_addr;
    if (persist && !unchanged) {
        nvs_handle_t nvs = 0;
        esp_err_t err = nvs_open(TARGET_NVS_NAMESPACE, NVS_READWRITE, &nvs);
        if (err == ESP_OK) err = nvs_set_str(nvs, TARGET_NVS_IP_KEY, ip_address);
        if (err == ESP_OK) err = nvs_set_u16(nvs, TARGET_NVS_PORT_KEY, port);
        if (err == ESP_OK) err = nvs_commit(nvs);
        if (nvs) nvs_close(nvs);
        if (err != ESP_OK) return err;
    }
    portENTER_CRITICAL(&s_target_lock);
    s_target = target;
    s_target_valid = true;
    portEXIT_CRITICAL(&s_target_lock);
    return ESP_OK;
}

static bool load_target(void)
{
    char ip_address[16] = {0};
    uint16_t port = CONFIG_UDP_REMOTE_TARGET_PORT;
    nvs_handle_t nvs = 0;
    size_t ip_length = sizeof(ip_address);
    esp_err_t err = nvs_open(TARGET_NVS_NAMESPACE, NVS_READONLY, &nvs);
    if (err == ESP_OK) {
        err = nvs_get_str(nvs, TARGET_NVS_IP_KEY, ip_address, &ip_length);
        if (err == ESP_OK) err = nvs_get_u16(nvs, TARGET_NVS_PORT_KEY, &port);
        nvs_close(nvs);
    }
    if (err == ESP_OK && target_apply(ip_address, port, false) == ESP_OK) return true;
    if (CONFIG_UDP_REMOTE_TARGET_IP[0] &&
        target_apply(CONFIG_UDP_REMOTE_TARGET_IP, CONFIG_UDP_REMOTE_TARGET_PORT, false) == ESP_OK) {
        ESP_LOGW(TAG, "using menuconfig fallback target; provision from CanonTetherReceiver");
        return true;
    }
    portENTER_CRITICAL(&s_target_lock);
    s_target_valid = false;
    memset(&s_target, 0, sizeof(s_target));
    portEXIT_CRITICAL(&s_target_lock);
    return false;
}

static uint32_t valid_random_id(void)
{
    uint32_t id;
    do { id = esp_random(); } while (id == 0 || id == UINT32_MAX);
    return id;
}

static uint32_t load_sender_id(void)
{
#if CONFIG_UDP_REMOTE_FIXED_SENDER_ID_ENABLE
    return (uint32_t)CONFIG_UDP_REMOTE_FIXED_SENDER_ID;
#else
    nvs_handle_t nvs;
    uint32_t id = 0;
    esp_err_t err = nvs_open("udp_remote", NVS_READWRITE, &nvs);
    if (err == ESP_OK) {
        err = nvs_get_u32(nvs, "sender_id", &id);
        if (err != ESP_OK || id == 0 || id == UINT32_MAX) {
            id = valid_random_id();
            err = nvs_set_u32(nvs, "sender_id", id);
            if (err == ESP_OK) err = nvs_commit(nvs);
            if (err != ESP_OK) ESP_LOGW(TAG, "sender ID NVS save failed: %s", esp_err_to_name(err));
        }
        nvs_close(nvs);
    } else {
        id = valid_random_id();
        ESP_LOGW(TAG, "sender ID NVS open failed: %s", esp_err_to_name(err));
    }
    return id;
#endif
}

static uint32_t ttl_ms(remote_command_type_t command)
{
    return command == REMOTE_COMMAND_SHOOT ? CONFIG_UDP_REMOTE_SHOOT_TTL_MS
                                            : CONFIG_UDP_REMOTE_APERTURE_TTL_MS;
}

static bool expired(const remote_tx_job_t *job)
{
    return (uint32_t)((xTaskGetTickCount() - job->created_tick) * portTICK_PERIOD_MS) > ttl_ms(job->command);
}

static int open_socket(void)
{
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_IP);
    if (sock < 0) ESP_LOGE(TAG, "socket failed errno=%d", errno);
    return sock;
}

static bool wait_for_valid_ack(int sock, const struct sockaddr_in *target,
                               const remote_tx_job_t *job,
                               udp_remote_ack_fields_t *ack)
{
    fd_set readfds;
    FD_ZERO(&readfds); FD_SET(sock, &readfds);
    struct timeval timeout = {
        .tv_sec = CONFIG_UDP_REMOTE_ACK_TIMEOUT_MS / 1000,
        .tv_usec = (CONFIG_UDP_REMOTE_ACK_TIMEOUT_MS % 1000) * 1000,
    };
    int ready = select(sock + 1, &readfds, NULL, NULL, &timeout);
    if (ready <= 0) return false;
    uint8_t data[UDP_REMOTE_ACK_SIZE];
    struct sockaddr_in source;
    socklen_t source_len = sizeof(source);
    int len = recvfrom(sock, data, sizeof(data), 0, (struct sockaddr *)&source, &source_len);
    if (len < 0) return false;
    if (source.sin_addr.s_addr != target->sin_addr.s_addr ||
        source.sin_port != target->sin_port) {
        ESP_LOGW(TAG, "ignored ACK from unexpected endpoint");
        return false;
    }
    esp_err_t err = udp_remote_ack_decode_and_verify(data, (size_t)len,
        s_sender_id, job->sequence, job->command,
        (const uint8_t *)CONFIG_UDP_REMOTE_AUTH_KEY,
        strlen(CONFIG_UDP_REMOTE_AUTH_KEY), ack);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "invalid ACK seq=%lu: %s", (unsigned long)job->sequence,
                 esp_err_to_name(err));
        return false;
    }
    return true;
}

static void process_job(int *sock, const remote_tx_job_t *job)
{
    if (expired(job)) {
        ESP_LOGW(TAG, "expired command=%d seq=%lu", job->command, (unsigned long)job->sequence);
        emit(UDP_REMOTE_EVENT_EXPIRED, job, 0, 0);
        return;
    }
    while (s_running && !wifi_manager_wait_connected(pdMS_TO_TICKS(100))) {
        if (expired(job)) { emit(UDP_REMOTE_EVENT_EXPIRED, job, 0, 0); return; }
    }
    if (!s_running) return;
    struct sockaddr_in target;
    if (!target_snapshot(&target)) {
        ESP_LOGW(TAG, "P4 target not configured");
        emit(UDP_REMOTE_EVENT_FAILED, job, 0, EDESTADDRREQ);
        return;
    }
    if (*sock < 0) *sock = open_socket();
    if (*sock < 0) { emit(UDP_REMOTE_EVENT_FAILED, job, 0, errno); return; }

    udp_remote_packet_fields_t fields = {.command = job->command, .flags = 0,
        .sender_id = s_sender_id, .sequence = job->sequence,
        .timestamp_ms = (uint32_t)(esp_timer_get_time() / 1000ULL)};
    uint8_t packet[UDP_REMOTE_PACKET_SIZE];
    if (udp_remote_packet_encode(packet, sizeof(packet), &fields,
        (const uint8_t *)CONFIG_UDP_REMOTE_AUTH_KEY,
        strlen(CONFIG_UDP_REMOTE_AUTH_KEY)) != ESP_OK) {
        emit(UDP_REMOTE_EVENT_FAILED, job, 0, 0); return;
    }

    for (unsigned attempt = 1; attempt <= CONFIG_UDP_REMOTE_MAX_RETRIES; ++attempt) {
        if (expired(job)) { emit(UDP_REMOTE_EVENT_EXPIRED, job, attempt, 0); return; }
        if (!wifi_manager_is_connected()) { closesocket(*sock); *sock = -1; attempt--; continue; }
        emit(UDP_REMOTE_EVENT_SENDING, job, attempt, 0);
        ESP_LOGI(TAG, "tx command=%d seq=%lu attempt=%u", job->command,
                 (unsigned long)job->sequence, attempt);
        int sent = sendto(*sock, packet, sizeof(packet), 0,
                          (struct sockaddr *)&target, sizeof(target));
        if (sent != sizeof(packet)) {
            ESP_LOGW(TAG, "sendto failed errno=%d", errno);
            closesocket(*sock); *sock = -1;
        } else {
            udp_remote_ack_fields_t ack;
            if (wait_for_valid_ack(*sock, &target, job, &ack)) {
                if (ack.result == UDP_REMOTE_ACK_ACCEPTED || ack.result == UDP_REMOTE_ACK_DUPLICATE) {
                    ESP_LOGI(TAG, "ack result=%s command=%d seq=%lu",
                             ack.result == UDP_REMOTE_ACK_ACCEPTED ? "ACCEPTED" : "DUPLICATE",
                             job->command, (unsigned long)job->sequence);
                    emit(ack.result == UDP_REMOTE_ACK_ACCEPTED ? UDP_REMOTE_EVENT_ACCEPTED : UDP_REMOTE_EVENT_DUPLICATE,
                         job, attempt, ack.result);
                    return;
                }
                ESP_LOGW(TAG, "negative ACK result=%d seq=%lu", ack.result,
                         (unsigned long)job->sequence);
                emit(UDP_REMOTE_EVENT_FAILED, job, attempt, ack.result);
                return;
            }
            ESP_LOGW(TAG, "ack timeout seq=%lu attempt=%u/%d",
                     (unsigned long)job->sequence, attempt, CONFIG_UDP_REMOTE_MAX_RETRIES);
        }
        if (attempt < CONFIG_UDP_REMOTE_MAX_RETRIES)
            vTaskDelay(pdMS_TO_TICKS(CONFIG_UDP_REMOTE_RETRY_INTERVAL_MS));
        if (*sock < 0 && wifi_manager_is_connected()) *sock = open_socket();
    }
    emit(UDP_REMOTE_EVENT_FAILED, job, CONFIG_UDP_REMOTE_MAX_RETRIES, ETIMEDOUT);
}

static int open_config_socket(void)
{
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) return -1;
    const struct timeval timeout = {
        .tv_sec = CONFIG_SOCKET_TIMEOUT_MS / 1000,
        .tv_usec = (CONFIG_SOCKET_TIMEOUT_MS % 1000) * 1000,
    };
    (void)setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    const struct sockaddr_in address = {
        .sin_family = AF_INET,
        .sin_port = htons(CONFIG_UDP_REMOTE_CONFIG_PORT),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };
    if (bind(sock, (const struct sockaddr *)&address, sizeof(address)) != 0) {
        ESP_LOGW(TAG, "config port %d bind failed errno=%d",
                 CONFIG_UDP_REMOTE_CONFIG_PORT, errno);
        closesocket(sock);
        return -1;
    }
    ESP_LOGI(TAG, "waiting for authenticated config on UDP port %d",
             CONFIG_UDP_REMOTE_CONFIG_PORT);
    return sock;
}

static void config_task(void *arg)
{
    (void)arg;
    int sock = -1;
    uint8_t data[UDP_REMOTE_CONFIG_PACKET_SIZE];
    while (s_running) {
        if (sock < 0) {
            sock = open_config_socket();
            if (sock < 0) {
                vTaskDelay(pdMS_TO_TICKS(1000));
                continue;
            }
        }
        struct sockaddr_in peer = {0};
        socklen_t peer_length = sizeof(peer);
        const int received = recvfrom(sock, data, sizeof(data), 0,
                                      (struct sockaddr *)&peer, &peer_length);
        if (received < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) continue;
            ESP_LOGW(TAG, "config recv failed errno=%d", errno);
            closesocket(sock);
            sock = -1;
            continue;
        }
        udp_remote_config_fields_t fields = {0};
        esp_err_t err = udp_remote_config_decode_and_verify(
            data, (size_t)received, s_sender_id,
            (const uint8_t *)CONFIG_UDP_REMOTE_AUTH_KEY,
            strlen(CONFIG_UDP_REMOTE_AUTH_KEY), &fields);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "ignored invalid config from %08lx: %s",
                     (unsigned long)ntohl(peer.sin_addr.s_addr), esp_err_to_name(err));
            continue;
        }
        char ip_address[16];
        snprintf(ip_address, sizeof(ip_address), "%u.%u.%u.%u",
                 (unsigned)(fields.target_ipv4 >> 24),
                 (unsigned)((fields.target_ipv4 >> 16) & 0xff),
                 (unsigned)((fields.target_ipv4 >> 8) & 0xff),
                 (unsigned)(fields.target_ipv4 & 0xff));
        udp_remote_config_result_t result = UDP_REMOTE_CONFIG_APPLIED;
        if (!target_ipv4_valid(fields.target_ipv4)) {
            result = UDP_REMOTE_CONFIG_INVALID_TARGET;
        } else if (target_apply(ip_address, fields.target_port, true) != ESP_OK) {
            result = UDP_REMOTE_CONFIG_STORAGE_FAILED;
        }
        uint8_t ack[UDP_REMOTE_CONFIG_PACKET_SIZE];
        if (udp_remote_config_ack_encode(ack, sizeof(ack), result, &fields,
                (const uint8_t *)CONFIG_UDP_REMOTE_AUTH_KEY,
                strlen(CONFIG_UDP_REMOTE_AUTH_KEY)) == ESP_OK) {
            bool sent_at_least_once = false;
            for (unsigned attempt = 0; attempt < CONFIG_ACK_REPEAT_COUNT; ++attempt) {
                const int sent = sendto(sock, ack, sizeof(ack), 0,
                                        (const struct sockaddr *)&peer, sizeof(peer));
                sent_at_least_once |= sent == (int)sizeof(ack);
                if (attempt + 1U < CONFIG_ACK_REPEAT_COUNT) {
                    vTaskDelay(pdMS_TO_TICKS(CONFIG_ACK_REPEAT_INTERVAL_MS));
                }
            }
            if (!sent_at_least_once) {
                ESP_LOGW(TAG, "config ACK send failed errno=%d", errno);
            }
        }
        if (result == UDP_REMOTE_CONFIG_APPLIED) {
            ESP_LOGI(TAG, "P4 target provisioned as %s:%u by %08lx",
                     ip_address, (unsigned)fields.target_port,
                     (unsigned long)ntohl(peer.sin_addr.s_addr));
            emit_configured(ip_address);
        } else {
            ESP_LOGW(TAG, "P4 target provisioning failed result=%d", result);
        }
    }
    if (sock >= 0) closesocket(sock);
    s_config_task = NULL;
    vTaskDelete(NULL);
}

static void udp_task(void *arg)
{
    (void)arg;
    int sock = -1;
    remote_tx_job_t job;
    while (s_running) {
        if (xQueueReceive(s_queue, &job, pdMS_TO_TICKS(100)) == pdTRUE)
            process_job(&sock, &job);
        if (sock >= 0 && !wifi_manager_is_connected()) { closesocket(sock); sock = -1; }
    }
    if (sock >= 0) closesocket(sock);
    s_task = NULL;
    vTaskDelete(NULL);
}

esp_err_t udp_remote_client_init(udp_remote_event_cb_t cb, void *ctx)
{
    if (!CONFIG_UDP_REMOTE_AUTH_KEY[0] ||
        strcmp(CONFIG_UDP_REMOTE_AUTH_KEY, "change-me") == 0 ||
        CONFIG_UDP_REMOTE_TARGET_PORT == 0 || CONFIG_UDP_REMOTE_CONFIG_PORT == 0)
        return ESP_ERR_INVALID_ARG;
    s_queue = xQueueCreate(CONFIG_UDP_REMOTE_QUEUE_LENGTH, sizeof(remote_tx_job_t));
    if (!s_queue) return ESP_ERR_NO_MEM;
    s_cb = cb; s_cb_ctx = ctx; s_sender_id = load_sender_id();
    const bool have_target = load_target();
    s_sequence = esp_random(); /* zero and uint32 wrap are valid */
    s_running = true;
    BaseType_t ok = xTaskCreatePinnedToCore(udp_task, "udp_remote",
        CONFIG_UDP_REMOTE_TASK_STACK_SIZE, NULL, CONFIG_UDP_REMOTE_TASK_PRIORITY,
        &s_task, CONFIG_UDP_REMOTE_TASK_CORE < 0 ? tskNO_AFFINITY : CONFIG_UDP_REMOTE_TASK_CORE);
    if (ok != pdPASS) { s_running = false; return ESP_ERR_NO_MEM; }
    ok = xTaskCreate(config_task, "udp_config", CONFIG_UDP_REMOTE_TASK_STACK_SIZE, NULL,
                     CONFIG_UDP_REMOTE_TASK_PRIORITY, &s_config_task);
    if (ok != pdPASS) { s_running = false; return ESP_ERR_NO_MEM; }
    if (have_target) {
        char ip_address[16];
        uint16_t port;
        udp_remote_client_get_target(ip_address, sizeof(ip_address), &port);
        ESP_LOGI(TAG, "target=%s:%u sender=%08lx", ip_address, (unsigned)port,
                 (unsigned long)s_sender_id);
    } else {
        ESP_LOGW(TAG, "P4 target not configured; use CanonTetherReceiver sender=%08lx",
                 (unsigned long)s_sender_id);
    }
    return ESP_OK;
}

esp_err_t udp_remote_client_submit(remote_command_type_t command)
{
    if (!s_running || !s_queue) return ESP_ERR_INVALID_STATE;
    if (!target_snapshot(NULL)) return ESP_ERR_INVALID_STATE;
    if (command < REMOTE_COMMAND_APERTURE_UP || command > REMOTE_COMMAND_SHOOT)
        return ESP_ERR_INVALID_ARG;
    remote_tx_job_t job = {.command = command, .created_tick = xTaskGetTickCount()};
    portENTER_CRITICAL(&s_sequence_lock);
    job.sequence = s_sequence++;
    portEXIT_CRITICAL(&s_sequence_lock);
    if (xQueueSend(s_queue, &job, 0) != pdTRUE) {
        emit(UDP_REMOTE_EVENT_QUEUE_FULL, &job, 0, 0);
        ESP_LOGW(TAG, "queue full command=%d", command);
        return ESP_ERR_NO_MEM;
    }
    emit(UDP_REMOTE_EVENT_QUEUED, &job, 0, 0);
    return ESP_OK;
}

bool udp_remote_client_has_target(void)
{
    return target_snapshot(NULL);
}

void udp_remote_client_get_target(char *buffer, size_t buffer_size, uint16_t *port)
{
    if (buffer && buffer_size > 0) buffer[0] = '\0';
    struct sockaddr_in target;
    if (!target_snapshot(&target)) return;
    if (buffer && buffer_size > 0) {
        if (!inet_ntop(AF_INET, &target.sin_addr, buffer, buffer_size))
            strlcpy(buffer, "-", buffer_size);
    }
    if (port) *port = ntohs(target.sin_port);
}

void udp_remote_client_stop(void)
{
    s_running = false;
    if (s_task) xTaskNotifyGive(s_task);
    if (s_config_task) xTaskNotifyGive(s_config_task);
}

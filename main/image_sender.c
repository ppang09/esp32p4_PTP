#include "image_sender.h"

#include "display_ui.h"
#include "transfer_queue.h"
#include "wifi_station.h"
#include "tether_config.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/tcp.h>
#include <stdatomic.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "TETHER_SEND";
#define PROTOCOL_MAGIC 0x50345450U
#define PROTOCOL_VERSION 1
#define MSG_HELLO 1
#define MSG_HELLO_OK 2
#define MSG_FILE_BEGIN 3
#define MSG_READY 4
#define MSG_SKIP 5
#define MSG_FILE_DATA 6
#define MSG_FILE_END 7
#define MSG_ACK_OK 8
#define MSG_ACK_RETRY 9
#define MSG_AUTH_FAIL 10

#ifndef CONFIG_TETHER_TCP_CONNECT_TIMEOUT_MS
#define CONFIG_TETHER_TCP_CONNECT_TIMEOUT_MS 5000
#endif
#ifndef CONFIG_TETHER_TCP_CHUNK_KB
#define CONFIG_TETHER_TCP_CHUNK_KB 32
#endif
#ifndef CONFIG_TETHER_TCP_IDLE_TIMEOUT_SEC
#define CONFIG_TETHER_TCP_IDLE_TIMEOUT_SEC 30
#endif
#define SEND_BUFFER_SIZE ((size_t)CONFIG_TETHER_TCP_CHUNK_KB * 1024U)

#if defined(CONFIG_LWIP_IRAM_OPTIMIZATION) && CONFIG_LWIP_IRAM_OPTIMIZATION
#define TETHER_LWIP_IRAM_ENABLED 1
#else
#define TETHER_LWIP_IRAM_ENABLED 0
#endif

#ifndef MIN
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#endif

typedef struct __attribute__((packed)) {
    uint32_t magic;
    uint16_t version;
    uint16_t type;
    uint32_t length;
} frame_header_t;

typedef enum {
    SESSION_AUTH_OK,
    SESSION_AUTH_REJECTED,
    SESSION_AUTH_IO_ERROR,
} session_auth_result_t;

typedef enum {
    JOB_SESSION_ERROR,
    JOB_ACK_OK,
    JOB_SKIP,
    JOB_ACK_RETRY,
} job_send_result_t;

typedef struct {
    int64_t connect_us;
    int64_t auth_us;
} session_metrics_t;

static atomic_bool s_sender_busy;
static atomic_bool s_tcp_config_logged;

static uint64_t host_to_be64(uint64_t value)
{
    return ((uint64_t)htonl((uint32_t)(value >> 32))) |
           ((uint64_t)htonl((uint32_t)value) << 32);
}

static bool send_all(int sock, const void *data, size_t length)
{
    const uint8_t *cursor = data;
    while (length > 0) {
        const ssize_t sent = send(sock, cursor, length, 0);
        if (sent < 0 && errno == EINTR) {
            continue;
        }
        if (sent <= 0) {
            return false;
        }
        cursor += (size_t)sent;
        length -= (size_t)sent;
    }
    return true;
}

static bool recv_all(int sock, void *data, size_t length)
{
    uint8_t *cursor = data;
    while (length > 0) {
        const ssize_t received = recv(sock, cursor, length, 0);
        if (received < 0 && errno == EINTR) {
            continue;
        }
        if (received <= 0) {
            return false;
        }
        cursor += (size_t)received;
        length -= (size_t)received;
    }
    return true;
}

static bool send_frame(int sock, uint16_t type,
                       const void *payload, uint32_t length)
{
    const frame_header_t header = {
        .magic = htonl(PROTOCOL_MAGIC),
        .version = htons(PROTOCOL_VERSION),
        .type = htons(type),
        .length = htonl(length),
    };
    return send_all(sock, &header, sizeof(header)) &&
           (length == 0 || send_all(sock, payload, length));
}

static bool recv_control_frame(int sock, uint16_t *type,
                               void *payload, size_t capacity,
                               uint32_t *payload_length)
{
    frame_header_t header;
    if (!type || !payload_length || !recv_all(sock, &header, sizeof(header)) ||
        ntohl(header.magic) != PROTOCOL_MAGIC ||
        ntohs(header.version) != PROTOCOL_VERSION) {
        return false;
    }
    const uint32_t length = ntohl(header.length);
    if (length > capacity) {
        return false;
    }
    *type = ntohs(header.type);
    *payload_length = length;
    return length == 0 || recv_all(sock, payload, length);
}

static void set_socket_option_warning(int sock, int level, int option,
                                      const void *value, socklen_t length,
                                      const char *name)
{
    if (setsockopt(sock, level, option, value, length) != 0) {
        ESP_LOGW(TAG, "setsockopt(%s) failed errno=%d", name, errno);
    }
}

static int connect_server(const tether_runtime_config_t *config,
                          session_metrics_t *metrics,
                          image_sender_probe_result_t *probe_result)
{
    if (probe_result) {
        *probe_result = IMAGE_SENDER_PROBE_SOCKET_FAILED;
    }
    if (!config || !tether_config_receiver_ready(config)) {
        if (probe_result) {
            *probe_result = IMAGE_SENDER_PROBE_NOT_CONFIGURED;
        }
        return -1;
    }
    struct sockaddr_in address = {0};
    address.sin_family = AF_INET;
    address.sin_port = htons(config->receiver_port);
    if (inet_pton(AF_INET, config->receiver_ipv4, &address.sin_addr) != 1) {
        ESP_LOGE(TAG, "invalid server IPv4 address");
        if (probe_result) {
            *probe_result = IMAGE_SENDER_PROBE_INVALID_ADDRESS;
        }
        return -1;
    }

    const int64_t started = esp_timer_get_time();
    const int sock = socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
    if (sock < 0) {
        return -1;
    }
    if (!atomic_exchange_explicit(&s_tcp_config_logged, true,
                                  memory_order_acq_rel)) {
#if defined(CONFIG_ESP_HOSTED_SDIO_TX_Q_SIZE)
        ESP_LOGI(
            TAG,
            "TCP configured: chunk=%u snd_buf_default=%u lwip_iram=%u hosted_tx_q=%u",
            (unsigned)SEND_BUFFER_SIZE,
            (unsigned)CONFIG_LWIP_TCP_SND_BUF_DEFAULT,
            (unsigned)TETHER_LWIP_IRAM_ENABLED,
            (unsigned)CONFIG_ESP_HOSTED_SDIO_TX_Q_SIZE);
#else
        ESP_LOGI(TAG,
                 "TCP configured: chunk=%u snd_buf_default=%u lwip_iram=%u",
                 (unsigned)SEND_BUFFER_SIZE,
                 (unsigned)CONFIG_LWIP_TCP_SND_BUF_DEFAULT,
                 (unsigned)TETHER_LWIP_IRAM_ENABLED);
#endif
    }

    const struct timeval timeout = {
        .tv_sec = CONFIG_TETHER_TCP_IDLE_TIMEOUT_SEC,
        .tv_usec = 0,
    };
    const int keepalive = 1;
    set_socket_option_warning(sock, SOL_SOCKET, SO_RCVTIMEO,
                              &timeout, sizeof(timeout), "SO_RCVTIMEO");
    set_socket_option_warning(sock, SOL_SOCKET, SO_SNDTIMEO,
                              &timeout, sizeof(timeout), "SO_SNDTIMEO");
    /* ESP-IDF 6.0.2's lwIP sockets.h declares SO_SNDBUF unimplemented.
     * CONFIG_LWIP_TCP_SND_BUF_DEFAULT is therefore the supported control. */
    set_socket_option_warning(sock, SOL_SOCKET, SO_KEEPALIVE,
                              &keepalive, sizeof(keepalive), "SO_KEEPALIVE");
#ifdef TCP_KEEPIDLE
    const int keep_idle = CONFIG_TETHER_TCP_IDLE_TIMEOUT_SEC;
    set_socket_option_warning(sock, IPPROTO_TCP, TCP_KEEPIDLE,
                              &keep_idle, sizeof(keep_idle), "TCP_KEEPIDLE");
#endif
#ifdef TCP_KEEPINTVL
    const int keep_interval = 5;
    set_socket_option_warning(sock, IPPROTO_TCP, TCP_KEEPINTVL,
                              &keep_interval, sizeof(keep_interval),
                              "TCP_KEEPINTVL");
#endif
#ifdef TCP_KEEPCNT
    const int keep_count = 3;
    set_socket_option_warning(sock, IPPROTO_TCP, TCP_KEEPCNT,
                              &keep_count, sizeof(keep_count),
                              "TCP_KEEPCNT");
#endif

    const int old_flags = fcntl(sock, F_GETFL, 0);
    if (old_flags < 0 ||
        fcntl(sock, F_SETFL, old_flags | O_NONBLOCK) < 0) {
        close(sock);
        return -1;
    }

    int result =
        connect(sock, (struct sockaddr *)&address, sizeof(address));
    if (result != 0 && errno != EINPROGRESS && errno != EALREADY) {
        close(sock);
        return -1;
    }
    if (result != 0) {
        fd_set writable;
        FD_ZERO(&writable);
        FD_SET(sock, &writable);
        struct timeval connect_timeout = {
            .tv_sec = CONFIG_TETHER_TCP_CONNECT_TIMEOUT_MS / 1000,
            .tv_usec =
                (CONFIG_TETHER_TCP_CONNECT_TIMEOUT_MS % 1000) * 1000,
        };
        result = select(sock + 1, NULL, &writable, NULL, &connect_timeout);
        int socket_error = 0;
        socklen_t error_length = sizeof(socket_error);
        if (result <= 0 || !FD_ISSET(sock, &writable) ||
            getsockopt(sock, SOL_SOCKET, SO_ERROR, &socket_error,
                       &error_length) != 0 ||
            socket_error != 0) {
            if (probe_result && result == 0) {
                *probe_result = IMAGE_SENDER_PROBE_TIMEOUT;
            }
            close(sock);
            return -1;
        }
    }
    if (fcntl(sock, F_SETFL, old_flags) < 0) {
        close(sock);
        return -1;
    }
    if (metrics) {
        metrics->connect_us = esp_timer_get_time() - started;
    }
    return sock;
}

static session_auth_result_t authenticate_server(int sock,
                                                 const tether_runtime_config_t *config,
                                                 session_metrics_t *metrics)
{
    uint8_t hello[256] = {0};
    if (!config || !tether_config_receiver_ready(config)) {
        return SESSION_AUTH_IO_ERROR;
    }
    const size_t id_size = strlen(config->device_id);
    const size_t token_size = strlen(config->tether_auth_token);
    if (id_size > UINT16_MAX || token_size > UINT16_MAX ||
        id_size + token_size + 4U > sizeof(hello)) {
        ESP_LOGE(TAG, "HELLO fields exceed protocol buffer");
        return SESSION_AUTH_IO_ERROR;
    }
    const uint16_t id_len = (uint16_t)id_size;
    const uint16_t token_len = (uint16_t)token_size;
    const uint16_t network_id_len = htons(id_len);
    const uint16_t network_token_len = htons(token_len);
    memcpy(hello, &network_id_len, sizeof(network_id_len));
    memcpy(hello + 2, config->device_id, id_len);
    memcpy(hello + 2 + id_len, &network_token_len,
           sizeof(network_token_len));
    memcpy(hello + 4 + id_len, config->tether_auth_token, token_len);

    const int64_t started = esp_timer_get_time();
    if (!send_frame(sock, MSG_HELLO, hello,
                    (uint32_t)(4U + id_len + token_len))) {
        return SESSION_AUTH_IO_ERROR;
    }
    uint16_t type = 0;
    uint32_t length = 0;
    uint8_t response[16];
    if (!recv_control_frame(sock, &type, response, sizeof(response),
                            &length)) {
        return SESSION_AUTH_IO_ERROR;
    }
    if (metrics) {
        metrics->auth_us = esp_timer_get_time() - started;
    }
    if (type == MSG_AUTH_FAIL) {
        ESP_LOGE(TAG, "receiver rejected tether authentication");
        return SESSION_AUTH_REJECTED;
    }
    if (type != MSG_HELLO_OK || length != 0) {
        return SESSION_AUTH_IO_ERROR;
    }
    return SESSION_AUTH_OK;
}

static job_send_result_t send_job_on_session(int sock,
                                              const transfer_job_t *job)
{
    const uint8_t *cache_data = NULL;
    size_t cache_size = 0;
    if (!transfer_job_payload(job, &cache_data, &cache_size) ||
        job->file_size > SIZE_MAX ||
        cache_size != (size_t)job->file_size) {
        ESP_LOGE(TAG, "invalid prepared PSRAM transfer job: %s",
                 job->filename);
        return JOB_SESSION_ERROR;
    }
    uint8_t begin[256] = {0};
    const size_t filename_size = strlen(job->filename);
    if (filename_size > UINT16_MAX ||
        filename_size + 22U > sizeof(begin)) {
        ESP_LOGE(TAG, "FILE_BEGIN filename exceeds protocol buffer");
        return JOB_SESSION_ERROR;
    }

    const uint64_t network_id = host_to_be64(job->transfer_id);
    const uint64_t network_size = host_to_be64(job->file_size);
    const uint32_t network_crc = htonl(job->crc32);
    const uint16_t network_name_len = htons((uint16_t)filename_size);
    memcpy(begin, &network_id, 8);
    memcpy(begin + 8, &network_size, 8);
    memcpy(begin + 16, &network_crc, 4);
    memcpy(begin + 20, &network_name_len, 2);
    memcpy(begin + 22, job->filename, filename_size);
    if (!send_frame(sock, MSG_FILE_BEGIN, begin,
                    22U + (uint32_t)filename_size)) {
        return JOB_SESSION_ERROR;
    }

    uint16_t type = 0;
    uint32_t length = 0;
    uint8_t response[16];
    if (!recv_control_frame(sock, &type, response, sizeof(response),
                            &length) ||
        length != 0) {
        return JOB_SESSION_ERROR;
    }
    if (type == MSG_SKIP) {
        return JOB_SKIP;
    }
    if (type != MSG_READY) {
        return JOB_SESSION_ERROR;
    }

    bool source_ok = true;
    uint64_t total_read = 0;
    while (total_read < job->file_size) {
        const size_t count = (size_t)MIN(
            (uint64_t)SEND_BUFFER_SIZE, job->file_size - total_read);
        if (!send_frame(sock, MSG_FILE_DATA,
                        cache_data + (size_t)total_read,
                        (uint32_t)count)) {
            source_ok = false;
            break;
        }
        total_read += count;
    }

    if (!source_ok || total_read != job->file_size) {
        if (source_ok) {
            ESP_LOGE(TAG,
                     "PSRAM transfer size changed: %s read=%llu expected=%llu",
                     job->filename, (unsigned long long)total_read,
                     (unsigned long long)job->file_size);
        }
        return JOB_SESSION_ERROR;
    }

    if (!send_frame(sock, MSG_FILE_END, NULL, 0) ||
        !recv_control_frame(sock, &type, response, sizeof(response),
                            &length) ||
        length != 0) {
        return JOB_SESSION_ERROR;
    }
    if (type == MSG_ACK_OK) {
        return JOB_ACK_OK;
    }
    if (type == MSG_ACK_RETRY) {
        return JOB_ACK_RETRY;
    }
    return JOB_SESSION_ERROR;
}

static uint32_t transfer_retry_delay_ms(uint32_t failure_count)
{
    static const uint32_t delays_ms[] =
        {2000, 5000, 10000, 20000, 30000, 60000};
    const size_t count = sizeof(delays_ms) / sizeof(delays_ms[0]);
    const size_t index = failure_count < count ? failure_count : count - 1U;
    return delays_ms[index];
}

static void sender_set_busy(bool busy)
{
    atomic_store_explicit(&s_sender_busy, busy, memory_order_release);
    tether_wifi_notify_transfer_activity();
}

static void close_session(int *sock)
{
    if (sock && *sock >= 0) {
        close(*sock);
        *sock = -1;
    }
}

static void image_sender_task(void *arg)
{
    (void)arg;
    int sock = -1;
    uint32_t session_file_count = 0;
    session_metrics_t session_metrics = {0};
    transfer_job_t *job = NULL;
    bool waiting_for_config_logged = false;

    for (;;) {
        if (!job) {
            const TickType_t wait_ticks =
                sock >= 0
                    ? pdMS_TO_TICKS(CONFIG_TETHER_TCP_IDLE_TIMEOUT_SEC * 1000U)
                    : portMAX_DELAY;
            if (!transfer_queue_receive_ticks(&job, wait_ticks)) {
                if (sock >= 0) {
                    ESP_LOGI(TAG,
                             "persistent TCP idle timeout; closing session");
                    close_session(&sock);
                    session_file_count = 0;
                    memset(&session_metrics, 0, sizeof(session_metrics));
                    (void)tether_wifi_set_transfer_mode(false);
                }
                continue;
            }
        }

        if (!display_ui_transfer_format_matches_filename(job->filename)) {
            ESP_LOGI(TAG,
                     "Deferring %s because the selected transfer format changed",
                     job->filename);
            (void)transfer_job_discard(job);
            job = NULL;
            continue;
        }

        sender_set_busy(true);
        transfer_job_mark_network_state(
            job, TRANSFER_CACHE_NETWORK_QUEUED);
#if CONFIG_LS013B7DH03_UI_ENABLE
        display_ui_notify_file(job->filename, job->file_size,
                               DISPLAY_UI_FILE_SENDING);
#endif
        uint32_t failure_count = job->retry_count;
        for (;;) {
            if (!display_ui_transfer_format_matches_filename(job->filename)) {
                ESP_LOGI(TAG,
                         "Stopping retry for %s because the selected transfer format changed",
                         job->filename);
                close_session(&sock);
                session_file_count = 0;
                memset(&session_metrics, 0, sizeof(session_metrics));
                (void)tether_wifi_set_transfer_mode(false);
                (void)transfer_job_discard(job);
                job = NULL;
                break;
            }
            tether_runtime_config_t runtime_config = {0};
            if (tether_config_snapshot(&runtime_config) != ESP_OK ||
                !tether_config_receiver_ready(&runtime_config)) {
                if (!waiting_for_config_logged) {
                    ESP_LOGW(TAG, "receiver endpoint not configured; queued image remains in PSRAM");
                    waiting_for_config_logged = true;
                }
                close_session(&sock);
                session_file_count = 0;
                (void)tether_config_wait_receiver_ready(1000);
                continue;
            }
            waiting_for_config_logged = false;
            (void)tether_wifi_connect_start();
            if (!tether_wifi_wait_connected(
                    CONFIG_TETHER_TCP_IDLE_TIMEOUT_SEC * 1000U)) {
                ESP_LOGW(TAG, "Wi-Fi wait timed out for %s", job->filename);
                close_session(&sock);
                session_file_count = 0;
                goto retry;
            }
            (void)tether_wifi_set_transfer_mode(true);

            bool reused_connection = sock >= 0 && session_file_count > 0;
            if (sock < 0) {
                memset(&session_metrics, 0, sizeof(session_metrics));
                sock = connect_server(&runtime_config, &session_metrics, NULL);
                if (sock < 0) {
                    goto retry;
                }
                const session_auth_result_t auth =
                    authenticate_server(sock, &runtime_config, &session_metrics);
                if (auth != SESSION_AUTH_OK) {
                    close_session(&sock);
                    if (auth == SESSION_AUTH_REJECTED) {
                        ESP_LOGE(TAG,
                                 "AUTH_FAIL: check TETHER_AUTH_TOKEN and receiver token");
                    }
                    goto retry;
                }
                session_file_count = 0;
                reused_connection = false;
            }

            const int64_t transfer_started = esp_timer_get_time();
            transfer_job_mark_network_state(
                job, TRANSFER_CACHE_NETWORK_SENDING);
            const job_send_result_t result =
                send_job_on_session(sock, job);
            const int64_t transfer_us =
                esp_timer_get_time() - transfer_started;
            if (result == JOB_ACK_OK || result == JOB_SKIP) {
                const bool skipped = result == JOB_SKIP;
                transfer_job_mark_network_state(
                    job, TRANSFER_CACHE_NETWORK_SENT);
                const uint64_t rate_kib =
                    transfer_us > 0 && !skipped
                        ? (job->file_size * 1000000ULL) /
                              ((uint64_t)transfer_us * 1024ULL)
                        : 0;
                session_file_count++;
                ESP_LOGI(TAG,
                         "%s %s source=%s crc=%08lx rate=%lluKiB/s",
                         skipped ? "receiver skipped" : "transferred",
                         job->filename,
                         "PSRAM",
                          (unsigned long)job->crc32,
                          (unsigned long long)rate_kib);
                ESP_LOGI(
                    TAG,
                    "TCP complete file=%s elapsed=%lldms",
                    job->filename, (long long)(transfer_us / 1000));
#if CONFIG_LS013B7DH03_UI_ENABLE
                display_ui_notify_file(job->filename, job->file_size,
                                       DISPLAY_UI_FILE_SENT);
#endif
#if CONFIG_TETHER_RUNTIME_METRICS
                const int64_t now = esp_timer_get_time();
                const uint64_t queue_wait_us =
                    now > job->queued_at_us
                        ? (uint64_t)(now - job->queued_at_us)
                        : 0;
                ESP_LOGI(
                    TAG,
                    "METRIC file=%s connect_ms=%llu auth_ms=%llu tcp_ms=%llu tcp_kib_s=%llu queue_wait_ms=%llu cache=%u/%u transfer_ready=%u retries=%lu reused=%u stack_hwm=%u",
                    job->filename,
                    (unsigned long long)(reused_connection
                                             ? 0
                                             : session_metrics.connect_us / 1000),
                    (unsigned long long)(reused_connection
                                             ? 0
                                             : session_metrics.auth_us / 1000),
                    (unsigned long long)(transfer_us / 1000),
                    (unsigned long long)rate_kib,
                    (unsigned long long)(queue_wait_us / 1000),
                    (unsigned)transfer_cache_used_bytes(),
                    (unsigned)transfer_cache_limit(),
                    (unsigned)transfer_queue_waiting_count(),
                    (unsigned long)failure_count,
                    reused_connection ? 1U : 0U,
                    (unsigned)uxTaskGetStackHighWaterMark(NULL));
#endif
                (void)transfer_job_complete(
                    job,
                    skipped ? TRANSFER_JOB_COMPLETED_SKIP
                            : TRANSFER_JOB_COMPLETED_ACK);
                job = NULL;
                (void)tether_wifi_set_transfer_mode(false);
                break;
            }

            close_session(&sock);
            session_file_count = 0;
            memset(&session_metrics, 0, sizeof(session_metrics));
            if (result == JOB_ACK_RETRY) {
                ESP_LOGW(TAG,
                         "receiver requested ACK_RETRY for %s; reconnecting",
                         job->filename);
            }

retry:
            (void)tether_wifi_set_transfer_mode(false);
            transfer_job_mark_network_state(
                job, TRANSFER_CACHE_NETWORK_RETRYING);
#if CONFIG_LS013B7DH03_UI_ENABLE
            display_ui_notify_file(job->filename, job->file_size,
                                   DISPLAY_UI_FILE_ERROR);
#endif
            if (failure_count < UINT32_MAX) {
                failure_count++;
            }
            job->retry_count = failure_count;
            const uint32_t delay_ms =
                transfer_retry_delay_ms(failure_count > 0
                                            ? failure_count - 1U
                                            : 0);
            ESP_LOGW(TAG, "sender backlog retry for %s in %lus",
                     job->filename, (unsigned long)(delay_ms / 1000U));
            vTaskDelay(pdMS_TO_TICKS(delay_ms));
        }
        sender_set_busy(false);
    }
}

esp_err_t image_sender_start(void)
{
    return xTaskCreatePinnedToCore(image_sender_task, "image_sender",
                                   14336, NULL, 5, NULL, 0) == pdPASS
               ? ESP_OK
               : ESP_ERR_NO_MEM;
}

bool image_sender_busy(void)
{
    return atomic_load_explicit(&s_sender_busy, memory_order_acquire);
}

esp_err_t image_sender_probe_receiver(image_sender_probe_result_t *result)
{
    if (!result) {
        return ESP_ERR_INVALID_ARG;
    }
    *result = IMAGE_SENDER_PROBE_NOT_CONFIGURED;
    tether_runtime_config_t config = {0};
    if (tether_config_snapshot(&config) != ESP_OK ||
        !tether_config_receiver_ready(&config)) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!tether_wifi_connected()) {
        *result = IMAGE_SENDER_PROBE_WIFI_UNAVAILABLE;
        return ESP_ERR_INVALID_STATE;
    }
    session_metrics_t metrics = {0};
    int sock = connect_server(&config, &metrics, result);
    if (sock < 0) {
        return ESP_FAIL;
    }
    const session_auth_result_t auth = authenticate_server(sock, &config, &metrics);
    close(sock);
    if (auth == SESSION_AUTH_REJECTED) {
        *result = IMAGE_SENDER_PROBE_AUTH_REJECTED;
        return ESP_ERR_INVALID_CRC;
    }
    if (auth != SESSION_AUTH_OK) {
        *result = IMAGE_SENDER_PROBE_IO_ERROR;
        return ESP_FAIL;
    }
    *result = IMAGE_SENDER_PROBE_SUCCESS;
    return ESP_OK;
}

#include "transfer_queue.h"

#include "wifi_station.h"

#include <stdatomic.h>
#include <string.h>

#include "esp_crc.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/queue.h"
#include "freertos/task.h"

static const char *TAG = "TETHER_QUEUE";

#define CACHE_ALLOCATION_RECORDS 64

#ifndef CONFIG_TETHER_TRANSFER_JOB_POOL_SIZE
#define CONFIG_TETHER_TRANSFER_JOB_POOL_SIZE 8
#endif

#if CONFIG_TETHER_RUNTIME_METRICS
#define TETHER_METRIC_NOW_US() esp_timer_get_time()
#else
#define TETHER_METRIC_NOW_US() ((int64_t)0)
#endif

typedef struct {
    uint8_t *data;
    size_t size;
    uint64_t transfer_id;
    int64_t allocated_at_us;
    int64_t usb_complete_us;
    int64_t queue_handoff_us;
    int64_t tcp_start_us;
    int64_t tcp_ack_us;
    transfer_cache_network_state_t network_state;
} transfer_cache_record_t;

static QueueHandle_t s_free_queue;
static QueueHandle_t s_ready_queue;
static transfer_job_t s_job_pool[CONFIG_TETHER_TRANSFER_JOB_POOL_SIZE];
static atomic_bool s_job_in_use[CONFIG_TETHER_TRANSFER_JOB_POOL_SIZE];
static atomic_size_t s_cache_used;
static portMUX_TYPE s_cache_record_lock = portMUX_INITIALIZER_UNLOCKED;
static transfer_cache_record_t s_cache_records[CACHE_ALLOCATION_RECORDS];
static bool s_pool_initialized;

static bool transfer_job_pool_index(const transfer_job_t *job, size_t *index)
{
    if (!job) {
        return false;
    }
    const uintptr_t start = (uintptr_t)&s_job_pool[0];
    const uintptr_t end =
        (uintptr_t)&s_job_pool[CONFIG_TETHER_TRANSFER_JOB_POOL_SIZE];
    const uintptr_t address = (uintptr_t)job;
    if (address < start || address >= end ||
        ((address - start) % sizeof(s_job_pool[0])) != 0) {
        return false;
    }
    if (index) {
        *index = (address - start) / sizeof(s_job_pool[0]);
    }
    return true;
}

static transfer_cache_record_t *cache_record_find_locked(const uint8_t *data)
{
    if (!data) {
        return NULL;
    }
    for (size_t i = 0; i < CACHE_ALLOCATION_RECORDS; i++) {
        if (s_cache_records[i].data == data) {
            return &s_cache_records[i];
        }
    }
    return NULL;
}

static bool cache_record_add(uint8_t *data, size_t size)
{
    bool added = false;
    taskENTER_CRITICAL(&s_cache_record_lock);
    for (size_t i = 0; i < CACHE_ALLOCATION_RECORDS; i++) {
        if (!s_cache_records[i].data) {
            s_cache_records[i] = (transfer_cache_record_t) {
                .data = data,
                .size = size,
                .allocated_at_us = esp_timer_get_time(),
            };
            added = true;
            break;
        }
    }
    taskEXIT_CRITICAL(&s_cache_record_lock);
    return added;
}

static transfer_job_t *transfer_job_acquire(TickType_t timeout_ticks)
{
    transfer_job_t *job = NULL;
    if (!s_free_queue ||
        xQueueReceive(s_free_queue, &job, timeout_ticks) != pdTRUE) {
        ESP_LOGW(TAG, "transfer job pool exhausted (ready=%u)",
                 (unsigned)transfer_queue_waiting_count());
        return NULL;
    }

    size_t index = 0;
    if (!transfer_job_pool_index(job, &index) ||
        atomic_exchange_explicit(&s_job_in_use[index], true,
                                 memory_order_acq_rel)) {
        ESP_LOGE(TAG, "transfer free-pool corruption detected");
        return NULL;
    }
    memset(job, 0, sizeof(*job));
    return job;
}

static void transfer_job_recycle(transfer_job_t *job, bool release_cache)
{
    size_t index = 0;
    if (!transfer_job_pool_index(job, &index)) {
        ESP_LOGE(TAG, "attempted to release a non-pool transfer job");
        return;
    }

    bool expected = true;
    if (!atomic_compare_exchange_strong_explicit(
            &s_job_in_use[index], &expected, false,
            memory_order_acq_rel, memory_order_acquire)) {
        ESP_LOGE(TAG, "double release of transfer job slot %u",
                 (unsigned)index);
        return;
    }

    uint8_t *cache_data = release_cache ? job->cache_data : NULL;
    const size_t cache_size = release_cache ? job->cache_size : 0;
    memset(job, 0, sizeof(*job));
    if (cache_data) {
        transfer_cache_release(cache_data, cache_size);
    }
    if (!s_free_queue ||
        xQueueSend(s_free_queue, &job, portMAX_DELAY) != pdTRUE) {
        ESP_LOGE(TAG, "failed to return transfer job slot %u",
                 (unsigned)index);
    }
}

static uint64_t make_transfer_id(const transfer_job_t *job)
{
    uint64_t hash = 1469598103934665603ULL;
    const uint8_t *parts[] = {
        (const uint8_t *)job->filename,
        (const uint8_t *)&job->file_size,
        (const uint8_t *)&job->crc32,
    };
    const size_t lengths[] = {
        strlen(job->filename), sizeof(job->file_size), sizeof(job->crc32)
    };
    for (size_t p = 0; p < 3; p++) {
        for (size_t i = 0; i < lengths[p]; i++) {
            hash ^= parts[p][i];
            hash *= 1099511628211ULL;
        }
    }
    return hash;
}

uint32_t transfer_crc32_update(uint32_t crc, const uint8_t *data, size_t len)
{
    while (len > 0) {
        const uint32_t chunk = len > UINT32_MAX ? UINT32_MAX : (uint32_t)len;
        crc = esp_crc32_le(crc, data, chunk);
        data += chunk;
        len -= chunk;
    }
    return crc;
}

size_t transfer_cache_limit(void)
{
#if CONFIG_TETHER_ENABLE && CONFIG_SPIRAM
    const size_t megabyte = 1024U * 1024U;
    if ((size_t)CONFIG_TETHER_PSRAM_CACHE_MB > SIZE_MAX / megabyte) {
        return SIZE_MAX;
    }
    return (size_t)CONFIG_TETHER_PSRAM_CACHE_MB * megabyte;
#else
    return 0;
#endif
}

uint8_t *transfer_cache_alloc(size_t size)
{
#if CONFIG_TETHER_ENABLE && CONFIG_SPIRAM
    const size_t limit = transfer_cache_limit();
    if (size == 0 || size > limit) {
        ESP_LOGW(TAG,
                 "PSRAM image exceeds cache limit: request=%u used=%u limit=%u",
                 (unsigned)size, (unsigned)transfer_cache_used_bytes(),
                 (unsigned)limit);
        return NULL;
    }

    size_t used = atomic_load_explicit(&s_cache_used, memory_order_relaxed);
    do {
        if (used > limit || size > limit - used) {
            ESP_LOGW(TAG,
                     "PSRAM cache is full: request=%u used=%u limit=%u",
                     (unsigned)size, (unsigned)used, (unsigned)limit);
            return NULL;
        }
    } while (!atomic_compare_exchange_weak_explicit(
        &s_cache_used, &used, used + size,
        memory_order_acq_rel, memory_order_relaxed));

    uint8_t *data = heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!data) {
        atomic_fetch_sub_explicit(&s_cache_used, size, memory_order_release);
        ESP_LOGW(TAG,
                 "PSRAM allocation failed: size=%u free=%u largest=%u",
                 (unsigned)size,
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM));
    } else if (!cache_record_add(data, size)) {
        heap_caps_free(data);
        data = NULL;
        atomic_fetch_sub_explicit(&s_cache_used, size, memory_order_release);
        ESP_LOGE(TAG, "PSRAM allocation registry exhausted");
    }
    return data;
#else
    (void)size;
    return NULL;
#endif
}

void transfer_cache_release(uint8_t *data, size_t size)
{
    if (!data) {
        return;
    }

    transfer_cache_record_t released = {0};
    bool found = false;
    taskENTER_CRITICAL(&s_cache_record_lock);
    transfer_cache_record_t *record = cache_record_find_locked(data);
    if (record) {
        released = *record;
        memset(record, 0, sizeof(*record));
        found = true;
    }
    taskEXIT_CRITICAL(&s_cache_record_lock);

    if (!found) {
        ESP_LOGE(TAG, "PSRAM double release or foreign pointer prevented: %p",
                 (void *)data);
        return;
    }
    if (size != released.size) {
        ESP_LOGE(TAG, "PSRAM release size corrected: supplied=%u recorded=%u",
                 (unsigned)size, (unsigned)released.size);
    }
    heap_caps_free(data);

    size_t used = atomic_load_explicit(&s_cache_used, memory_order_acquire);
    for (;;) {
        if (released.size > used) {
            ESP_LOGE(TAG,
                     "PSRAM accounting underflow prevented: release=%u used=%u",
                     (unsigned)released.size, (unsigned)used);
            atomic_store_explicit(&s_cache_used, 0, memory_order_release);
            break;
        }
        if (atomic_compare_exchange_weak_explicit(
                &s_cache_used, &used, used - released.size,
                memory_order_acq_rel, memory_order_acquire)) {
            break;
        }
    }

    const int64_t now = esp_timer_get_time();
    const int64_t lifetime_us =
        now > released.allocated_at_us ? now - released.allocated_at_us : 0;
    ESP_LOGI(TAG, "CACHE final release id=%016llx lifetime=%lldms",
             (unsigned long long)released.transfer_id,
             (long long)(lifetime_us / 1000));
#if CONFIG_TETHER_RUNTIME_METRICS
    ESP_LOGI(TAG,
             "METRIC id=%016llx usb_complete_us=%lld queue_handoff_us=%lld "
             "tcp_start_us=%lld tcp_ack_us=%lld cache_final_release_us=%lld",
             (unsigned long long)released.transfer_id,
             (long long)released.usb_complete_us,
             (long long)released.queue_handoff_us,
             (long long)released.tcp_start_us,
             (long long)released.tcp_ack_us,
             (long long)now);
#endif
}

void transfer_cache_mark_usb_complete(uint8_t *data)
{
    taskENTER_CRITICAL(&s_cache_record_lock);
    transfer_cache_record_t *record = cache_record_find_locked(data);
    if (record && record->usb_complete_us == 0) {
        record->usb_complete_us = esp_timer_get_time();
    }
    taskEXIT_CRITICAL(&s_cache_record_lock);
}

void transfer_cache_mark_handoff(uint8_t *data, uint64_t transfer_id)
{
    taskENTER_CRITICAL(&s_cache_record_lock);
    transfer_cache_record_t *record = cache_record_find_locked(data);
    if (record) {
        record->transfer_id = transfer_id;
        if (record->queue_handoff_us == 0) {
            record->queue_handoff_us = esp_timer_get_time();
        }
        if (record->network_state == TRANSFER_CACHE_NETWORK_UNKNOWN) {
            record->network_state = TRANSFER_CACHE_NETWORK_QUEUED;
        }
    }
    taskEXIT_CRITICAL(&s_cache_record_lock);
}

void transfer_cache_mark_network_state(uint8_t *data,
                                       transfer_cache_network_state_t state)
{
    if (!data) {
        return;
    }
    taskENTER_CRITICAL(&s_cache_record_lock);
    transfer_cache_record_t *record = cache_record_find_locked(data);
    if (record) {
        record->network_state = state;
        const int64_t now = esp_timer_get_time();
        if (state == TRANSFER_CACHE_NETWORK_SENDING &&
            record->tcp_start_us == 0) {
            record->tcp_start_us = now;
        } else if (state == TRANSFER_CACHE_NETWORK_SENT) {
            record->tcp_ack_us = now;
        }
    }
    taskEXIT_CRITICAL(&s_cache_record_lock);
}

esp_err_t transfer_queue_start(void)
{
    if (s_pool_initialized) {
        return ESP_OK;
    }
    if (!s_free_queue) {
        s_free_queue = xQueueCreate(CONFIG_TETHER_TRANSFER_JOB_POOL_SIZE,
                                    sizeof(transfer_job_t *));
    }
    if (!s_ready_queue) {
        s_ready_queue = xQueueCreate(CONFIG_TETHER_TRANSFER_JOB_POOL_SIZE,
                                     sizeof(transfer_job_t *));
    }
    if (!s_free_queue || !s_ready_queue) {
        ESP_LOGE(TAG, "transfer pointer-pool initialization failed");
        return ESP_ERR_NO_MEM;
    }

    for (size_t i = 0; i < CONFIG_TETHER_TRANSFER_JOB_POOL_SIZE; i++) {
        transfer_job_t *job = &s_job_pool[i];
        memset(job, 0, sizeof(*job));
        atomic_store_explicit(&s_job_in_use[i], false, memory_order_release);
        if (xQueueSend(s_free_queue, &job, 0) != pdTRUE) {
            ESP_LOGE(TAG, "failed to seed transfer job pool at slot %u",
                     (unsigned)i);
            return ESP_FAIL;
        }
    }
    s_pool_initialized = true;
    ESP_LOGI(TAG, "PSRAM transfer pool ready: %u jobs, cache limit=%u bytes",
             (unsigned)CONFIG_TETHER_TRANSFER_JOB_POOL_SIZE,
             (unsigned)transfer_cache_limit());
    return ESP_OK;
}

esp_err_t transfer_queue_submit_ready_wait(const char *filename,
                                           uint64_t file_size,
                                           uint32_t crc32,
                                           uint8_t *cache_data,
                                           size_t cache_size,
                                           TickType_t timeout_ticks)
{
    if (!s_pool_initialized || !filename || filename[0] == '\0' ||
        !cache_data || file_size == 0 || file_size > SIZE_MAX ||
        cache_size != (size_t)file_size) {
        return ESP_ERR_INVALID_ARG;
    }

    transfer_job_t *job = transfer_job_acquire(timeout_ticks);
    if (!job) {
        return ESP_ERR_TIMEOUT;
    }
    strlcpy(job->filename, filename, sizeof(job->filename));
    job->file_size = file_size;
    job->crc32 = crc32;
    job->cache_data = cache_data;
    job->cache_size = cache_size;
    job->transfer_id = make_transfer_id(job);
    job->queued_at_us = TETHER_METRIC_NOW_US();

    if (xQueueSend(s_ready_queue, &job, 0) != pdTRUE) {
        job->cache_data = NULL;
        job->cache_size = 0;
        transfer_job_recycle(job, false);
        ESP_LOGE(TAG, "ready pointer queue rejected an acquired transfer job");
        return ESP_FAIL;
    }

    transfer_cache_mark_handoff(cache_data, job->transfer_id);
    ESP_LOGI(TAG, "queued %s size=%llu source=PSRAM crc=%08lx",
             job->filename, (unsigned long long)job->file_size,
             (unsigned long)job->crc32);
    tether_wifi_notify_transfer_activity();
    (void)tether_wifi_connect_start();
    return ESP_OK;
}

void transfer_job_release(transfer_job_t *job)
{
    transfer_job_recycle(job, true);
}

bool transfer_queue_receive_ticks(transfer_job_t **job,
                                  TickType_t timeout_ticks)
{
    if (job) {
        *job = NULL;
    }
    return s_ready_queue && job &&
           xQueueReceive(s_ready_queue, job, timeout_ticks) == pdTRUE;
}

size_t transfer_queue_waiting_count(void)
{
    return s_ready_queue ? (size_t)uxQueueMessagesWaiting(s_ready_queue) : 0;
}

bool transfer_queue_empty(void)
{
    return transfer_queue_waiting_count() == 0;
}

size_t transfer_cache_used_bytes(void)
{
    return atomic_load_explicit(&s_cache_used, memory_order_acquire);
}

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "freertos/FreeRTOS.h"

typedef struct {
    char filename[128];
    uint64_t file_size;
    uint32_t crc32;
    uint64_t transfer_id;
    uint8_t *cache_data;
    size_t cache_size;
    int64_t queued_at_us;
    uint32_t retry_count;
} transfer_job_t;

typedef enum {
    TRANSFER_CACHE_NETWORK_UNKNOWN = 0,
    TRANSFER_CACHE_NETWORK_QUEUED,
    TRANSFER_CACHE_NETWORK_SENDING,
    TRANSFER_CACHE_NETWORK_SENT,
    TRANSFER_CACHE_NETWORK_RETRYING,
} transfer_cache_network_state_t;

esp_err_t transfer_queue_start(void);

/* Takes ownership of cache_data only when ESP_OK is returned. */
esp_err_t transfer_queue_submit_ready_wait(const char *filename,
                                           uint64_t file_size,
                                           uint32_t crc32,
                                           uint8_t *cache_data,
                                           size_t cache_size,
                                           TickType_t timeout_ticks);

void transfer_job_release(transfer_job_t *job);
bool transfer_queue_receive_ticks(transfer_job_t **job,
                                  TickType_t timeout_ticks);
size_t transfer_queue_waiting_count(void);
bool transfer_queue_empty(void);

uint32_t transfer_crc32_update(uint32_t crc, const uint8_t *data, size_t len);
uint8_t *transfer_cache_alloc(size_t size);
void transfer_cache_release(uint8_t *data, size_t size);
size_t transfer_cache_limit(void);
size_t transfer_cache_used_bytes(void);
void transfer_cache_mark_usb_complete(uint8_t *data);
void transfer_cache_mark_handoff(uint8_t *data, uint64_t transfer_id);
void transfer_cache_mark_network_state(uint8_t *data,
                                       transfer_cache_network_state_t state);

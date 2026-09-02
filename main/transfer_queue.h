#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "freertos/FreeRTOS.h"

typedef struct {
    uint64_t handle;
} transfer_receiving_image_t;

typedef struct {
    uint64_t handle;
} transfer_validated_image_t;

typedef struct {
    char filename[128];
    uint64_t file_size;
    uint32_t crc32;
    uint64_t transfer_id;
    uint64_t image_handle;
    int64_t queued_at_us;
    uint32_t retry_count;
} transfer_job_t;

typedef enum {
    TRANSFER_JOB_COMPLETED_ACK = 1,
    TRANSFER_JOB_COMPLETED_SKIP = 2,
} transfer_job_completion_t;

typedef enum {
    TRANSFER_CACHE_NETWORK_UNKNOWN = 0,
    TRANSFER_CACHE_NETWORK_QUEUED,
    TRANSFER_CACHE_NETWORK_SENDING,
    TRANSFER_CACHE_NETWORK_SENT,
    TRANSFER_CACHE_NETWORK_RETRYING,
} transfer_cache_network_state_t;

esp_err_t transfer_queue_start(void);

/* write_data is mutable only while image remains a ReceivingImage. */
esp_err_t transfer_image_receive_begin(size_t capacity,
                                       transfer_receiving_image_t *image,
                                       uint8_t **write_data);
/* On success receiving is invalidated and validated becomes immutable. */
esp_err_t transfer_image_validate(transfer_receiving_image_t *receiving,
                                  size_t validated_size,
                                  bool size_valid,
                                  bool content_valid,
                                  transfer_validated_image_t *validated);
void transfer_receiving_image_discard(transfer_receiving_image_t *image);
void transfer_validated_image_discard(transfer_validated_image_t *image);

/* Takes ownership of validated only when ESP_OK is returned. */
esp_err_t transfer_queue_submit_ready_wait(const char *filename,
                                           uint64_t file_size,
                                           uint32_t crc32,
                                           transfer_validated_image_t *validated,
                                           TickType_t timeout_ticks);

esp_err_t transfer_job_complete(transfer_job_t *job,
                                transfer_job_completion_t completion);
esp_err_t transfer_job_discard(transfer_job_t *job);
/* Immutable zero-copy view; valid until this job is completed or discarded. */
bool transfer_job_payload(const transfer_job_t *job,
                          const uint8_t **data,
                          size_t *size);
void transfer_job_mark_network_state(transfer_job_t *job,
                                     transfer_cache_network_state_t state);

/* Compatibility entry point: an unacknowledged release is an explicit discard. */
void transfer_job_release(transfer_job_t *job);
bool transfer_queue_receive_ticks(transfer_job_t **job,
                                  TickType_t timeout_ticks);
size_t transfer_queue_waiting_count(void);
bool transfer_queue_empty(void);

uint32_t transfer_crc32_update(uint32_t crc, const uint8_t *data, size_t len);
size_t transfer_cache_limit(void);
size_t transfer_cache_used_bytes(void);

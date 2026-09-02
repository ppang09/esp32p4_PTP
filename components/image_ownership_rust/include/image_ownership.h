#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    IMAGE_OWNERSHIP_OK = 0,
    IMAGE_OWNERSHIP_INVALID_ARGUMENT = 1,
    IMAGE_OWNERSHIP_INVALID_STATE = 2,
    IMAGE_OWNERSHIP_NO_SLOT = 3,
};

enum {
    IMAGE_OWNERSHIP_ACK = 1,
    IMAGE_OWNERSHIP_SKIP = 2,
};

int32_t image_ownership_receiving_register(uint8_t *data,
                                           size_t capacity,
                                           uint64_t *handle);
int32_t image_ownership_receiving_view(uint64_t handle,
                                       uint8_t **data,
                                       size_t *capacity);
int32_t image_ownership_validate(uint64_t handle,
                                 size_t length,
                                 uint8_t size_valid,
                                 uint8_t content_valid);
int32_t image_ownership_validated_view(uint64_t handle,
                                       const uint8_t **data,
                                       size_t *length);
int32_t image_ownership_queue_submit(uint64_t handle);
int32_t image_ownership_queue_rollback(uint64_t handle);
int32_t image_ownership_transfer_view(uint64_t handle,
                                      const uint8_t **data,
                                      size_t *length);
int32_t image_ownership_ack_release(uint64_t handle, uint32_t outcome);
int32_t image_ownership_discard(uint64_t handle);

/* C allocator callback used only by Rust final-state release. */
void transfer_cache_release_owned(uint8_t *data, size_t size);

#ifdef __cplusplus
}
#endif

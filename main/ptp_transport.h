#pragma once

#include "ptp_internal.h"

typedef struct {
    usb_transfer_t *transfer;
    transfer_wait_ctx_t wait;
    size_t capacity;
    bool in_flight;
} ptp_sync_slot_t;

typedef struct {
    usb_transfer_t *transfer;
    transfer_wait_ctx_t wait;
    uint32_t sequence;
    size_t useful_requested;
    bool submitted;
} ptp_stream_slot_t;

typedef struct {
    ptp_stream_slot_t slot[PTP_STREAM_BUFFER_COUNT];
    uint32_t next_sequence;
} ptp_stream_pipe_t;

extern uint8_t *s_ptp_event_buffer;
extern uint8_t *s_ptp_metadata_buffer;
extern ptp_sync_slot_t s_bulk_out_slot;
extern ptp_sync_slot_t s_bulk_in_slot;
extern ptp_stream_pipe_t s_ptp_stream_pipe;
extern bool s_ptp_stream_pipe_ready;

esp_err_t ptp_metadata_buffer_init(void);

uint16_t le16_read(const uint8_t *p);
uint32_t le32_read(const uint8_t *p);
void le32_write(uint8_t *p, uint32_t v);

const char *ptp_rc_to_str(uint16_t rc);
void log_hex(const char *label, const uint8_t *data, size_t len, size_t max_len);
void usb_str_desc_to_ascii(const usb_str_desc_t *str_desc,
                           char *out,
                           size_t out_size);

void ptp_sync_slot_deinit(ptp_sync_slot_t *slot);
esp_err_t ptp_sync_slots_init(void);
void ptp_stream_pipe_deinit(ptp_stream_pipe_t *pipe);
esp_err_t ptp_stream_pipe_init(ptp_stream_pipe_t *pipe);
esp_err_t ptp_stream_submit_slot(ptp_dev_t *dev,
                                 ptp_stream_slot_t *slot,
                                 size_t useful_requested,
                                 size_t transfer_bytes,
                                 uint32_t sequence,
                                 uint32_t timeout_ms);
esp_err_t ptp_stream_wait_sequence(ptp_dev_t *dev,
                                   ptp_stream_pipe_t *pipe,
                                   uint32_t sequence,
                                   const uint8_t **data,
                                   size_t *actual_len,
                                   ptp_stream_slot_t **completed_slot,
                                   uint32_t timeout_ms);
void ptp_stream_cancel_all(ptp_dev_t *dev, ptp_stream_pipe_t *pipe);
esp_err_t ptp_stream_read_single(ptp_dev_t *dev,
                                 ptp_stream_pipe_t *pipe,
                                 size_t wanted_len,
                                 const uint8_t **data,
                                 size_t *actual_len,
                                 uint32_t timeout_ms);

esp_err_t ptp_send_command(ptp_dev_t *dev,
                           uint16_t opcode,
                           uint32_t transaction_id,
                           const uint32_t *params,
                           size_t param_count);
esp_err_t ptp_send_data(ptp_dev_t *dev,
                        uint16_t opcode,
                        uint32_t transaction_id,
                        const uint8_t *payload,
                        size_t payload_length);
esp_err_t ptp_parse_container_header(const uint8_t *buf,
                                     size_t len,
                                     ptp_container_t *out);
esp_err_t ptp_read_container(ptp_dev_t *dev,
                             ptp_container_t *out,
                             uint8_t *payload_buf,
                             size_t payload_buf_size,
                             size_t *payload_len);
esp_err_t ptp_validate_response(const ptp_container_t *resp,
                                uint16_t expected_opcode,
                                uint32_t expected_transaction_id);
uint32_t ptp_next_transaction_id(ptp_dev_t *dev);
esp_err_t ptp_read_final_response_code(ptp_dev_t *dev,
                                       uint16_t expected_opcode,
                                       uint32_t expected_transaction_id,
                                       const char *label,
                                       uint16_t *response_code);
esp_err_t ptp_read_final_response(ptp_dev_t *dev,
                                  uint16_t expected_opcode,
                                  uint32_t expected_transaction_id,
                                  const char *label);
esp_err_t ptp_get_device_info(ptp_dev_t *dev);
esp_err_t ptp_open_session(ptp_dev_t *dev, uint32_t session_id);

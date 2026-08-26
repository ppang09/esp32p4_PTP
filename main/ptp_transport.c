#include "ptp_transport.h"

static const char *TAG = "CANON_PTP";

uint8_t *s_ptp_event_buffer;
uint8_t *s_ptp_metadata_buffer;
ptp_sync_slot_t s_bulk_out_slot;
ptp_sync_slot_t s_bulk_in_slot;
ptp_stream_pipe_t s_ptp_stream_pipe;
bool s_ptp_stream_pipe_ready;

static bool ptp_metadata_buffers_alloc(uint32_t caps)
{
    uint8_t *event_buffer = heap_caps_malloc(PTP_EOS_EVENT_BUF_SIZE, caps);
    uint8_t *metadata_buffer = heap_caps_malloc(PTP_METADATA_BUF_SIZE, caps);
    if (!event_buffer || !metadata_buffer) {
        heap_caps_free(event_buffer);
        heap_caps_free(metadata_buffer);
        return false;
    }

    s_ptp_event_buffer = event_buffer;
    s_ptp_metadata_buffer = metadata_buffer;
    return true;
}

esp_err_t ptp_metadata_buffer_init(void)
{
    if (s_ptp_event_buffer && s_ptp_metadata_buffer) {
        return ESP_OK;
    }

    heap_caps_free(s_ptp_event_buffer);
    heap_caps_free(s_ptp_metadata_buffer);
    s_ptp_event_buffer = NULL;
    s_ptp_metadata_buffer = NULL;

#if CONFIG_SPIRAM
    const uint32_t psram_caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
    const size_t psram_total = heap_caps_get_total_size(psram_caps);
    if (psram_total > 0 && ptp_metadata_buffers_alloc(psram_caps)) {
        ESP_LOGI(TAG,
                 "Reusable PTP metadata buffers ready in PSRAM: event=%u metadata=%u",
                 (unsigned)PTP_EOS_EVENT_BUF_SIZE,
                 (unsigned)PTP_METADATA_BUF_SIZE);
        return ESP_OK;
    }

    ESP_LOGW(TAG,
             "PSRAM unavailable for PTP buffers; falling back to internal RAM "
             "(total=%u free=%u largest=%u)",
             (unsigned)psram_total,
             (unsigned)heap_caps_get_free_size(psram_caps),
             (unsigned)heap_caps_get_largest_free_block(psram_caps));
#endif

    const uint32_t internal_caps = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
    if (!ptp_metadata_buffers_alloc(internal_caps)) {
        ESP_LOGE(TAG,
                 "Cannot allocate reusable PTP buffers "
                 "(event=%u metadata=%u internal_free=%u internal_largest=%u)",
                 (unsigned)PTP_EOS_EVENT_BUF_SIZE,
                 (unsigned)PTP_METADATA_BUF_SIZE,
                 (unsigned)heap_caps_get_free_size(internal_caps),
                 (unsigned)heap_caps_get_largest_free_block(internal_caps));
        return ESP_ERR_NO_MEM;
    }

    ESP_LOGW(TAG,
             "Reusable PTP metadata buffers ready in internal RAM fallback: "
             "event=%u metadata=%u",
             (unsigned)PTP_EOS_EVENT_BUF_SIZE,
             (unsigned)PTP_METADATA_BUF_SIZE);
    return ESP_OK;
}


/* ---------- Little-endian helpers: safe for unaligned buffers ---------- */

uint16_t le16_read(const uint8_t *p)
{
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

uint32_t le32_read(const uint8_t *p)
{
    return (uint32_t)p[0]
         | ((uint32_t)p[1] << 8)
         | ((uint32_t)p[2] << 16)
         | ((uint32_t)p[3] << 24);
}

static void le16_write(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xff);
    p[1] = (uint8_t)((v >> 8) & 0xff);
}

void le32_write(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xff);
    p[1] = (uint8_t)((v >> 8) & 0xff);
    p[2] = (uint8_t)((v >> 16) & 0xff);
    p[3] = (uint8_t)((v >> 24) & 0xff);
}

/* ---------- Logging helpers ---------- */

const char *ptp_rc_to_str(uint16_t rc)
{
    switch (rc) {
    case PTP_RC_OK: return "OK";
    case PTP_RC_GeneralError: return "GeneralError";
    case PTP_RC_SessionNotOpen: return "SessionNotOpen";
    case PTP_RC_InvalidTransactionID: return "InvalidTransactionID";
    case PTP_RC_OperationNotSupported: return "OperationNotSupported";
    case PTP_RC_DeviceBusy: return "DeviceBusy";
    default: return "Unknown/vendor-specific";
    }
}

static const char *usb_transfer_status_to_str(usb_transfer_status_t st)
{
    switch (st) {
    case USB_TRANSFER_STATUS_COMPLETED: return "COMPLETED";
    case USB_TRANSFER_STATUS_ERROR: return "ERROR";
    case USB_TRANSFER_STATUS_TIMED_OUT: return "TIMED_OUT";
    case USB_TRANSFER_STATUS_CANCELED: return "CANCELED";
    case USB_TRANSFER_STATUS_STALL: return "STALL";
    case USB_TRANSFER_STATUS_OVERFLOW: return "OVERFLOW";
    case USB_TRANSFER_STATUS_SKIPPED: return "SKIPPED";
    case USB_TRANSFER_STATUS_NO_DEVICE: return "NO_DEVICE";
    default: return "UNKNOWN";
    }
}

static esp_err_t status_to_esp_err(usb_transfer_status_t st)
{
    switch (st) {
    case USB_TRANSFER_STATUS_COMPLETED:
        return ESP_OK;
    case USB_TRANSFER_STATUS_TIMED_OUT:
        return ESP_ERR_TIMEOUT;
    case USB_TRANSFER_STATUS_NO_DEVICE:
        return ESP_ERR_INVALID_STATE;
    case USB_TRANSFER_STATUS_STALL:
        return ESP_ERR_INVALID_RESPONSE;
    case USB_TRANSFER_STATUS_OVERFLOW:
        return ESP_ERR_INVALID_SIZE;
    case USB_TRANSFER_STATUS_CANCELED:
        return ESP_ERR_INVALID_STATE;
    case USB_TRANSFER_STATUS_ERROR:
    case USB_TRANSFER_STATUS_SKIPPED:
    default:
        return ESP_FAIL;
    }
}

void log_hex(const char *label, const uint8_t *data, size_t len, size_t max_len)
{
    const size_t dump_len = MIN(len, max_len);
    ESP_LOGD(TAG, "%s len=%u dump=%u", label, (unsigned)len, (unsigned)dump_len);
    if (dump_len > 0) {
        ESP_LOG_BUFFER_HEXDUMP(TAG, data, dump_len, ESP_LOG_DEBUG);
    }
}

void usb_str_desc_to_ascii(const usb_str_desc_t *str_desc, char *out, size_t out_size)
{
    if (!out || out_size == 0) {
        return;
    }
    out[0] = '\0';
    if (!str_desc || str_desc->bLength < USB_STR_DESC_SIZE) {
        return;
    }

    const size_t char_count = (str_desc->bLength - USB_STR_DESC_SIZE) / 2;
    const size_t copy_count = MIN(char_count, out_size - 1);
    for (size_t i = 0; i < copy_count; i++) {
        const uint16_t wc = str_desc->wData[i];
        out[i] = (wc >= 0x20 && wc <= 0x7e) ? (char)wc : '?';
    }
    out[copy_count] = '\0';
}


/* ---------- USB transfer sync wrapper ---------- */

static void transfer_complete_cb(usb_transfer_t *transfer)
{
    transfer_wait_ctx_t *ctx = (transfer_wait_ctx_t *)transfer->context;
    if (!ctx) {
        return;
    }
    ctx->status = transfer->status;
    ctx->actual_num_bytes = transfer->actual_num_bytes;
    ctx->completed = true;
    xSemaphoreGive(ctx->done_sem);
}

static esp_err_t pump_client_until_done(ptp_dev_t *dev,
                                        transfer_wait_ctx_t *ctx,
                                        uint8_t ep,
                                        uint32_t timeout_ms)
{
    const TickType_t start = xTaskGetTickCount();
    const TickType_t timeout_ticks = pdMS_TO_TICKS(timeout_ms);
    const bool wait_forever = (timeout_ms == 0);

    while (!ctx->completed && (wait_forever || ((xTaskGetTickCount() - start) <= timeout_ticks))) {
        if (xSemaphoreTake(ctx->done_sem, 0) == pdTRUE) {
            break;
        }
        esp_err_t err = usb_host_client_handle_events(dev->client_hdl, pdMS_TO_TICKS(20));
        if (err != ESP_OK && err != ESP_ERR_TIMEOUT) {
            ESP_LOGW(TAG, "usb_host_client_handle_events while waiting failed: %s", esp_err_to_name(err));
        }
        if (xSemaphoreTake(ctx->done_sem, 0) == pdTRUE) {
            break;
        }
    }

    if (!ctx->completed) {
        ESP_LOGE(TAG, "Transfer timeout on ep=0x%02x; halting/flushing", ep);
        if (dev->dev_hdl) {
            esp_err_t hret = usb_host_endpoint_halt(dev->dev_hdl, ep);
            if (hret != ESP_OK) {
                ESP_LOGW(TAG, "usb_host_endpoint_halt(0x%02x) failed: %s", ep, esp_err_to_name(hret));
            }
            esp_err_t fret = usb_host_endpoint_flush(dev->dev_hdl, ep);
            if (fret != ESP_OK) {
                ESP_LOGW(TAG, "usb_host_endpoint_flush(0x%02x) failed: %s", ep, esp_err_to_name(fret));
            }
        }

        const TickType_t cancel_start = xTaskGetTickCount();
        while (!ctx->completed && ((xTaskGetTickCount() - cancel_start) <= pdMS_TO_TICKS(1000))) {
            esp_err_t err = usb_host_client_handle_events(dev->client_hdl, pdMS_TO_TICKS(20));
            if (err != ESP_OK && err != ESP_ERR_TIMEOUT) {
                ESP_LOGW(TAG, "usb_host_client_handle_events during cancel failed: %s", esp_err_to_name(err));
            }
            (void)xSemaphoreTake(ctx->done_sem, 0);
        }

        if (!ctx->completed) {
            ESP_LOGE(TAG, "Transfer cancel did not complete quickly on ep=0x%02x; waiting until callback to avoid freeing an in-flight transfer", ep);
            while (!ctx->completed) {
                esp_err_t err = usb_host_client_handle_events(dev->client_hdl, pdMS_TO_TICKS(100));
                if (err != ESP_OK && err != ESP_ERR_TIMEOUT) {
                    ESP_LOGW(TAG, "usb_host_client_handle_events during forced wait failed: %s", esp_err_to_name(err));
                }
                (void)xSemaphoreTake(ctx->done_sem, 0);
            }
        }

        /* usb_host_endpoint_halt() rejects subsequent submissions until the
         * endpoint is explicitly cleared. Restore it after the timed-out URB
         * has completed cancellation. */
        if (dev->dev_hdl && !dev->dev_gone) {
            esp_err_t cret = usb_host_endpoint_clear(dev->dev_hdl, ep);
            if (cret != ESP_OK) {
                ESP_LOGW(TAG, "usb_host_endpoint_clear(0x%02x) after timeout failed: %s",
                         ep, esp_err_to_name(cret));
            }
        }
        return ESP_ERR_TIMEOUT;
    }

    if (ctx->status == USB_TRANSFER_STATUS_STALL && dev->dev_hdl) {
        ESP_LOGW(TAG, "STALL on ep=0x%02x; clear halt", ep);
        esp_err_t cret = usb_host_endpoint_clear(dev->dev_hdl, ep);
        if (cret != ESP_OK) {
            ESP_LOGW(TAG, "usb_host_endpoint_clear(0x%02x) failed: %s", ep, esp_err_to_name(cret));
        }
    }

    return status_to_esp_err(ctx->status);
}


void ptp_sync_slot_deinit(ptp_sync_slot_t *slot)
{
    if (!slot || slot->in_flight) {
        return;
    }
    if (slot->transfer) {
        usb_host_transfer_free(slot->transfer);
        slot->transfer = NULL;
    }
    if (slot->wait.done_sem) {
        vSemaphoreDelete(slot->wait.done_sem);
        slot->wait.done_sem = NULL;
    }
    slot->capacity = 0;
}

static esp_err_t ptp_sync_slot_init(ptp_sync_slot_t *slot, size_t capacity)
{
    if (!slot || capacity == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    if (slot->transfer && slot->wait.done_sem) {
        return ESP_OK;
    }
    memset(slot, 0, sizeof(*slot));
    esp_err_t err = usb_host_transfer_alloc(capacity, 0, &slot->transfer);
    if (err != ESP_OK) {
        return err;
    }
    slot->wait.done_sem = xSemaphoreCreateBinary();
    if (!slot->wait.done_sem) {
        ptp_sync_slot_deinit(slot);
        return ESP_ERR_NO_MEM;
    }
    slot->capacity = capacity;
    return ESP_OK;
}

esp_err_t ptp_sync_slots_init(void)
{
    esp_err_t err = ptp_sync_slot_init(&s_bulk_out_slot,
                                        PTP_PAYLOAD_BUF_SIZE);
    if (err == ESP_OK) {
        err = ptp_sync_slot_init(&s_bulk_in_slot,
                                 PTP_PAYLOAD_BUF_SIZE);
    }
    if (err != ESP_OK) {
        ptp_sync_slot_deinit(&s_bulk_out_slot);
        ptp_sync_slot_deinit(&s_bulk_in_slot);
    }
    return err;
}

static esp_err_t submit_transfer_sync(ptp_dev_t *dev,
                                      uint8_t ep,
                                      const uint8_t *out_data,
                                      uint8_t *in_buf,
                                      size_t len,
                                      uint32_t flags,
                                      size_t *actual_len,
                                      uint32_t timeout_ms)
{
    if (!dev || !dev->dev_hdl || len == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    if (dev->dev_gone) {
        return ESP_ERR_INVALID_STATE;
    }

    ptp_sync_slot_t *slot = out_data ? &s_bulk_out_slot : &s_bulk_in_slot;
    if (!slot->transfer || !slot->wait.done_sem || len > slot->capacity ||
        slot->in_flight) {
        ESP_LOGE(TAG, "PTP sync slot unavailable: dir=%s len=%u capacity=%u in_flight=%d",
                 out_data ? "OUT" : "IN", (unsigned)len,
                 (unsigned)slot->capacity, slot->in_flight);
        return slot->in_flight ? ESP_ERR_INVALID_STATE : ESP_ERR_INVALID_SIZE;
    }

    if (out_data) {
        memcpy(slot->transfer->data_buffer, out_data, len);
    } else if (!in_buf) {
        return ESP_ERR_INVALID_ARG;
    }

    while (xSemaphoreTake(slot->wait.done_sem, 0) == pdTRUE) {
    }
    slot->wait.status = USB_TRANSFER_STATUS_ERROR;
    slot->wait.actual_num_bytes = 0;
    slot->wait.completed = false;
    slot->transfer->device_handle = dev->dev_hdl;
    slot->transfer->bEndpointAddress = ep;
    slot->transfer->num_bytes = (int)len;
    slot->transfer->actual_num_bytes = 0;
    slot->transfer->flags = flags;
    slot->transfer->callback = transfer_complete_cb;
    slot->transfer->context = &slot->wait;
    slot->transfer->timeout_ms = timeout_ms;
    slot->in_flight = true;

    esp_err_t err = usb_host_transfer_submit(slot->transfer);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "usb_host_transfer_submit(ep=0x%02x len=%u) failed: %s",
                 ep, (unsigned)len, esp_err_to_name(err));
        slot->in_flight = false;
        return err;
    }

    err = pump_client_until_done(dev, &slot->wait, ep, timeout_ms);
    slot->in_flight = false;
    if (actual_len) {
        *actual_len = slot->wait.actual_num_bytes > 0
                          ? (size_t)slot->wait.actual_num_bytes
                          : 0;
    }

    if (slot->wait.completed && !out_data && in_buf &&
        slot->wait.actual_num_bytes > 0) {
        const size_t copy_len =
            MIN((size_t)slot->wait.actual_num_bytes, len);
        memcpy(in_buf, slot->transfer->data_buffer, copy_len);
    }

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "transfer ep=0x%02x status=%s actual=%d err=%s",
                 ep,
                 usb_transfer_status_to_str(slot->wait.status),
                 slot->wait.actual_num_bytes,
                 esp_err_to_name(err));
    }
    return err;
}

static esp_err_t usb_bulk_out_sync(ptp_dev_t *dev, const uint8_t *data, size_t len, uint32_t timeout_ms)
{
    if (!dev || !data || len == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    uint32_t flags = 0;
#if CONFIG_PTP_OUT_ZLP_ENABLE
    flags |= USB_TRANSFER_FLAG_ZERO_PACK;
#endif
    return submit_transfer_sync(dev, dev->bulk_out_ep, data, NULL, len, flags, NULL, timeout_ms);
}

static esp_err_t usb_bulk_in_sync(ptp_dev_t *dev, uint8_t *buf, size_t wanted_len, size_t *actual_len, uint32_t timeout_ms)
{
    if (!dev || !buf || !actual_len || wanted_len == 0 || dev->bulk_in_mps == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    int rounded = usb_round_up_to_mps((int)wanted_len, (int)dev->bulk_in_mps);
    if (rounded <= 0) {
        return ESP_ERR_INVALID_ARG;
    }
    return submit_transfer_sync(dev, dev->bulk_in_ep, NULL, buf, (size_t)rounded, 0, actual_len, timeout_ms);
}


void ptp_stream_pipe_deinit(ptp_stream_pipe_t *pipe)
{
    if (!pipe) {
        return;
    }
    for (unsigned i = 0; i < PTP_STREAM_BUFFER_COUNT; i++) {
        ptp_stream_slot_t *slot = &pipe->slot[i];
        if (slot->submitted) {
            ESP_LOGE(TAG, "refusing to free in-flight stream slot %u", i);
            continue;
        }
        if (slot->transfer) {
            usb_host_transfer_free(slot->transfer);
            slot->transfer = NULL;
        }
        if (slot->wait.done_sem) {
            vSemaphoreDelete(slot->wait.done_sem);
            slot->wait.done_sem = NULL;
        }
    }
}

esp_err_t ptp_stream_pipe_init(ptp_stream_pipe_t *pipe)
{
    if (!pipe) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(pipe, 0, sizeof(*pipe));
    for (unsigned i = 0; i < PTP_STREAM_BUFFER_COUNT; i++) {
        ptp_stream_slot_t *slot = &pipe->slot[i];
        esp_err_t err = usb_host_transfer_alloc(
            PTP_STREAM_BUFFER_SIZE, 0, &slot->transfer);
        if (err != ESP_OK) {
            ptp_stream_pipe_deinit(pipe);
            return err;
        }
        slot->wait.done_sem = xSemaphoreCreateBinary();
        if (!slot->wait.done_sem) {
            ptp_stream_pipe_deinit(pipe);
            return ESP_ERR_NO_MEM;
        }
    }
    return ESP_OK;
}

esp_err_t ptp_stream_submit_slot(ptp_dev_t *dev,
                                        ptp_stream_slot_t *slot,
                                        size_t useful_requested,
                                        size_t transfer_bytes,
                                        uint32_t sequence,
                                        uint32_t timeout_ms)
{
    if (!dev || !slot || !slot->transfer || !slot->wait.done_sem ||
        slot->submitted || useful_requested == 0 || transfer_bytes == 0 ||
        transfer_bytes > PTP_STREAM_BUFFER_SIZE ||
        useful_requested > transfer_bytes) {
        return ESP_ERR_INVALID_ARG;
    }
    while (xSemaphoreTake(slot->wait.done_sem, 0) == pdTRUE) {
    }
    slot->wait.status = USB_TRANSFER_STATUS_ERROR;
    slot->wait.actual_num_bytes = 0;
    slot->wait.completed = false;
    slot->sequence = sequence;
    slot->useful_requested = useful_requested;
    slot->transfer->device_handle = dev->dev_hdl;
    slot->transfer->bEndpointAddress = dev->bulk_in_ep;
    slot->transfer->num_bytes = (int)transfer_bytes;
    slot->transfer->actual_num_bytes = 0;
    slot->transfer->flags = 0;
    slot->transfer->callback = transfer_complete_cb;
    slot->transfer->context = &slot->wait;
    slot->transfer->timeout_ms = timeout_ms;
    slot->submitted = true;

    const esp_err_t err = usb_host_transfer_submit(slot->transfer);
    if (err != ESP_OK) {
        slot->submitted = false;
    }
    return err;
}

static esp_err_t ptp_stream_wait_slot(ptp_dev_t *dev,
                                      ptp_stream_slot_t *slot,
                                      uint32_t timeout_ms)
{
    if (!dev || !slot || !slot->submitted) {
        return ESP_ERR_INVALID_ARG;
    }
    const esp_err_t err = pump_client_until_done(
        dev, &slot->wait, dev->bulk_in_ep, timeout_ms);
    slot->submitted = false;
    return err;
}

esp_err_t ptp_stream_wait_sequence(ptp_dev_t *dev,
                                          ptp_stream_pipe_t *pipe,
                                          uint32_t sequence,
                                          const uint8_t **data,
                                          size_t *actual_len,
                                          ptp_stream_slot_t **completed_slot,
                                          uint32_t timeout_ms)
{
    if (!dev || !pipe || !data || !actual_len) {
        return ESP_ERR_INVALID_ARG;
    }
    for (unsigned i = 0; i < PTP_STREAM_BUFFER_COUNT; i++) {
        ptp_stream_slot_t *slot = &pipe->slot[i];
        if (!slot->submitted || slot->sequence != sequence) {
            continue;
        }
        const esp_err_t err =
            ptp_stream_wait_slot(dev, slot, timeout_ms);
        if (err != ESP_OK) {
            return err;
        }
        *data = slot->transfer->data_buffer;
        *actual_len = slot->wait.actual_num_bytes > 0
                          ? (size_t)slot->wait.actual_num_bytes
                          : 0;
        if (completed_slot) {
            *completed_slot = slot;
        }
        return ESP_OK;
    }
    return ESP_ERR_NOT_FOUND;
}

void ptp_stream_cancel_all(ptp_dev_t *dev, ptp_stream_pipe_t *pipe)
{
    if (!dev || !pipe) {
        return;
    }
    bool have_in_flight = false;
    for (unsigned i = 0; i < PTP_STREAM_BUFFER_COUNT; i++) {
        have_in_flight |= pipe->slot[i].submitted;
    }
    if (!have_in_flight) {
        return;
    }

    if (dev->dev_hdl) {
        (void)usb_host_endpoint_halt(dev->dev_hdl, dev->bulk_in_ep);
        (void)usb_host_endpoint_flush(dev->dev_hdl, dev->bulk_in_ep);
    }
    for (;;) {
        bool all_completed = true;
        for (unsigned i = 0; i < PTP_STREAM_BUFFER_COUNT; i++) {
            ptp_stream_slot_t *slot = &pipe->slot[i];
            if (slot->submitted && !slot->wait.completed) {
                all_completed = false;
            }
        }
        if (all_completed) {
            break;
        }
        const esp_err_t err = usb_host_client_handle_events(
            dev->client_hdl, pdMS_TO_TICKS(20));
        if (err != ESP_OK && err != ESP_ERR_TIMEOUT) {
            ESP_LOGW(TAG, "USB event pump while draining stream failed: %s",
                     esp_err_to_name(err));
        }
    }
    for (unsigned i = 0; i < PTP_STREAM_BUFFER_COUNT; i++) {
        pipe->slot[i].submitted = false;
    }
    if (dev->dev_hdl && !dev->dev_gone) {
        (void)usb_host_endpoint_clear(dev->dev_hdl, dev->bulk_in_ep);
    }
}

esp_err_t ptp_stream_read_single(ptp_dev_t *dev,
                                        ptp_stream_pipe_t *pipe,
                                        size_t wanted_len,
                                        const uint8_t **data,
                                        size_t *actual_len,
                                        uint32_t timeout_ms)
{
    if (!dev || !pipe || !data || !actual_len || wanted_len == 0 ||
        dev->bulk_in_mps == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    const int rounded =
        usb_round_up_to_mps((int)wanted_len, (int)dev->bulk_in_mps);
    if (rounded <= 0 || (size_t)rounded > PTP_STREAM_BUFFER_SIZE) {
        return ESP_ERR_INVALID_SIZE;
    }

    ptp_stream_slot_t *slot = NULL;
    for (unsigned i = 0; i < PTP_STREAM_BUFFER_COUNT; i++) {
        if (!pipe->slot[i].submitted) {
            slot = &pipe->slot[i];
            break;
        }
    }
    if (!slot) {
        return ESP_ERR_INVALID_STATE;
    }
    const uint32_t sequence = pipe->next_sequence++;
    esp_err_t err = ptp_stream_submit_slot(
        dev, slot, wanted_len, (size_t)rounded, sequence, timeout_ms);
    if (err == ESP_OK) {
        err = ptp_stream_wait_sequence(dev, pipe, sequence, data,
                                       actual_len, NULL, timeout_ms);
    }
    return err;
}

/* ---------- PTP container encode/decode ---------- */

esp_err_t ptp_send_command(ptp_dev_t *dev,
                                  uint16_t opcode,
                                  uint32_t transaction_id,
                                  const uint32_t *params,
                                  size_t param_count)
{
    if (!dev || param_count > PTP_MAX_PARAMS) {
        return ESP_ERR_INVALID_ARG;
    }

    uint8_t cmd[PTP_MAX_COMMAND_BYTES] = {0};
    const uint32_t length = 12 + (uint32_t)(param_count * 4);

    le32_write(&cmd[0], length);
    le16_write(&cmd[4], PTP_USB_CONTAINER_COMMAND);
    le16_write(&cmd[6], opcode);
    le32_write(&cmd[8], transaction_id);
    for (size_t i = 0; i < param_count; i++) {
        le32_write(&cmd[12 + 4 * i], params[i]);
    }

    log_hex("Bulk OUT command", cmd, length, length);
    return usb_bulk_out_sync(dev, cmd, length, PTP_COMMAND_TIMEOUT_MS);
}

esp_err_t ptp_send_data(ptp_dev_t *dev,
                               uint16_t opcode,
                               uint32_t transaction_id,
                               const uint8_t *payload,
                               size_t payload_length)
{
    if (!dev || (!payload && payload_length > 0) ||
        payload_length > PTP_PAYLOAD_BUF_SIZE - 12U) {
        return ESP_ERR_INVALID_ARG;
    }

    const size_t total_length = 12U + payload_length;
    uint8_t *container = heap_caps_malloc(total_length, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!container) {
        return ESP_ERR_NO_MEM;
    }
    le32_write(&container[0], (uint32_t)total_length);
    le16_write(&container[4], PTP_USB_CONTAINER_DATA);
    le16_write(&container[6], opcode);
    le32_write(&container[8], transaction_id);
    if (payload_length > 0) {
        memcpy(&container[12], payload, payload_length);
    }
    log_hex("Bulk OUT data", container, total_length, MIN(total_length, 64));
    const esp_err_t err = usb_bulk_out_sync(dev, container, total_length,
                                             PTP_COMMAND_TIMEOUT_MS);
    free(container);
    return err;
}

esp_err_t ptp_parse_container_header(const uint8_t *buf, size_t len, ptp_container_t *out)
{
    if (!buf || !out) {
        return ESP_ERR_INVALID_ARG;
    }
    if (len < 12) {
        return ESP_ERR_INVALID_SIZE;
    }

    memset(out, 0, sizeof(*out));
    out->length = le32_read(&buf[0]);
    out->type = le16_read(&buf[4]);
    out->code = le16_read(&buf[6]);
    out->transaction_id = le32_read(&buf[8]);

    if (out->length < 12) {
        return ESP_ERR_INVALID_RESPONSE;
    }

    if ((out->type == PTP_USB_CONTAINER_RESPONSE || out->type == PTP_USB_CONTAINER_EVENT) && out->length > 12) {
        size_t param_bytes = MIN((size_t)out->length - 12, (size_t)PTP_MAX_PARAMS * 4);
        out->param_count = param_bytes / 4;
        for (size_t i = 0; i < out->param_count; i++) {
            if (12 + 4 * i + 4 <= len) {
                out->params[i] = le32_read(&buf[12 + 4 * i]);
            }
        }
    }

    return ESP_OK;
}

esp_err_t ptp_read_container(ptp_dev_t *dev,
                                    ptp_container_t *out,
                                    uint8_t *payload_buf,
                                    size_t payload_buf_size,
                                    size_t *payload_len)
{
    if (!dev || !out || !payload_len || dev->bulk_in_mps == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    *payload_len = 0;
    uint8_t chunk[PTP_RX_CHUNK_MAX];
    const size_t first_read = (PTP_FIRST_IN_BYTES == 0) ? dev->bulk_in_mps : PTP_FIRST_IN_BYTES;
    size_t actual = 0;

    esp_err_t err = ESP_FAIL;
    for (int zlp_skip = 0; zlp_skip < 3; zlp_skip++) {
        err = usb_bulk_in_sync(dev, chunk, first_read, &actual, PTP_TRANSFER_TIMEOUT_MS);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "usb_bulk_in_sync(first) failed: %s actual=%u", esp_err_to_name(err), (unsigned)actual);
            return err;
        }
        if (actual > 0) {
            break;
        }
        ESP_LOGD(TAG, "Skipped zero-length bulk IN packet");
    }
    if (actual == 0) {
        return ESP_ERR_TIMEOUT;
    }

    log_hex("Bulk IN response", chunk, actual, MIN(actual, 128));

    err = ptp_parse_container_header(chunk, actual, out);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "PTP invalid container header: %s actual=%u", esp_err_to_name(err), (unsigned)actual);
        return err;
    }

    const size_t total_len = out->length;
    /* Metadata responses are buffered in memory; reject oversized declarations
     * before attempting to drain an attacker-/device-controlled length. */
    if (payload_buf && total_len > payload_buf_size + 12U) {
        ESP_LOGE(TAG, "PTP container too large: length=%u payload_capacity=%u",
                 (unsigned)total_len, (unsigned)payload_buf_size);
        return ESP_ERR_INVALID_SIZE;
    }
    if (actual > total_len) {
        ESP_LOGW(TAG, "PTP container actual(%u) > declared length(%u); extra bytes discarded",
                 (unsigned)actual, (unsigned)total_len);
        actual = total_len;
    }

    size_t copied_total = actual;
    if (actual > 12 && payload_buf && payload_buf_size > 0) {
        const size_t payload_part = actual - 12;
        const size_t copy_len = MIN(payload_part, payload_buf_size);
        memcpy(payload_buf, &chunk[12], copy_len);
        *payload_len = copy_len;
    }

    while (copied_total < total_len) {
        const size_t remaining = total_len - copied_total;
        size_t request = MIN(remaining, (size_t)PTP_RX_CHUNK_MAX);
        request = (size_t)usb_round_up_to_mps((int)request, (int)dev->bulk_in_mps);
        if (request == 0 || request > sizeof(chunk)) {
            ESP_LOGE(TAG, "Invalid rounded IN request=%u remaining=%u mps=%u",
                     (unsigned)request, (unsigned)remaining, (unsigned)dev->bulk_in_mps);
            return ESP_ERR_INVALID_SIZE;
        }

        actual = 0;
        err = usb_bulk_in_sync(dev, chunk, request, &actual, PTP_TRANSFER_TIMEOUT_MS);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "usb_bulk_in_sync(continue) failed: %s actual=%u", esp_err_to_name(err), (unsigned)actual);
            return err;
        }
        if (actual == 0) {
            ESP_LOGE(TAG, "Bulk IN returned zero bytes while remaining=%u", (unsigned)remaining);
            return ESP_ERR_TIMEOUT;
        }

        const size_t useful = MIN(actual, remaining);
        if (payload_buf && *payload_len < payload_buf_size) {
            const size_t copy_len = MIN(useful, payload_buf_size - *payload_len);
            memcpy(payload_buf + *payload_len, chunk, copy_len);
            *payload_len += copy_len;
        }
        copied_total += useful;

        if (actual > remaining) {
            ESP_LOGW(TAG, "Bulk IN actual=%u exceeded remaining=%u; extra bytes discarded",
                     (unsigned)actual, (unsigned)remaining);
            break;
        }
    }

    if (total_len > 12 && *payload_len < (total_len - 12)) {
        ESP_LOGW(TAG, "Payload truncated: copied=%u total_payload=%u buffer=%u",
                 (unsigned)*payload_len, (unsigned)(total_len - 12), (unsigned)payload_buf_size);
        return ESP_ERR_INVALID_SIZE;
    }

    return ESP_OK;
}

esp_err_t ptp_validate_response(const ptp_container_t *resp,
                                       uint16_t expected_opcode,
                                       uint32_t expected_transaction_id)
{
    if (!resp) {
        return ESP_ERR_INVALID_ARG;
    }
    if (resp->type != PTP_USB_CONTAINER_RESPONSE) {
        ESP_LOGE(TAG, "Expected RESPONSE container, got type=%u code=0x%04x tx=%lu",
                 resp->type, resp->code, (unsigned long)resp->transaction_id);
        return ESP_ERR_INVALID_RESPONSE;
    }
    if (resp->transaction_id != expected_transaction_id) {
        ESP_LOGE(TAG, "Response transaction mismatch: got=%lu expected=%lu",
                 (unsigned long)resp->transaction_id, (unsigned long)expected_transaction_id);
        return ESP_ERR_INVALID_RESPONSE;
    }
    (void)expected_opcode;
    return ESP_OK;
}

uint32_t ptp_next_transaction_id(ptp_dev_t *dev)
{
    if (!dev) {
        return 0;
    }
    if (dev->next_transaction_id == 0) {
        dev->next_transaction_id = 1;
    }
    return dev->next_transaction_id++;
}

esp_err_t ptp_read_final_response_code(ptp_dev_t *dev,
                                              uint16_t expected_opcode,
                                              uint32_t expected_transaction_id,
                                              const char *label,
                                              uint16_t *response_code)
{
    uint8_t payload[64];
    size_t payload_len = 0;
    ptp_container_t resp = {0};

    esp_err_t err = ptp_read_container(dev, &resp, payload, sizeof(payload), &payload_len);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "ptp_read_container(%s response) failed: %s", label, esp_err_to_name(err));
        return err;
    }

    err = ptp_validate_response(&resp, expected_opcode, expected_transaction_id);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "%s response invalid: err=%s code=0x%04x len=%lu payload=%u",
                 label, esp_err_to_name(err), resp.code, (unsigned long)resp.length, (unsigned)payload_len);
        return err;
    }

    if (expected_opcode == PTP_OC_CANON_EOS_GetEvent ||
        expected_opcode == PTP_OC_GetObjectHandles) {
        ESP_LOGD(TAG, "%s response code: 0x%04x %s", label, resp.code, ptp_rc_to_str(resp.code));
    } else {
        ESP_LOGI(TAG, "%s response code: 0x%04x %s", label, resp.code, ptp_rc_to_str(resp.code));
    }
    if (response_code) {
        *response_code = resp.code;
    }
    return ESP_OK;
}

esp_err_t ptp_read_final_response(ptp_dev_t *dev,
                                         uint16_t expected_opcode,
                                         uint32_t expected_transaction_id,
                                         const char *label)
{
    uint16_t response_code = 0;
    const esp_err_t err = ptp_read_final_response_code(dev, expected_opcode,
                                                        expected_transaction_id,
                                                        label, &response_code);
    if (err != ESP_OK) {
        return err;
    }
    return response_code == PTP_RC_OK ? ESP_OK : ESP_FAIL;
}

esp_err_t ptp_get_device_info(ptp_dev_t *dev)
{
    ESP_LOGI(TAG, "Sending PTP GetDeviceInfo");

    const uint32_t tx_id = ptp_next_transaction_id(dev);
    esp_err_t err = ptp_send_command(dev, PTP_OC_GetDeviceInfo, tx_id, NULL, 0);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "ptp_send_command(GetDeviceInfo) failed: %s", esp_err_to_name(err));
        return err;
    }

    uint8_t *payload = s_ptp_metadata_buffer;
    if (!payload) {
        ESP_LOGE(TAG, "reusable PTP metadata buffer unavailable");
        return ESP_ERR_NO_MEM;
    }
    size_t payload_len = 0;
    ptp_container_t data = {0};

    err = ptp_read_container(dev, &data, payload, PTP_PAYLOAD_BUF_SIZE, &payload_len);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "ptp_read_container(GetDeviceInfo data) failed: %s", esp_err_to_name(err));
        return err;
    }

    if (data.type == PTP_USB_CONTAINER_RESPONSE) {
        ESP_LOGW(TAG, "GetDeviceInfo immediate response: 0x%04x %s",
                 data.code, ptp_rc_to_str(data.code));
        err = ptp_validate_response(&data, PTP_OC_GetDeviceInfo, tx_id);
        return err != ESP_OK ? err
                             : (data.code == PTP_RC_OK
                                    ? ESP_ERR_INVALID_RESPONSE
                                    : ESP_FAIL);
    }

    if (data.type != PTP_USB_CONTAINER_DATA || data.code != PTP_OC_GetDeviceInfo || data.transaction_id != tx_id) {
        ESP_LOGE(TAG, "Unexpected GetDeviceInfo DATA: type=%u code=0x%04x tx=%lu len=%lu",
                 data.type, data.code, (unsigned long)data.transaction_id, (unsigned long)data.length);
        return ESP_ERR_INVALID_RESPONSE;
    }

    ESP_LOGI(TAG, "GetDeviceInfo DATA length=%lu payload=%u", (unsigned long)data.length, (unsigned)payload_len);
    log_hex("GetDeviceInfo data first bytes", payload, payload_len, MIN(payload_len, 160));

    ptp_container_t resp = {0};
    payload_len = 0;
    err = ptp_read_container(dev, &resp, payload, PTP_PAYLOAD_BUF_SIZE, &payload_len);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "ptp_read_container(GetDeviceInfo response) failed: %s", esp_err_to_name(err));
        return err;
    }

    err = ptp_validate_response(&resp, PTP_OC_GetDeviceInfo, tx_id);
    if (err != ESP_OK) {
        return err;
    }

    ESP_LOGI(TAG, "GetDeviceInfo response code: 0x%04x %s", resp.code, ptp_rc_to_str(resp.code));
    esp_err_t ret = (resp.code == PTP_RC_OK) ? ESP_OK : ESP_FAIL;
    return ret;
}

esp_err_t ptp_open_session(ptp_dev_t *dev, uint32_t session_id)
{
    ESP_LOGI(TAG, "Sending PTP OpenSession session_id=%lu", (unsigned long)session_id);

    const uint32_t tx_id = ptp_next_transaction_id(dev);
    uint32_t params[1] = { session_id };
    esp_err_t err = ptp_send_command(dev, PTP_OC_OpenSession, tx_id, params, 1);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "ptp_send_command(OpenSession) failed: %s", esp_err_to_name(err));
        return err;
    }

    uint8_t payload[64];
    size_t payload_len = 0;
    ptp_container_t resp = {0};

    err = ptp_read_container(dev, &resp, payload, sizeof(payload), &payload_len);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "ptp_read_container(OpenSession response) failed: %s", esp_err_to_name(err));
        return err;
    }

    err = ptp_validate_response(&resp, PTP_OC_OpenSession, tx_id);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "OpenSession response invalid: err=%s code=0x%04x len=%lu payload=%u",
                 esp_err_to_name(err), resp.code, (unsigned long)resp.length, (unsigned)payload_len);
        return err;
    }

    ESP_LOGI(TAG, "OpenSession response code: 0x%04x %s", resp.code, ptp_rc_to_str(resp.code));
    if (resp.code == PTP_RC_OK) {
        ESP_LOGI(TAG, "OpenSession OK");
        return ESP_OK;
    }

    ESP_LOGE(TAG, "OpenSession FAIL code=0x%04x %s", resp.code, ptp_rc_to_str(resp.code));
    return ESP_FAIL;
}

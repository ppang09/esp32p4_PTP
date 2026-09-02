#include "ptp_object.h"

#include "ptp_transport.h"

static const char *TAG = "CANON_PTP";

bool s_tether_pipeline_ready;

void ptp_refresh_active_poll_window(ptp_dev_t *dev)
{
    if (!dev) {
        return;
    }
    dev->active_poll_started_tick = xTaskGetTickCount();
    dev->active_poll_window = true;
}

bool ptp_active_poll_window(const ptp_dev_t *dev, TickType_t now)
{
    if (!dev || !dev->active_poll_window) {
        return false;
    }

    /* Subtraction is wrap-safe for the configured interval, unlike an
     * absolute deadline comparison. */
    return (TickType_t)(now - dev->active_poll_started_tick) <
           pdMS_TO_TICKS(PTP_EOS_ACTIVE_WINDOW_MS);
}

void ptp_event_health_failed(ptp_dev_t *dev, const char *reason)
{
    if (!dev) {
        return;
    }
    const bool was_degraded = dev->event_degraded;
    dev->event_degraded = true;
    dev->event_scan_urgent = true;
    dev->event_success_streak = 0;
    if (!was_degraded) {
        ESP_LOGW(TAG, "GetEvent health degraded: %s; fallback scan expedited",
                 reason ? reason : "transaction failure");
    }
}

void ptp_event_health_succeeded(ptp_dev_t *dev)
{
    if (!dev) {
        return;
    }
    if (dev->event_pending_overflow) {
        ptp_event_health_failed(dev, "pending object array overflow");
        return;
    }
    if (dev->event_success_streak < UINT8_MAX) {
        dev->event_success_streak++;
    }
    if (dev->event_degraded &&
        dev->event_success_streak >= PTP_EVENT_HEALTHY_SUCCESS_COUNT) {
        dev->event_degraded = false;
        ESP_LOGI(TAG, "GetEvent health restored after %u consecutive successes",
                 (unsigned)dev->event_success_streak);
    }
}

void ptp_completed_handle_record(ptp_dev_t *dev, uint32_t handle)
{
    if (!dev || handle == 0) {
        return;
    }
    for (size_t i = 0; i < dev->completed_object_handle_count; i++) {
        if (dev->completed_object_handles[i] == handle) {
            return;
        }
    }
    if (dev->completed_object_handle_count < PTP_COMPLETED_OBJECTS_TRACKED) {
        dev->completed_object_handles[dev->completed_object_handle_count++] =
            handle;
    } else {
        ESP_LOGW(TAG,
                 "completed-handle tracker full; fallback scan may safely redownload 0x%08lx",
                 (unsigned long)handle);
    }
}

bool ptp_completed_handle_take(ptp_dev_t *dev, uint32_t handle)
{
    if (!dev) {
        return false;
    }
    for (size_t i = 0; i < dev->completed_object_handle_count; i++) {
        if (dev->completed_object_handles[i] != handle) {
            continue;
        }
        dev->completed_object_handles[i] =
            dev->completed_object_handles[dev->completed_object_handle_count - 1U];
        dev->completed_object_handle_count--;
        return true;
    }
    return false;
}

bool ptp_completed_handle_known(const ptp_dev_t *dev, uint32_t handle)
{
    if (!dev) {
        return false;
    }
    for (size_t i = 0; i < dev->completed_object_handle_count; i++) {
        if (dev->completed_object_handles[i] == handle) {
            return true;
        }
    }
    return false;
}


static bool safe_filename_char(char c)
{
    return (c >= 'A' && c <= 'Z') ||
           (c >= 'a' && c <= 'z') ||
           (c >= '0' && c <= '9') ||
           c == '.' || c == '_' || c == '-';
}

static void sanitize_filename(char *name)
{
    if (!name) {
        return;
    }

    for (char *p = name; *p; p++) {
        if (!safe_filename_char(*p)) {
            *p = '_';
        }
    }
}

static bool filename_has_jpeg_ext(const char *name)
{
    if (!name) {
        return false;
    }

    const char *dot = strrchr(name, '.');
    if (!dot) {
        return false;
    }

    return strcasecmp(dot, ".JPG") == 0 ||
           strcasecmp(dot, ".JPEG") == 0;
}

static bool filename_has_raw_ext(const char *name)
{
    const char *dot = name ? strrchr(name, '.') : NULL;
    return dot && (strcasecmp(dot, ".CR2") == 0 ||
                   strcasecmp(dot, ".CR3") == 0 ||
                   strcasecmp(dot, ".CRW") == 0);
}

static ptp_media_kind_t ptp_object_media_kind(const ptp_object_info_t *info)
{
    if (!info) {
        return PTP_MEDIA_UNSUPPORTED;
    }
    if (info->object_format == PTP_OF_EXIF_JPEG ||
        filename_has_jpeg_ext(info->filename)) {
        return PTP_MEDIA_JPEG;
    }
    if (filename_has_raw_ext(info->filename)) {
        return PTP_MEDIA_RAW;
    }
    return PTP_MEDIA_UNSUPPORTED;
}

static const char *ptp_media_kind_name(ptp_media_kind_t kind)
{
    return kind == PTP_MEDIA_RAW ? "RAW" :
           kind == PTP_MEDIA_JPEG ? "JPEG" : "unsupported";
}

static bool ptp_media_kind_selected(ptp_media_kind_t kind)
{
    const display_ui_transfer_format_t selected =
        display_ui_get_transfer_format();
    return (selected == DISPLAY_UI_TRANSFER_RAW && kind == PTP_MEDIA_RAW) ||
           (selected == DISPLAY_UI_TRANSFER_JPEG && kind == PTP_MEDIA_JPEG);
}

static void ptp_string_to_ascii_filename(const uint8_t *buf, size_t len, char *out, size_t out_size)
{
    if (!out || out_size == 0) {
        return;
    }
    out[0] = '\0';

    if (!buf || len < 1) {
        return;
    }

    const uint8_t char_count = buf[0];
    if (char_count == 0 || len < 1 + (size_t)char_count * 2) {
        return;
    }

    size_t out_idx = 0;
    for (uint8_t i = 0; i < char_count && out_idx + 1 < out_size; i++) {
        const uint16_t wc = le16_read(&buf[1 + i * 2]);
        if (wc == 0) {
            break;
        }
        out[out_idx++] = (wc >= 0x20 && wc <= 0x7e) ? (char)wc : '_';
    }
    out[out_idx] = '\0';
    sanitize_filename(out);
}

static esp_err_t make_transfer_filename(uint32_t object_handle,
                                        const char *camera_name,
                                        ptp_media_kind_t media_kind,
                                        char *filename,
                                        size_t filename_size)
{
    if (!filename || filename_size == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    if (camera_name && camera_name[0]) {
        strlcpy(filename, camera_name, filename_size);
        sanitize_filename(filename);
    } else {
        snprintf(filename, filename_size, "IMG_%08lX.%s",
                 (unsigned long)object_handle,
                 media_kind == PTP_MEDIA_RAW ? "CR2" : "JPG");
    }

    const char *default_ext =
        media_kind == PTP_MEDIA_RAW ? ".CR2" : ".JPG";
    const bool expected_ext =
        media_kind == PTP_MEDIA_RAW
            ? filename_has_raw_ext(filename)
            : filename_has_jpeg_ext(filename);
    if (!expected_ext) {
        const size_t len = strlen(filename);
        if (len + strlen(default_ext) + 1 > filename_size) {
            return ESP_ERR_INVALID_SIZE;
        }
        strlcat(filename, default_ext, filename_size);
    }
    return filename[0] != '\0' ? ESP_OK : ESP_ERR_INVALID_RESPONSE;
}


static esp_err_t ptp_parse_object_info(const uint8_t *payload, size_t payload_len, ptp_object_info_t *info)
{
    if (!payload || !info) {
        return ESP_ERR_INVALID_ARG;
    }
    if (payload_len < 53) {
        return ESP_ERR_INVALID_SIZE;
    }

    memset(info, 0, sizeof(*info));
    info->object_format = le16_read(&payload[4]);
    info->compressed_size = le32_read(&payload[8]);
    ptp_string_to_ascii_filename(&payload[52], payload_len - 52, info->filename, sizeof(info->filename));
    return ESP_OK;
}

static esp_err_t ptp_get_object_info(ptp_dev_t *dev, uint32_t object_handle, ptp_object_info_t *info)
{
    if (!dev || !info) {
        return ESP_ERR_INVALID_ARG;
    }

    const uint32_t tx_id = ptp_next_transaction_id(dev);
    uint32_t params[1] = { object_handle };
    ESP_LOGI(TAG, "Sending PTP GetObjectInfo handle=0x%08lx", (unsigned long)object_handle);

    esp_err_t err = ptp_send_command(dev, PTP_OC_GetObjectInfo, tx_id, params, 1);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "ptp_send_command(GetObjectInfo) failed: %s", esp_err_to_name(err));
        return err;
    }

    uint8_t *payload = s_ptp_metadata_buffer;
    if (!payload) {
        return ESP_ERR_NO_MEM;
    }

    size_t payload_len = 0;
    ptp_container_t data = {0};
    err = ptp_read_container(dev, &data, payload, PTP_PAYLOAD_BUF_SIZE, &payload_len);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "ptp_read_container(GetObjectInfo data) failed: %s", esp_err_to_name(err));
        return err;
    }

    if (data.type == PTP_USB_CONTAINER_RESPONSE) {
        ESP_LOGW(TAG, "GetObjectInfo immediate response: 0x%04x %s",
                 data.code, ptp_rc_to_str(data.code));
        err = ptp_validate_response(&data, PTP_OC_GetObjectInfo, tx_id);
        return err != ESP_OK ? err
                             : (data.code == PTP_RC_OK
                                    ? ESP_ERR_INVALID_RESPONSE
                                    : ESP_FAIL);
    }

    if (data.type != PTP_USB_CONTAINER_DATA || data.code != PTP_OC_GetObjectInfo || data.transaction_id != tx_id) {
        ESP_LOGE(TAG, "Unexpected GetObjectInfo DATA: type=%u code=0x%04x tx=%lu len=%lu",
                 data.type, data.code, (unsigned long)data.transaction_id, (unsigned long)data.length);
        return ESP_ERR_INVALID_RESPONSE;
    }

    err = ptp_parse_object_info(payload, payload_len, info);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "ObjectInfo parse failed: %s", esp_err_to_name(err));
        return err;
    }

    err = ptp_read_final_response(dev, PTP_OC_GetObjectInfo, tx_id, "GetObjectInfo");
    if (err != ESP_OK) {
        return err;
    }

    ESP_LOGI(TAG, "ObjectInfo: format=0x%04x size=%lu filename=%s",
             info->object_format,
             (unsigned long)info->compressed_size,
             info->filename[0] ? info->filename : "(none)");
    return ESP_OK;
}

typedef struct {
    uint8_t first[2];
    uint8_t tail[2];
    uint8_t first_count;
    uint8_t tail_count;
    size_t total;
} jpeg_boundary_t;

static void jpeg_boundary_update(jpeg_boundary_t *boundary, const uint8_t *data, size_t len)
{
    if (!boundary || !data) {
        return;
    }

    if (len == 0) {
        return;
    }
    if (boundary->first_count < sizeof(boundary->first)) {
        const size_t needed = sizeof(boundary->first) - boundary->first_count;
        const size_t copy = MIN(len, needed);
        memcpy(boundary->first + boundary->first_count, data, copy);
        boundary->first_count += (uint8_t)copy;
    }

    if (len >= 2) {
        boundary->tail[0] = data[len - 2];
        boundary->tail[1] = data[len - 1];
        boundary->tail_count = 2;
    } else if (boundary->tail_count == 0) {
        boundary->tail[0] = data[0];
        boundary->tail_count = 1;
    } else if (boundary->tail_count == 1) {
        boundary->tail[1] = data[0];
        boundary->tail_count = 2;
    } else {
        boundary->tail[0] = boundary->tail[1];
        boundary->tail[1] = data[0];
    }
    boundary->total += len;
}

static bool jpeg_boundary_valid(const jpeg_boundary_t *boundary)
{
    return boundary && boundary->first_count == 2 &&
           boundary->tail_count == 2 && boundary->total >= 4 &&
           boundary->first[0] == 0xff && boundary->first[1] == 0xd8 &&
           boundary->tail[0] == 0xff && boundary->tail[1] == 0xd9;
}

static esp_err_t consume_object_payload(uint8_t *cache_data,
                                        size_t cache_size,
                                        const uint8_t *data,
                                        size_t len,
                                        size_t *file_bytes,
                                        uint32_t *crc,
                                        jpeg_boundary_t *boundary,
                                        int64_t *crc_time_us)
{
    if (!cache_data || !data || !file_bytes || !crc || !boundary ||
        !crc_time_us) {
        return ESP_ERR_INVALID_ARG;
    }
    if (*file_bytes > cache_size || len > cache_size - *file_bytes) {
        return ESP_ERR_INVALID_SIZE;
    }

    jpeg_boundary_update(boundary, data, len);
    const int64_t crc_started = TETHER_METRIC_NOW_US();
    *crc = transfer_crc32_update(*crc, data, len);
    *crc_time_us += TETHER_METRIC_NOW_US() - crc_started;
    memcpy(cache_data + *file_bytes, data, len);
    *file_bytes += len;
    return ESP_OK;
}

static esp_err_t ptp_download_object_to_psram(ptp_dev_t *dev,
                                              uint32_t object_handle,
                                              const ptp_object_info_t *info,
                                              ptp_media_kind_t media_kind)
{
    if (!dev || !info ||
        (media_kind != PTP_MEDIA_JPEG && media_kind != PTP_MEDIA_RAW)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_tether_pipeline_ready) {
        ESP_LOGW(TAG, "Tether pipeline is not ready; object remains on camera");
        return ESP_ERR_INVALID_STATE;
    }
    if (info->compressed_size == 0) {
        return ESP_ERR_INVALID_SIZE;
    }

    char filename[PTP_TRANSFER_NAME_MAX] = {0};
    esp_err_t err = make_transfer_filename(
        object_handle, info->filename, media_kind,
        filename, sizeof(filename));
    if (err != ESP_OK) {
        return err;
    }

    const size_t cache_size = (size_t)info->compressed_size;
    if (cache_size > transfer_cache_limit()) {
        ESP_LOGE(TAG,
                 "%s is too large for the configured PSRAM cache: image=%u limit=%u; object remains on camera",
                 filename, (unsigned)cache_size,
                 (unsigned)transfer_cache_limit());
        return ESP_ERR_NO_MEM;
    }
    transfer_receiving_image_t receiving_image = {0};
    uint8_t *cache_data = NULL;
    err = transfer_image_receive_begin(
        cache_size, &receiving_image, &cache_data);
    if (err != ESP_OK) {
        ESP_LOGW(TAG,
                 "PSRAM cache unavailable for %s; object remains on camera for retry",
                 filename);
        return err;
    }
    ESP_LOGI(TAG, "Reserved %u-byte PSRAM cache for %s",
             (unsigned)cache_size, filename);

    ptp_stream_pipe_t *pipe = &s_ptp_stream_pipe;
    uint32_t object_crc = 0;
    size_t file_bytes = 0;
    jpeg_boundary_t jpeg_boundary = {0};
    int64_t crc_time_us = 0;
    const int64_t get_object_started_us = TETHER_METRIC_NOW_US();
    int64_t usb_data_done_us = 0;
#if !CONFIG_TETHER_RUNTIME_METRICS
    (void)get_object_started_us;
    (void)usb_data_done_us;
#endif

    if (!s_ptp_stream_pipe_ready) {
        ESP_LOGE(TAG, "USB stream pipe was not initialized");
        err = ESP_ERR_INVALID_STATE;
        goto fail;
    }

    const uint32_t tx_id = ptp_next_transaction_id(dev);
    uint32_t params[1] = { object_handle };
    ESP_LOGI(TAG, "Sending PTP GetObject handle=0x%08lx -> PSRAM (%s)",
             (unsigned long)object_handle, filename);
    err = ptp_send_command(dev, PTP_OC_GetObject, tx_id, params, 1);
    if (err != ESP_OK) {
        goto fail;
    }

    const size_t first_read = (PTP_FIRST_IN_BYTES == 0) ? dev->bulk_in_mps : PTP_FIRST_IN_BYTES;
    const uint8_t *chunk = NULL;
    size_t actual = 0;

    for (int zlp_skip = 0; zlp_skip < 3; zlp_skip++) {
        err = ptp_stream_read_single(dev, pipe, first_read, &chunk,
                                     &actual, PTP_TRANSFER_TIMEOUT_MS);
        if (err != ESP_OK) {
            goto fail;
        }
        if (actual > 0) {
            break;
        }
    }
    if (actual == 0) {
        err = ESP_ERR_TIMEOUT;
        goto fail;
    }

    log_hex("GetObject first IN", chunk, actual, MIN(actual, 64));

    ptp_container_t data = {0};
    err = ptp_parse_container_header(chunk, actual, &data);
    if (err != ESP_OK) {
        goto fail;
    }

    if (data.type == PTP_USB_CONTAINER_RESPONSE) {
        ESP_LOGE(TAG, "GetObject immediate response code=0x%04x %s", data.code, ptp_rc_to_str(data.code));
        err = ptp_validate_response(&data, PTP_OC_GetObject, tx_id);
        if (err == ESP_OK) {
            err = data.code == PTP_RC_OK ? ESP_ERR_INVALID_RESPONSE
                                         : ESP_FAIL;
        }
        goto fail;
    }

    if (data.type != PTP_USB_CONTAINER_DATA || data.code != PTP_OC_GetObject || data.transaction_id != tx_id) {
        ESP_LOGE(TAG, "Unexpected GetObject DATA: type=%u code=0x%04x tx=%lu len=%lu",
                 data.type, data.code, (unsigned long)data.transaction_id, (unsigned long)data.length);
        err = ESP_ERR_INVALID_RESPONSE;
        goto fail;
    }

    const size_t total_len = data.length;
    if (total_len < 12 || actual > total_len) {
        err = ESP_ERR_INVALID_RESPONSE;
        goto fail;
    }
    if (info->compressed_size > 0 &&
        (uint64_t)total_len > (uint64_t)info->compressed_size + 12ULL) {
        ESP_LOGE(TAG, "GetObject container exceeds ObjectInfo size: container=%u object=%lu",
                 (unsigned)total_len, (unsigned long)info->compressed_size);
        err = ESP_ERR_INVALID_SIZE;
        goto fail;
    }

    size_t copied_total = MIN(actual, total_len);
    if (copied_total > 12) {
        const size_t payload_part = copied_total - 12;
        err = consume_object_payload(cache_data, cache_size,
                                     &chunk[12], payload_part,
                                     &file_bytes, &object_crc, &jpeg_boundary,
                                     &crc_time_us);
        if (err != ESP_OK) {
            goto fail;
        }
    }

    size_t bytes_to_submit =
        ((total_len - copied_total) / PTP_STREAM_BUFFER_SIZE) *
        PTP_STREAM_BUFFER_SIZE;
    if ((PTP_STREAM_BUFFER_SIZE % dev->bulk_in_mps) != 0) {
        bytes_to_submit = 0;
    }
    uint32_t process_sequence = pipe->next_sequence;
    unsigned in_flight = 0;
    for (unsigned i = 0;
         i < PTP_STREAM_BUFFER_COUNT &&
         bytes_to_submit >= PTP_STREAM_BUFFER_SIZE;
         i++) {
        const uint32_t sequence = pipe->next_sequence++;
        err = ptp_stream_submit_slot(
            dev, &pipe->slot[i], PTP_STREAM_BUFFER_SIZE,
            PTP_STREAM_BUFFER_SIZE, sequence, PTP_TRANSFER_TIMEOUT_MS);
        if (err != ESP_OK) {
            ptp_stream_cancel_all(dev, pipe);
            goto fail;
        }
        bytes_to_submit -= PTP_STREAM_BUFFER_SIZE;
        in_flight++;
    }

    while (in_flight > 0) {
        ptp_stream_slot_t *completed_slot = NULL;
        actual = 0;
        err = ptp_stream_wait_sequence(
            dev, pipe, process_sequence++, &chunk, &actual,
            &completed_slot, PTP_TRANSFER_TIMEOUT_MS);
        if (err != ESP_OK || actual != PTP_STREAM_BUFFER_SIZE) {
            if (err == ESP_OK) {
                ESP_LOGE(TAG,
                         "short pipelined GetObject chunk: actual=%u expected=%u",
                         (unsigned)actual,
                         (unsigned)PTP_STREAM_BUFFER_SIZE);
                err = ESP_ERR_INVALID_SIZE;
            }
            ptp_stream_cancel_all(dev, pipe);
            goto fail;
        }
        err = consume_object_payload(
            cache_data, cache_size, chunk, actual, &file_bytes,
            &object_crc, &jpeg_boundary, &crc_time_us);
        if (err != ESP_OK) {
            ptp_stream_cancel_all(dev, pipe);
            goto fail;
        }
        copied_total += actual;
        in_flight--;

        if (bytes_to_submit >= PTP_STREAM_BUFFER_SIZE) {
            const uint32_t sequence = pipe->next_sequence++;
            err = ptp_stream_submit_slot(
                dev, completed_slot, PTP_STREAM_BUFFER_SIZE,
                PTP_STREAM_BUFFER_SIZE, sequence,
                PTP_TRANSFER_TIMEOUT_MS);
            if (err != ESP_OK) {
                ptp_stream_cancel_all(dev, pipe);
                goto fail;
            }
            bytes_to_submit -= PTP_STREAM_BUFFER_SIZE;
            in_flight++;
        }
    }

    /* All full-sized in-flight transfers are drained before the final,
     * possibly MPS-nonaligned tail. This preserves the separate RESPONSE
     * container for ptp_read_final_response(). */
    const size_t tail_bytes = total_len - copied_total;
    if (tail_bytes > 0) {
        actual = 0;
        err = ptp_stream_read_single(dev, pipe, tail_bytes, &chunk, &actual,
                                     PTP_TRANSFER_TIMEOUT_MS);
        if (err != ESP_OK) {
            goto fail;
        }
        if (actual != tail_bytes) {
            ESP_LOGE(TAG,
                     "invalid GetObject tail: actual=%u expected=%u",
                     (unsigned)actual, (unsigned)tail_bytes);
            err = ESP_ERR_INVALID_SIZE;
            goto fail;
        }
        err = consume_object_payload(
            cache_data, cache_size, chunk, actual, &file_bytes,
            &object_crc, &jpeg_boundary, &crc_time_us);
        if (err != ESP_OK) {
            goto fail;
        }
        copied_total += actual;
    }
    usb_data_done_us = TETHER_METRIC_NOW_US();

    const bool size_valid =
        info->compressed_size > 0 &&
        file_bytes == info->compressed_size &&
        (uint64_t)file_bytes + 12ULL == (uint64_t)total_len;
    const bool content_valid =
        media_kind != PTP_MEDIA_JPEG || jpeg_boundary_valid(&jpeg_boundary);
    if (!size_valid || !content_valid) {
        ESP_LOGE(
            TAG,
            "Rejecting incomplete %s: received=%u object=%lu container=%u first=%02x%02x tail=%02x%02x",
            ptp_media_kind_name(media_kind), (unsigned)file_bytes,
            (unsigned long)info->compressed_size, (unsigned)total_len,
            jpeg_boundary.first[0], jpeg_boundary.first[1],
            jpeg_boundary.tail[0], jpeg_boundary.tail[1]);
        err = ESP_ERR_INVALID_RESPONSE;
        goto fail;
    }

    err = ptp_read_final_response(dev, PTP_OC_GetObject, tx_id, "GetObject");
    if (err != ESP_OK) {
        goto fail;
    }
    /* The validated GetObject payload becomes immutable at this point. */
    transfer_validated_image_t validated_image = {0};
    err = transfer_image_validate(
        &receiving_image, file_bytes, size_valid, content_valid,
        &validated_image);
    if (err != ESP_OK) {
        goto fail;
    }
    cache_data = NULL;

    const esp_err_t queue_err = transfer_queue_submit_ready_wait(
        filename, file_bytes, object_crc, &validated_image,
        portMAX_DELAY);
    if (queue_err != ESP_OK) {
        transfer_validated_image_discard(&validated_image);
        ESP_LOGE(TAG, "%s handoff failed: %s",
                 ptp_media_kind_name(media_kind), esp_err_to_name(queue_err));
        return queue_err;
    }
#if CONFIG_TETHER_RUNTIME_METRICS
    const int64_t usb_elapsed_us =
        usb_data_done_us > get_object_started_us
            ? usb_data_done_us - get_object_started_us
            : 0;
    const uint64_t usb_kib_per_sec =
        usb_elapsed_us > 0
            ? ((uint64_t)file_bytes * 1000000ULL) /
                  ((uint64_t)usb_elapsed_us * 1024ULL)
            : 0;
    ESP_LOGI(
        TAG,
        "METRIC file=%s usb_ms=%llu usb_kib_s=%llu crc_ms=%llu cache=%u/%u transfer_ready=%u usb_stack_hwm=%u",
        filename,
        (unsigned long long)(usb_elapsed_us / 1000),
        (unsigned long long)usb_kib_per_sec,
        (unsigned long long)(crc_time_us / 1000),
        (unsigned)transfer_cache_used_bytes(),
        (unsigned)transfer_cache_limit(),
        (unsigned)transfer_queue_waiting_count(),
        (unsigned)uxTaskGetStackHighWaterMark(NULL));
#endif
    ESP_LOGI(TAG, "Captured %s staged in PSRAM: %s (%u bytes, crc=%08lx)",
             ptp_media_kind_name(media_kind), filename,
             (unsigned)file_bytes, (unsigned long)object_crc);
#if CONFIG_LS013B7DH03_UI_ENABLE
    display_ui_notify_file(filename, file_bytes, DISPLAY_UI_FILE_RECEIVED);
#endif
    ptp_refresh_active_poll_window(dev);
    return ESP_OK;

fail:
    ptp_stream_cancel_all(dev, pipe);
    transfer_receiving_image_discard(&receiving_image);
    ESP_LOGE(TAG, "GetObject staging failed for %s: %s",
             filename, esp_err_to_name(err));
    return err;
}

esp_err_t ptp_handle_object_added(ptp_dev_t *dev, uint32_t object_handle)
{
    ptp_object_info_t info = {0};

    esp_err_t err = ptp_get_object_info(dev, object_handle, &info);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "GetObjectInfo failed for handle=0x%08lx: %s",
                 (unsigned long)object_handle, esp_err_to_name(err));
        return err;
    }

    const ptp_media_kind_t media_kind = ptp_object_media_kind(&info);
    if (media_kind == PTP_MEDIA_UNSUPPORTED) {
        ESP_LOGI(TAG, "Skipping unsupported object handle=0x%08lx format=0x%04x name=%s",
                 (unsigned long)object_handle,
                 info.object_format,
                 info.filename[0] ? info.filename : "(none)");
        return ESP_OK;
    }
    if (!ptp_media_kind_selected(media_kind)) {
        ESP_LOGI(TAG,
                 "Skipping %s object because %s transfer is selected: handle=0x%08lx name=%s",
                 ptp_media_kind_name(media_kind),
                 display_ui_get_transfer_format() == DISPLAY_UI_TRANSFER_RAW
                     ? "RAW"
                     : "JPEG",
                 (unsigned long)object_handle,
                 info.filename[0] ? info.filename : "(none)");
        return ESP_OK;
    }

    return ptp_download_object_to_psram(dev, object_handle, &info, media_kind);
}

static int ptp_le32_ascending_compare(const void *left, const void *right)
{
    const uint32_t a = le32_read(left);
    const uint32_t b = le32_read(right);
    return (a > b) - (a < b);
}

/* Fallback for EOS bodies that do not report a physical shutter release
 * through GetEvent. The initial scan establishes a watermark only; later
 * scans inspect handles that appeared after that watermark. */
esp_err_t ptp_scan_camera_objects(ptp_dev_t *dev, bool save_new_objects)
{
    if (!dev || dev->dev_gone || dev->state != PTP_STATE_SESSION_OPEN) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!s_ptp_event_buffer) {
        ESP_LOGE(TAG, "Canon event buffer is unavailable for GetObjectHandles");
        return ESP_ERR_NO_MEM;
    }

    const uint32_t tx_id = ptp_next_transaction_id(dev);
    const uint32_t params[3] = {
        0xffffffffUL,       /* all camera storage */
        0,                  /* all object formats; ObjectInfo applies selection */
        0,                  /* all parent associations */
    };
    esp_err_t err = ptp_send_command(dev, PTP_OC_GetObjectHandles, tx_id, params, 3);
    if (err != ESP_OK) {
        return err;
    }

    uint8_t *payload = s_ptp_event_buffer;

    size_t payload_len = 0;
    ptp_container_t data = {0};
    err = ptp_read_container(dev, &data, payload, PTP_EOS_EVENT_BUF_SIZE, &payload_len);
    if (err != ESP_OK) {
        return err;
    }
    if (data.type != PTP_USB_CONTAINER_DATA || data.code != PTP_OC_GetObjectHandles ||
        data.transaction_id != tx_id || payload_len < sizeof(uint32_t)) {
        ESP_LOGW(TAG, "Unexpected GetObjectHandles data: type=%u code=0x%04x tx=%lu len=%u",
                 data.type, data.code, (unsigned long)data.transaction_id, (unsigned)payload_len);
        return ESP_ERR_INVALID_RESPONSE;
    }

    const uint32_t count = le32_read(payload);
    if (count > (payload_len - sizeof(uint32_t)) / sizeof(uint32_t)) {
        ESP_LOGW(TAG, "Malformed GetObjectHandles payload: count=%lu len=%u",
                 (unsigned long)count, (unsigned)payload_len);
        return ESP_ERR_INVALID_RESPONSE;
    }
    qsort(payload + sizeof(uint32_t), count, sizeof(uint32_t),
          ptp_le32_ascending_compare);

    err = ptp_read_final_response(dev, PTP_OC_GetObjectHandles, tx_id, "GetObjectHandles");
    if (err != ESP_OK) {
        return err;
    }

    uint32_t newest_handle = dev->last_seen_object_handle;
    for (uint32_t i = 0; i < count; i++) {
        const uint32_t handle = le32_read(&payload[sizeof(uint32_t) + i * sizeof(uint32_t)]);
        if (handle > newest_handle) {
            newest_handle = handle;
        }
    }

    if (!dev->object_scan_primed || !save_new_objects) {
        dev->last_seen_object_handle = newest_handle;
        dev->object_scan_primed = true;
        ESP_LOGI(TAG, "Object scan baseline established: %lu object(s), newest=0x%08lx",
                 (unsigned long)count, (unsigned long)newest_handle);
        return ESP_OK;
    }

    const uint32_t previous_watermark = dev->last_seen_object_handle;
    bool found_new_object = false;
    esp_err_t first_download_error = ESP_OK;
    for (uint32_t i = 0; i < count; i++) {
        const uint32_t handle = le32_read(&payload[sizeof(uint32_t) + i * sizeof(uint32_t)]);
        if (handle <= dev->last_seen_object_handle) {
            continue;
        }

        if (ptp_completed_handle_take(dev, handle)) {
            dev->last_seen_object_handle = handle;
            if (dev->retry_object_handle == handle) {
                dev->retry_object_handle = 0;
            }
            continue;
        }
        ESP_LOGI(TAG, "New object found by camera scan: handle=0x%08lx",
                 (unsigned long)handle);
        found_new_object = true;
        err = ptp_handle_object_added(dev, handle);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Object scan processing failed for handle=0x%08lx: %s",
                     (unsigned long)handle, esp_err_to_name(err));
            if (first_download_error == ESP_OK) {
                first_download_error = err;
            }
            dev->retry_object_handle = handle;
            break;
        }
        dev->last_seen_object_handle = handle;
        if (dev->retry_object_handle == handle) {
            dev->retry_object_handle = 0;
        }
    }

    /* Sorted processing advances only through successful handles. A failed
     * handle remains immediately above the watermark and is retried before
     * any newer object can advance it. */
    if (first_download_error == ESP_OK) {
        dev->last_seen_object_handle = newest_handle;
    } else {
        ESP_LOGW(TAG,
                 "Object scan watermark retained at 0x%08lx for retry",
                 (unsigned long)previous_watermark);
    }
    if (found_new_object) {
        ptp_refresh_active_poll_window(dev);
    }

    return first_download_error;
}

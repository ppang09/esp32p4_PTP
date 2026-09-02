#include "canon_eos.h"

#include "ptp_object.h"
#include "ptp_transport.h"

static const char *TAG = "CANON_PTP";

static int ptp_le32_ascending_compare(const void *left, const void *right)
{
    const uint32_t a = le32_read(left);
    const uint32_t b = le32_read(right);
    return (a > b) - (a < b);
}

/* ---------- Canon EOS passive tether event queue ---------- */

static esp_err_t ptp_canon_eos_set_mode(ptp_dev_t *dev,
                                        uint16_t opcode,
                                        uint32_t value,
                                        const char *label)
{
    const uint32_t tx_id = ptp_next_transaction_id(dev);
    const uint32_t params[1] = { value };

    ESP_LOGI(TAG, "Sending Canon EOS %s=%lu", label, (unsigned long)value);
    esp_err_t err = ptp_send_command(dev, opcode, tx_id, params, 1);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "ptp_send_command(%s) failed: %s", label, esp_err_to_name(err));
        return err;
    }

    return ptp_read_final_response(dev, opcode, tx_id, label);
}

static esp_err_t ptp_canon_eos_remote_no_data(ptp_dev_t *dev,
                                               uint16_t opcode,
                                               const uint32_t *params,
                                               size_t param_count,
                                               const char *label,
                                               uint16_t *last_response)
{
    for (int attempt = 0; attempt <= PTP_REMOTE_BUSY_RETRIES; attempt++) {
        const uint32_t tx_id = ptp_next_transaction_id(dev);
        esp_err_t err = ptp_send_command(dev, opcode, tx_id, params, param_count);
        if (err != ESP_OK) {
            return err;
        }
        uint16_t response = 0;
        err = ptp_read_final_response_code(dev, opcode, tx_id, label, &response);
        if (err != ESP_OK) {
            return err;
        }
        if (last_response) {
            *last_response = response;
        }
        if (response == PTP_RC_OK) {
            return ESP_OK;
        }
        if (response != PTP_RC_DeviceBusy || attempt == PTP_REMOTE_BUSY_RETRIES) {
            ESP_LOGW(TAG, "%s rejected: response=0x%04x %s", label,
                     response, ptp_rc_to_str(response));
            return ESP_FAIL;
        }
        vTaskDelay(pdMS_TO_TICKS(100U * (uint32_t)(attempt + 1)));
    }
    return ESP_FAIL;
}

static esp_err_t ptp_canon_eos_set_aperture_value(ptp_dev_t *dev,
                                                   uint16_t aperture,
                                                   uint16_t *last_response)
{
    /* SetDevicePropValueEx sends a 12-byte EOS property record as its DATA
     * phase: record size, 32-bit property code, then the zero-extended value. */
    uint8_t property_data[12] = {0};
    le32_write(&property_data[0], sizeof(property_data));
    le32_write(&property_data[4], PTP_DPC_CANON_EOS_Aperture);
    le32_write(&property_data[8], aperture);

    for (int attempt = 0; attempt <= PTP_REMOTE_BUSY_RETRIES; attempt++) {
        const uint32_t tx_id = ptp_next_transaction_id(dev);
        esp_err_t err = ptp_send_command(dev, PTP_OC_CANON_EOS_SetDevicePropValueEx,
                                         tx_id, NULL, 0);
        if (err == ESP_OK) {
            err = ptp_send_data(dev, PTP_OC_CANON_EOS_SetDevicePropValueEx,
                                tx_id, property_data, sizeof(property_data));
        }
        if (err != ESP_OK) {
            return err;
        }
        uint16_t response = 0;
        err = ptp_read_final_response_code(dev, PTP_OC_CANON_EOS_SetDevicePropValueEx,
                                            tx_id, "SetDevicePropValueEx(Aperture)",
                                            &response);
        if (err != ESP_OK) {
            return err;
        }
        if (last_response) {
            *last_response = response;
        }
        if (response == PTP_RC_OK) {
            return ESP_OK;
        }
        if (response != PTP_RC_DeviceBusy || attempt == PTP_REMOTE_BUSY_RETRIES) {
            ESP_LOGW(TAG, "Aperture set rejected: response=0x%04x %s",
                     response, ptp_rc_to_str(response));
            return ESP_FAIL;
        }
        vTaskDelay(pdMS_TO_TICKS(100U * (uint32_t)(attempt + 1)));
    }
    return ESP_FAIL;
}

static void ptp_format_aperture(uint16_t value, char *output, size_t output_size)
{
    if (!output || output_size == 0) {
        return;
    }
    if (value < 0x08 || value == 0xffff) {
        snprintf(output, output_size, "0x%04x", value);
        return;
    }
    /* Canon EOS Av codes use 1/8 EV units; 0x18 represents F1.0. */
    const float f_number = powf(2.0f, ((float)value - 24.0f) / 16.0f);
    snprintf(output, output_size, "F%.1f", (double)f_number);
}

static esp_err_t ptp_canon_eos_change_aperture(ptp_dev_t *dev,
                                                const udp_remote_command_t *command)
{
    if (!dev->aperture_current_valid || !dev->aperture_values_valid ||
        dev->aperture_value_count == 0) {
        ESP_LOGW("CAMERA_REMOTE", "aperture state unavailable; seq=%lu",
                 (unsigned long)command->sequence);
        return ESP_ERR_INVALID_STATE;
    }

    size_t current_index = dev->aperture_value_count;
    for (size_t i = 0; i < dev->aperture_value_count; i++) {
        if (dev->aperture_values[i] == dev->aperture_current) {
            current_index = i;
            break;
        }
    }
    if (current_index == dev->aperture_value_count) {
        ESP_LOGW("CAMERA_REMOTE", "current aperture 0x%04x is absent from camera list",
                 dev->aperture_current);
        return ESP_ERR_NOT_FOUND;
    }

    size_t target_index = current_index;
    if (command->type == UDP_REMOTE_CMD_APERTURE_UP) {
        if (current_index + 1U >= dev->aperture_value_count) {
            ESP_LOGI("CAMERA_REMOTE", "aperture already at numeric upper boundary");
            return ESP_ERR_NOT_SUPPORTED;
        }
        target_index++;
    } else {
        if (current_index == 0) {
            ESP_LOGI("CAMERA_REMOTE", "aperture already at numeric lower boundary");
            return ESP_ERR_NOT_SUPPORTED;
        }
        target_index--;
    }

    const uint16_t target = dev->aperture_values[target_index];
    char before[16];
    char after[16];
    ptp_format_aperture(dev->aperture_current, before, sizeof(before));
    ptp_format_aperture(target, after, sizeof(after));
    uint16_t response = 0;
    const esp_err_t err = ptp_canon_eos_set_aperture_value(dev, target, &response);
    if (err == ESP_OK) {
        /* Update optimistically so consecutive queued steps remain ordered;
         * the next 0xC189 event remains the camera-authoritative value. */
        dev->aperture_current = target;
        ESP_LOGI("CAMERA_REMOTE", "aperture %s -> %s seq=%lu",
                 before, after, (unsigned long)command->sequence);
    } else {
        ESP_LOGW("CAMERA_REMOTE", "aperture change failed seq=%lu response=0x%04x err=%s",
                 (unsigned long)command->sequence, response, esp_err_to_name(err));
    }
    return err;
}

static esp_err_t ptp_canon_eos_shoot(ptp_dev_t *dev,
                                      const udp_remote_command_t *command)
{
    uint16_t response = 0;
    /* The DSLR RemoteReleaseOn protocol uses button 1 for half press and 2
     * for full press. Parameter 0 enables AF. Canon completes the focusing
     * phase before RemoteReleaseOn(Half,AF) returns, so the following full
     * press preserves the physical half-press -> full-press sequence. */
    const uint32_t half_press[2] = { PTP_EOS_RELEASE_HALF, PTP_EOS_RELEASE_WITH_AF };
    const uint32_t full_press[2] = { PTP_EOS_RELEASE_FULL, PTP_EOS_RELEASE_WITH_AF };
    const uint32_t full_release[1] = { PTP_EOS_RELEASE_FULL };
    const uint32_t half_release[1] = { PTP_EOS_RELEASE_HALF };

    esp_err_t err = ptp_canon_eos_remote_no_data(dev, PTP_OC_CANON_EOS_RemoteReleaseOn,
                                                  half_press, 2,
                                                  "RemoteReleaseOn(Half,AF)", &response);
    if (err != ESP_OK) {
        goto done;
    }
    err = ptp_canon_eos_remote_no_data(dev, PTP_OC_CANON_EOS_RemoteReleaseOn,
                                       full_press, 2,
                                       "RemoteReleaseOn(Full,AF)", &response);
    if (err != ESP_OK) {
        (void)ptp_canon_eos_remote_no_data(dev, PTP_OC_CANON_EOS_RemoteReleaseOff,
                                           half_release, 1,
                                           "RemoteReleaseOff(HalfRollback)", NULL);
        goto done;
    }
    esp_err_t release_err = ptp_canon_eos_remote_no_data(dev,
                                                          PTP_OC_CANON_EOS_RemoteReleaseOff,
                                                          full_release, 1,
                                                          "RemoteReleaseOff(Full)", &response);
    esp_err_t half_release_err = ptp_canon_eos_remote_no_data(dev,
                                                               PTP_OC_CANON_EOS_RemoteReleaseOff,
                                                               half_release, 1,
                                                               "RemoteReleaseOff(Half)", &response);
    if (release_err != ESP_OK || half_release_err != ESP_OK) {
        err = release_err != ESP_OK ? release_err : half_release_err;
    }

done:
    if (err == ESP_OK) {
        ptp_refresh_active_poll_window(dev);
        ESP_LOGI("CAMERA_REMOTE", "SHOOT completed seq=%lu",
                 (unsigned long)command->sequence);
    } else {
        ESP_LOGW("CAMERA_REMOTE", "SHOOT failed seq=%lu response=0x%04x err=%s",
                 (unsigned long)command->sequence, response, esp_err_to_name(err));
    }
    return err;
}

void ptp_process_remote_command(ptp_dev_t *dev)
{
#if CONFIG_UDP_REMOTE_ENABLE
    udp_remote_command_t command;
    if (!udp_remote_receive(&command, 0)) {
        return;
    }

    const TickType_t now = xTaskGetTickCount();
    const uint32_t age_ms = (uint32_t)((TickType_t)(now - (TickType_t)command.received_tick) *
                                       portTICK_PERIOD_MS);
    const uint32_t ttl_ms = command.type == UDP_REMOTE_CMD_SHOOT ?
                            CONFIG_UDP_REMOTE_SHOOT_TTL_MS :
                            CONFIG_UDP_REMOTE_APERTURE_TTL_MS;
    ESP_LOGI("CAMERA_REMOTE", "executing %s sender=%08lx seq=%lu age=%lums",
             udp_remote_command_name(command.type), (unsigned long)command.sender_id,
             (unsigned long)command.sequence, (unsigned long)age_ms);

    if (age_ms > ttl_ms) {
        ESP_LOGW("CAMERA_REMOTE", "dropping expired %s seq=%lu age=%lums ttl=%lums",
                 udp_remote_command_name(command.type), (unsigned long)command.sequence,
                 (unsigned long)age_ms, (unsigned long)ttl_ms);
        return;
    }
    if (!dev || dev->dev_gone || !dev->dev_open || !dev->intf_claimed ||
        dev->state != PTP_STATE_SESSION_OPEN) {
        ESP_LOGW("CAMERA_REMOTE", "dropping %s seq=%lu: camera session unavailable",
                 udp_remote_command_name(command.type), (unsigned long)command.sequence);
        return;
    }

    if (command.type == UDP_REMOTE_CMD_SHOOT) {
        if (dev->remote_shoot_executed &&
            (TickType_t)(now - dev->last_remote_shoot_tick) <
                pdMS_TO_TICKS(CONFIG_UDP_REMOTE_SHOOT_MIN_INTERVAL_MS)) {
            ESP_LOGW("CAMERA_REMOTE", "dropping SHOOT seq=%lu: minimum interval",
                     (unsigned long)command.sequence);
            return;
        }
        dev->last_remote_shoot_tick = now;
        dev->remote_shoot_executed = true;
        (void)ptp_canon_eos_shoot(dev, &command);
    } else if (command.type == UDP_REMOTE_CMD_APERTURE_UP ||
               command.type == UDP_REMOTE_CMD_APERTURE_DOWN) {
        if (dev->remote_aperture_executed &&
            (TickType_t)(now - dev->last_remote_aperture_tick) <
                pdMS_TO_TICKS(CONFIG_UDP_REMOTE_APERTURE_MIN_INTERVAL_MS)) {
            ESP_LOGW("CAMERA_REMOTE", "dropping %s seq=%lu: minimum interval",
                     udp_remote_command_name(command.type), (unsigned long)command.sequence);
            return;
        }
        dev->last_remote_aperture_tick = now;
        dev->remote_aperture_executed = true;
        (void)ptp_canon_eos_change_aperture(dev, &command);
    }
#else
    (void)dev;
#endif
}

bool ptp_wait_or_remote_wakeup(uint32_t timeout_ms)
{
#if CONFIG_UDP_REMOTE_ENABLE
    /* UDP reception runs in another task. A command notification ends the
     * otherwise long idle EOS polling wait without increasing USB traffic. */
    return ulTaskNotifyTake(pdFALSE, pdMS_TO_TICKS(timeout_ms)) > 0;
#else
    vTaskDelay(pdMS_TO_TICKS(timeout_ms));
    return false;
#endif
}

static esp_err_t ptp_canon_eos_process_events(ptp_dev_t *dev,
                                               const uint8_t *payload,
                                               size_t payload_len,
                                               bool save_new_objects,
                                               uint32_t *pending_objects,
                                               size_t pending_capacity,
                                               size_t *pending_count)
{
    if (!dev || !payload || !pending_count ||
        (pending_capacity > 0 && !pending_objects)) {
        return ESP_ERR_INVALID_ARG;
    }

    *pending_count = 0;
    size_t offset = 0;

    while (offset < payload_len) {
        if (payload_len - offset < PTP_EOS_EVENT_HEADER_SIZE) {
            ESP_LOGW(TAG, "Truncated Canon EOS event header: remaining=%u",
                     (unsigned)(payload_len - offset));
            return ESP_ERR_INVALID_RESPONSE;
        }

        const uint32_t record_size = le32_read(&payload[offset]);
        const uint32_t event_code = le32_read(&payload[offset + 4]);
        if (record_size < PTP_EOS_EVENT_HEADER_SIZE || record_size > payload_len - offset) {
            ESP_LOGW(TAG, "Invalid Canon EOS event record: code=0x%04lx size=%lu remaining=%u",
                     (unsigned long)event_code, (unsigned long)record_size,
                     (unsigned)(payload_len - offset));
            return ESP_ERR_INVALID_RESPONSE;
        }

        /* Canon returns this sentinel record when its event queue is empty. */
        if (record_size == PTP_EOS_EVENT_HEADER_SIZE && event_code == 0) {
            offset += record_size;
            continue;
        }

        if (event_code == PTP_EC_CANON_EOS_ObjectAddedEx ||
            event_code == PTP_EC_CANON_EOS_ObjectAddedUnknown) {
            if (record_size < PTP_EOS_EVENT_OBJECT_FORMAT_OFFSET + sizeof(uint16_t)) {
                ESP_LOGW(TAG, "Short Canon EOS object-added record: code=0x%04lx size=%lu",
                         (unsigned long)event_code, (unsigned long)record_size);
            } else {
                const uint32_t object_handle = le32_read(&payload[offset + PTP_EOS_EVENT_OBJECT_ID_OFFSET]);
                const uint16_t object_format = le16_read(&payload[offset + PTP_EOS_EVENT_OBJECT_FORMAT_OFFSET]);
                ESP_LOGI(TAG, "Canon EOS object added: code=0x%04lx handle=0x%08lx format=0x%04x%s",
                         (unsigned long)event_code,
                         (unsigned long)object_handle, object_format,
                         save_new_objects ? "" : " (initial queue discarded)");

                if (save_new_objects && object_handle != 0) {
                    ptp_refresh_active_poll_window(dev);
                    if (*pending_count < pending_capacity) {
                        pending_objects[(*pending_count)++] = object_handle;
                    } else {
                        dev->event_pending_overflow = true;
                        ESP_LOGW(TAG, "Too many object events in one GetEvent response; handle=0x%08lx deferred to scan",
                                 (unsigned long)object_handle);
                    }
                }
            }
        } else if (event_code == PTP_EC_CANON_EOS_PropValueChanged &&
                   record_size >= PTP_EOS_PROP_VALUE_OFFSET + sizeof(uint32_t)) {
            const uint32_t property = le32_read(&payload[offset + 8]);
            if (property == PTP_DPC_CANON_EOS_Aperture) {
                dev->aperture_current = (uint16_t)le32_read(
                    &payload[offset + PTP_EOS_PROP_VALUE_OFFSET]);
                dev->aperture_current_valid = true;
                char aperture[16];
                ptp_format_aperture(dev->aperture_current, aperture, sizeof(aperture));
                ESP_LOGI(TAG, "Canon EOS aperture current=%s code=0x%04x",
                         aperture, dev->aperture_current);
            }
        } else if (event_code == PTP_EC_CANON_EOS_AvailListChanged &&
                   record_size >= PTP_EOS_PROP_LIST_DATA_OFFSET) {
            const uint32_t property = le32_read(&payload[offset + 8]);
            const uint32_t list_type = le32_read(
                &payload[offset + PTP_EOS_PROP_LIST_TYPE_OFFSET]);
            const uint32_t declared_count = le32_read(
                &payload[offset + PTP_EOS_PROP_LIST_COUNT_OFFSET]);
            const size_t available_count =
                (record_size - PTP_EOS_PROP_LIST_DATA_OFFSET) / sizeof(uint32_t);
            if (property == PTP_DPC_CANON_EOS_Aperture) {
                if (list_type != PTP_EOS_PROP_LIST_ENUM_TYPE || declared_count == 0 ||
                    declared_count > available_count ||
                    declared_count > PTP_EOS_MAX_APERTURE_VALUES) {
                    dev->aperture_values_valid = false;
                    dev->aperture_value_count = 0;
                    ESP_LOGW(TAG, "Invalid aperture list: type=%lu count=%lu available=%u",
                             (unsigned long)list_type, (unsigned long)declared_count,
                             (unsigned)available_count);
                } else {
                    dev->aperture_value_count = declared_count;
                    for (size_t i = 0; i < dev->aperture_value_count; i++) {
                        dev->aperture_values[i] = (uint16_t)le32_read(
                            &payload[offset + PTP_EOS_PROP_LIST_DATA_OFFSET + i * 4U]);
                    }
                    dev->aperture_values_valid = true;
                    ESP_LOGI(TAG, "Canon EOS aperture list updated: %u values first=0x%04x last=0x%04x",
                             (unsigned)dev->aperture_value_count,
                             dev->aperture_values[0],
                             dev->aperture_values[dev->aperture_value_count - 1U]);
                }
            }
        } else if (event_code == PTP_EC_CANON_EOS_RequestObjectTransfer &&
                   record_size >= PTP_EOS_EVENT_OBJECT_FORMAT_OFFSET + sizeof(uint16_t)) {
            /* This is the EOS direct-transfer variant. It needs the EOS
             * partial-object protocol, so report its complete metadata rather
             * than incorrectly issuing the normal GetObject command. */
            const uint32_t object_handle = le32_read(&payload[offset + PTP_EOS_EVENT_OBJECT_ID_OFFSET]);
            const uint16_t object_format = le16_read(&payload[offset + 0x0c]);
            ESP_LOGI(TAG, "Canon EOS RequestObjectTransfer: handle=0x%08lx format=0x%04x size=%lu",
                     (unsigned long)object_handle, object_format,
                     record_size >= 0x18 ? (unsigned long)le32_read(&payload[offset + 0x14]) : 0UL);
        } else {
            ESP_LOGD(TAG, "Canon EOS event: code=0x%04lx size=%lu",
                     (unsigned long)event_code, (unsigned long)record_size);
        }

        offset += record_size;
    }

    return ESP_OK;
}

esp_err_t ptp_canon_eos_poll_once(ptp_dev_t *dev, bool save_new_objects)
{
    if (!dev || dev->dev_gone || dev->state != PTP_STATE_SESSION_OPEN) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!s_ptp_event_buffer) {
        ESP_LOGE(TAG, "Canon event buffer is unavailable for GetEvent");
        return ESP_ERR_NO_MEM;
    }

    const uint32_t tx_id = ptp_next_transaction_id(dev);
    esp_err_t err = ptp_send_command(dev, PTP_OC_CANON_EOS_GetEvent, tx_id, NULL, 0);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "ptp_send_command(Canon EOS GetEvent) failed: %s", esp_err_to_name(err));
        return err;
    }

    uint8_t *payload = s_ptp_event_buffer;

    size_t payload_len = 0;
    ptp_container_t data = {0};
    uint32_t pending_objects[PTP_EOS_MAX_PENDING_OBJECTS] = {0};
    size_t pending_count = 0;
    dev->event_pending_overflow = false;
    err = ptp_read_container(dev, &data, payload, PTP_EOS_EVENT_BUF_SIZE, &payload_len);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "ptp_read_container(Canon EOS GetEvent data) failed: %s", esp_err_to_name(err));
        return err;
    }

    if (data.type == PTP_USB_CONTAINER_RESPONSE) {
        ESP_LOGW(TAG, "Canon EOS GetEvent immediate response: 0x%04x %s",
                 data.code, ptp_rc_to_str(data.code));
        err = ptp_validate_response(&data, PTP_OC_CANON_EOS_GetEvent,
                                    tx_id);
        return err == ESP_OK && data.code == PTP_RC_OK ? ESP_OK
                                                       : ESP_FAIL;
    }

    if (data.type != PTP_USB_CONTAINER_DATA || data.code != PTP_OC_CANON_EOS_GetEvent ||
        data.transaction_id != tx_id) {
        ESP_LOGE(TAG, "Unexpected Canon EOS GetEvent DATA: type=%u code=0x%04x tx=%lu len=%lu",
                 data.type, data.code, (unsigned long)data.transaction_id, (unsigned long)data.length);
        return ESP_ERR_INVALID_RESPONSE;
    }

    err = ptp_canon_eos_process_events(dev, payload, payload_len,
                                       save_new_objects, pending_objects,
                                       PTP_EOS_MAX_PENDING_OBJECTS,
                                       &pending_count);
    if (err != ESP_OK) {
        return err;
    }

    /* Finish the GetEvent transaction before issuing GetObjectInfo/GetObject.
     * Starting a second command earlier makes EOS stop accepting Bulk OUT. */
    err = ptp_read_final_response(dev, PTP_OC_CANON_EOS_GetEvent, tx_id, "Canon EOS GetEvent");
    if (err != ESP_OK) {
        return err;
    }

    qsort(pending_objects, pending_count, sizeof(pending_objects[0]),
          ptp_le32_ascending_compare);
    esp_err_t first_download_error = ESP_OK;
    for (size_t i = 0; i < pending_count; i++) {
        const uint32_t object_handle = pending_objects[i];
        if (ptp_completed_handle_known(dev, object_handle)) {
            continue;
        }
        esp_err_t save_err = ptp_handle_object_added(dev, object_handle);
        if (save_err == ESP_OK) {
            ptp_refresh_active_poll_window(dev);
            ptp_completed_handle_record(dev, object_handle);
        } else {
            ESP_LOGE(TAG, "Object processing failed for handle=0x%08lx: %s",
                     (unsigned long)object_handle, esp_err_to_name(save_err));
            if (first_download_error == ESP_OK) {
                first_download_error = save_err;
            }
            dev->retry_object_handle = object_handle;
            break;
        }
    }

    return first_download_error;
}

esp_err_t ptp_canon_eos_enable_passive_tether(ptp_dev_t *dev)
{
    /* EOS requires these two mode changes before GetEvent. They enable only
     * the vendor event queue: this application never sends shutter, release,
     * UI-lock, or camera-setting commands. */
    esp_err_t err = ptp_canon_eos_set_mode(dev, PTP_OC_CANON_EOS_SetRemoteMode, 1,
                                           "SetRemoteMode");
    if (err != ESP_OK) {
        return err;
    }
    err = ptp_canon_eos_set_mode(dev, PTP_OC_CANON_EOS_SetEventMode, 1,
                                 "SetEventMode");
    if (err != ESP_OK) {
        return err;
    }

    /* Ignore notifications generated while opening the session, so reconnecting
     * never re-downloads existing photographs. */
    dev->eos_events_primed = false;
    err = ptp_canon_eos_poll_once(dev, false);
    if (err != ESP_OK) {
        return err;
    }
    dev->eos_events_primed = true;

    err = ptp_scan_camera_objects(dev, false);
    if (err == ESP_OK) {
        dev->last_object_scan_tick = xTaskGetTickCount();
        dev->event_degraded = false;
        dev->event_scan_urgent = false;
        dev->event_success_streak = 1;
        ESP_LOGI(TAG, "Canon EOS passive tether armed; use the camera controls to capture");
#if CONFIG_TETHER_ENABLE
        tether_wifi_notify_ptp_ready(true);
#if CONFIG_TETHER_WIFI_START_ON_PTP_READY || CONFIG_UDP_REMOTE_ENABLE
        const esp_err_t wifi_err = tether_wifi_connect_start();
        if (wifi_err != ESP_OK) {
            ESP_LOGW(TAG, "Wi-Fi start after PTP ready failed: %s", esp_err_to_name(wifi_err));
        }
#if CONFIG_UDP_REMOTE_ENABLE
        if (wifi_err == ESP_OK) {
            const esp_err_t remote_err = udp_remote_start();
            if (remote_err != ESP_OK) {
                ESP_LOGW(TAG, "UDP remote start failed; tethering continues: %s",
                         esp_err_to_name(remote_err));
            }
        }
#endif
#endif
#endif
    }
    return err;
}

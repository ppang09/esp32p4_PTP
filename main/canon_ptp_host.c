#include "canon_ptp_host.h"

#include "canon_eos.h"
#include "ptp_object.h"
#include "ptp_transport.h"

static const char *TAG = "CANON_PTP";

SemaphoreHandle_t s_usb_host_ready_sem;
ptp_dev_t s_ptp_dev;

/* ---------- Descriptor parsing ---------- */

static bool parse_ptp_interface(ptp_dev_t *dev, const usb_config_desc_t *cfg)
{
    if (!dev || !cfg) {
        return false;
    }

    ESP_LOGI(TAG, "Active config: value=%u interfaces=%u total_len=%u attributes=0x%02x max_power=%u",
             cfg->bConfigurationValue,
             cfg->bNumInterfaces,
             cfg->wTotalLength,
             cfg->bmAttributes,
             cfg->bMaxPower);

    const uint8_t *cfg_bytes = (const uint8_t *)cfg;
    int offset = USB_CONFIG_DESC_SIZE;

    while (offset + USB_STANDARD_DESC_SIZE <= cfg->wTotalLength) {
        const usb_standard_desc_t *std = (const usb_standard_desc_t *)(cfg_bytes + offset);
        if (std->bLength < USB_STANDARD_DESC_SIZE) {
            ESP_LOGW(TAG, "Malformed descriptor at offset=%d length=%u", offset, std->bLength);
            break;
        }
        if (offset + std->bLength > cfg->wTotalLength) {
            ESP_LOGW(TAG, "Descriptor exceeds config length at offset=%d length=%u", offset, std->bLength);
            break;
        }

        if (std->bDescriptorType == USB_B_DESCRIPTOR_TYPE_INTERFACE && std->bLength >= USB_INTF_DESC_SIZE) {
            const usb_intf_desc_t *raw_intf = (const usb_intf_desc_t *)std;
            int intf_offset = 0;
            const usb_intf_desc_t *intf = usb_parse_interface_descriptor(cfg,
                                                                         raw_intf->bInterfaceNumber,
                                                                         raw_intf->bAlternateSetting,
                                                                         &intf_offset);
            if (!intf) {
                ESP_LOGW(TAG, "usb_parse_interface_descriptor(intf=%u alt=%u) returned NULL",
                         raw_intf->bInterfaceNumber, raw_intf->bAlternateSetting);
                offset += std->bLength;
                continue;
            }

            ESP_LOGI(TAG, "Interface desc: intf=%u alt=%u class=0x%02x sub=0x%02x proto=0x%02x eps=%u",
                     intf->bInterfaceNumber,
                     intf->bAlternateSetting,
                     intf->bInterfaceClass,
                     intf->bInterfaceSubClass,
                     intf->bInterfaceProtocol,
                     intf->bNumEndpoints);

            if (intf->bInterfaceClass == USB_CLASS_STILL_IMAGE_PTP) {
                bool have_bulk_in = false;
                bool have_bulk_out = false;
                bool have_intr_in = false;
                uint8_t bulk_in_ep = 0;
                uint8_t bulk_out_ep = 0;
                uint8_t intr_in_ep = 0;
                uint16_t bulk_in_mps = 0;
                uint16_t bulk_out_mps = 0;
                uint16_t intr_in_mps = 0;

                for (int i = 0; i < intf->bNumEndpoints; i++) {
                    int ep_offset = intf_offset;
                    const usb_ep_desc_t *ep = usb_parse_endpoint_descriptor_by_index(intf, i, cfg->wTotalLength, &ep_offset);
                    if (!ep) {
                        ESP_LOGW(TAG, "usb_parse_endpoint_descriptor_by_index(index=%d) returned NULL", i);
                        continue;
                    }

                    const usb_transfer_type_t type = USB_EP_DESC_GET_XFERTYPE(ep);
                    const bool is_in = (USB_EP_DESC_GET_EP_DIR(ep) != 0);
                    const uint16_t mps = USB_EP_DESC_GET_MPS(ep);

                    ESP_LOGI(TAG, "Endpoint: addr=0x%02x type=%u dir=%s mps=%u interval=%u offset=%d",
                             ep->bEndpointAddress,
                             type,
                             is_in ? "IN" : "OUT",
                             mps,
                             ep->bInterval,
                             ep_offset);

                    if (type == USB_TRANSFER_TYPE_BULK && is_in && !have_bulk_in) {
                        bulk_in_ep = ep->bEndpointAddress;
                        bulk_in_mps = mps;
                        have_bulk_in = true;
                    } else if (type == USB_TRANSFER_TYPE_BULK && !is_in && !have_bulk_out) {
                        bulk_out_ep = ep->bEndpointAddress;
                        bulk_out_mps = mps;
                        have_bulk_out = true;
                    } else if (type == USB_TRANSFER_TYPE_INTR && is_in && !have_intr_in) {
                        intr_in_ep = ep->bEndpointAddress;
                        intr_in_mps = mps;
                        have_intr_in = true;
                    }
                }

                if (have_bulk_in && have_bulk_out) {
                    dev->interface_number = intf->bInterfaceNumber;
                    dev->alternate_setting = intf->bAlternateSetting;
                    dev->bulk_in_ep = bulk_in_ep;
                    dev->bulk_out_ep = bulk_out_ep;
                    dev->intr_in_ep = intr_in_ep;
                    dev->bulk_in_mps = bulk_in_mps;
                    dev->bulk_out_mps = bulk_out_mps;
                    dev->intr_in_mps = intr_in_mps;

                    ESP_LOGI(TAG, "PTP interface found: intf=%u alt=%u", dev->interface_number, dev->alternate_setting);
                    ESP_LOGI(TAG, "Bulk OUT ep=0x%02x mps=%u", dev->bulk_out_ep, dev->bulk_out_mps);
                    ESP_LOGI(TAG, "Bulk IN ep=0x%02x mps=%u", dev->bulk_in_ep, dev->bulk_in_mps);
                    if (have_intr_in) {
                        ESP_LOGI(TAG, "Interrupt IN ep=0x%02x mps=%u", dev->intr_in_ep, dev->intr_in_mps);
                    } else {
                        ESP_LOGW(TAG, "Interrupt IN endpoint not found; event polling disabled");
                    }

                    if (dev->bulk_in_ep != EXPECTED_BULK_IN_EP) {
                        ESP_LOGW(TAG, "Bulk IN differs from expected 0x%02x; descriptor value 0x%02x is used",
                                 EXPECTED_BULK_IN_EP, dev->bulk_in_ep);
                    }
                    if (dev->bulk_out_ep != EXPECTED_BULK_OUT_EP) {
                        ESP_LOGW(TAG, "Bulk OUT differs from expected 0x%02x; descriptor value 0x%02x is used",
                                 EXPECTED_BULK_OUT_EP, dev->bulk_out_ep);
                    }
                    if (have_intr_in && dev->intr_in_ep != EXPECTED_INTR_IN_EP) {
                        ESP_LOGW(TAG, "Interrupt IN differs from expected 0x%02x; descriptor value 0x%02x is used",
                                 EXPECTED_INTR_IN_EP, dev->intr_in_ep);
                    }
                    return true;
                }

                ESP_LOGW(TAG, "Still Image interface lacks required bulk endpoints");
            }
        }

        offset += std->bLength;
    }

    return false;
}

/* ---------- Device state and cleanup ---------- */

static void ptp_cleanup_device(ptp_dev_t *dev)
{
    if (!dev) {
        return;
    }

    ESP_LOGI(TAG, "Cleanup state=%d dev_open=%d intf_claimed=%d dev_gone=%d",
             dev->state, dev->dev_open, dev->intf_claimed, dev->dev_gone);

    if (dev->dev_hdl && dev->intf_claimed && !dev->dev_gone) {
        if (dev->bulk_in_ep) {
            esp_err_t err = usb_host_endpoint_halt(dev->dev_hdl, dev->bulk_in_ep);
            if (err != ESP_OK) ESP_LOGW(TAG, "usb_host_endpoint_halt(Bulk IN) failed: %s", esp_err_to_name(err));
            err = usb_host_endpoint_flush(dev->dev_hdl, dev->bulk_in_ep);
            if (err != ESP_OK) ESP_LOGW(TAG, "usb_host_endpoint_flush(Bulk IN) failed: %s", esp_err_to_name(err));
        }
        if (dev->bulk_out_ep) {
            esp_err_t err = usb_host_endpoint_halt(dev->dev_hdl, dev->bulk_out_ep);
            if (err != ESP_OK) ESP_LOGW(TAG, "usb_host_endpoint_halt(Bulk OUT) failed: %s", esp_err_to_name(err));
            err = usb_host_endpoint_flush(dev->dev_hdl, dev->bulk_out_ep);
            if (err != ESP_OK) ESP_LOGW(TAG, "usb_host_endpoint_flush(Bulk OUT) failed: %s", esp_err_to_name(err));
        }
        if (dev->intr_in_ep) {
            esp_err_t err = usb_host_endpoint_halt(dev->dev_hdl, dev->intr_in_ep);
            if (err != ESP_OK) ESP_LOGW(TAG, "usb_host_endpoint_halt(Intr IN) failed: %s", esp_err_to_name(err));
            err = usb_host_endpoint_flush(dev->dev_hdl, dev->intr_in_ep);
            if (err != ESP_OK) ESP_LOGW(TAG, "usb_host_endpoint_flush(Intr IN) failed: %s", esp_err_to_name(err));
        }
    }

    if (dev->dev_hdl && dev->intf_claimed) {
        esp_err_t err = usb_host_interface_release(dev->client_hdl, dev->dev_hdl, dev->interface_number);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "usb_host_interface_release(intf=%u) failed: %s",
                     dev->interface_number, esp_err_to_name(err));
        }
        dev->intf_claimed = false;
    }

    if (dev->dev_hdl && dev->dev_open) {
        esp_err_t err = usb_host_device_close(dev->client_hdl, dev->dev_hdl);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "usb_host_device_close failed: %s", esp_err_to_name(err));
        }
    }

    usb_host_client_handle_events(dev->client_hdl, 0);

    dev->dev_hdl = NULL;
    dev->dev_open = false;
    dev->dev_addr = 0;
    dev->interface_number = 0;
    dev->alternate_setting = 0;
    dev->bulk_in_ep = 0;
    dev->bulk_out_ep = 0;
    dev->intr_in_ep = 0;
    dev->bulk_in_mps = 0;
    dev->bulk_out_mps = 0;
    dev->intr_in_mps = 0;
    dev->session_id = 0;
    dev->next_transaction_id = 0;
    dev->eos_events_primed = false;
    dev->object_scan_primed = false;
    dev->last_seen_object_handle = 0;
    dev->retry_object_handle = 0;
    memset(dev->completed_object_handles, 0,
           sizeof(dev->completed_object_handles));
    dev->completed_object_handle_count = 0;
    dev->last_object_scan_tick = 0;
    dev->event_degraded = false;
    dev->event_scan_urgent = false;
    dev->event_pending_overflow = false;
    dev->event_success_streak = 0;
    dev->active_poll_started_tick = 0;
    dev->active_poll_window = false;
    dev->aperture_current = 0;
    dev->aperture_value_count = 0;
    dev->aperture_current_valid = false;
    dev->aperture_values_valid = false;
    dev->last_remote_shoot_tick = 0;
    dev->last_remote_aperture_tick = 0;
    dev->remote_shoot_executed = false;
    dev->remote_aperture_executed = false;
#if CONFIG_TETHER_ENABLE
    tether_wifi_notify_ptp_ready(false);
#endif
    dev->state = dev->dev_gone ? PTP_STATE_DISCONNECTED : PTP_STATE_IDLE;
    dev->dev_gone = false;
    dev->actions &= ~ACTION_CLEANUP;
}

static esp_err_t open_parse_claim(ptp_dev_t *dev)
{
    esp_err_t err = usb_host_device_open(dev->client_hdl, dev->dev_addr, &dev->dev_hdl);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "usb_host_device_open(addr=%u) failed: %s", dev->dev_addr, esp_err_to_name(err));
        return err;
    }
    dev->dev_open = true;
    dev->state = PTP_STATE_DEV_OPEN;

    vTaskDelay(pdMS_TO_TICKS(PTP_CAMERA_SETTLE_MS));

    const usb_device_desc_t *dev_desc = NULL;
    err = usb_host_get_device_descriptor(dev->dev_hdl, &dev_desc);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "usb_host_get_device_descriptor failed: %s", esp_err_to_name(err));
        return err;
    }

    ESP_LOGI(TAG, "Device descriptor VID/PID: %04x:%04x",
             dev_desc->idVendor, dev_desc->idProduct);

    usb_device_info_t dev_info = {0};
    err = usb_host_device_info(dev->dev_hdl, &dev_info);
    if (err == ESP_OK) {
        char manufacturer[64];
        char product[64];
        usb_str_desc_to_ascii(dev_info.str_desc_manufacturer, manufacturer, sizeof(manufacturer));
        usb_str_desc_to_ascii(dev_info.str_desc_product, product, sizeof(product));
        ESP_LOGI(TAG, "Manufacturer string: %s", manufacturer[0] ? manufacturer : "(none)");
        ESP_LOGI(TAG, "Product string: %s", product[0] ? product : "(none)");
    } else {
        ESP_LOGW(TAG, "usb_host_device_info failed: %s", esp_err_to_name(err));
    }

    if (dev_desc->idVendor != CANON_VID || dev_desc->idProduct != CANON_EOS_5D_MARK_IV_PID) {
        ESP_LOGW(TAG, "Not target Canon DSLR; got VID=%04x PID=%04x", dev_desc->idVendor, dev_desc->idProduct);
        return ESP_ERR_NOT_FOUND;
    }
    ESP_LOGI(TAG, "Canon DSLR matched VID=%04X PID=%04X", dev_desc->idVendor, dev_desc->idProduct);

    const usb_config_desc_t *cfg = NULL;
    err = usb_host_get_active_config_descriptor(dev->dev_hdl, &cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "usb_host_get_active_config_descriptor failed: %s", esp_err_to_name(err));
        return err;
    }

    if (!parse_ptp_interface(dev, cfg)) {
        ESP_LOGE(TAG, "No Still Image/PTP interface with bulk IN/OUT endpoints found");
        return ESP_ERR_NOT_FOUND;
    }
    dev->state = PTP_STATE_DESC_PARSED;

    err = usb_host_interface_claim(dev->client_hdl, dev->dev_hdl, dev->interface_number, dev->alternate_setting);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "usb_host_interface_claim(intf=%u alt=%u) failed: %s",
                 dev->interface_number, dev->alternate_setting, esp_err_to_name(err));
        return err;
    }

    dev->intf_claimed = true;
    dev->next_transaction_id = 1;
    dev->state = PTP_STATE_INTF_CLAIMED;
    ESP_LOGI(TAG, "Interface claimed");
    return ESP_OK;
}

static esp_err_t run_ptp_sequence(ptp_dev_t *dev)
{
    esp_err_t err = ESP_FAIL;

    for (int attempt = 1; attempt <= 3; attempt++) {
        ESP_LOGI(TAG, "GetDeviceInfo attempt %d/3", attempt);
        err = ptp_get_device_info(dev);
        if (err == ESP_OK) {
            dev->state = PTP_STATE_GET_INFO_DONE;
            break;
        }
        if (dev->dev_gone) {
            return ESP_ERR_INVALID_STATE;
        }
        ESP_LOGW(TAG, "GetDeviceInfo failed attempt=%d err=%s", attempt, esp_err_to_name(err));
        vTaskDelay(pdMS_TO_TICKS(PTP_RETRY_BASE_DELAY_MS + attempt * 50));
    }
    if (err != ESP_OK) {
        return err;
    }

    for (int attempt = 1; attempt <= 6; attempt++) {
        ESP_LOGI(TAG, "OpenSession attempt %d/6", attempt);
        err = ptp_open_session(dev, 1);
        if (err == ESP_OK) {
            dev->session_id = 1;
            dev->state = PTP_STATE_SESSION_OPEN;
            ESP_LOGI(TAG, "PTP session opened");
            return ptp_canon_eos_enable_passive_tether(dev);
        }
        if (dev->dev_gone) {
            return ESP_ERR_INVALID_STATE;
        }
        ESP_LOGW(TAG, "OpenSession failed attempt=%d err=%s", attempt, esp_err_to_name(err));
        vTaskDelay(pdMS_TO_TICKS(PTP_RETRY_BASE_DELAY_MS + attempt * 30));
    }

    return err;
}

static void handle_open_device_action(ptp_dev_t *dev)
{
    if (!dev || dev->dev_addr == 0) {
        return;
    }
    if (dev->state != PTP_STATE_IDLE && dev->state != PTP_STATE_DISCONNECTED) {
        ESP_LOGW(TAG, "Ignoring OPEN_DEV action in state=%d", dev->state);
        return;
    }

    esp_err_t err = open_parse_claim(dev);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "open_parse_claim failed: %s", esp_err_to_name(err));
        dev->state = PTP_STATE_ERROR;
        dev->actions |= ACTION_CLEANUP;
        return;
    }

    err = run_ptp_sequence(dev);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "PTP sequence failed: %s", esp_err_to_name(err));
        dev->state = PTP_STATE_ERROR;
        dev->actions |= ACTION_CLEANUP;
        return;
    }

}

/* ---------- USB Host tasks ---------- */

static void usb_client_event_cb(const usb_host_client_event_msg_t *event_msg, void *arg)
{
    ptp_dev_t *dev = (ptp_dev_t *)arg;
    if (!dev || !event_msg) {
        return;
    }

    switch (event_msg->event) {
    case USB_HOST_CLIENT_EVENT_NEW_DEV:
        ESP_LOGI(TAG, "NEW_DEV addr=%u", event_msg->new_dev.address);
        if (dev->state == PTP_STATE_IDLE || dev->state == PTP_STATE_DISCONNECTED) {
            dev->dev_addr = event_msg->new_dev.address;
            dev->actions |= ACTION_OPEN_DEV;
        } else {
            ESP_LOGW(TAG, "Device already active/state=%d; new addr=%u ignored",
                     dev->state, event_msg->new_dev.address);
        }
        break;

    case USB_HOST_CLIENT_EVENT_DEV_GONE:
        ESP_LOGW(TAG, "DEV_GONE dev_hdl=%p", event_msg->dev_gone.dev_hdl);
        if (event_msg->dev_gone.dev_hdl == dev->dev_hdl || dev->dev_hdl == NULL) {
            dev->dev_gone = true;
            dev->state = PTP_STATE_DISCONNECTED;
            dev->actions |= ACTION_CLEANUP;
        }
        break;

    default:
        ESP_LOGW(TAG, "Unhandled USB client event=%d", event_msg->event);
        break;
    }
}

void usb_host_daemon_task(void *arg)
{
    (void)arg;

    const usb_host_config_t host_config = {
        .skip_phy_setup = false,
        .root_port_unpowered = false,
        .intr_flags = ESP_INTR_FLAG_LEVEL1,
        .enum_filter_cb = NULL,
        .fifo_settings_custom = {0},
        .peripheral_map = 0,      /* ESP32-P4: 0 selects default host peripheral, normally HS-capable. */
    };

    esp_err_t err = usb_host_install(&host_config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "usb_host_install failed: %s", esp_err_to_name(err));
        vTaskDelete(NULL);
        return;
    }

    ESP_LOGI(TAG, "USB Host installed");
    xSemaphoreGive(s_usb_host_ready_sem);

    while (1) {
        uint32_t event_flags = 0;
        err = usb_host_lib_handle_events(portMAX_DELAY, &event_flags);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "usb_host_lib_handle_events failed: %s", esp_err_to_name(err));
            continue;
        }

        if (event_flags & USB_HOST_LIB_EVENT_FLAGS_NO_CLIENTS) {
            ESP_LOGI(TAG, "USB_HOST_LIB_EVENT_FLAGS_NO_CLIENTS");
            err = usb_host_device_free_all();
            if (err != ESP_OK && err != ESP_ERR_NOT_FINISHED) {
                ESP_LOGW(TAG, "usb_host_device_free_all failed: %s", esp_err_to_name(err));
            }
        }
        if (event_flags & USB_HOST_LIB_EVENT_FLAGS_ALL_FREE) {
            ESP_LOGI(TAG, "USB_HOST_LIB_EVENT_FLAGS_ALL_FREE");
            /* Demo keeps running. For a real shutdown, call usb_host_uninstall() here after all clients deregister. */
        }
    }

    /* Not reached in this demo. */
    usb_host_uninstall();
    vTaskDelete(NULL);
}

void usb_client_task(void *arg)
{
    ptp_dev_t *dev = (ptp_dev_t *)arg;

    xSemaphoreTake(s_usb_host_ready_sem, portMAX_DELAY);

    const usb_host_client_config_t client_config = {
        .is_synchronous = false,
        .max_num_event_msg = PTP_CLIENT_EVENT_QUEUE_LEN,
        .async = {
            .client_event_callback = usb_client_event_cb,
            .callback_arg = dev,
        },
    };

    esp_err_t err = usb_host_client_register(&client_config, &dev->client_hdl);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "usb_host_client_register failed: %s", esp_err_to_name(err));
        vTaskDelete(NULL);
        return;
    }
    ESP_LOGI(TAG, "USB client registered");

    err = ptp_metadata_buffer_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "PTP metadata buffer initialization failed: %s", esp_err_to_name(err));
        usb_host_client_deregister(dev->client_hdl);
        vTaskDelete(NULL);
        return;
    }
    err = ptp_sync_slots_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "PTP command/metadata transfer slots unavailable: %s",
                 esp_err_to_name(err));
        usb_host_client_deregister(dev->client_hdl);
        vTaskDelete(NULL);
        return;
    }
    err = ptp_stream_pipe_init(&s_ptp_stream_pipe);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "PTP double-buffer stream slots unavailable: %s",
                 esp_err_to_name(err));
        ptp_sync_slot_deinit(&s_bulk_out_slot);
        ptp_sync_slot_deinit(&s_bulk_in_slot);
        usb_host_client_deregister(dev->client_hdl);
        vTaskDelete(NULL);
        return;
    }
    s_ptp_stream_pipe_ready = true;
    ESP_LOGI(TAG,
             "Reusable USB slots ready: command OUT=1 metadata IN=1 stream IN=%u x %u",
             (unsigned)PTP_STREAM_BUFFER_COUNT,
             (unsigned)PTP_STREAM_BUFFER_SIZE);

#if CONFIG_UDP_REMOTE_ENABLE
    udp_remote_set_wakeup_task(xTaskGetCurrentTaskHandle());
#endif

    uint8_t addr_list[4] = {0};
    int num_devs = 0;
    err = usb_host_device_addr_list_fill(4, addr_list, &num_devs);
    if (err == ESP_OK && num_devs > 0) {
        ESP_LOGI(TAG, "Existing USB device count=%d; opening addr=%u", num_devs, addr_list[0]);
        dev->dev_addr = addr_list[0];
        dev->actions |= ACTION_OPEN_DEV;
    } else if (err != ESP_OK) {
        ESP_LOGW(TAG, "usb_host_device_addr_list_fill failed: %s", esp_err_to_name(err));
    }

    while (1) {
        err = usb_host_client_handle_events(dev->client_hdl, pdMS_TO_TICKS(20));
        if (err != ESP_OK && err != ESP_ERR_TIMEOUT) {
            ESP_LOGW(TAG, "usb_host_client_handle_events failed: %s", esp_err_to_name(err));
        }

        if (dev->actions & ACTION_CLEANUP) {
            ptp_cleanup_device(dev);
        }

        if (dev->actions & ACTION_OPEN_DEV) {
            dev->actions &= ~ACTION_OPEN_DEV;
            handle_open_device_action(dev);
        }

        /* This point is outside every PTP transaction, including GetEvent's
         * DATA/final-RESPONSE pair and all GetObject downloads. Commands are
         * also drained and discarded here while the camera is unavailable so
         * an old SHOOT can never execute after a later reconnect. */
        ptp_process_remote_command(dev);

        if (dev->state == PTP_STATE_SESSION_OPEN) {
            bool remote_wakeup = false;
            /* This task is the sole owner of the USB client handle. EOS
             * notifications and their follow-up downloads must stay here. */
            err = ptp_canon_eos_poll_once(dev, dev->eos_events_primed);
            if (err != ESP_OK) {
                if (!dev->dev_gone) {
                    ESP_LOGW(TAG, "Canon EOS event poll failed: %s", esp_err_to_name(err));
                    ptp_event_health_failed(dev, "GetEvent transport/parse/transaction error");
                    remote_wakeup = ptp_wait_or_remote_wakeup(PTP_RETRY_BASE_DELAY_MS);
                }
            } else {
                ptp_event_health_succeeded(dev);
                const TickType_t poll_now = xTaskGetTickCount();
                const bool active = ptp_active_poll_window(dev, poll_now);
                if (!active) {
                    dev->active_poll_window = false;
                }
                remote_wakeup = ptp_wait_or_remote_wakeup(
                    active ? PTP_EOS_EVENT_POLL_ACTIVE_MS : PTP_EOS_EVENT_POLL_IDLE_MS);
            }

            if (remote_wakeup) {
                /* Process the queued camera command before a periodic object
                 * scan can add latency. */
                continue;
            }

            const TickType_t now = xTaskGetTickCount();
            const uint32_t scan_interval_ms =
                dev->event_degraded ? PTP_OBJECT_SCAN_DEGRADED_MS
                                    : PTP_OBJECT_SCAN_HEALTHY_MS;
            if (dev->event_scan_urgent ||
                (now - dev->last_object_scan_tick) >=
                    pdMS_TO_TICKS(scan_interval_ms)) {
                dev->last_object_scan_tick = now;
                err = ptp_scan_camera_objects(dev, true);
                if (err == ESP_OK) {
                    dev->event_scan_urgent = false;
                } else if (!dev->dev_gone) {
                    ESP_LOGW(TAG, "Object fallback scan failed: %s",
                             esp_err_to_name(err));
                    dev->event_scan_urgent = true;
                }
            }
        }
    }

    ptp_stream_cancel_all(dev, &s_ptp_stream_pipe);
    ptp_stream_pipe_deinit(&s_ptp_stream_pipe);
    ptp_sync_slot_deinit(&s_bulk_out_slot);
    ptp_sync_slot_deinit(&s_bulk_in_slot);
    usb_host_client_deregister(dev->client_hdl);
    vTaskDelete(NULL);
}

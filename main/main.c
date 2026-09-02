/*
 * ESP32-P4 / ESP-IDF 6.0.2 / espressif/usb
 * Canon EOS 5D Mark IV USB PTP minimal host:
 *   GetDeviceInfo -> OpenSession(session_id=1)
 *
 * Notes:
 * - The USB Host Library is asynchronous. The sync-style wrappers below keep
 *   calling usb_host_client_handle_events() while waiting, because transfer
 *   callbacks are dispatched from that function.
 * - This is a minimal PTP transport example. It intentionally avoids a generic
 *   PTP object layer and focuses on opening a PTP session reliably.
 */

#include <stdbool.h>
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_intr_alloc.h"
#include "esp_log.h"
#include "esp_timer.h"

#include "usb/usb_host.h"
#include "usb/usb_helpers.h"
#include "transfer_queue.h"
#include "wifi_station.h"
#include "image_sender.h"
#include "ls013b7dh03.h"
#include "display_ui.h"
#include "udp_remote.h"
#include "canon_ptp_host.h"
#include "ptp_object.h"
#include "tether_config.h"
#include "tether_provision.h"

static const char *TAG = "CANON_PTP";

void app_main(void)
{
    memset(&s_ptp_dev, 0, sizeof(s_ptp_dev));
    s_ptp_dev.state = PTP_STATE_IDLE;

    esp_err_t err;

#if CONFIG_LS013B7DH03_ENABLE
    err = ls013b7dh03_init();
    if (err != ESP_OK) {
        /* The display is an optional observer; PTP capture continues on error. */
        ESP_LOGE(TAG, "Memory LCD initialization failed; continuing without display: %s",
                 esp_err_to_name(err));
    }
#endif

#if CONFIG_TETHER_ENABLE
    bool transfer_queue_ready = false;
    bool tether_wifi_ready = false;

    err = tether_config_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "runtime tether config init failed: %s",
                 esp_err_to_name(err));
    }

    err = transfer_queue_start();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "transfer queue init failed: %s", esp_err_to_name(err));
    } else {
        transfer_queue_ready = true;
    }

    err = tether_wifi_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Wi-Fi station init failed: %s", esp_err_to_name(err));
    } else {
        tether_wifi_ready = true;
    }

    if (transfer_queue_ready && tether_wifi_ready) {
        err = image_sender_start();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "image sender init failed: %s", esp_err_to_name(err));
        } else {
            s_tether_pipeline_ready = true;
            ESP_LOGI(TAG,
                     "PSRAM-only tether pipeline ready: cache=%u bytes, no local image storage",
                     (unsigned)transfer_cache_limit());
        }
    }

#if CONFIG_TETHER_PROVISION_ENABLE
    err = tether_provision_start();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "USB-UART provisioning init failed; PTP continues: %s",
                 esp_err_to_name(err));
    }
#endif
#endif

    s_usb_host_ready_sem = xSemaphoreCreateBinary();
    if (!s_usb_host_ready_sem) {
        ESP_LOGE(TAG, "xSemaphoreCreateBinary(host_ready) failed");
        return;
    }

    xTaskCreatePinnedToCore(usb_host_daemon_task, "usb_daemon", 4096, NULL, 20, NULL, 1);
    xTaskCreatePinnedToCore(usb_client_task, "usb_client", 16384, &s_ptp_dev, 10, NULL, 1);

#if CONFIG_LS013B7DH03_ENABLE && CONFIG_LS013B7DH03_UI_ENABLE
    err = display_ui_start();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Display UI initialization failed; system will continue: %s",
                 esp_err_to_name(err));
    }
#endif
}

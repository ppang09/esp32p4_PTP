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

static const char *TAG = "CANON_PTP";

#if CONFIG_TETHER_RUNTIME_METRICS
#define TETHER_METRIC_NOW_US() esp_timer_get_time()
#else
#define TETHER_METRIC_NOW_US() ((int64_t)0)
#endif

#define CANON_VID                         0x04A9
#define CANON_EOS_5D_MARK_IV_PID          0x3281

#define EXPECTED_BULK_IN_EP               0x81
#define EXPECTED_BULK_OUT_EP              0x02
#define EXPECTED_INTR_IN_EP               0x83

#define USB_CLASS_STILL_IMAGE_PTP         0x06

#define PTP_USB_CONTAINER_COMMAND         1
#define PTP_USB_CONTAINER_DATA            2
#define PTP_USB_CONTAINER_RESPONSE        3
#define PTP_USB_CONTAINER_EVENT           4

#define PTP_OC_GetDeviceInfo              0x1001
#define PTP_OC_OpenSession                0x1002
#define PTP_OC_GetObjectInfo              0x1008
#define PTP_OC_GetObject                  0x1009
#define PTP_OC_GetObjectHandles           0x1007

/* Canon EOS uses a vendor event queue on the bulk endpoints instead of the
 * standard PTP interrupt endpoint for object notifications. */
#define PTP_OC_CANON_EOS_SetRemoteMode    0x9114
#define PTP_OC_CANON_EOS_SetEventMode     0x9115
#define PTP_OC_CANON_EOS_GetEvent         0x9116
#define PTP_OC_CANON_EOS_SetDevicePropValueEx 0x9110
#define PTP_OC_CANON_EOS_RemoteReleaseOn  0x9128
#define PTP_OC_CANON_EOS_RemoteReleaseOff 0x9129

#define PTP_EC_ObjectAdded                0x4002
#define PTP_EC_CANON_EOS_ObjectAddedEx    0xc181
#define PTP_EC_CANON_EOS_RequestObjectTransfer 0xc186
#define PTP_EC_CANON_EOS_PropValueChanged 0xc189
#define PTP_EC_CANON_EOS_AvailListChanged 0xc18a
/* EOS 5D Mark IV reports newly captured card objects with this newer
 * ObjectAdded layout (ObjectAddedEx64 in newer libmtp terminology). */
#define PTP_EC_CANON_EOS_ObjectAddedUnknown 0xc1a7

#define PTP_OF_EXIF_JPEG                  0x3801
#define PTP_DPC_CANON_EOS_Aperture        0xd101

#define PTP_RC_OK                         0x2001
#define PTP_RC_GeneralError               0x2002
#define PTP_RC_SessionNotOpen             0x2003
#define PTP_RC_InvalidTransactionID       0x2004
#define PTP_RC_OperationNotSupported      0x2005
#define PTP_RC_DeviceBusy                 0x2019

#ifndef CONFIG_PTP_OUT_ZLP_ENABLE
#define CONFIG_PTP_OUT_ZLP_ENABLE         1
#endif

#define PTP_CLIENT_EVENT_QUEUE_LEN        8
#define PTP_CAMERA_SETTLE_MS              350
#define PTP_TRANSFER_TIMEOUT_MS           2000
#define PTP_COMMAND_TIMEOUT_MS            2500
#define PTP_RETRY_BASE_DELAY_MS           300
#define PTP_MAX_PARAMS                    5
#define PTP_MAX_COMMAND_BYTES             (12 + 4 * PTP_MAX_PARAMS)
#define PTP_PAYLOAD_BUF_SIZE              8192
#define PTP_EOS_EVENT_BUF_SIZE            32768
#define PTP_METADATA_BUF_SIZE             8192
#ifndef CONFIG_TETHER_EVENT_POLL_IDLE_MS
#define CONFIG_TETHER_EVENT_POLL_IDLE_MS  750
#endif
#ifndef CONFIG_TETHER_EVENT_POLL_ACTIVE_MS
#define CONFIG_TETHER_EVENT_POLL_ACTIVE_MS 100
#endif
#ifndef CONFIG_TETHER_EVENT_ACTIVE_WINDOW_MS
#define CONFIG_TETHER_EVENT_ACTIVE_WINDOW_MS 3000
#endif
#ifndef CONFIG_TETHER_OBJECT_SCAN_HEALTHY_MS
#define CONFIG_TETHER_OBJECT_SCAN_HEALTHY_MS 15000
#endif
#ifndef CONFIG_TETHER_OBJECT_SCAN_DEGRADED_MS
#define CONFIG_TETHER_OBJECT_SCAN_DEGRADED_MS 1500
#endif
#define PTP_EOS_EVENT_POLL_IDLE_MS        CONFIG_TETHER_EVENT_POLL_IDLE_MS
#define PTP_EOS_EVENT_POLL_ACTIVE_MS      CONFIG_TETHER_EVENT_POLL_ACTIVE_MS
#define PTP_EOS_ACTIVE_WINDOW_MS          CONFIG_TETHER_EVENT_ACTIVE_WINDOW_MS
#define PTP_OBJECT_SCAN_HEALTHY_MS        CONFIG_TETHER_OBJECT_SCAN_HEALTHY_MS
#define PTP_OBJECT_SCAN_DEGRADED_MS       CONFIG_TETHER_OBJECT_SCAN_DEGRADED_MS
#define PTP_EVENT_HEALTHY_SUCCESS_COUNT   5
#define PTP_RX_CHUNK_MAX                  1024
#define PTP_STREAM_BUFFER_SIZE            (32 * 1024)
#define PTP_STREAM_BUFFER_COUNT           2
#define PTP_FIRST_IN_BYTES                0   /* 0 means one endpoint MPS */
#define PTP_FILENAME_MAX                  64
#define PTP_TRANSFER_NAME_MAX             128

#define PTP_EOS_EVENT_HEADER_SIZE         8
#define PTP_EOS_EVENT_OBJECT_ID_OFFSET    8
#define PTP_EOS_EVENT_OBJECT_FORMAT_OFFSET 0x10
#define PTP_EOS_MAX_PENDING_OBJECTS       8
#define PTP_COMPLETED_OBJECTS_TRACKED     256
#define PTP_EOS_MAX_APERTURE_VALUES       64
#define PTP_EOS_PROP_VALUE_OFFSET         0x0c
#define PTP_EOS_PROP_LIST_TYPE_OFFSET     0x0c
#define PTP_EOS_PROP_LIST_COUNT_OFFSET    0x10
#define PTP_EOS_PROP_LIST_DATA_OFFSET     0x14
#define PTP_EOS_PROP_LIST_ENUM_TYPE       3
#define PTP_EOS_RELEASE_HALF              1U
#define PTP_EOS_RELEASE_FULL              2U
#define PTP_EOS_RELEASE_WITH_AF           0U
#define PTP_REMOTE_BUSY_RETRIES           2

#define ACTION_OPEN_DEV                   (1UL << 0)
#define ACTION_CLEANUP                    (1UL << 1)

#ifndef MIN
#define MIN(a, b)                         ((a) < (b) ? (a) : (b))
#endif

#ifndef MAX
#define MAX(a, b)                         ((a) > (b) ? (a) : (b))
#endif

typedef enum {
    PTP_STATE_IDLE = 0,
    PTP_STATE_DEV_OPEN,
    PTP_STATE_DESC_PARSED,
    PTP_STATE_INTF_CLAIMED,
    PTP_STATE_GET_INFO_DONE,
    PTP_STATE_SESSION_OPEN,
    PTP_STATE_ERROR,
    PTP_STATE_DISCONNECTED,
} ptp_state_t;

typedef struct {
    uint32_t length;
    uint16_t type;
    uint16_t code;
    uint32_t transaction_id;
    uint32_t params[5];
    size_t param_count;
} ptp_container_t;

typedef struct {
    SemaphoreHandle_t done_sem;
    usb_transfer_status_t status;
    int actual_num_bytes;
    bool completed;
} transfer_wait_ctx_t;

typedef struct {
    usb_host_client_handle_t client_hdl;
    usb_device_handle_t dev_hdl;

    uint8_t dev_addr;
    uint32_t actions;
    bool dev_open;
    bool intf_claimed;
    volatile bool dev_gone;

    ptp_state_t state;

    uint8_t interface_number;
    uint8_t alternate_setting;

    uint8_t bulk_in_ep;
    uint8_t bulk_out_ep;
    uint8_t intr_in_ep;
    uint16_t bulk_in_mps;
    uint16_t bulk_out_mps;
    uint16_t intr_in_mps;

    uint32_t session_id;
    uint32_t next_transaction_id;
    bool eos_events_primed;
    bool object_scan_primed;
    uint32_t last_seen_object_handle;
    uint32_t retry_object_handle;
    uint32_t completed_object_handles[PTP_COMPLETED_OBJECTS_TRACKED];
    size_t completed_object_handle_count;
    TickType_t last_object_scan_tick;
    bool event_degraded;
    bool event_scan_urgent;
    bool event_pending_overflow;
    uint8_t event_success_streak;
    TickType_t active_poll_started_tick;
    bool active_poll_window;
    uint16_t aperture_current;
    uint16_t aperture_values[PTP_EOS_MAX_APERTURE_VALUES];
    size_t aperture_value_count;
    bool aperture_current_valid;
    bool aperture_values_valid;
    TickType_t last_remote_shoot_tick;
    TickType_t last_remote_aperture_tick;
    bool remote_shoot_executed;
    bool remote_aperture_executed;
} ptp_dev_t;

typedef struct {
    uint16_t object_format;
    uint32_t compressed_size;
    char filename[PTP_FILENAME_MAX];
} ptp_object_info_t;

typedef enum {
    PTP_MEDIA_UNSUPPORTED = 0,
    PTP_MEDIA_JPEG,
    PTP_MEDIA_RAW,
} ptp_media_kind_t;

_Static_assert(SIZE_MAX >= UINT32_MAX,
               "PTP ObjectInfo compressed_size must fit in size_t");

static SemaphoreHandle_t s_usb_host_ready_sem;
static ptp_dev_t s_ptp_dev;
static bool s_tether_pipeline_ready;
/* GetEvent and GetObjectHandles are strictly serialized in usb_client_task.
 * This metadata buffer must never be used by the asynchronous USB stream pipe. */
static uint8_t *s_ptp_event_buffer;
static uint8_t *s_ptp_metadata_buffer;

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

static esp_err_t ptp_metadata_buffer_init(void)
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

static void ptp_refresh_active_poll_window(ptp_dev_t *dev)
{
    if (!dev) {
        return;
    }
    dev->active_poll_started_tick = xTaskGetTickCount();
    dev->active_poll_window = true;
}

static bool ptp_active_poll_window(const ptp_dev_t *dev, TickType_t now)
{
    if (!dev || !dev->active_poll_window) {
        return false;
    }

    /* Subtraction is wrap-safe for the configured interval, unlike an
     * absolute deadline comparison. */
    return (TickType_t)(now - dev->active_poll_started_tick) <
           pdMS_TO_TICKS(PTP_EOS_ACTIVE_WINDOW_MS);
}

static void ptp_event_health_failed(ptp_dev_t *dev, const char *reason)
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

static void ptp_event_health_succeeded(ptp_dev_t *dev)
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

static void ptp_completed_handle_record(ptp_dev_t *dev, uint32_t handle)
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

static bool ptp_completed_handle_take(ptp_dev_t *dev, uint32_t handle)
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

static bool ptp_completed_handle_known(const ptp_dev_t *dev, uint32_t handle)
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

/* ---------- Little-endian helpers: safe for unaligned buffers ---------- */

static uint16_t le16_read(const uint8_t *p)
{
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t le32_read(const uint8_t *p)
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

static void le32_write(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xff);
    p[1] = (uint8_t)((v >> 8) & 0xff);
    p[2] = (uint8_t)((v >> 16) & 0xff);
    p[3] = (uint8_t)((v >> 24) & 0xff);
}

/* ---------- Logging helpers ---------- */

static const char *ptp_rc_to_str(uint16_t rc)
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

static void log_hex(const char *label, const uint8_t *data, size_t len, size_t max_len)
{
    const size_t dump_len = MIN(len, max_len);
    ESP_LOGD(TAG, "%s len=%u dump=%u", label, (unsigned)len, (unsigned)dump_len);
    if (dump_len > 0) {
        ESP_LOG_BUFFER_HEXDUMP(TAG, data, dump_len, ESP_LOG_DEBUG);
    }
}

static void usb_str_desc_to_ascii(const usb_str_desc_t *str_desc, char *out, size_t out_size)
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

typedef struct {
    usb_transfer_t *transfer;
    transfer_wait_ctx_t wait;
    size_t capacity;
    bool in_flight;
} ptp_sync_slot_t;

static ptp_sync_slot_t s_bulk_out_slot;
static ptp_sync_slot_t s_bulk_in_slot;

static void ptp_sync_slot_deinit(ptp_sync_slot_t *slot)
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

static esp_err_t ptp_sync_slots_init(void)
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

static ptp_stream_pipe_t s_ptp_stream_pipe;
static bool s_ptp_stream_pipe_ready;

static void ptp_stream_pipe_deinit(ptp_stream_pipe_t *pipe)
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

static esp_err_t ptp_stream_pipe_init(ptp_stream_pipe_t *pipe)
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

static esp_err_t ptp_stream_submit_slot(ptp_dev_t *dev,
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

static esp_err_t ptp_stream_wait_sequence(ptp_dev_t *dev,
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

static void ptp_stream_cancel_all(ptp_dev_t *dev, ptp_stream_pipe_t *pipe)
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

static esp_err_t ptp_stream_read_single(ptp_dev_t *dev,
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

static esp_err_t ptp_send_command(ptp_dev_t *dev,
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

static esp_err_t ptp_send_data(ptp_dev_t *dev,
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

static esp_err_t ptp_parse_container_header(const uint8_t *buf, size_t len, ptp_container_t *out)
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

static esp_err_t ptp_read_container(ptp_dev_t *dev,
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

static esp_err_t ptp_validate_response(const ptp_container_t *resp,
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

static uint32_t ptp_next_transaction_id(ptp_dev_t *dev)
{
    if (!dev) {
        return 0;
    }
    if (dev->next_transaction_id == 0) {
        dev->next_transaction_id = 1;
    }
    return dev->next_transaction_id++;
}

static esp_err_t ptp_read_final_response_code(ptp_dev_t *dev,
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

static esp_err_t ptp_read_final_response(ptp_dev_t *dev,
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

static esp_err_t ptp_get_device_info(ptp_dev_t *dev)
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

static esp_err_t ptp_open_session(ptp_dev_t *dev, uint32_t session_id)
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
    uint8_t *cache_data = transfer_cache_alloc(cache_size);
    if (!cache_data) {
        ESP_LOGW(TAG,
                 "PSRAM cache unavailable for %s; object remains on camera for retry",
                 filename);
        return ESP_ERR_NO_MEM;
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
    transfer_cache_mark_usb_complete(cache_data);

    const esp_err_t queue_err = transfer_queue_submit_ready_wait(
        filename, file_bytes, object_crc, cache_data, cache_size,
        portMAX_DELAY);
    if (queue_err != ESP_OK) {
        transfer_cache_release(cache_data, cache_size);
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
    transfer_cache_release(cache_data, cache_size);
    ESP_LOGE(TAG, "GetObject staging failed for %s: %s",
             filename, esp_err_to_name(err));
    return err;
}

static esp_err_t ptp_handle_object_added(ptp_dev_t *dev, uint32_t object_handle)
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
static esp_err_t ptp_scan_camera_objects(ptp_dev_t *dev, bool save_new_objects)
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

static void ptp_process_remote_command(ptp_dev_t *dev)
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

static bool ptp_wait_or_remote_wakeup(uint32_t timeout_ms)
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

static esp_err_t ptp_canon_eos_poll_once(ptp_dev_t *dev, bool save_new_objects)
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

static esp_err_t ptp_canon_eos_enable_passive_tether(ptp_dev_t *dev)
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

static void usb_host_daemon_task(void *arg)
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

static void usb_client_task(void *arg)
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

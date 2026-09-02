#pragma once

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
               "size_t must hold every 32-bit PTP payload length");

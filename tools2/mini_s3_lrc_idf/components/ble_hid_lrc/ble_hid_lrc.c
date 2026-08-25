#include "ble_hid_lrc.h"

#include <string.h>

#include "app_config.h"
#include "app_state.h"
#include "esp_bt.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_pm.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "freertos/timers.h"
#include "host/ble_gap.h"
#include "host/ble_gatt.h"
#include "host/ble_hs.h"
#include "host/ble_hs_mbuf.h"
#include "host/ble_store.h"
#include "host/util/util.h"
#include "nimble/ble.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "os/os_mbuf.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"
#include "store/config/ble_store_config.h"

#define UUID_DEVICE_INFO_SERVICE     0x180A
#define UUID_BATTERY_SERVICE         0x180F
#define UUID_HID_SERVICE             0x1812
#define UUID_MANUFACTURER_NAME       0x2A29
#define UUID_PNP_ID                  0x2A50
#define UUID_BATTERY_LEVEL           0x2A19
#define UUID_HID_INFORMATION         0x2A4A
#define UUID_REPORT_MAP              0x2A4B
#define UUID_HID_CONTROL_POINT       0x2A4C
#define UUID_REPORT                  0x2A4D
#define UUID_PROTOCOL_MODE           0x2A4E
#define UUID_BOOT_KEYBOARD_INPUT     0x2A22
#define UUID_REPORT_REFERENCE        0x2908

#define HID_REPORT_TYPE_INPUT        0x01
#define HID_PROTOCOL_MODE_REPORT     0x01

static const char *TAG = "ble_hid";

/*
 * ESP-IDF 6.0.1 provides this symbol but does not declare it from
 * store/config/ble_store_config.h. Espressif's own NimBLE examples use the
 * same forward declaration before calling it.
 */
void ble_store_config_init(void);

static const uint8_t s_hid_report_map[] = {
    0x05, 0x01,
    0x09, 0x06,
    0xA1, 0x01,
    0x85, APP_HID_REPORT_ID_KEYBOARD,
    0x05, 0x07,
    0x19, 0xE0,
    0x29, 0xE7,
    0x15, 0x00,
    0x25, 0x01,
    0x75, 0x01,
    0x95, 0x08,
    0x81, 0x02,
    0x95, 0x01,
    0x75, 0x08,
    0x81, 0x03,
    0x95, 0x06,
    0x75, 0x08,
    0x15, 0x00,
    0x25, 0x65,
    0x05, 0x07,
    0x19, 0x00,
    0x29, 0x65,
    0x81, 0x00,
    0xC0,
};

static const uint8_t s_hid_info[] = {
    0x11, 0x01, 0x00, 0x01,
};

static const uint8_t s_pnp_id[] = {
    0x02,
    0x5E, 0x04,
    0x8E, 0x02,
    0x00, 0x01,
};

static uint8_t s_protocol_mode = HID_PROTOCOL_MODE_REPORT;
static uint8_t s_keyboard_report[8];
static uint8_t s_battery_level;
static uint16_t s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
static uint16_t s_input_report_handle;
static uint16_t s_boot_input_report_handle;
static uint16_t s_battery_level_handle;
static uint8_t s_own_addr_type;
static bool s_connected;
static bool s_synced;
static bool s_pairing_open;
static bool s_fast_adv_active;
#if CONFIG_PM_ENABLE
static esp_pm_lock_handle_t s_no_light_sleep_lock;
static esp_pm_lock_handle_t s_cpu_freq_lock;
static esp_pm_lock_handle_t s_apb_freq_lock;
static bool s_no_light_sleep_lock_taken;
static bool s_cpu_freq_lock_taken;
static bool s_apb_freq_lock_taken;
#endif
#if defined(CONFIG_BT_CTRL_MODEM_SLEEP) && CONFIG_BT_CTRL_MODEM_SLEEP
static bool s_bt_sleep_disabled;
#endif
static QueueHandle_t s_key_queue;
static TimerHandle_t s_fast_timer;
static TimerHandle_t s_low_power_restore_timer;
static ble_hid_lrc_event_cb_t s_event_cb;
static void *s_event_ctx;

static int gap_event_cb(struct ble_gap_event *event, void *arg);

static int append_mbuf(struct os_mbuf *om, const void *data, size_t len)
{
    return os_mbuf_append(om, data, len) == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
}

static uint16_t uuid16_value(const ble_uuid_t *uuid)
{
    if (!uuid || uuid->type != BLE_UUID_TYPE_16) {
        return 0;
    }
    return ((const ble_uuid16_t *)uuid)->value;
}

static const char *hs_status_name(int status)
{
    switch (status) {
    case 0:
        return "ok";
    case BLE_HS_ENOTCONN:
        return "not connected";
    case BLE_HS_EAUTHEN:
        return "authentication";
    case BLE_HS_EENCRYPT:
        return "encryption";
    case BLE_HS_EENCRYPT_KEY_SZ:
        return "encryption key size";
    case BLE_HS_ETIMEOUT:
        return "timeout";
    case BLE_HS_EREJECT:
        return "rejected";
    default:
        if (status >= BLE_HS_ERR_HCI_BASE &&
            status < BLE_HS_ERR_HCI_BASE + 0x100) {
            return "hci";
        }
        return "unknown";
    }
}

static uint8_t hs_hci_reason(int reason)
{
    if (reason >= BLE_HS_ERR_HCI_BASE &&
        reason < BLE_HS_ERR_HCI_BASE + 0x100) {
        return (uint8_t)(reason - BLE_HS_ERR_HCI_BASE);
    }
    return (uint8_t)reason;
}

static const char *hci_reason_name(uint8_t reason)
{
    switch (reason) {
    case BLE_ERR_REM_USER_CONN_TERM:
        return "remote user terminated";
    case BLE_ERR_CONN_TERM_LOCAL:
        return "local host terminated";
    case BLE_ERR_CONN_ESTABLISHMENT:
        return "connection establishment failed";
    case BLE_ERR_CONN_SPVN_TMO:
        return "supervision timeout";
    case BLE_ERR_AUTH_FAIL:
        return "authentication failed";
    case BLE_ERR_PINKEY_MISSING:
        return "pin or key missing";
    case BLE_ERR_DIFF_TRANS_COLL:
        return "transaction collision";
    default:
        return "unknown";
    }
}

static void emit_event(ble_hid_lrc_event_id_t id, int reason)
{
    ble_hid_lrc_event_t event = {
        .id = id,
        .connected = s_connected,
        .pairing_open = s_pairing_open,
        .fast_adv_active = s_fast_adv_active,
        .reason = reason,
    };

    app_state_set_ble_connected(s_connected);
    app_state_set_pairing_open(s_pairing_open);
    app_state_set_fast_adv_active(s_fast_adv_active);

    if (s_event_cb) {
        s_event_cb(&event, s_event_ctx);
    }
}

static void acquire_pm_lock(esp_pm_lock_handle_t lock, bool *taken,
                            const char *name, const char *reason)
{
#if CONFIG_PM_ENABLE
    if (!lock || *taken) {
        return;
    }

    esp_err_t err = esp_pm_lock_acquire(lock);
    if (err == ESP_OK) {
        *taken = true;
        ESP_LOGI(TAG, "%s lock acquired: %s", name, reason);
    } else {
        ESP_LOGW(TAG, "%s lock acquire failed: %s", name,
                 esp_err_to_name(err));
    }
#else
    (void)lock;
    (void)taken;
    (void)name;
    (void)reason;
#endif
}

static void release_pm_lock(esp_pm_lock_handle_t lock, bool *taken,
                            const char *name, const char *reason)
{
#if CONFIG_PM_ENABLE
    if (!lock || !*taken) {
        return;
    }

    esp_err_t err = esp_pm_lock_release(lock);
    if (err == ESP_OK) {
        *taken = false;
        ESP_LOGI(TAG, "%s lock released: %s", name, reason);
    } else {
        ESP_LOGW(TAG, "%s lock release failed: %s", name,
                 esp_err_to_name(err));
    }
#else
    (void)lock;
    (void)taken;
    (void)name;
    (void)reason;
#endif
}

static void bt_modem_sleep_disable(const char *reason)
{
#if defined(CONFIG_BT_CTRL_MODEM_SLEEP) && CONFIG_BT_CTRL_MODEM_SLEEP
    if (s_bt_sleep_disabled) {
        return;
    }

    esp_err_t err = esp_bt_sleep_disable();
    if (err == ESP_OK) {
        s_bt_sleep_disabled = true;
        ESP_LOGI(TAG, "BT modem sleep disabled: %s", reason);
    } else if (err != ESP_ERR_NOT_SUPPORTED &&
               err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "BT modem sleep disable failed: %s",
                 esp_err_to_name(err));
    }
#else
    (void)reason;
#endif
}

static void bt_modem_sleep_enable(const char *reason)
{
#if defined(CONFIG_BT_CTRL_MODEM_SLEEP) && CONFIG_BT_CTRL_MODEM_SLEEP
    if (!s_bt_sleep_disabled) {
        return;
    }

    esp_err_t err = esp_bt_sleep_enable();
    if (err == ESP_OK) {
        s_bt_sleep_disabled = false;
        ESP_LOGI(TAG, "BT modem sleep enabled: %s", reason);
    } else if (err != ESP_ERR_NOT_SUPPORTED) {
        ESP_LOGW(TAG, "BT modem sleep enable failed: %s",
                 esp_err_to_name(err));
    }
#else
    (void)reason;
#endif
}

static void low_power_modes_disable(const char *reason)
{
#if CONFIG_PM_ENABLE
    acquire_pm_lock(s_no_light_sleep_lock, &s_no_light_sleep_lock_taken,
                    "no-light-sleep", reason);
    acquire_pm_lock(s_cpu_freq_lock, &s_cpu_freq_lock_taken,
                    "cpu-max", reason);
    acquire_pm_lock(s_apb_freq_lock, &s_apb_freq_lock_taken,
                    "apb-max", reason);
#else
    (void)reason;
#endif
    bt_modem_sleep_disable(reason);
}

static void low_power_modes_enable(const char *reason)
{
#if CONFIG_PM_ENABLE
    release_pm_lock(s_apb_freq_lock, &s_apb_freq_lock_taken,
                    "apb-max", reason);
    release_pm_lock(s_cpu_freq_lock, &s_cpu_freq_lock_taken,
                    "cpu-max", reason);
    release_pm_lock(s_no_light_sleep_lock, &s_no_light_sleep_lock_taken,
                    "no-light-sleep", reason);
#else
    (void)reason;
#endif
    bt_modem_sleep_enable(reason);
}

static void low_power_restore_timer_cb(TimerHandle_t timer)
{
    (void)timer;

    if (s_connected) {
        low_power_modes_enable("connected stable");
    } else {
        low_power_modes_disable("waiting for host");
    }
}

static void schedule_low_power_restore(void)
{
    if (!s_low_power_restore_timer) {
        return;
    }

    (void)xTimerStop(s_low_power_restore_timer, 0);
    (void)xTimerChangePeriod(
        s_low_power_restore_timer,
        pdMS_TO_TICKS(APP_CONNECTED_LOW_POWER_DELAY_MS), 0);
    (void)xTimerStart(s_low_power_restore_timer, 0);
}

static void cancel_low_power_restore(void)
{
    if (s_low_power_restore_timer) {
        (void)xTimerStop(s_low_power_restore_timer, 0);
    }
}

static int report_ref_access_cb(uint16_t conn_handle, uint16_t attr_handle,
                                struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn_handle;
    (void)attr_handle;
    (void)arg;

    if (ctxt->op != BLE_GATT_ACCESS_OP_READ_DSC) {
        return BLE_ATT_ERR_UNLIKELY;
    }

    const uint8_t report_ref[2] = {
        APP_HID_REPORT_ID_KEYBOARD,
        HID_REPORT_TYPE_INPUT,
    };
    return append_mbuf(ctxt->om, report_ref, sizeof(report_ref));
}

static int gatt_access_cb(uint16_t conn_handle, uint16_t attr_handle,
                          struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn_handle;
    (void)attr_handle;
    (void)arg;

    const uint16_t uuid = uuid16_value(ctxt->chr ? ctxt->chr->uuid : NULL);

    switch (ctxt->op) {
    case BLE_GATT_ACCESS_OP_READ_CHR:
        switch (uuid) {
        case UUID_MANUFACTURER_NAME:
            return append_mbuf(ctxt->om, APP_MANUFACTURER_NAME,
                               strlen(APP_MANUFACTURER_NAME));
        case UUID_PNP_ID:
            return append_mbuf(ctxt->om, s_pnp_id, sizeof(s_pnp_id));
        case UUID_BATTERY_LEVEL:
            return append_mbuf(ctxt->om, &s_battery_level, sizeof(s_battery_level));
        case UUID_HID_INFORMATION:
            return append_mbuf(ctxt->om, s_hid_info, sizeof(s_hid_info));
        case UUID_REPORT_MAP:
            return append_mbuf(ctxt->om, s_hid_report_map,
                               sizeof(s_hid_report_map));
        case UUID_PROTOCOL_MODE:
            return append_mbuf(ctxt->om, &s_protocol_mode,
                               sizeof(s_protocol_mode));
        case UUID_REPORT:
        case UUID_BOOT_KEYBOARD_INPUT:
            return append_mbuf(ctxt->om, s_keyboard_report,
                               sizeof(s_keyboard_report));
        default:
            return BLE_ATT_ERR_UNLIKELY;
        }

    case BLE_GATT_ACCESS_OP_WRITE_CHR:
        switch (uuid) {
        case UUID_PROTOCOL_MODE:
            if (OS_MBUF_PKTLEN(ctxt->om) != 1) {
                return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
            }
            if (os_mbuf_copydata(ctxt->om, 0, 1, &s_protocol_mode) != 0) {
                return BLE_ATT_ERR_UNLIKELY;
            }
            return 0;
        case UUID_HID_CONTROL_POINT:
            return 0;
        default:
            return BLE_ATT_ERR_UNLIKELY;
        }

    default:
        return BLE_ATT_ERR_UNLIKELY;
    }
}

static const struct ble_gatt_svc_def s_gatt_svcs[] = {
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = BLE_UUID16_DECLARE(UUID_DEVICE_INFO_SERVICE),
        .characteristics = (struct ble_gatt_chr_def[]) {
            {
                .uuid = BLE_UUID16_DECLARE(UUID_MANUFACTURER_NAME),
                .access_cb = gatt_access_cb,
                .flags = BLE_GATT_CHR_F_READ,
            },
            {
                .uuid = BLE_UUID16_DECLARE(UUID_PNP_ID),
                .access_cb = gatt_access_cb,
                .flags = BLE_GATT_CHR_F_READ,
            },
            {0},
        },
    },
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = BLE_UUID16_DECLARE(UUID_BATTERY_SERVICE),
        .characteristics = (struct ble_gatt_chr_def[]) {
            {
                .uuid = BLE_UUID16_DECLARE(UUID_BATTERY_LEVEL),
                .access_cb = gatt_access_cb,
                .val_handle = &s_battery_level_handle,
                .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_NOTIFY,
            },
            {0},
        },
    },
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = BLE_UUID16_DECLARE(UUID_HID_SERVICE),
        .characteristics = (struct ble_gatt_chr_def[]) {
            {
                .uuid = BLE_UUID16_DECLARE(UUID_HID_INFORMATION),
                .access_cb = gatt_access_cb,
                .flags = BLE_GATT_CHR_F_READ,
            },
            {
                .uuid = BLE_UUID16_DECLARE(UUID_REPORT_MAP),
                .access_cb = gatt_access_cb,
                .flags = BLE_GATT_CHR_F_READ,
            },
            {
                .uuid = BLE_UUID16_DECLARE(UUID_HID_CONTROL_POINT),
                .access_cb = gatt_access_cb,
                .flags = BLE_GATT_CHR_F_WRITE_NO_RSP,
            },
            {
                .uuid = BLE_UUID16_DECLARE(UUID_PROTOCOL_MODE),
                .access_cb = gatt_access_cb,
                .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_WRITE_NO_RSP,
            },
            {
                .uuid = BLE_UUID16_DECLARE(UUID_REPORT),
                .access_cb = gatt_access_cb,
                .val_handle = &s_input_report_handle,
                .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_NOTIFY,
                .descriptors = (struct ble_gatt_dsc_def[]) {
                    {
                        .uuid = BLE_UUID16_DECLARE(UUID_REPORT_REFERENCE),
                        .att_flags = BLE_ATT_F_READ,
                        .access_cb = report_ref_access_cb,
                    },
                    {0},
                },
            },
            {
                .uuid = BLE_UUID16_DECLARE(UUID_BOOT_KEYBOARD_INPUT),
                .access_cb = gatt_access_cb,
                .val_handle = &s_boot_input_report_handle,
                .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_NOTIFY,
            },
            {0},
        },
    },
    {0},
};

static void configure_adv_payload(void)
{
    static const ble_uuid16_t hid_uuid = BLE_UUID16_INIT(UUID_HID_SERVICE);
    struct ble_hs_adv_fields fields = {0};

    fields.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    fields.tx_pwr_lvl_is_present = 1;
    fields.tx_pwr_lvl = BLE_HS_ADV_TX_PWR_LVL_AUTO;
    fields.appearance_is_present = 1;
    fields.appearance = APP_HID_APPEARANCE_KEYBOARD;
    fields.uuids16 = &hid_uuid;
    fields.num_uuids16 = 1;
    fields.uuids16_is_complete = 1;
    int rc = ble_gap_adv_set_fields(&fields);
    if (rc != 0) {
        ESP_LOGW(TAG, "ble_gap_adv_set_fields rc=%d", rc);
    }

    struct ble_hs_adv_fields rsp = {0};
    rsp.name = (uint8_t *)APP_DEVICE_NAME;
    rsp.name_len = strlen(APP_DEVICE_NAME);
    rsp.name_is_complete = 1;
    rc = ble_gap_adv_rsp_set_fields(&rsp);
    if (rc != 0) {
        ESP_LOGW(TAG, "ble_gap_adv_rsp_set_fields rc=%d", rc);
    }
}

static void start_advertising(bool fast)
{
    if (!s_synced || s_connected) {
        return;
    }

    configure_adv_payload();
    (void)ble_gap_adv_stop();

    struct ble_gap_adv_params adv_params = {
        .conn_mode = BLE_GAP_CONN_MODE_UND,
        .disc_mode = BLE_GAP_DISC_MODE_GEN,
        .itvl_min = fast ? APP_ADV_FAST_MIN_INTERVAL : APP_ADV_SLOW_MIN_INTERVAL,
        .itvl_max = fast ? APP_ADV_FAST_MAX_INTERVAL : APP_ADV_SLOW_MAX_INTERVAL,
    };

    int rc = ble_gap_adv_start(s_own_addr_type, NULL, BLE_HS_FOREVER,
                               &adv_params, gap_event_cb, NULL);
    if (rc != 0) {
        ESP_LOGW(TAG, "Advertising start failed rc=%d fast=%d", rc, fast);
        return;
    }

    s_fast_adv_active = fast;
    emit_event(BLE_HID_LRC_EVENT_ADV_CHANGED, 0);
    ESP_LOGI(TAG, "Advertising started interval=%s", fast ? "fast" : "slow");
}

static void fast_timer_cb(TimerHandle_t timer)
{
    (void)timer;

    if (s_connected) {
        s_fast_adv_active = false;
        s_pairing_open = false;
        emit_event(BLE_HID_LRC_EVENT_ADV_CHANGED, 0);
        return;
    }

    if (s_pairing_open) {
        s_pairing_open = false;
        emit_event(BLE_HID_LRC_EVENT_PAIRING_CHANGED, 0);
    }

    s_fast_adv_active = false;
    start_advertising(false);
}

static void start_fast_window(uint32_t duration_ms, bool pairing)
{
    if (pairing) {
        cancel_low_power_restore();
        low_power_modes_disable("pairing window");
        s_pairing_open = true;
        emit_event(BLE_HID_LRC_EVENT_PAIRING_CHANGED, 0);
    }

    s_fast_adv_active = true;
    (void)xTimerStop(s_fast_timer, 0);
    (void)xTimerChangePeriod(s_fast_timer, pdMS_TO_TICKS(duration_ms), 0);
    (void)xTimerStart(s_fast_timer, 0);
    start_advertising(true);
}

static int notify_flat(uint16_t attr_handle, const void *data, size_t len)
{
    if (!s_connected || s_conn_handle == BLE_HS_CONN_HANDLE_NONE) {
        return BLE_HS_ENOTCONN;
    }

    struct os_mbuf *om = ble_hs_mbuf_from_flat(data, len);
    if (!om) {
        return BLE_HS_ENOMEM;
    }

    return ble_gatts_notify_custom(s_conn_handle, attr_handle, om);
}

static void hid_task(void *arg)
{
    (void)arg;
    uint8_t keycode;

    while (true) {
        if (xQueueReceive(s_key_queue, &keycode, portMAX_DELAY) != pdTRUE) {
            continue;
        }

        if (!s_connected) {
            ESP_LOGW(TAG, "Dropping key 0x%02X: not connected", keycode);
            continue;
        }

        memset(s_keyboard_report, 0, sizeof(s_keyboard_report));
        s_keyboard_report[2] = keycode;
        int rc = notify_flat(s_input_report_handle, s_keyboard_report,
                             sizeof(s_keyboard_report));
        if (rc != 0) {
            ESP_LOGW(TAG, "Key press notify failed rc=%d", rc);
            continue;
        }

        vTaskDelay(pdMS_TO_TICKS(25));

        memset(s_keyboard_report, 0, sizeof(s_keyboard_report));
        rc = notify_flat(s_input_report_handle, s_keyboard_report,
                         sizeof(s_keyboard_report));
        if (rc != 0) {
            ESP_LOGW(TAG, "Key release notify failed rc=%d", rc);
        }
    }
}

static void request_connection_params(uint16_t conn_handle)
{
    struct ble_gap_upd_params params = {
#if APP_USE_FALLBACK_CONN_PARAMS
        .itvl_min = APP_CONN_FALLBACK_INTERVAL_MIN,
        .itvl_max = APP_CONN_FALLBACK_INTERVAL_MAX,
        .latency = APP_CONN_FALLBACK_LATENCY,
        .supervision_timeout = APP_CONN_FALLBACK_TIMEOUT,
#else
        .itvl_min = APP_CONN_INTERVAL_MIN,
        .itvl_max = APP_CONN_INTERVAL_MAX,
        .latency = APP_CONN_SLAVE_LATENCY,
        .supervision_timeout = APP_CONN_SUPERVISION_TIMEOUT,
#endif
        .min_ce_len = 0,
        .max_ce_len = 0,
    };

    int rc = ble_gap_update_params(conn_handle, &params);
    if (rc != 0) {
        ESP_LOGW(TAG, "Connection parameter update failed rc=%d", rc);
    }
}

static int gap_event_cb(struct ble_gap_event *event, void *arg)
{
    (void)arg;

    switch (event->type) {
    case BLE_GAP_EVENT_CONNECT:
        if (event->connect.status == 0) {
            s_connected = true;
            s_conn_handle = event->connect.conn_handle;
            s_pairing_open = false;
            s_fast_adv_active = false;
            (void)xTimerStop(s_fast_timer, 0);

            ESP_LOGI(TAG, "Connected handle=%d", s_conn_handle);
            request_connection_params(s_conn_handle);
            low_power_modes_disable("connected settle");
            schedule_low_power_restore();
            int rc = ble_gap_security_initiate(s_conn_handle);
            if (rc != 0) {
                ESP_LOGW(TAG, "Security initiate failed rc=%d", rc);
            }
            emit_event(BLE_HID_LRC_EVENT_CONNECTED, 0);
        } else {
            ESP_LOGW(TAG, "Connection failed status=%d", event->connect.status);
            s_connected = false;
            s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
            cancel_low_power_restore();
            low_power_modes_disable("connect failed");
            start_advertising(s_fast_adv_active || s_pairing_open);
        }
        return 0;

    case BLE_GAP_EVENT_DISCONNECT: {
        uint8_t hci_reason = hs_hci_reason(event->disconnect.reason);
        ESP_LOGW(TAG, "Disconnected reason=%d hci=0x%02X (%s)",
                 event->disconnect.reason, hci_reason,
                 hci_reason_name(hci_reason));
        s_connected = false;
        s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
        cancel_low_power_restore();
        low_power_modes_disable("disconnect");
        emit_event(BLE_HID_LRC_EVENT_DISCONNECTED, event->disconnect.reason);
        start_advertising(s_pairing_open || s_fast_adv_active);
        return 0;
    }

    case BLE_GAP_EVENT_ADV_COMPLETE:
        if (!s_connected) {
            start_advertising(s_pairing_open || s_fast_adv_active);
        }
        return 0;

    case BLE_GAP_EVENT_ENC_CHANGE: {
        if (event->enc_change.status == 0) {
            struct ble_gap_conn_desc desc;
            if (ble_gap_conn_find(event->enc_change.conn_handle, &desc) == 0 &&
                desc.sec_state.bonded) {
                ESP_LOGI(TAG, "Bonded host");
                emit_event(BLE_HID_LRC_EVENT_BONDED, 0);
            }
        } else {
            ESP_LOGW(TAG, "Encryption change failed status=%d (%s)",
                     event->enc_change.status,
                     hs_status_name(event->enc_change.status));
        }
        return 0;
    }

    case BLE_GAP_EVENT_REPEAT_PAIRING: {
        struct ble_gap_conn_desc desc;
        int rc = ble_gap_conn_find(event->repeat_pairing.conn_handle, &desc);
        if (rc == 0) {
            ESP_LOGW(TAG,
                     "Repeat pairing: deleting old bond key_size=%u auth=%u sc=%u",
                     event->repeat_pairing.cur_key_size,
                     event->repeat_pairing.cur_authenticated,
                     event->repeat_pairing.cur_sc);
            ble_store_util_delete_peer(&desc.peer_id_addr);
        } else {
            ESP_LOGW(TAG, "Repeat pairing: conn find failed rc=%d", rc);
        }
        return BLE_GAP_REPEAT_PAIRING_RETRY;
    }

    case BLE_GAP_EVENT_SUBSCRIBE:
        ESP_LOGI(TAG, "Subscribe attr=%d notify=%d",
                 event->subscribe.attr_handle,
                 event->subscribe.cur_notify);
        return 0;

    case BLE_GAP_EVENT_CONN_UPDATE:
        ESP_LOGI(TAG, "Connection update status=%d",
                 event->conn_update.status);
        return 0;

    case BLE_GAP_EVENT_MTU:
        ESP_LOGI(TAG, "MTU updated value=%d", event->mtu.value);
        return 0;

    default:
        return 0;
    }
}

static void ble_on_sync(void)
{
    int rc = ble_hs_id_infer_auto(0, &s_own_addr_type);
    if (rc != 0) {
        ESP_LOGE(TAG, "ble_hs_id_infer_auto rc=%d", rc);
        return;
    }

    s_synced = true;
    ESP_LOGI(TAG, "NimBLE synced, starting boot fast advertising");
    start_fast_window(APP_BOOT_FAST_ADV_MS, false);
}

static void ble_on_reset(int reason)
{
    ESP_LOGW(TAG, "NimBLE reset reason=%d", reason);
}

static void host_task(void *param)
{
    (void)param;
    nimble_port_run();
    nimble_port_freertos_deinit();
}

esp_err_t ble_hid_lrc_init(ble_hid_lrc_event_cb_t cb, void *ctx)
{
    s_event_cb = cb;
    s_event_ctx = ctx;

    app_state_t state;
    app_state_get(&state);
    s_battery_level = (uint8_t)state.battery_percent;

    s_key_queue = xQueueCreate(8, sizeof(uint8_t));
    ESP_RETURN_ON_FALSE(s_key_queue != NULL, ESP_ERR_NO_MEM, TAG, "key queue");

    s_fast_timer = xTimerCreate("ble_fast", pdMS_TO_TICKS(APP_BOOT_FAST_ADV_MS),
                                pdFALSE, NULL, fast_timer_cb);
    ESP_RETURN_ON_FALSE(s_fast_timer != NULL, ESP_ERR_NO_MEM, TAG, "timer");

    s_low_power_restore_timer = xTimerCreate(
        "ble_lp_restore", pdMS_TO_TICKS(APP_CONNECTED_LOW_POWER_DELAY_MS),
        pdFALSE, NULL, low_power_restore_timer_cb);
    ESP_RETURN_ON_FALSE(s_low_power_restore_timer != NULL, ESP_ERR_NO_MEM,
                        TAG, "low power timer");

#if CONFIG_PM_ENABLE
    esp_err_t lock_err = esp_pm_lock_create(ESP_PM_NO_LIGHT_SLEEP, 0,
                                            "ble_no_ls",
                                            &s_no_light_sleep_lock);
    if (lock_err != ESP_OK) {
        ESP_LOGW(TAG, "No-light-sleep lock create failed: %s",
                 esp_err_to_name(lock_err));
    }

    lock_err = esp_pm_lock_create(ESP_PM_CPU_FREQ_MAX, 0, "ble_cpu_max",
                                  &s_cpu_freq_lock);
    if (lock_err != ESP_OK) {
        ESP_LOGW(TAG, "CPU max lock create failed: %s",
                 esp_err_to_name(lock_err));
    }

    lock_err = esp_pm_lock_create(ESP_PM_APB_FREQ_MAX, 0, "ble_apb_max",
                                  &s_apb_freq_lock);
    if (lock_err != ESP_OK) {
        ESP_LOGW(TAG, "APB max lock create failed: %s",
                 esp_err_to_name(lock_err));
    }
#endif

    low_power_modes_disable("waiting for host");
    ESP_RETURN_ON_ERROR(nimble_port_init(), TAG, "nimble_port_init");
    low_power_modes_disable("waiting for host");

    (void)esp_ble_tx_power_set(ESP_BLE_PWR_TYPE_DEFAULT, ESP_PWR_LVL_P3);
    (void)esp_ble_tx_power_set(ESP_BLE_PWR_TYPE_ADV, ESP_PWR_LVL_P3);
    (void)esp_ble_tx_power_set(ESP_BLE_PWR_TYPE_SCAN, ESP_PWR_LVL_P3);

    ble_hs_cfg.reset_cb = ble_on_reset;
    ble_hs_cfg.sync_cb = ble_on_sync;
    ble_hs_cfg.store_status_cb = ble_store_util_status_rr;
    ble_hs_cfg.sm_io_cap = BLE_HS_IO_NO_INPUT_OUTPUT;
    ble_hs_cfg.sm_bonding = 1;
    ble_hs_cfg.sm_mitm = 0;
    ble_hs_cfg.sm_sc = 1;
    ble_hs_cfg.sm_our_key_dist = BLE_SM_PAIR_KEY_DIST_ENC |
                                 BLE_SM_PAIR_KEY_DIST_ID;
    ble_hs_cfg.sm_their_key_dist = BLE_SM_PAIR_KEY_DIST_ENC |
                                   BLE_SM_PAIR_KEY_DIST_ID;

    ble_svc_gap_init();
    ble_svc_gatt_init();
    ble_svc_gap_device_name_set(APP_DEVICE_NAME);
    ble_svc_gap_device_appearance_set(APP_HID_APPEARANCE_KEYBOARD);

    int rc = ble_gatts_count_cfg(s_gatt_svcs);
    ESP_RETURN_ON_FALSE(rc == 0, ESP_FAIL, TAG, "ble_gatts_count_cfg rc=%d", rc);

    rc = ble_gatts_add_svcs(s_gatt_svcs);
    ESP_RETURN_ON_FALSE(rc == 0, ESP_FAIL, TAG, "ble_gatts_add_svcs rc=%d", rc);

    ble_store_config_init();

    BaseType_t ok = xTaskCreate(hid_task, "hid_keys", 3072, NULL, 5, NULL);
    ESP_RETURN_ON_FALSE(ok == pdPASS, ESP_ERR_NO_MEM, TAG, "hid task");

    nimble_port_freertos_init(host_task);

    ESP_LOGI(TAG, "BLE HID initialized device=%s battery=%u%%",
             APP_DEVICE_NAME, s_battery_level);
    return ESP_OK;
}

esp_err_t ble_hid_lrc_send_key(uint8_t keycode)
{
    if (!s_connected) {
        return ESP_ERR_INVALID_STATE;
    }
    if (xQueueSend(s_key_queue, &keycode, pdMS_TO_TICKS(20)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    return ESP_OK;
}

esp_err_t ble_hid_lrc_update_battery_level(int percent)
{
    if (percent < 0) {
        percent = 0;
    } else if (percent > 100) {
        percent = 100;
    }

    if (s_battery_level == (uint8_t)percent) {
        return ESP_OK;
    }

    s_battery_level = (uint8_t)percent;
    if (s_connected && s_battery_level_handle != 0) {
        int rc = notify_flat(s_battery_level_handle, &s_battery_level,
                             sizeof(s_battery_level));
        if (rc != 0) {
            ESP_LOGW(TAG, "Battery notify failed rc=%d", rc);
        }
    }

    return ESP_OK;
}

esp_err_t ble_hid_lrc_open_pairing_window(void)
{
    if (s_connected && s_conn_handle != BLE_HS_CONN_HANDLE_NONE) {
        (void)ble_gap_terminate(s_conn_handle, BLE_ERR_REM_USER_CONN_TERM);
    }

    start_fast_window(APP_PAIRING_WINDOW_MS, true);
    return ESP_OK;
}

bool ble_hid_lrc_is_connected(void)
{
    return s_connected;
}

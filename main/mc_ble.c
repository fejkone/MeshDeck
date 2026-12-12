#include "mc_ble.h"
#include "mc_proto.h"
#include "app_config.h"
#include "notify.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "host/ble_hs.h"
#include "host/ble_gap.h"
#include "host/ble_gatt.h"
#include "host/ble_uuid.h"
#include "host/ble_store.h"
#include <string.h>
#include <stdio.h>

extern void ble_store_config_init(void);

static const char *TAG = "MC_BLE";

// Nordic UART Service UUIDs (128-bit little-endian for NimBLE)
// Service: 6E400001-B5A3-F393-E0A9-E50E24DCCA9E
static const ble_uuid128_t UUID_NUS_SVC = BLE_UUID128_INIT(
    0x9e, 0xca, 0xdc, 0x24, 0x0e, 0xe5, 0xa9, 0xe0,
    0x93, 0xf3, 0xa3, 0xb5, 0x01, 0x00, 0x40, 0x6e);
// RX (Write): 6E400002-B5A3-F393-E0A9-E50E24DCCA9E
static const ble_uuid128_t UUID_NUS_RX = BLE_UUID128_INIT(
    0x9e, 0xca, 0xdc, 0x24, 0x0e, 0xe5, 0xa9, 0xe0,
    0x93, 0xf3, 0xa3, 0xb5, 0x02, 0x00, 0x40, 0x6e);
// TX (Notify): 6E400003-B5A3-F393-E0A9-E50E24DCCA9E
static const ble_uuid128_t UUID_NUS_TX = BLE_UUID128_INIT(
    0x9e, 0xca, 0xdc, 0x24, 0x0e, 0xe5, 0xa9, 0xe0,
    0x93, 0xf3, 0xa3, 0xb5, 0x03, 0x00, 0x40, 0x6e);

static bool s_started = false;
static bool s_synced = false;
static volatile bool s_scanning = false;
static volatile bool s_reconn_paused = false;
static uint16_t s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
static uint16_t s_svc_start = 0, s_svc_end = 0;
static uint16_t s_rx_val_handle = 0;
static uint16_t s_tx_val_handle = 0;
static uint16_t s_tx_cccd_handle = 0;
static bool s_ready = false;

// Interactive dynamic PIN pairing state
static volatile bool s_passkey_pending = false;
static uint16_t s_passkey_conn = BLE_HS_CONN_HANDLE_NONE;
static uint8_t s_passkey_action = 0;

static SemaphoreHandle_t s_scan_mtx = NULL;
static mc_ble_dev_t s_scan_devs[MC_BLE_MAX_SCAN];
static int s_scan_cnt = 0;
static mc_ble_scan_cb_t s_scan_cb = NULL;
static mc_ble_passkey_cb_t s_passkey_cb = NULL;
static TaskHandle_t s_reconn_task = NULL;

static int gap_event_cb(struct ble_gap_event *event, void *arg);

static int on_rx_written(uint16_t conn_handle, const struct ble_gatt_error *error,
                         struct ble_gatt_attr *attr, void *arg)
{
    (void)conn_handle; (void)attr; (void)arg;
    if (error->status != 0) {
        ESP_LOGW(TAG, "NUS RX write error status=%d", error->status);
        if (error->status == BLE_HS_ATT_ERR(BLE_ATT_ERR_INSUFFICIENT_AUTHEN) ||
            error->status == BLE_HS_ATT_ERR(BLE_ATT_ERR_INSUFFICIENT_ENC)) {
            ble_gap_security_initiate(conn_handle);
        }
    }
    return 0;
}

static int on_cccd_written(uint16_t conn_handle, const struct ble_gatt_error *error,
                           struct ble_gatt_attr *attr, void *arg)
{
    (void)attr; (void)arg;
    if (error->status == 0) {
        ESP_LOGI(TAG, "NUS TX notifications enabled & link encrypted! Ready.");
        s_ready = true;
        mc_proto_on_connected();
    } else if (error->status == BLE_HS_ATT_ERR(BLE_ATT_ERR_INSUFFICIENT_AUTHEN) ||
               error->status == BLE_HS_ATT_ERR(BLE_ATT_ERR_INSUFFICIENT_ENC)) {
        ESP_LOGW(TAG, "CCCD write requires security, initiating pairing...");
        ble_gap_security_initiate(conn_handle);
    } else {
        ESP_LOGE(TAG, "CCCD write failed: status=%d", error->status);
    }
    return 0;
}

static void subscribe_tx_notify(uint16_t conn_handle)
{
    uint16_t cccd = (s_tx_cccd_handle != 0) ? s_tx_cccd_handle : (s_tx_val_handle + 1);
    uint8_t val[2] = { 0x01, 0x00 };
    int rc = ble_gattc_write_flat(conn_handle, cccd, val, sizeof(val), on_cccd_written, NULL);
    if (rc != 0) {
        ESP_LOGE(TAG, "ble_gattc_write_flat CCCD failed rc=%d", rc);
    }
}

static void ensure_encrypted_then_subscribe(uint16_t conn_handle)
{
    struct ble_gap_conn_desc desc;
    if (ble_gap_conn_find(conn_handle, &desc) == 0 && desc.sec_state.encrypted) {
        ESP_LOGI(TAG, "Link already encrypted (authen=%d bonded=%d), subscribing TX...",
                 desc.sec_state.authenticated, desc.sec_state.bonded);
        subscribe_tx_notify(conn_handle);
    } else {
        ESP_LOGI(TAG, "Initiating BLE security/pairing (required by MeshCore NUS)...");
        mc_proto_set_status_text("BLE Pairing...");
        int rc = ble_gap_security_initiate(conn_handle);
        if (rc != 0 && rc != BLE_HS_EALREADY) {
            ESP_LOGW(TAG, "ble_gap_security_initiate rc=%d, subscribing directly", rc);
            subscribe_tx_notify(conn_handle);
        }
    }
}

static int on_dsc_disc(uint16_t conn_handle, const struct ble_gatt_error *error,
                       uint16_t chr_val_handle, const struct ble_gatt_dsc *dsc, void *arg)
{
    (void)chr_val_handle; (void)arg;
    if (error->status == 0 && dsc != NULL) {
        if (ble_uuid_u16(&dsc->uuid.u) == 0x2902) {
            s_tx_cccd_handle = dsc->handle;
        }
    } else if (error->status == BLE_HS_EDONE) {
        ensure_encrypted_then_subscribe(conn_handle);
    }
    return 0;
}

static int on_chr_disc(uint16_t conn_handle, const struct ble_gatt_error *error,
                       const struct ble_gatt_chr *chr, void *arg)
{
    (void)arg;
    if (error->status == 0 && chr != NULL) {
        if (ble_uuid_cmp(&chr->uuid.u, &UUID_NUS_RX.u) == 0) {
            s_rx_val_handle = chr->val_handle;
            ESP_LOGI(TAG, "Found NUS RX handle=%u", s_rx_val_handle);
        } else if (ble_uuid_cmp(&chr->uuid.u, &UUID_NUS_TX.u) == 0) {
            s_tx_val_handle = chr->val_handle;
            ESP_LOGI(TAG, "Found NUS TX handle=%u", s_tx_val_handle);
        }
    } else if (error->status == BLE_HS_EDONE) {
        if (s_rx_val_handle && s_tx_val_handle) {
            s_tx_cccd_handle = 0;
            uint16_t end_h = (s_tx_val_handle + 3 <= s_svc_end) ? (s_tx_val_handle + 3) : s_svc_end;
            if (s_tx_val_handle < end_h) {
                ble_gattc_disc_all_dscs(conn_handle, s_tx_val_handle, end_h, on_dsc_disc, NULL);
            } else {
                ensure_encrypted_then_subscribe(conn_handle);
            }
        } else {
            ESP_LOGE(TAG, "NUS characteristics not found (rx=%u tx=%u)", s_rx_val_handle, s_tx_val_handle);
            mc_proto_set_status_text("No MeshCore NUS!");
            ble_gap_terminate(conn_handle, BLE_ERR_REM_USER_CONN_TERM);
        }
    }
    return 0;
}

static int on_svc_disc(uint16_t conn_handle, const struct ble_gatt_error *error,
                       const struct ble_gatt_svc *service, void *arg)
{
    (void)arg;
    if (error->status == 0 && service != NULL) {
        s_svc_start = service->start_handle;
        s_svc_end = service->end_handle;
        ESP_LOGI(TAG, "Found NUS service handles %u..%u", s_svc_start, s_svc_end);
    } else if (error->status == BLE_HS_EDONE) {
        if (s_svc_start && s_svc_end) {
            s_rx_val_handle = 0;
            s_tx_val_handle = 0;
            ble_gattc_disc_all_chrs(conn_handle, s_svc_start, s_svc_end, on_chr_disc, NULL);
        } else {
            ESP_LOGW(TAG, "NUS service not found on peer");
            mc_proto_set_status_text("Not MeshCore BLE");
            ble_gap_terminate(conn_handle, BLE_ERR_REM_USER_CONN_TERM);
        }
    }
    return 0;
}

static int on_mtu_exchanged(uint16_t conn_handle, const struct ble_gatt_error *error,
                            uint16_t mtu, void *arg)
{
    (void)arg;
    ESP_LOGI(TAG, "MTU exchanged: %u (status=%d)", mtu, error->status);
    s_svc_start = s_svc_end = 0;
    ble_gattc_disc_svc_by_uuid(conn_handle, &UUID_NUS_SVC.u, on_svc_disc, NULL);
    return 0;
}

static void record_scan_dev(const struct ble_gap_disc_desc *disc)
{
    struct ble_hs_adv_fields fields;
    if (ble_hs_adv_parse_fields(&fields, disc->data, disc->length_data) != 0) return;

    bool has_nus = false;
    for (int i = 0; i < fields.num_uuids128; i++) {
        if (ble_uuid_cmp(&fields.uuids128[i].u, &UUID_NUS_SVC.u) == 0) {
            has_nus = true;
            break;
        }
    }

    char name[32] = {0};
    bool has_name = (fields.name && fields.name_len > 0);
    if (has_name) {
        size_t n = (fields.name_len < sizeof(name) - 1) ? fields.name_len : (sizeof(name) - 1);
        memcpy(name, fields.name, n);
        name[n] = '\0';
    }

    bool name_match = (strstr(name, "MeshCore") != NULL || strstr(name, "meshcore") != NULL ||
                       strstr(name, "Heltec") != NULL);

    bool changed = false;
    if (xSemaphoreTake(s_scan_mtx, pdMS_TO_TICKS(50)) == pdTRUE) {
        int found = -1;
        for (int i = 0; i < s_scan_cnt; i++) {
            if (memcmp(s_scan_devs[i].addr, disc->addr.val, 6) == 0) {
                found = i;
                break;
            }
        }
        if (found >= 0) {
            s_scan_devs[found].rssi = disc->rssi;
            if (has_nus) s_scan_devs[found].has_nus_uuid = true;
            // Always accept name from scan-response for an already-matched NUS device!
            if (has_name && strcmp(s_scan_devs[found].name, name) != 0) {
                strncpy(s_scan_devs[found].name, name, sizeof(s_scan_devs[found].name) - 1);
                s_scan_devs[found].name[sizeof(s_scan_devs[found].name) - 1] = '\0';
                changed = true;
                ESP_LOGI(TAG, "Updated BLE name: '%s' rssi=%d", s_scan_devs[found].name, disc->rssi);
            }
        } else if ((has_nus || name_match) && s_scan_cnt < MC_BLE_MAX_SCAN) {
            if (!has_name) {
                snprintf(name, sizeof(name), "BLE-%02X:%02X:%02X",
                         disc->addr.val[2], disc->addr.val[1], disc->addr.val[0]);
            }
            mc_ble_dev_t *d = &s_scan_devs[s_scan_cnt++];
            memcpy(d->addr, disc->addr.val, 6);
            d->addr_type = disc->addr.type;
            d->rssi = disc->rssi;
            strncpy(d->name, name, sizeof(d->name) - 1);
            d->name[sizeof(d->name) - 1] = '\0';
            d->has_nus_uuid = has_nus;
            changed = true;
            ESP_LOGI(TAG, "Discovered MeshCore BLE: '%s' rssi=%d nus=%d", d->name, d->rssi, d->has_nus_uuid);
        }
        xSemaphoreGive(s_scan_mtx);
    }
    if (changed && s_scan_cb) s_scan_cb();
}

static int gap_event_cb(struct ble_gap_event *event, void *arg)
{
    (void)arg;
    switch (event->type) {
        case BLE_GAP_EVENT_DISC:
            record_scan_dev(&event->disc);
            return 0;

        case BLE_GAP_EVENT_DISC_COMPLETE:
            s_scanning = false;
            ESP_LOGI(TAG, "BLE scan complete (%d devices)", s_scan_cnt);
            if (s_scan_cb) s_scan_cb();
            return 0;

        case BLE_GAP_EVENT_CONNECT:
            if (event->connect.status == 0) {
                s_conn_handle = event->connect.conn_handle;
                s_ready = false;
                s_reconn_paused = false;
                ESP_LOGI(TAG, "BLE connected handle=%u", s_conn_handle);
                mc_proto_set_status_text("BLE Discovering...");
                ble_gattc_exchange_mtu(s_conn_handle, on_mtu_exchanged, NULL);
            } else {
                ESP_LOGW(TAG, "BLE connect failed status=%d", event->connect.status);
                s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
                s_ready = false;
                mc_proto_on_disconnected("BLE Retry...");
            }
            return 0;

        case BLE_GAP_EVENT_DISCONNECT:
            ESP_LOGW(TAG, "BLE disconnected reason=%d", event->disconnect.reason);
            if (s_passkey_pending) {
                s_passkey_pending = false;
                s_passkey_conn = BLE_HS_CONN_HANDLE_NONE;
                if (s_passkey_cb) s_passkey_cb(false, 0);
            }
            s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
            s_ready = false;
            s_rx_val_handle = s_tx_val_handle = 0;
            mc_proto_on_disconnected("BLE Disconnected");
            return 0;

        case BLE_GAP_EVENT_NOTIFY_RX: {
            uint16_t len = OS_MBUF_PKTLEN(event->notify_rx.om);
            if (len > 0 && len <= 512) {
                uint8_t buf[512];
                uint16_t out_len = 0;
                if (ble_hs_mbuf_to_flat(event->notify_rx.om, buf, sizeof(buf), &out_len) == 0) {
                    mc_proto_on_frame(buf, out_len);
                }
            }
            return 0;
        }

        case BLE_GAP_EVENT_ENC_CHANGE: {
            ESP_LOGI(TAG, "BLE encryption changed status=%d", event->enc_change.status);
            if (s_passkey_pending) {
                s_passkey_pending = false;
                s_passkey_conn = BLE_HS_CONN_HANDLE_NONE;
                if (s_passkey_cb) s_passkey_cb(false, 0);
            }
            if (event->enc_change.status == 0) {
                if (!s_ready && s_tx_val_handle) {
                    subscribe_tx_notify(event->enc_change.conn_handle);
                }
            } else {
                ESP_LOGW(TAG, "BLE encryption/auth failed (status=%d) — deleting stale bond", event->enc_change.status);
                struct ble_gap_conn_desc desc;
                if (ble_gap_conn_find(event->enc_change.conn_handle, &desc) == 0) {
                    ble_store_util_delete_peer(&desc.peer_id_addr);
                }
                mc_proto_set_status_text("PIN/Auth Err!");
                ble_gap_terminate(event->enc_change.conn_handle, BLE_ERR_REM_USER_CONN_TERM);
            }
            return 0;
        }

        case BLE_GAP_EVENT_REPEAT_PAIRING: {
            ESP_LOGW(TAG, "BLE repeat pairing requested — deleting old bond and retrying");
            struct ble_gap_conn_desc desc;
            if (ble_gap_conn_find(event->repeat_pairing.conn_handle, &desc) == 0) {
                ble_store_util_delete_peer(&desc.peer_id_addr);
            }
            return BLE_GAP_REPEAT_PAIRING_RETRY;
        }

        case BLE_GAP_EVENT_PASSKEY_ACTION: {
            uint8_t act = event->passkey.params.action;
            ESP_LOGI(TAG, "BLE_GAP_EVENT_PASSKEY_ACTION action=%u", act);
            if (act == BLE_SM_IOACT_INPUT) {
                s_passkey_conn = event->passkey.conn_handle;
                s_passkey_action = act;
                s_passkey_pending = true;
                mc_proto_set_status_text("Wpisz PIN z Helteca!");
                notify_trigger(NOTIFY_EVENT_ADVERT);
                if (s_passkey_cb) s_passkey_cb(true, 0);
            } else if (act == BLE_SM_IOACT_NUMCMP) {
                s_passkey_conn = event->passkey.conn_handle;
                s_passkey_action = act;
                s_passkey_pending = true;
                mc_proto_set_status_text("Potwierdz PIN!");
                if (s_passkey_cb) s_passkey_cb(true, event->passkey.params.numcmp);
            }
            return 0;
        }

        default:
            return 0;
    }
}

void mc_ble_submit_passkey(uint32_t pin)
{
    if (!s_passkey_pending || s_passkey_conn == BLE_HS_CONN_HANDLE_NONE) return;
    struct ble_sm_io pkey = {0};
    pkey.action = s_passkey_action;
    if (s_passkey_action == BLE_SM_IOACT_INPUT) {
        pkey.passkey = pin;
        g_cfg.ble_pin = pin;
        app_config_save();
        ESP_LOGI(TAG, "Injecting user-entered BLE PIN: %06lu", (unsigned long)pin);
    } else if (s_passkey_action == BLE_SM_IOACT_NUMCMP) {
        pkey.numcmp_accept = 1;
        ESP_LOGI(TAG, "Accepting BLE NUMCMP");
    }
    uint16_t ch = s_passkey_conn;
    s_passkey_pending = false;
    s_passkey_conn = BLE_HS_CONN_HANDLE_NONE;
    mc_proto_set_status_text("BLE Authing...");
    int rc = ble_sm_inject_io(ch, &pkey);
    if (rc != 0) {
        ESP_LOGE(TAG, "ble_sm_inject_io failed rc=%d", rc);
    }
}

void mc_ble_cancel_passkey(void)
{
    if (!s_passkey_pending) return;
    uint16_t ch = s_passkey_conn;
    s_passkey_pending = false;
    s_passkey_conn = BLE_HS_CONN_HANDLE_NONE;
    s_reconn_paused = true;
    if (ch != BLE_HS_CONN_HANDLE_NONE) {
        ble_gap_terminate(ch, BLE_ERR_REM_USER_CONN_TERM);
    }
    mc_proto_set_status_text("Pairing Cancelled");
}

void mc_ble_forget_bonds(void)
{
    s_reconn_paused = true;
    if (s_conn_handle != BLE_HS_CONN_HANDLE_NONE) {
        ble_gap_terminate(s_conn_handle, BLE_ERR_REM_USER_CONN_TERM);
        vTaskDelay(pdMS_TO_TICKS(300));
    }
    int rc = ble_store_clear();
    ESP_LOGI(TAG, "Cleared BLE bonds (rc=%d) and saved target", rc);
    g_cfg.ble_has_target = false;
    memset(g_cfg.ble_addr, 0, sizeof(g_cfg.ble_addr));
    g_cfg.ble_target_name[0] = '\0';
    app_config_save();
    mc_proto_set_status_text("BLE Cleared");
}

static void on_ble_sync(void)
{
    s_synced = true;
    ESP_LOGI(TAG, "NimBLE synced");
    if (g_cfg.ble_has_target) {
        mc_ble_connect_to(g_cfg.ble_addr, g_cfg.ble_addr_type, g_cfg.ble_target_name);
    } else {
        mc_ble_start_scan();
    }
}

static void on_ble_reset(int reason)
{
    ESP_LOGW(TAG, "NimBLE reset reason=%d", reason);
    s_synced = false;
    s_ready = false;
    s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
}

static void nimble_host_task(void *param)
{
    (void)param;
    nimble_port_run();
    nimble_port_freertos_deinit();
}

static void ble_reconnect_task(void *arg)
{
    (void)arg;
    while (s_started) {
        vTaskDelay(pdMS_TO_TICKS(5000));
        if (!s_started || !s_synced) continue;
        if (s_reconn_paused || s_passkey_pending || s_scanning) continue;
        if (s_conn_handle == BLE_HS_CONN_HANDLE_NONE && g_cfg.ble_has_target) {
            ESP_LOGI(TAG, "Auto-reconnecting to saved BLE target '%s'...", g_cfg.ble_target_name);
            mc_ble_connect_to(g_cfg.ble_addr, g_cfg.ble_addr_type, g_cfg.ble_target_name);
        }
    }
    s_reconn_task = NULL;
    vTaskDelete(NULL);
}

void mc_ble_start(mc_ble_scan_cb_t on_scan_update, mc_ble_passkey_cb_t on_passkey_req)
{
    if (s_started) return;
    s_scan_cb = on_scan_update;
    s_passkey_cb = on_passkey_req;
    if (!s_scan_mtx) s_scan_mtx = xSemaphoreCreateMutex();
    s_started = true;
    s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
    s_ready = false;
    s_reconn_paused = false;

    mc_proto_set_transport(mc_ble_send_frame, "BLE");
    mc_proto_set_status_text("BLE Starting...");
    notify_set_status(NOTIFY_STATUS_CONNECTING);

    ESP_ERROR_CHECK(nimble_port_init());
    ble_hs_cfg.sync_cb = on_ble_sync;
    ble_hs_cfg.reset_cb = on_ble_reset;
    ble_hs_cfg.sm_io_cap = BLE_SM_IO_CAP_KEYBOARD_ONLY;
    ble_hs_cfg.sm_bonding = 1;
    ble_hs_cfg.sm_mitm = 1;
    ble_hs_cfg.sm_sc = 1;
    ble_hs_cfg.sm_our_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
    ble_hs_cfg.sm_their_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
    ble_store_config_init();

    nimble_port_freertos_init(nimble_host_task);
    xTaskCreate(ble_reconnect_task, "ble_reconn", 3072, NULL, 2, &s_reconn_task);
}

void mc_ble_stop(void)
{
    if (!s_started) return;
    s_started = false;
    s_ready = false;
    if (s_conn_handle != BLE_HS_CONN_HANDLE_NONE) {
        ble_gap_terminate(s_conn_handle, BLE_ERR_REM_USER_CONN_TERM);
    }
    if (s_scanning) {
        ble_gap_disc_cancel();
        s_scanning = false;
    }
    nimble_port_stop();
    nimble_port_deinit();
    s_synced = false;
    s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
}

void mc_ble_start_scan(void)
{
    if (!s_started || !s_synced) return;
    s_reconn_paused = true;
    if (s_conn_handle != BLE_HS_CONN_HANDLE_NONE) {
        ble_gap_terminate(s_conn_handle, BLE_ERR_REM_USER_CONN_TERM);
        vTaskDelay(pdMS_TO_TICKS(350));
    }
    if (s_scanning) {
        ble_gap_disc_cancel();
        vTaskDelay(pdMS_TO_TICKS(150));
    }
    if (xSemaphoreTake(s_scan_mtx, pdMS_TO_TICKS(100)) == pdTRUE) {
        s_scan_cnt = 0;
        xSemaphoreGive(s_scan_mtx);
    }

    struct ble_gap_disc_params params = {0};
    params.filter_duplicates = 0;
    params.passive = 0;
    params.itvl = 0x50;
    params.window = 0x30;

    uint8_t own_addr_type = BLE_OWN_ADDR_PUBLIC;
    ble_hs_id_infer_auto(0, &own_addr_type);

    int rc = ble_gap_disc(own_addr_type, 12000, &params, gap_event_cb, NULL);
    if (rc == BLE_HS_EBUSY) {
        vTaskDelay(pdMS_TO_TICKS(300));
        rc = ble_gap_disc(own_addr_type, 12000, &params, gap_event_cb, NULL);
    }
    if (rc == 0) {
        s_scanning = true;
        mc_proto_set_status_text("BLE Scanning...");
        notify_set_status(NOTIFY_STATUS_CONNECTING);
        ESP_LOGI(TAG, "BLE scan started (12s)");
    } else {
        ESP_LOGE(TAG, "ble_gap_disc failed rc=%d", rc);
    }
    if (s_scan_cb) s_scan_cb();
}

void mc_ble_connect_to(const uint8_t addr[6], uint8_t addr_type, const char *name)
{
    if (!s_started || !s_synced || !addr) return;
    s_reconn_paused = false;
    if (s_scanning) {
        ble_gap_disc_cancel();
        s_scanning = false;
        vTaskDelay(pdMS_TO_TICKS(150));
    }
    if (s_conn_handle != BLE_HS_CONN_HANDLE_NONE) {
        ble_gap_terminate(s_conn_handle, BLE_ERR_REM_USER_CONN_TERM);
        vTaskDelay(pdMS_TO_TICKS(300));
    }

    ble_addr_t peer = {0};
    peer.type = addr_type;
    memcpy(peer.val, addr, 6);

    uint8_t own_addr_type = BLE_OWN_ADDR_PUBLIC;
    ble_hs_id_infer_auto(0, &own_addr_type);

    mc_proto_set_status_text("BLE Connecting...");
    notify_set_status(NOTIFY_STATUS_CONNECTING);
    ESP_LOGI(TAG, "Connecting BLE to '%s' (%02X:%02X:%02X:%02X:%02X:%02X)",
             name ? name : "?", addr[5], addr[4], addr[3], addr[2], addr[1], addr[0]);

    int rc = ble_gap_connect(own_addr_type, &peer, 10000, NULL, gap_event_cb, NULL);
    if (rc != 0) {
        ESP_LOGE(TAG, "ble_gap_connect failed rc=%d", rc);
        mc_proto_on_disconnected("BLE Conn Err");
    }
}

bool mc_ble_send_frame(const uint8_t *data, size_t len)
{
    if (!s_ready || s_conn_handle == BLE_HS_CONN_HANDLE_NONE || !s_rx_val_handle) {
        return false;
    }
    // MeshCore NUS RX uses PROPERTY_WRITE + ESP_GATT_PERM_WRITE_ENC_MITM (requires Write WITH Response!)
    int rc = ble_gattc_write_flat(s_conn_handle, s_rx_val_handle, data, (uint16_t)len, on_rx_written, NULL);
    if (rc != 0) {
        ESP_LOGW(TAG, "ble_gattc_write_flat rc=%d (len=%u)", rc, (unsigned)len);
    }
    return rc == 0;
}

int mc_ble_get_scan_results(mc_ble_dev_t *out, int max_out)
{
    int n = 0;
    if (!s_scan_mtx || !out) return 0;
    if (xSemaphoreTake(s_scan_mtx, pdMS_TO_TICKS(50)) == pdTRUE) {
        n = (s_scan_cnt < max_out) ? s_scan_cnt : max_out;
        memcpy(out, s_scan_devs, sizeof(mc_ble_dev_t) * n);
        xSemaphoreGive(s_scan_mtx);
    }
    return n;
}

bool mc_ble_is_scanning(void)
{
    return s_scanning;
}

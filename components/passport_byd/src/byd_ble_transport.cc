#include "byd_ble_transport.h"

#ifdef ESP_PLATFORM
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>

#include "esp_bt.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "wifi_manager.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "mbedtls/platform_util.h"
#include "bsp_audio_workspace.h"

#include "host/ble_hs.h"
#include "host/util/util.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"

extern "C" {
#include "ble_vehicle.h"
#include "byd_ble_dk_codec.h"
#include "byd_legacy_crypto.h"
#include "byd_legacy_frames.h"
}

static const char *TAG = "passport_byd";

namespace {

// Exact BYD UUIDs verified against Ling-G/byd-vehicle-control byd_legacy_ble.c
const ble_uuid128_t kBydDkService = BLE_UUID128_INIT(
    0x9e, 0xca, 0xdc, 0x24, 0x0e, 0xe5, 0xa9, 0xe0, 0x4f, 0x54, 0x55, 0x41, 0x20, 0x44, 0x59, 0x42);
const ble_uuid16_t kBydLegacySvc16 = BLE_UUID16_INIT(0x3008);
const ble_uuid128_t kBydLegacySvc128 = BLE_UUID128_INIT(
    0xfb, 0x34, 0x9b, 0x5f, 0x80, 0x00, 0x00, 0x80, 0x00, 0x10, 0x00, 0x00, 0x08, 0x30, 0x00, 0x00);
const ble_uuid128_t kBydTxUuid = BLE_UUID128_INIT(
    0x9e, 0xca, 0xdc, 0x24, 0x0e, 0xe5, 0xa9, 0xe0, 0x4f, 0x54, 0x55, 0x41, 0x02, 0x00, 0x59, 0x42);
const ble_uuid128_t kBydRxUuid = BLE_UUID128_INIT(
    0x9e, 0xca, 0xdc, 0x24, 0x0e, 0xe5, 0xa9, 0xe0, 0x4f, 0x54, 0x55, 0x41, 0x03, 0x00, 0x59, 0x42);
const ble_uuid16_t kCccdUuid = BLE_UUID16_INIT(0x2902);

// BYD command opcodes (match Ling-G/byd-vehicle-control byd_legacy_ble.h)
constexpr uint8_t kCmdAcOn = 0x03;
constexpr uint8_t kCmdUnlock = 0x05;
constexpr uint8_t kCmdLock = 0x07;
constexpr uint8_t kCmdPowerOff = 0x08;
constexpr uint8_t kCmdCloseWin = 0x0c;

constexpr int64_t kConnectTimeoutMs = 9000;
constexpr int64_t kDiscTimeoutMs = 5000;
constexpr int64_t kReplyTimeoutMs = 4000;
constexpr int64_t kReadLockListenMs = 4500;
constexpr int64_t kVerifyLockMs = 3200;

enum class EvtKind : uint8_t {
    Connected,
    Disconnected,
    SvcDone,
    ChrDone,
    DscDone,
    SubDone,
    WriteDone,
    Reply,
};

struct BleEvt {
    EvtKind kind;
    int status;
    uint16_t a;
    uint16_t b;
    uint16_t c;
    uint8_t payload[BYD_DK_PAYLOAD_LEN];
    int64_t ts_ms;
};

struct LinkCtx {
    uint16_t conn = BLE_HS_CONN_HANDLE_NONE;
    uint16_t svc_start = 0;
    uint16_t svc_end = 0;
    uint16_t tx_handle = 0;
    uint16_t rx_handle = 0;
    uint16_t rx_end = 0;
    uint16_t cccd_handle = 0;
    bool write_with_rsp = false;
    bool is_dk = false;
    uintptr_t link_id = 0;
    byd_legacy_rx_t leg_rx{};
    byd_dk_reassembler_t dk_rx{};
    uint8_t seed[16]{};
    byd_dk_session_t dk_sess{};
};

SemaphoreHandle_t s_state_mu = nullptr;
SemaphoreHandle_t s_sync_sem = nullptr;
QueueHandle_t s_evt_q = nullptr;
QueueHandle_t s_cmd_q = nullptr;
TaskHandle_t s_worker = nullptr;
StaticTask_t s_worker_tcb{};
bool s_ws_owned = false;
constexpr size_t kWorkerStackBytes = 4096;
static_assert(kWorkerStackBytes <= audio_workspace::kRealtimeBytes);

std::atomic<bool> s_active{false};
std::atomic<bool> s_ble_up{false};
std::atomic<bool> s_cancel{false};
std::atomic<bool> s_busy{false};
std::atomic<uint16_t> s_legacy_counter{1};

uint8_t s_own_addr_type = BLE_OWN_ADDR_PUBLIC;
uint32_t s_link_seq = 1;
LinkCtx s_link{};
byd_store_blob_t s_store{};
byd_snapshot_t s_snap{};

int64_t now_ms() { return esp_timer_get_time() / 1000; }

void ensure_locks() {
    if (!s_state_mu) s_state_mu = xSemaphoreCreateMutex();
    if (!s_sync_sem) s_sync_sem = xSemaphoreCreateBinary();
    if (!s_evt_q) s_evt_q = xQueueCreate(32, sizeof(BleEvt));
    if (!s_cmd_q) s_cmd_q = xQueueCreate(2, sizeof(uint8_t));
}

void set_status(const char *stage, const char *text, bool ok, int64_t rtt = -1, int lock_val = -2) {
    ensure_locks();
    if (xSemaphoreTake(s_state_mu, pdMS_TO_TICKS(50)) == pdTRUE) {
        if (stage) {
            std::strncpy(s_snap.stage, stage, sizeof(s_snap.stage) - 1);
            s_snap.stage[sizeof(s_snap.stage) - 1] = '\0';
        }
        if (text) {
            std::strncpy(s_snap.status_text, text, sizeof(s_snap.status_text) - 1);
            s_snap.status_text[sizeof(s_snap.status_text) - 1] = '\0';
        }
        s_snap.last_ok = ok;
        if (rtt >= 0) s_snap.rtt_ms = rtt;
        if (lock_val >= -1) s_snap.lock_state = lock_val;
        s_snap.ble_ready = s_ble_up.load();
        s_snap.busy = s_busy.load();
        xSemaphoreGive(s_state_mu);
    }
}

void refresh_store_locked() {
    byd_store_load(&s_store);
    s_snap.legacy_configured = s_store.legacy.configured != 0;
    s_snap.dk_configured = s_store.dk.configured != 0 && s_store.dk.dk_len > 0;
    s_snap.active_family = byd_resolve_family(&s_store);
    s_snap.masked_mac[0] = '\0';
    if (s_snap.active_family == BYD_FAM_DK) {
        byd_format_mac_masked(s_store.dk.car_mac, s_snap.masked_mac);
    } else if (s_snap.active_family == BYD_FAM_LEGACY) {
        byd_format_mac_masked(s_store.legacy.car_mac, s_snap.masked_mac);
    }
}

void post_evt(EvtKind kind, int status, uint16_t a = 0, uint16_t b = 0, uint16_t c = 0) {
    if (!s_evt_q) return;
    BleEvt e{};
    e.kind = kind;
    e.status = status;
    e.a = a;
    e.b = b;
    e.c = c;
    e.ts_ms = now_ms();
    xQueueSend(s_evt_q, &e, 0);
}

void on_legacy_payload(const uint8_t payload[BYD_REPLY_LEN], void *) {
    int64_t ts = now_ms();
    if (ble_vehicle_feed(s_link.link_id, payload, BYD_REPLY_LEN, ts)) return;
    if (!s_evt_q) return;
    BleEvt e{};
    e.kind = EvtKind::Reply;
    e.ts_ms = ts;
    std::memcpy(e.payload, payload, BYD_REPLY_LEN);
    xQueueSend(s_evt_q, &e, 0);
}

void on_dk_payload(const uint8_t payload[BYD_DK_PAYLOAD_LEN], void *) {
    int64_t ts = now_ms();
    if (ble_vehicle_feed(s_link.link_id, payload, BYD_REPLY_LEN, ts)) return;
    if (!s_evt_q) return;
    BleEvt e{};
    e.kind = EvtKind::Reply;
    e.ts_ms = ts;
    std::memcpy(e.payload, payload, BYD_DK_PAYLOAD_LEN);
    xQueueSend(s_evt_q, &e, 0);
}

int gap_event_cb(struct ble_gap_event *event, void *) {
    switch (event->type) {
        case BLE_GAP_EVENT_CONNECT:
            if (event->connect.status == 0) {
                s_link.conn = event->connect.conn_handle;
            }
            post_evt(EvtKind::Connected, event->connect.status, event->connect.conn_handle);
            break;
        case BLE_GAP_EVENT_DISCONNECT:
            s_link.conn = BLE_HS_CONN_HANDLE_NONE;
            ble_vehicle_end(s_link.link_id);
            post_evt(EvtKind::Disconnected, event->disconnect.reason);
            break;
        case BLE_GAP_EVENT_NOTIFY_RX:
            if (event->notify_rx.conn_handle == s_link.conn &&
                event->notify_rx.attr_handle == s_link.rx_handle) {
                for (struct os_mbuf *m = event->notify_rx.om; m; m = SLIST_NEXT(m, om_next)) {
                    if (s_link.is_dk) {
                        byd_dk_feed(&s_link.dk_rx, m->om_data, m->om_len, on_dk_payload, nullptr);
                    } else {
                        byd_legacy_rx_feed(&s_link.leg_rx, m->om_data, m->om_len, on_legacy_payload, nullptr);
                    }
                }
            }
            break;
        default:
            break;
    }
    return 0;
}

int on_svc_cb(uint16_t, const struct ble_gatt_error *err, const struct ble_gatt_svc *svc, void *) {
    if (err->status == 0 && svc) {
        s_link.svc_start = svc->start_handle;
        s_link.svc_end = svc->end_handle;
    } else {
        post_evt(EvtKind::SvcDone, err->status == BLE_HS_EDONE ? 0 : err->status,
                 s_link.svc_start, s_link.svc_end);
    }
    return 0;
}

int on_chr_cb(uint16_t, const struct ble_gatt_error *err, const struct ble_gatt_chr *chr, void *) {
    if (err->status == 0 && chr) {
        if (s_link.rx_handle && s_link.rx_end == s_link.svc_end && chr->def_handle > s_link.rx_handle) {
            s_link.rx_end = chr->def_handle - 1;
        }
        unsigned wp = BLE_GATT_CHR_PROP_WRITE_NO_RSP;
        if (s_link.is_dk) wp |= BLE_GATT_CHR_PROP_WRITE;
        if (ble_uuid_cmp(&chr->uuid.u, &kBydTxUuid.u) == 0 && (chr->properties & wp)) {
            s_link.tx_handle = chr->val_handle;
            s_link.write_with_rsp = !(chr->properties & BLE_GATT_CHR_PROP_WRITE_NO_RSP);
        } else if (ble_uuid_cmp(&chr->uuid.u, &kBydRxUuid.u) == 0 &&
                   (chr->properties & BLE_GATT_CHR_PROP_NOTIFY)) {
            s_link.rx_handle = chr->val_handle;
            s_link.rx_end = s_link.svc_end;
        }
    } else {
        post_evt(EvtKind::ChrDone, err->status == BLE_HS_EDONE ? 0 : err->status,
                 s_link.tx_handle, s_link.rx_handle, s_link.rx_end);
    }
    return 0;
}

int on_dsc_cb(uint16_t, const struct ble_gatt_error *err, uint16_t chr_handle,
              const struct ble_gatt_dsc *dsc, void *) {
    if (err->status == 0 && dsc) {
        if (chr_handle == s_link.rx_handle && ble_uuid_cmp(&dsc->uuid.u, &kCccdUuid.u) == 0) {
            s_link.cccd_handle = dsc->handle;
        }
    } else {
        post_evt(EvtKind::DscDone, err->status == BLE_HS_EDONE ? 0 : err->status, s_link.cccd_handle);
    }
    return 0;
}

int on_sub_cb(uint16_t, const struct ble_gatt_error *err, struct ble_gatt_attr *, void *) {
    post_evt(EvtKind::SubDone, err->status);
    return 0;
}

int on_wr_cb(uint16_t, const struct ble_gatt_error *err, struct ble_gatt_attr *, void *) {
    post_evt(EvtKind::WriteDone, err->status);
    return 0;
}

void on_hs_sync() {
    if (ble_hs_id_infer_auto(0, &s_own_addr_type) != 0) {
        s_own_addr_type = BLE_OWN_ADDR_PUBLIC;
    }
    s_ble_up = true;
    if (s_sync_sem) xSemaphoreGive(s_sync_sem);
}

void on_hs_reset(int reason) {
    ESP_LOGW(TAG, "NimBLE host reset: %d", reason);
    s_ble_up = false;
}

void nimble_host_task(void *) {
    nimble_port_run();
    nimble_port_freertos_deinit();
}

bool wait_evt(EvtKind kind, uint8_t reply_op, int64_t earliest, int64_t deadline, BleEvt &out) {
    for (;;) {
        if (s_cancel.load()) return false;
        int64_t rem = deadline - now_ms();
        if (rem <= 0) return false;
        if (xQueueReceive(s_evt_q, &out, pdMS_TO_TICKS(rem) + 1) != pdTRUE) return false;
        if (out.kind == EvtKind::Disconnected) return false;
        if (out.kind == kind) {
            if (kind != EvtKind::Reply) return out.status == 0;
            if (out.payload[0] == reply_op && out.ts_ms >= earliest) return true;
        }
    }
}

bool pause_ms(unsigned ms, int64_t deadline) {
    if (s_cancel.load() || now_ms() + (int64_t)ms >= deadline) return false;
    vTaskDelay(pdMS_TO_TICKS(ms) + 1);
    return !s_cancel.load() && now_ms() < deadline;
}

bool write_car_frame(const uint8_t *data, size_t len, int64_t deadline) {
    if (s_link.conn == BLE_HS_CONN_HANDLE_NONE || s_link.tx_handle == 0) return false;
    if (s_link.write_with_rsp) {
        int rc = ble_gattc_write_flat(s_link.conn, s_link.tx_handle, data, (uint16_t)len, on_wr_cb, nullptr);
        if (rc != 0) return false;
        BleEvt ev{};
        return wait_evt(EvtKind::WriteDone, 0, 0, deadline, ev);
    }
    int rc = ble_gattc_write_no_rsp_flat(s_link.conn, s_link.tx_handle, data, (uint16_t)len);
    return rc == 0;
}

void disconnect_car() {
    if (s_link.conn != BLE_HS_CONN_HANDLE_NONE) {
        ble_gap_terminate(s_link.conn, BLE_ERR_REM_USER_CONN_TERM);
        BleEvt ev{};
        int64_t dl = now_ms() + 1500;
        while (s_link.conn != BLE_HS_CONN_HANDLE_NONE && now_ms() < dl) {
            if (xQueueReceive(s_evt_q, &ev, pdMS_TO_TICKS(100)) == pdTRUE &&
                ev.kind == EvtKind::Disconnected) {
                break;
            }
        }
    }
    s_link.conn = BLE_HS_CONN_HANDLE_NONE;
}

bool discover_handles(bool is_dk, uint16_t &tx, uint16_t &rx, uint16_t &cccd, int64_t deadline) {
    s_link.svc_start = s_link.svc_end = 0;
    s_link.tx_handle = s_link.rx_handle = s_link.rx_end = s_link.cccd_handle = 0;

    const ble_uuid_t *svcs[] = {&kBydDkService.u, &kBydLegacySvc16.u, &kBydLegacySvc128.u};
    size_t n = is_dk ? 1 : 3;
    BleEvt ev{};
    for (size_t i = 0; i < n && !s_link.svc_start; ++i) {
        int rc = ble_gattc_disc_svc_by_uuid(s_link.conn, svcs[i], on_svc_cb, nullptr);
        if (rc != 0 || !wait_evt(EvtKind::SvcDone, 0, 0, deadline, ev)) continue;
    }
    if (!s_link.svc_start || !s_link.svc_end) return false;

    int rc = ble_gattc_disc_all_chrs(s_link.conn, s_link.svc_start, s_link.svc_end, on_chr_cb, nullptr);
    if (rc != 0 || !wait_evt(EvtKind::ChrDone, 0, 0, deadline, ev)) return false;
    if (!s_link.tx_handle || !s_link.rx_handle || s_link.rx_handle >= s_link.rx_end) return false;

    rc = ble_gattc_disc_all_dscs(s_link.conn, s_link.rx_handle, s_link.rx_end, on_dsc_cb, nullptr);
    if (rc != 0 || !wait_evt(EvtKind::DscDone, 0, 0, deadline, ev)) return false;
    if (!s_link.cccd_handle) return false;

    tx = s_link.tx_handle;
    rx = s_link.rx_handle;
    cccd = s_link.cccd_handle;
    return true;
}

bool enable_notify(uint16_t cccd, int64_t deadline) {
    const uint8_t val[2] = {1, 0};
    int rc = ble_gattc_write_flat(s_link.conn, cccd, val, sizeof(val), on_sub_cb, nullptr);
    if (rc != 0) return false;
    BleEvt ev{};
    return wait_evt(EvtKind::SubDone, 0, 0, deadline, ev);
}

bool auth_legacy(const byd_legacy_cred_t &cred, int64_t deadline, const char **err_out) {
    uint8_t frame[BYD_FRAME_LEN]{};
    BleEvt reply{};

    set_status("WAKE", "唤醒老钥匙...", false);
    for (int i = 0; i < 2; ++i) {
        if (!write_car_frame(byd_legacy_wake, sizeof(byd_legacy_wake), deadline) ||
            !pause_ms(200, deadline)) {
            *err_out = "唤醒失败";
            return false;
        }
    }

    set_status("VER", "查询协议版本...", false);
    int64_t t0 = now_ms();
    if (!write_car_frame(byd_legacy_version, sizeof(byd_legacy_version), deadline) ||
        !wait_evt(EvtKind::Reply, BYD_RSP_VERSION, t0, t0 + kReplyTimeoutMs, reply) ||
        reply.payload[1] != 1) {
        *err_out = "版本握手失败";
        return false;
    }

    set_status("KA", "密钥交换...", false);
    if (!pause_ms(60, deadline)) { *err_out = "已取消"; return false; }
    t0 = now_ms();
    uint16_t g2 = 0;
    if (!write_car_frame(byd_legacy_ka, sizeof(byd_legacy_ka), deadline) ||
        !wait_evt(EvtKind::Reply, BYD_RSP_KA, t0, t0 + kReplyTimeoutMs, reply) ||
        !byd_legacy_parse_ka(reply.payload, &g2)) {
        *err_out = "KA 握手失败";
        return false;
    }
    byd_legacy_derive_seed(g2, s_link.seed);

    set_status("AUTH", "校验老钥匙...", false);
    if (!pause_ms(60, deadline)) { *err_out = "已取消"; return false; }
    int64_t auth_start = now_ms();
    byd_build_uid_frame(cred.uid11, s_link.seed, frame);
    if (!write_car_frame(frame, sizeof(frame), deadline) || !pause_ms(60, deadline)) {
        mbedtls_platform_zeroize(frame, sizeof(frame));
        *err_out = "发送 UID 失败";
        return false;
    }
    byd_build_pwd_frame(cred.pwd14, s_link.seed, frame);
    int64_t pwd_ts = now_ms();
    if (!write_car_frame(frame, sizeof(frame), deadline)) {
        mbedtls_platform_zeroize(frame, sizeof(frame));
        *err_out = "发送 PWD 失败";
        return false;
    }
    mbedtls_platform_zeroize(frame, sizeof(frame));

    int64_t auth_dl = std::min(deadline, pwd_ts + kReplyTimeoutMs);
    for (;;) {
        if (!wait_evt(EvtKind::Reply, BYD_RSP_AUTH, auth_start, auth_dl, reply)) {
            *err_out = "老钥匙认证超时";
            return false;
        }
        if (reply.payload[1] != 0xe1 && reply.payload[1] != 0xe2) continue;
        if (reply.payload[1] == 0xe2 && reply.ts_ms < pwd_ts) continue;
        if (reply.payload[2] == 0) {
            *err_out = "老钥匙被车机拒绝";
            return false;
        }
        if (byd_legacy_parse_auth(reply.payload)) break;
    }
    pause_ms(40, deadline);
    return true;
}

bool auth_dk(const byd_dk_cred_t &cred, int64_t deadline, const char **err_out) {
    uint8_t frame[BYD_DK_FRAME_LEN]{};
    BleEvt reply{};
    std::memset(&s_link.dk_sess, 0, sizeof(s_link.dk_sess));
    esp_fill_random(s_link.dk_sess.iv + 8, 8);

    set_status("WAKE", "唤醒 DK 钥匙...", false);
    if (!write_car_frame(byd_dk_wake_frame, sizeof(byd_dk_wake_frame), deadline) ||
        !pause_ms(200, deadline)) {
        *err_out = "DK 唤醒失败";
        return false;
    }

    set_status("EXCH", "DK 随机数交换...", false);
    byd_dk_exchange_frame(&s_link.dk_sess, cred.key_slot, frame);
    int64_t t0 = now_ms();
    uint8_t key_state = 0, crc_ok = 0;
    bool ok = write_car_frame(frame, sizeof(frame), deadline) &&
              wait_evt(EvtKind::Reply, 0x2a, t0, std::min(deadline, t0 + 5000), reply) &&
              byd_dk_parse_exchange(&s_link.dk_sess, reply.payload, BYD_DK_PAYLOAD_LEN, &key_state, &crc_ok) &&
              crc_ok == 1;
    mbedtls_platform_zeroize(frame, sizeof(frame));
    if (!ok) {
        *err_out = "DK 随机数交换失败";
        return false;
    }
    if (key_state != 1) {
        *err_out = "DK 钥匙未激活";
        return false;
    }

    set_status("AUTH", "校验 DK 钥匙...", false);
    if (!pause_ms(180, deadline)) { *err_out = "已取消"; return false; }
    uint8_t auth_res = 0;
    if (!byd_dk_derive(&s_link.dk_sess, cred.dk_bytes, cred.dk_len) ||
        !byd_dk_auth_frame(&s_link.dk_sess, frame)) {
        mbedtls_platform_zeroize(frame, sizeof(frame));
        *err_out = "DK 派生失败";
        return false;
    }
    t0 = now_ms();
    ok = write_car_frame(frame, sizeof(frame), deadline) &&
         wait_evt(EvtKind::Reply, 0x2b, t0, std::min(deadline, t0 + 5000), reply) &&
         byd_dk_parse_auth(reply.payload, BYD_DK_PAYLOAD_LEN, &auth_res);
    mbedtls_platform_zeroize(frame, sizeof(frame));
    if (!ok) {
        *err_out = "DK 认证超时";
        return false;
    }
    if (auth_res != 1) {
        *err_out = "DK 认证被拒绝";
        return false;
    }
    return true;
}

uint8_t action_opcode(byd_action_t act) {
    switch (act) {
        case BYD_ACT_UNLOCK:    return kCmdUnlock;
        case BYD_ACT_LOCK:      return kCmdLock;
        case BYD_ACT_AC_ON:     return kCmdAcOn;
        case BYD_ACT_CLOSE_WIN: return kCmdCloseWin;
        case BYD_ACT_POWER_OFF: return kCmdPowerOff;
        default:                return 0;
    }
}

void execute_action(byd_action_t act) {
    s_busy = true;
    s_cancel = false;
    int64_t t_start = now_ms();

    byd_store_blob_t local{};
    if (xSemaphoreTake(s_state_mu, pdMS_TO_TICKS(100)) == pdTRUE) {
        refresh_store_locked();
        local = s_store;
        xSemaphoreGive(s_state_mu);
    }

    byd_family_t fam = byd_resolve_family(&local);
    if (fam == BYD_FAM_AUTO) {
        set_status("NO KEY", "请先在 /byd 导入钥匙", false);
        mbedtls_platform_zeroize(&local, sizeof(local));
        s_busy = false;
        return;
    }

    bool is_dk = (fam == BYD_FAM_DK);
    ble_addr_t peer{};
    uint16_t cached_tx = 0, cached_rx = 0, cached_cccd = 0;
    if (is_dk) {
        peer.type = local.dk.car_addr_type & 1;
        std::memcpy(peer.val, local.dk.car_mac, 6);
        cached_tx = local.dk.tx_handle;
        cached_rx = local.dk.rx_handle;
        cached_cccd = local.dk.cccd_handle;
    } else {
        peer.type = local.legacy.car_addr_type & 1;
        std::memcpy(peer.val, local.legacy.car_mac, 6);
        cached_tx = local.legacy.tx_handle;
        cached_rx = local.legacy.rx_handle;
        cached_cccd = local.legacy.cccd_handle;
    }

    s_link = LinkCtx{};
    s_link.is_dk = is_dk;
    s_link.link_id = ++s_link_seq;
    xQueueReset(s_evt_q);

    int64_t deadline = t_start + 22000;
    const char *err_text = "连接失败";
    bool ok = false;
    int final_lock = CAR_UNKNOWN;

    set_status("CONN", is_dk ? "连接车机(DK)..." : "连接车机(老钥匙)...", false);
    struct ble_gap_conn_params cp{};
    cp.scan_itvl = 0x0060;
    cp.scan_window = 0x0030;
    cp.itvl_min = 0x0018;
    cp.itvl_max = 0x0030;
    cp.latency = 0;
    cp.supervision_timeout = 0x0c80;
    cp.min_ce_len = 0;
    cp.max_ce_len = 0;

    int rc = ble_gap_connect(s_own_addr_type, &peer, kConnectTimeoutMs, &cp, gap_event_cb, nullptr);
    BleEvt ev{};
    if (rc != 0 || !wait_evt(EvtKind::Connected, 0, 0, t_start + kConnectTimeoutMs + 500, ev)) {
        err_text = "未连上车机(请靠近车辆)";
        goto done;
    }

    if (cached_tx && cached_rx && cached_cccd) {
        s_link.tx_handle = cached_tx;
        s_link.rx_handle = cached_rx;
        s_link.cccd_handle = cached_cccd;
        s_link.write_with_rsp = false;
        set_status("SUB", "启用通知(缓存)...", false);
        if (!enable_notify(s_link.cccd_handle, now_ms() + kReplyTimeoutMs)) {
            cached_tx = cached_rx = cached_cccd = 0;
        }
    }
    if (!cached_tx || !cached_rx || !cached_cccd) {
        set_status("DISC", "发现车机服务...", false);
        if (!discover_handles(is_dk, s_link.tx_handle, s_link.rx_handle, s_link.cccd_handle,
                              std::min(deadline, now_ms() + kDiscTimeoutMs))) {
            err_text = "未找到 BYD 服务";
            goto done;
        }
        if (!enable_notify(s_link.cccd_handle, std::min(deadline, now_ms() + kReplyTimeoutMs))) {
            err_text = "订阅通知失败";
            goto done;
        }
        if (xSemaphoreTake(s_state_mu, pdMS_TO_TICKS(100)) == pdTRUE) {
            if (is_dk) {
                s_store.dk.tx_handle = s_link.tx_handle;
                s_store.dk.rx_handle = s_link.rx_handle;
                s_store.dk.cccd_handle = s_link.cccd_handle;
            } else {
                s_store.legacy.tx_handle = s_link.tx_handle;
                s_store.legacy.rx_handle = s_link.rx_handle;
                s_store.legacy.cccd_handle = s_link.cccd_handle;
            }
            byd_store_save(&s_store);
            xSemaphoreGive(s_state_mu);
        }
    }

    ble_vehicle_begin(s_link.link_id, is_dk, now_ms());
    ok = is_dk ? auth_dk(local.dk, deadline, &err_text)
               : auth_legacy(local.legacy, deadline, &err_text);
    if (!ok) goto done;

    {
        uint8_t sub_frame[BYD_FRAME_LEN]{};
        bool sub_ok = is_dk ? byd_dk_subscribe_status(&s_link.dk_sess, CAR_LOCK, sub_frame)
                            : byd_legacy_subscribe_status(s_link.seed, CAR_LOCK, sub_frame);
        if (sub_ok) {
            bool w = write_car_frame(sub_frame, sizeof(sub_frame), deadline);
            ble_vehicle_submitted(s_link.link_id, w);
        }
    }

    if (act == BYD_ACT_READ_LOCK) {
        set_status("LOCK?", "读取门锁状态...", false);
        int64_t end_ms = std::min(deadline, now_ms() + kReadLockListenMs);
        int64_t after = now_ms();
        while (!s_cancel.load() && now_ms() < end_ms && s_link.conn != BLE_HS_CONN_HANDLE_NONE) {
            vTaskDelay(pdMS_TO_TICKS(150));
            car_view_t cv{};
            ble_vehicle_view(&cv);
            if (ble_vehicle_stable(&cv, after, now_ms())) {
                final_lock = cv.lock;
                break;
            }
        }
        car_view_t cv{};
        ble_vehicle_view(&cv);
        if (final_lock == CAR_UNKNOWN && cv.lock != CAR_UNKNOWN) final_lock = cv.lock;
        ok = true;
        err_text = (final_lock == CAR_LOCKED) ? "锁态: 已锁定"
                 : (final_lock == CAR_UNLOCKED) ? "锁态: 已解锁"
                                                : "车机未上报锁态";
    } else {
        uint8_t cmd = action_opcode(act);
        uint8_t frame[BYD_FRAME_LEN]{};
        if (is_dk) {
            if (!byd_dk_control_frame(&s_link.dk_sess, cmd, frame)) {
                err_text = "DK 组包失败";
                ok = false;
                goto done;
            }
        } else {
            uint16_t ctr = s_legacy_counter.fetch_add(1);
            byd_build_ctrl_frame(cmd, ctr, local.legacy.uid11, local.legacy.pwd14, s_link.seed, frame);
        }

        set_status("SEND", "发送控车指令...", false);
        xQueueReset(s_evt_q);
        int64_t sent_ms = now_ms();
        ble_vehicle_after(s_link.link_id, sent_ms);
        bool wr = write_car_frame(frame, sizeof(frame), deadline);
        mbedtls_platform_zeroize(frame, sizeof(frame));
        if (!wr) {
            err_text = "指令发送失败";
            ok = false;
            goto done;
        }

        uint8_t status_byte = 0;
        bool acked = false;
        int64_t ack_dl = std::min(deadline, sent_ms + kReplyTimeoutMs);
        BleEvt r{};
        while (wait_evt(EvtKind::Reply, BYD_RSP_CONTROL, sent_ms, ack_dl, r)) {
            bool parsed = is_dk ? byd_dk_parse_ack(r.payload, BYD_DK_PAYLOAD_LEN, cmd, &status_byte)
                                : byd_legacy_parse_control(r.payload, cmd, &status_byte);
            if (parsed) {
                acked = true;
                break;
            }
        }
        if (!acked) {
            err_text = "未收到车机回执";
            ok = false;
            goto done;
        }
        if (status_byte != 1) {
            err_text = (status_byte == 0x41) ? "车机拒绝(0x41)" : "车机拒绝执行";
            ok = false;
            goto done;
        }
        ok = true;
        if (act == BYD_ACT_LOCK || act == BYD_ACT_UNLOCK) {
            set_status("VERIFY", "核验门锁状态...", true);
            bool want_lock = (act == BYD_ACT_LOCK);
            int64_t v_end = std::min(deadline, now_ms() + kVerifyLockMs);
            while (!s_cancel.load() && now_ms() < v_end && s_link.conn != BLE_HS_CONN_HANDLE_NONE) {
                vTaskDelay(pdMS_TO_TICKS(150));
                car_view_t cv{};
                ble_vehicle_view(&cv);
                car_verdict_t v = ble_vehicle_check(&cv, s_link.link_id, want_lock, sent_ms, now_ms());
                if (v == CAR_MATCH) {
                    final_lock = want_lock ? CAR_LOCKED : CAR_UNLOCKED;
                    break;
                }
                if (v == CAR_OPPOSITE) {
                    final_lock = want_lock ? CAR_UNLOCKED : CAR_LOCKED;
                    break;
                }
            }
            if (final_lock == (want_lock ? CAR_LOCKED : CAR_UNLOCKED)) {
                err_text = want_lock ? "已核实: 已锁车" : "已核实: 已解锁";
            } else if (final_lock != CAR_UNKNOWN) {
                err_text = want_lock ? "警告: 仍未锁定!" : "警告: 仍然锁定!";
                ok = false;
            } else {
                err_text = want_lock ? "锁车回执OK(未核实)" : "解锁回执OK(未核实)";
            }
        } else {
            err_text = "指令回执 OK";
        }
    }

done:
    disconnect_car();
    ble_vehicle_end(s_link.link_id);
    mbedtls_platform_zeroize(s_link.seed, sizeof(s_link.seed));
    mbedtls_platform_zeroize(&s_link.dk_sess, sizeof(s_link.dk_sess));
    mbedtls_platform_zeroize(&local, sizeof(local));

    int64_t rtt = now_ms() - t_start;
    set_status(ok ? "OK" : "ERR", err_text, ok, rtt, final_lock);
    s_busy = false;
}

void worker_task(void *) {
    uint8_t raw = 0;
    while (s_active.load()) {
        if (xQueueReceive(s_cmd_q, &raw, pdMS_TO_TICKS(100)) == pdTRUE) {
            if (!s_active.load()) break;
            execute_action(static_cast<byd_action_t>(raw));
        }
    }
    s_worker = nullptr;
    vTaskDelete(nullptr);
}

}  // namespace

bool byd_ble_enter(void) {
    if (s_active.load()) return true;
    ensure_locks();

    if (xSemaphoreTake(s_state_mu, pdMS_TO_TICKS(100)) == pdTRUE) {
        std::memset(&s_snap, 0, sizeof(s_snap));
        s_snap.lock_state = CAR_UNKNOWN;
        refresh_store_locked();
        std::strncpy(s_snap.stage, "INIT", sizeof(s_snap.stage) - 1);
        std::strncpy(s_snap.status_text, "正在启动蓝牙...", sizeof(s_snap.status_text) - 1);
        xSemaphoreGive(s_state_mu);
    }

    s_ble_up = false;
    s_cancel = false;
    s_busy = false;
    ble_vehicle_reset();

    // Stop Wi-Fi radio while BYD BLE is active: zero RF contention and prevents
    // concurrent Wi-Fi RX buffer allocations during NimBLE bring-up.
    WifiManager::GetInstance().StopConfigAp();
    WifiManager::GetInstance().StopStation();
    esp_wifi_stop();

    s_ws_owned = audio_workspace::acquire(audio_workspace::Owner::Plugin);
    if (!s_ws_owned) {
        WifiManager::GetInstance().StartStation();
        set_status("ERR", "工作缓冲忙，无法启动蓝牙", false);
        return false;
    }

    esp_err_t err = nimble_port_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nimble_port_init failed: %s", esp_err_to_name(err));
        audio_workspace::release(audio_workspace::Owner::Plugin);
        s_ws_owned = false;
        WifiManager::GetInstance().StartStation();
        set_status("ERR", "蓝牙初始化失败", false);
        return false;
    }

    ble_hs_cfg.sync_cb = on_hs_sync;
    ble_hs_cfg.reset_cb = on_hs_reset;
    nimble_port_freertos_init(nimble_host_task);

    if (xSemaphoreTake(s_sync_sem, pdMS_TO_TICKS(5000)) != pdTRUE) {
        ESP_LOGE(TAG, "NimBLE sync timeout");
        nimble_port_stop();
        nimble_port_deinit();
        audio_workspace::release(audio_workspace::Owner::Plugin);
        s_ws_owned = false;
        WifiManager::GetInstance().StartStation();
        set_status("ERR", "蓝牙同步超时", false);
        return false;
    }

    s_active = true;
    xQueueReset(s_cmd_q);
    s_worker = xTaskCreateStatic(
        worker_task, "byd_ble",
        static_cast<uint32_t>(kWorkerStackBytes / sizeof(StackType_t)),
        nullptr, 4,
        reinterpret_cast<StackType_t *>(audio_workspace::storage),
        &s_worker_tcb);

    byd_family_t fam = byd_resolve_family(&s_store);
    if (fam == BYD_FAM_AUTO) {
        set_status("NO KEY", "请在手机设置 /byd 导入钥匙", false);
    } else {
        set_status("READY", "就绪，按确认执行指令", true);
    }
    return true;
}

void byd_ble_exit(void) {
    if (!s_active.load() && !s_ble_up.load()) return;
    s_cancel = true;
    s_active = false;
    for (int i = 0; i < 40 && s_worker != nullptr; ++i) {
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    disconnect_car();
    nimble_port_stop();
    nimble_port_deinit();
    s_ble_up = false;
    s_busy = false;
    if (s_ws_owned) {
        audio_workspace::release(audio_workspace::Owner::Plugin);
        s_ws_owned = false;
    }
    set_status("OFF", "蓝牙已关闭", false);
    WifiManager::GetInstance().StartStation();
}

bool byd_ble_request_action(byd_action_t action) {
    if (!s_active.load() || !s_ble_up.load() || s_busy.load()) return false;
    if (action >= BYD_ACT_COUNT) return false;
    uint8_t raw = static_cast<uint8_t>(action);
    return xQueueSend(s_cmd_q, &raw, 0) == pdTRUE;
}

void byd_ble_cancel(void) {
    s_cancel = true;
}

void byd_ble_get_snapshot(byd_snapshot_t *out) {
    if (!out) return;
    ensure_locks();
    if (xSemaphoreTake(s_state_mu, pdMS_TO_TICKS(50)) == pdTRUE) {
        *out = s_snap;
        out->ble_ready = s_ble_up.load();
        out->busy = s_busy.load();
        xSemaphoreGive(s_state_mu);
    }
}

void byd_ble_refresh_store(void) {
    ensure_locks();
    if (xSemaphoreTake(s_state_mu, pdMS_TO_TICKS(100)) == pdTRUE) {
        refresh_store_locked();
        xSemaphoreGive(s_state_mu);
    }
}

#else
bool byd_ble_enter(void) { return false; }
void byd_ble_exit(void) {}
bool byd_ble_request_action(byd_action_t) { return false; }
void byd_ble_cancel(void) {}
void byd_ble_get_snapshot(byd_snapshot_t *out) { if (out) *out = {}; }
void byd_ble_refresh_store(void) {}
#endif

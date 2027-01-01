#ifdef ESP_PLATFORM

#include "civ_ldn_radio.h"

#include "bsp_audio_workspace.h"
#include "civ_blob_store.h"
#include "civ_chat_payload.h"
#include "civ_crypto.h"
#include "civ_keys.h"
#include "civ_nhole.h"
#include "civ_private_wifi.h"
#include "civ_protocol.h"
#include "passport_plugin.h"
#include "wifi_manager.h"

#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_private/wifi.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#if defined(CIV_HAS_EMBEDDED_ASSETS) && CIV_HAS_EMBEDDED_ASSETS
extern const uint8_t _binary_civ_tpl_civb_start[];
extern const uint8_t _binary_civ_tpl_civb_end[];
extern const uint8_t _binary_civ_apply_civb_start[];
extern const uint8_t _binary_civ_apply_civb_end[];
#define CIV_BUILTIN_TPL_PTR _binary_civ_tpl_civb_start
#define CIV_BUILTIN_TPL_LEN ((size_t)(_binary_civ_tpl_civb_end - _binary_civ_tpl_civb_start))
#define CIV_BUILTIN_APPLY_PTR _binary_civ_apply_civb_start
#define CIV_BUILTIN_APPLY_LEN ((size_t)(_binary_civ_apply_civb_end - _binary_civ_apply_civb_start))
#else
#define CIV_BUILTIN_TPL_PTR nullptr
#define CIV_BUILTIN_TPL_LEN ((size_t)0)
#define CIV_BUILTIN_APPLY_PTR nullptr
#define CIV_BUILTIN_APPLY_LEN ((size_t)0)
#endif

namespace {

constexpr int kScanChannels[] = {1, 6, 11};
constexpr uint32_t kDwellMs = 600;
constexpr size_t kFrameMax = 1392;
constexpr size_t kEthFrameMax = 1600;
constexpr size_t kTxRingSize = 48;
constexpr uint32_t kChatIntervalMs = 10;
constexpr uint32_t kLogQueueSlots = 8;
constexpr size_t kLogQueueItemBytes = 128;

// Partition audio_workspace::storage (22 KiB realtime + 26 KiB aux) with zero persistent BSS bloat.
constexpr size_t kWorkerStackBytes = 10 * 1024;
constexpr size_t kOffStack = 0;
constexpr size_t kOffFrame = kOffStack + kWorkerStackBytes;
constexpr size_t kOffEth = kOffFrame + kFrameMax;
constexpr size_t kOffScratch = kOffEth + kEthFrameMax;
constexpr size_t kOffAuth = kOffScratch + (32 + CIV_ADV_PAYLOAD_SIZE);
static_assert(kOffAuth + CIV_AUTH_FRAME_MAX <= audio_workspace::kRealtimeBytes,
              "civ_ldn workspace exceeds audio_workspace::kRealtimeBytes");
static_assert(CIV_BLOB_CACHE_BYTES <= audio_workspace::kAuxBytes,
              "CIVB cache exceeds audio_workspace::kAuxBytes");

uint8_t *ws_frame() { return audio_workspace::storage + kOffFrame; }
uint8_t *ws_eth() { return audio_workspace::storage + kOffEth; }
uint8_t *ws_scratch() { return audio_workspace::storage + kOffScratch; }
uint8_t *ws_auth() { return audio_workspace::storage + kOffAuth; }
uint8_t *ws_civb_cache() { return audio_workspace::aux(); }

const uint8_t kRsnIe[] = {
    0x30, 0x14, 0x01, 0x00, 0x00, 0x0f, 0xac, 0x04, 0x01, 0x00, 0x00, 0x0f,
    0xac, 0x04, 0x01, 0x00, 0x00, 0x0f, 0xac, 0x02, 0x0c, 0x00,
};

// Radio hook state
bool s_wpa_backup_valid = false;
struct wpa_funcs s_stock_wpa_cb{};
int (*s_stock_sta_connect)(uint8_t *bssid) = nullptr;
bool s_hooks_active = false;
uint8_t s_factory_mac[6]{};
uint8_t s_sta_mac[6]{};

// Runtime synchronization
StaticTask_t s_worker_tcb{};
TaskHandle_t s_worker = nullptr;
StaticSemaphore_t s_state_mu_buf{};
SemaphoreHandle_t s_state_mu = nullptr;
SemaphoreHandle_t s_tx_mu = nullptr;
QueueHandle_t s_nak_q = nullptr;
QueueHandle_t s_log_q = nullptr;
TaskHandle_t s_log_task = nullptr;

std::atomic<bool> s_active{false};
std::atomic<bool> s_stop_req{false};
std::atomic<bool> s_req_ldn{false};
std::atomic<bool> s_req_cancel{false};
std::atomic<bool> s_locked{false};
std::atomic<bool> s_pass_busy{false};

enum LdnRxState : uint8_t { ST_IDLE = 0, ST_SCANNING, ST_ASSOCIATING, ST_ASSOCIATED };
volatile LdnRxState s_rx_state = ST_IDLE;
volatile bool s_got_frame = false;
volatile bool s_assoc_seen = false;
volatile int s_frame_len = 0;
uint8_t s_channel = 0;

civ_keys_t s_keys{};
bool s_keys_ready = false;
civ_adv_info_t s_adv{};
uint8_t s_client_random[16]{};
volatile bool s_auth_ok = false;
volatile uint8_t s_auth_status = 0;
volatile bool s_have_ip = false;
uint8_t s_local_ip[4]{};
uint8_t s_host_ip[4]{};

constexpr size_t kUdpPayloadOffset = 14 + 20 + 8;

enum TxKind : uint8_t {
    TX_NONE = 0,
    TX_FIRECONN,
    TX_REGISTER,
    TX_APP_REGISTER,
    TX_SNAPSHOT,
    TX_CHAT,
};

struct TxMeta {
    uint64_t seq;
    uint32_t counter;
    uint32_t slot;
    int16_t chat_idx;
    uint8_t kind;
    bool valid;
};

// Civ7 game protocol state
volatile bool s_welcome = false;
uint32_t s_slot = 1;
uint64_t s_next_seq = 1;
uint32_t s_counter = 0;
char s_lobby_name[24]{};
TxMeta s_tx_ring[kTxRingSize]{};

// Installer UDP :9027 state
volatile bool s_inst_all_done = false;
volatile bool s_inst_done = false;
volatile bool s_inst_ok = false;
uint16_t s_last_log_seq = 0;
bool s_log_seq_init = false;

// UI snapshot (protected by s_state_mu)
civ_runtime_snapshot_t s_snap{};

void ensure_state_mu() {
    if (!s_state_mu) s_state_mu = xSemaphoreCreateMutexStatic(&s_state_mu_buf);
}

void push_log(const char *line) {
    if (!line || !line[0]) return;
    ensure_state_mu();
    if (xSemaphoreTake(s_state_mu, pdMS_TO_TICKS(50)) == pdTRUE) {
        uint32_t idx = s_snap.log_write_idx % CIV_LOG_RING_LINES;
        snprintf(s_snap.logs[idx], CIV_LOG_LINE_LEN, "%s", line);
        s_snap.log_write_idx++;
        s_snap.log_seq_total++;
        xSemaphoreGive(s_state_mu);
    }
    ESP_LOGI("console", "%s", line);
}

void set_ui_state(civ_ui_state_t st, const char *status = nullptr) {
    ensure_state_mu();
    if (xSemaphoreTake(s_state_mu, pdMS_TO_TICKS(50)) == pdTRUE) {
        s_snap.state = st;
        if (status) snprintf(s_snap.status_line, sizeof(s_snap.status_line), "%s", status);
        xSemaphoreGive(s_state_mu);
    }
}

void set_progress(uint32_t sent, uint32_t total, uint32_t naks) {
    ensure_state_mu();
    if (xSemaphoreTake(s_state_mu, pdMS_TO_TICKS(20)) == pdTRUE) {
        s_snap.sent_chunks = sent;
        s_snap.total_chunks = total;
        s_snap.nak_count = naks;
        xSemaphoreGive(s_state_mu);
    }
}

uint64_t now_ms() { return (uint64_t)(esp_timer_get_time() / 1000LL); }

void tx_ring_clear() {
    if (s_tx_mu && xSemaphoreTake(s_tx_mu, pdMS_TO_TICKS(200)) == pdTRUE) {
        memset(s_tx_ring, 0, sizeof(s_tx_ring));
        xSemaphoreGive(s_tx_mu);
    }
}

int eth_send_udp(uint16_t port, const uint8_t *payload, size_t len, TickType_t wait) {
    if (!s_tx_mu || xSemaphoreTake(s_tx_mu, wait) != pdTRUE) return -1;
    uint8_t *eth = ws_eth();
    size_t flen = civ_build_udp_eth_frame(s_adv.peer_mac, s_sta_mac,
                                          s_local_ip, s_host_ip, port,
                                          payload, len, eth, kEthFrameMax);
    int r = (flen > 0) ? esp_wifi_internal_tx(WIFI_IF_STA, eth, (uint16_t)flen) : -1;
    xSemaphoreGive(s_tx_mu);
    return r;
}

size_t build_game_udp_inplace(const TxMeta &meta, uint8_t *payload, size_t payload_cap) {
    if (payload_cap < 5) return 0;
    uint8_t *body = payload + 5;
    size_t body_cap = payload_cap - 5;
    size_t body_len = 0;
    if (meta.kind == TX_FIRECONN) {
        body_len = civ_build_fireconn_body(s_host_ip, s_lobby_name, body, body_cap);
    } else {
        if (body_cap < 8) return 0;
        for (int i = 0; i < 8; i++) body[i] = (uint8_t)((meta.seq >> (8 * i)) & 0xffu);
        uint8_t *msg = body + 8;
        size_t msg_cap = body_cap - 8;
        size_t mlen = 0;
        switch (meta.kind) {
            case TX_REGISTER:
                mlen = civ_build_net_register_msg(meta.counter, msg, msg_cap);
                break;
            case TX_APP_REGISTER:
                mlen = civ_build_net_app_register_msg(meta.counter, meta.slot, msg, msg_cap);
                break;
            case TX_SNAPSHOT:
                mlen = civ_build_net_snapshot_msg(meta.counter, msg, msg_cap);
                break;
            case TX_CHAT:
                if (meta.chat_idx >= 0 && meta.chat_idx < CHAT_LINE_COUNT) {
                    mlen = civ_build_net_chat_msg(meta.counter, meta.slot,
                                                  CHAT_LINES[meta.chat_idx], msg, msg_cap);
                }
                break;
            default:
                break;
        }
        if (mlen == 0) return 0;
        body_len = 8 + mlen;
    }
    if (body_len == 0) return 0;
    return civ_wrap_transport(s_host_ip, 'F', nullptr, body_len, payload, payload_cap);
}

void send_game_meta(uint8_t kind, uint32_t counter, uint32_t slot, int16_t chat_idx, bool initial) {
    if (!s_tx_mu || xSemaphoreTake(s_tx_mu, pdMS_TO_TICKS(50)) != pdTRUE) return;
    uint64_t seq = initial ? 0 : s_next_seq++;
    TxMeta meta{};
    meta.seq = seq;
    meta.counter = counter;
    meta.slot = slot;
    meta.chat_idx = chat_idx;
    meta.kind = kind;
    meta.valid = true;
    s_tx_ring[seq % kTxRingSize] = meta;

    uint8_t *eth = ws_eth();
    size_t plen = build_game_udp_inplace(meta, eth + kUdpPayloadOffset, kEthFrameMax - kUdpPayloadOffset);
    if (plen > 0) {
        size_t flen = civ_build_udp_eth_frame(s_adv.peer_mac, s_sta_mac,
                                              s_local_ip, s_host_ip, CIV_GAME_PORT,
                                              eth + kUdpPayloadOffset, plen, eth, kEthFrameMax);
        if (flen > 0) esp_wifi_internal_tx(WIFI_IF_STA, eth, (uint16_t)flen);
    }
    xSemaphoreGive(s_tx_mu);
}

void tx_ring_resend_try(uint64_t seq) {
    if (!s_tx_mu || xSemaphoreTake(s_tx_mu, 0) != pdTRUE) return;
    const TxMeta &meta = s_tx_ring[seq % kTxRingSize];
    if (meta.valid && meta.seq == seq) {
        uint8_t *eth = ws_eth();
        size_t plen = build_game_udp_inplace(meta, eth + kUdpPayloadOffset, kEthFrameMax - kUdpPayloadOffset);
        if (plen > 0) {
            size_t flen = civ_build_udp_eth_frame(s_adv.peer_mac, s_sta_mac,
                                                  s_local_ip, s_host_ip, CIV_GAME_PORT,
                                                  eth + kUdpPayloadOffset, plen, eth, kEthFrameMax);
            if (flen > 0) esp_wifi_internal_tx(WIFI_IF_STA, eth, (uint16_t)flen);
        }
    }
    xSemaphoreGive(s_tx_mu);
}

// ---- wpa_funcs hooks ----
int ldn_sta_connect(uint8_t *bssid) {
    int r = esp_wifi_set_appie_internal(CIV_APPIE_RSN, (uint8_t *)kRsnIe, sizeof(kRsnIe), 0);
    if (r == 0 && s_stock_sta_connect) r = s_stock_sta_connect(bssid);
    if (r == 0) r = esp_wifi_set_appie_internal(CIV_APPIE_RSN, (uint8_t *)kRsnIe, sizeof(kRsnIe), 0);
    return r;
}
int ldn_sta_rx_eapol(uint8_t *src, uint8_t *buf, uint32_t len) {
    (void)src; (void)buf; (void)len;
    return 0;
}
bool ldn_sta_in_handshake(void) { return false; }
void ldn_sta_connected(uint8_t *bssid) { (void)bssid; }

void install_ldn_hooks() {
    if (s_hooks_active || !s_wpa_backup_valid) return;
    auto *t = (struct wpa_funcs *)malloc(sizeof(struct wpa_funcs));
    if (!t) return;
    memcpy(t, &s_stock_wpa_cb, sizeof(struct wpa_funcs));
    s_stock_sta_connect = s_stock_wpa_cb.wpa_sta_connect;
    t->wpa_sta_connect = ldn_sta_connect;
    t->wpa_sta_connected_cb = ldn_sta_connected;
    t->wpa_sta_rx_eapol = ldn_sta_rx_eapol;
    t->wpa_sta_in_4way_handshake = ldn_sta_in_handshake;
    if (esp_wifi_register_wpa_cb_internal(t) == 0) {
        wpa_cb = t;
        s_hooks_active = true;
    } else {
        free(t);
    }
}

void restore_stock_wpa_cb() {
    if (!s_hooks_active || !s_wpa_backup_valid) return;
    auto *t = (struct wpa_funcs *)malloc(sizeof(struct wpa_funcs));
    if (!t) return;
    memcpy(t, &s_stock_wpa_cb, sizeof(struct wpa_funcs));
    if (esp_wifi_register_wpa_cb_internal(t) == 0) {
        wpa_cb = t;
        s_hooks_active = false;
    } else {
        free(t);
    }
}

void console_log_task(void *) {
    char line[kLogQueueItemBytes];
    while (s_active.load()) {
        if (xQueueReceive(s_log_q, line, pdMS_TO_TICKS(100)) == pdTRUE) {
            push_log(line);
        }
    }
    s_log_task = nullptr;
    vTaskDelete(nullptr);
}

void enqueue_console_log(const char line[kLogQueueItemBytes]) {
    if (!s_log_q || !line || !line[0]) return;
    (void)xQueueSend(s_log_q, line, 0);
}

esp_err_t ethernet_rx(void *buffer, uint16_t length, void *eb) {
    const uint8_t *f = (const uint8_t *)buffer;
    if (length >= 14) {
        uint16_t et = (uint16_t)(((uint16_t)f[12] << 8) | f[13]);
        if (et == CIV_ETH_TYPE_LDN) {
            uint8_t st = 0;
            if (civ_parse_auth_response(f + 14, length - 14, s_client_random, &st)) {
                s_auth_status = st;
                s_auth_ok = true;
            } else {
                s_auth_status = st;
            }
        } else if (et == CIV_ETH_TYPE_IP && length >= 14 + 20 + 8) {
            const uint8_t *ip = f + 14;
            if (ip[9] == 17) {
                uint16_t ihl = (uint16_t)((ip[0] & 0x0fu) * 4u);
                if (ihl >= 20 && length >= 14 + ihl + 8) {
                    const uint8_t *udp = ip + ihl;
                    uint16_t dport = (uint16_t)(((uint16_t)udp[2] << 8) | udp[3]);
                    const uint8_t *pl = udp + 8;
                    size_t pl_len = (size_t)(length - 14 - ihl - 8);
                    if (dport == CIV_GAME_PORT) {
                        civ_game_rx_t grx = civ_parse_game_rx(s_local_ip, pl, pl_len);
                        if (grx.kind == CIV_RX_PING) {
                            uint8_t zero8[8] = {0};
                            uint8_t pkt[13];
                            civ_wrap_transport(s_host_ip, 'S', zero8, 8, pkt, sizeof(pkt));
                            eth_send_udp(CIV_GAME_PORT, pkt, sizeof(pkt), 0);
                        } else if (grx.kind == CIV_RX_RESEND) {
                            tx_ring_resend_try(grx.seq);
                        } else if (grx.kind == CIV_RX_RESEND_LAST && s_next_seq > 0) {
                            tx_ring_resend_try(s_next_seq - 1);
                        } else if (grx.kind == CIV_RX_WELCOME) {
                            s_slot = grx.slot;
                            s_welcome = true;
                        }
                    } else if (dport == CIV_INSTALLER_PORT) {
                        civ_inst_rx_t irx = civ_parse_installer_rx(pl, pl_len);
                        if (irx.kind == CIV_INST_OK) {
                            s_inst_ok = true;
                            s_inst_done = true;
                        } else if (irx.kind == CIV_INST_ERR) {
                            s_inst_ok = false;
                            s_inst_done = true;
                        } else if (irx.kind == CIV_INST_ALL_DONE) {
                            s_inst_all_done = true;
                        } else if (irx.kind == CIV_INST_NAK_TPL || irx.kind == CIV_INST_NAK_JS) {
                            if (s_nak_q) {
                                uint32_t kind = (irx.kind == CIV_INST_NAK_TPL) ? 0u : 1u;
                                uint32_t v = (kind << 16) | ((uint32_t)irx.chunk_idx & 0xffffu);
                                (void)xQueueSend(s_nak_q, &v, 0);
                            }
                        } else if (irx.kind == CIV_INST_LOG && irx.log_text && irx.log_len > 0) {
                            if (irx.has_seq) {
                                if (s_log_seq_init && irx.log_seq == s_last_log_seq) {
                                    esp_wifi_internal_free_rx_buffer(eb);
                                    return ESP_OK;
                                }
                                s_last_log_seq = irx.log_seq;
                                s_log_seq_init = true;
                            }
                            char line[kLogQueueItemBytes];
                            size_t n = irx.log_len < sizeof(line) - 1 ? irx.log_len : sizeof(line) - 1;
                            if (irx.log_level) {
                                snprintf(line, sizeof(line), "%s:%.*s",
                                         irx.log_level, (int)n, (const char *)irx.log_text);
                            } else {
                                snprintf(line, sizeof(line), "%.*s",
                                         (int)n, (const char *)irx.log_text);
                            }
                            enqueue_console_log(line);
                        }
                    }
                }
            }
        }
    }
    esp_wifi_internal_free_rx_buffer(eb);
    return ESP_OK;
}

void promisc_rx_cb(void *buf, wifi_promiscuous_pkt_type_t type) {
    (void)type;
    auto *p = (wifi_promiscuous_pkt_t *)buf;
    const uint8_t *f = (const uint8_t *)p->payload;
    int len = (int)p->rx_ctrl.sig_len - 4;
    if (len < 24) return;
    uint8_t fc = f[0];
    uint8_t ftype = (fc >> 2) & 0x03u;
    if (ftype != 0) return;
    uint8_t subtype = fc & 0xfcu;

    if (subtype == 0x10 && s_rx_state == ST_ASSOCIATING && len >= 28 &&
        memcmp(f + 4, s_sta_mac, 6) == 0 &&
        memcmp(f + 10, s_adv.peer_mac, 6) == 0 &&
        f[26] == 0 && f[27] == 0) {
        s_assoc_seen = true;
        return;
    }

    if (subtype == 0xd0 && len >= 28 && memcmp(f + 24, "\x7f\x00\x22\xaa", 4) == 0) {
        int n = len < (int)kFrameMax ? len : (int)kFrameMax;
        if (s_auth_ok && !s_have_ip) {
            memcpy(ws_frame(), f, (size_t)n);
            s_frame_len = n;
            s_channel = p->rx_ctrl.channel;
        }
        if (s_rx_state == ST_SCANNING && !s_got_frame) {
            memcpy(ws_frame(), f, (size_t)n);
            s_frame_len = n;
            s_channel = p->rx_ctrl.channel;
            s_got_frame = true;
        }
    }
}

void restore_station_for_ldn() {
    esp_wifi_set_promiscuous(false);
    esp_wifi_set_mode(WIFI_MODE_STA);
    wifi_config_t empty{};
    esp_wifi_set_config(WIFI_IF_STA, &empty);
    esp_wifi_set_mac(WIFI_IF_STA, s_sta_mac);
    esp_wifi_set_protocol(WIFI_IF_STA, WIFI_PROTOCOL_11B | WIFI_PROTOCOL_11G | WIFI_PROTOCOL_11N);
    esp_wifi_start();
    esp_wifi_set_ps(WIFI_PS_NONE);
    wifi_promiscuous_filter_t flt = {.filter_mask = WIFI_PROMIS_FILTER_MASK_MGMT};
    esp_wifi_set_promiscuous_filter(&flt);
    esp_wifi_set_promiscuous_rx_cb(promisc_rx_cb);
    esp_wifi_set_promiscuous(true);
}

bool ldn_authenticate() {
    set_ui_state(CIV_UI_AUTHENTICATING, "LDN 认证中...");
    esp_wifi_internal_reg_rxcb(WIFI_IF_STA, ethernet_rx);

    uint8_t rand_seed[16];
    esp_fill_random(rand_seed, sizeof(rand_seed));
    uint8_t *auth = ws_auth();
    size_t flen = civ_build_auth_frame(&s_adv, s_client_random, rand_seed,
                                       "Civ7-Passport", auth, CIV_AUTH_FRAME_MAX);
    if (flen == 0) return false;

    uint8_t *eth = ws_eth();
    memcpy(eth, s_adv.peer_mac, 6);
    memcpy(eth + 6, s_sta_mac, 6);
    eth[12] = (uint8_t)(CIV_ETH_TYPE_LDN >> 8);
    eth[13] = (uint8_t)(CIV_ETH_TYPE_LDN & 0xffu);
    memcpy(eth + 14, auth, flen);

    for (int attempt = 1; attempt <= 3 && !s_auth_ok && !s_stop_req.load(); attempt++) {
        esp_wifi_internal_tx(WIFI_IF_STA, eth, (uint16_t)(14 + flen));
        for (int i = 0; i < 14 && !s_auth_ok; i++) vTaskDelay(pdMS_TO_TICKS(50));
    }
    return s_auth_ok;
}

bool associate_and_auth() {
    set_ui_state(CIV_UI_ASSOCIATING, "连接大厅无线...");
    for (int attempt = 1; attempt <= 5 && !s_auth_ok && !s_stop_req.load(); attempt++) {
        esp_wifi_stop();
        esp_wifi_set_mac(WIFI_IF_STA, s_sta_mac);
        esp_wifi_set_protocol(WIFI_IF_STA, WIFI_PROTOCOL_11B | WIFI_PROTOCOL_11G | WIFI_PROTOCOL_11N);
        esp_wifi_start();
        esp_wifi_set_ps(WIFI_PS_NONE);
        wifi_promiscuous_filter_t flt = {.filter_mask = WIFI_PROMIS_FILTER_MASK_MGMT};
        esp_wifi_set_promiscuous_filter(&flt);
        esp_wifi_set_promiscuous_rx_cb(promisc_rx_cb);
        esp_wifi_set_promiscuous(true);

        wifi_config_t cfg{};
        memcpy(cfg.sta.ssid, s_adv.ssid_hex, 32);
        memcpy(cfg.sta.password, "00000000", 8);
        memcpy(cfg.sta.bssid, s_adv.peer_mac, 6);
        cfg.sta.bssid_set = true;
        cfg.sta.channel = s_channel;
        cfg.sta.scan_method = WIFI_FAST_SCAN;
        cfg.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
        esp_wifi_set_config(WIFI_IF_STA, &cfg);

        s_rx_state = ST_ASSOCIATING;
        s_assoc_seen = false;
        if (esp_wifi_connect() != ESP_OK) {
            vTaskDelay(pdMS_TO_TICKS(300));
            continue;
        }
        for (int i = 0; i < 60 && s_rx_state == ST_ASSOCIATING; i++) {
            if (s_assoc_seen && esp_wifi_sta_is_running_internal()) {
                uint8_t seq[8] = {0};
                int pw = esp_wifi_set_sta_key_internal(
                    CIV_WPA_ALG_CCMP, s_adv.peer_mac, 0, 1, seq, 8, s_adv.ccmp_key, 16,
                    CIV_KEY_FLAG_PAIRWISE | CIV_KEY_FLAG_RX | CIV_KEY_FLAG_TX);
                int grp = esp_wifi_set_sta_key_internal(
                    CIV_WPA_ALG_CCMP, s_adv.peer_mac, 1, 0, seq, 8, s_adv.ccmp_key, 16,
                    CIV_KEY_FLAG_GROUP | CIV_KEY_FLAG_RX);
                if (pw == 0 && grp == 0) {
                    esp_wifi_auth_done_internal();
                    s_rx_state = ST_ASSOCIATED;
                    s_locked = true;
                    push_log("LDN 已关联，锁定按键");
                    if (ldn_authenticate()) return true;
                }
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(50));
        }
        esp_wifi_disconnect();
        vTaskDelay(pdMS_TO_TICKS(250));
    }
    s_rx_state = ST_IDLE;
    s_locked = false;
    return false;
}

bool send_civ7_chat() {
    set_ui_state(CIV_UI_SENDING_CHAT, "加入大厅并注入脚本...");
    s_welcome = false;
    s_next_seq = 1;
    s_counter = 0;
    s_slot = 1;
    tx_ring_clear();

    // ARP warmup
    uint8_t arp[42];
    civ_build_arp_eth_frame(s_adv.peer_mac, s_sta_mac, s_local_ip, s_host_ip, arp);
    for (int i = 0; i < 2; i++) {
        esp_wifi_internal_tx(WIFI_IF_STA, arp, sizeof(arp));
        vTaskDelay(pdMS_TO_TICKS(100));
    }

    snprintf(s_lobby_name, sizeof(s_lobby_name), "autoloader-%04X", (unsigned)(esp_random() & 0xffffu));
    for (int attempt = 0; attempt < 6 && !s_welcome; attempt++) {
        send_game_meta(TX_FIRECONN, 0, 0, -1, true);
        for (int i = 0; i < 30 && !s_welcome; i++) vTaskDelay(pdMS_TO_TICKS(100));
    }
    if (!s_welcome) {
        push_log("未收到大厅回应 (FireRPLY)");
        return false;
    }

    vTaskDelay(pdMS_TO_TICKS(100));
    send_game_meta(TX_REGISTER, s_counter++, 0, -1, false);
    vTaskDelay(pdMS_TO_TICKS(200));
    send_game_meta(TX_APP_REGISTER, s_counter++, s_slot, -1, false);
    vTaskDelay(pdMS_TO_TICKS(400));
    send_game_meta(TX_SNAPSHOT, s_counter++, 0, -1, false);

    uint64_t t0 = now_ms();
    for (int i = 0; i < CHAT_LINE_COUNT; i++) {
        uint64_t due = t0 + 500 + (uint64_t)(kChatIntervalMs * i);
        while (now_ms() < due) vTaskDelay(pdMS_TO_TICKS(2));
        send_game_meta(TX_CHAT, s_counter++, s_slot, (int16_t)i, false);
    }
    vTaskDelay(pdMS_TO_TICKS(300));
    return true;
}

enum ChunkSendResult : uint8_t {
    CHUNK_OK = 0,
    CHUNK_READ_ERR,
    CHUNK_TX_ERR,
};

ChunkSendResult send_one_chunk(civ_blob_reader_t *r, civ_blob_reader_t **cache_owner, char tag, uint32_t idx) {
    if (cache_owner && *cache_owner != r) {
        r->cached_block = UINT32_MAX;
        *cache_owner = r;
    }
    char pkt[16 + CIV_BLOB_UDP_CHUNK];
    int hlen = snprintf(pkt, 16, "%c%u:", tag, (unsigned)idx);
    if (hlen <= 0 || hlen >= 16) return CHUNK_READ_ERR;
    size_t blen = 0;
    if (!civ_blob_read_b64_chunk(r, idx, pkt + hlen, CIV_BLOB_UDP_CHUNK, &blen)) {
        char msg[64];
        snprintf(msg, sizeof(msg), "读取分片失败 %c#%u", tag, (unsigned)idx);
        push_log(msg);
        return CHUNK_READ_ERR;
    }
    int res = -1;
    for (int k = 0; k < 80 && res != 0 && !s_stop_req.load(); k++) {
        res = eth_send_udp(CIV_INSTALLER_PORT, (const uint8_t *)pkt, (size_t)hlen + blen, pdMS_TO_TICKS(50));
        if (res != 0) vTaskDelay(pdMS_TO_TICKS(k < 10 ? 2 : 10));
    }
    if (res != 0) {
        char msg[64];
        snprintf(msg, sizeof(msg), "UDP发送失败 %c#%u (rc=%d)", tag, (unsigned)idx, res);
        push_log(msg);
        return CHUNK_TX_ERR;
    }
    return CHUNK_OK;
}

bool run_udp_installer() {
    auto *host = passport_plugin_host();
    const bool has_custom_tpl = (s_snap.tpl_info.source != CIV_BLOB_SRC_BUILTIN);
    const bool has_custom_apply = (s_snap.apply_info.source != CIV_BLOB_SRC_BUILTIN);
    bool storage_held = false;
    if ((has_custom_tpl || has_custom_apply) && host && host->storage_acquire) {
        storage_held = (host->storage_acquire(false) == ESP_OK);
    }

    struct StorageGuard {
        bool held;
        const passport_plugin_host_t *host;
        ~StorageGuard() {
            if (held && host && host->storage_release) host->storage_release();
        }
    } guard{storage_held, host};

    struct InflaterGuard {
        civ_blob_inflater_t *inf;
        ~InflaterGuard() { civ_blob_inflater_destroy(inf); }
    } inf_guard{civ_blob_inflater_create()};
    if (!inf_guard.inf) {
        push_log("解压器内存不足，中止传输");
        return false;
    }

    civ_blob_reader_t tpl_r{}, apply_r{};
    civ_blob_reader_t *cache_owner = nullptr;
    uint8_t *cache = ws_civb_cache();

    bool ok_tpl = civ_blob_open(&tpl_r, CIV_BLOB_KIND_TPL, CIV_BUILTIN_TPL_PTR, CIV_BUILTIN_TPL_LEN,
                                storage_held ? CIV_BLOB_TPL_PATH : nullptr,
                                cache, CIV_BLOB_CACHE_BYTES);
    bool ok_apply = civ_blob_open(&apply_r, CIV_BLOB_KIND_APPLY, CIV_BUILTIN_APPLY_PTR, CIV_BUILTIN_APPLY_LEN,
                                  storage_held ? CIV_BLOB_APPLY_PATH : nullptr,
                                  cache, CIV_BLOB_CACHE_BYTES);
    if (!ok_tpl || !ok_apply) {
        push_log("模板或安装脚本读取失败");
        return false;
    }
    civ_blob_reader_set_inflater(&tpl_r, inf_guard.inf);
    civ_blob_reader_set_inflater(&apply_r, inf_guard.inf);

    uint32_t total = tpl_r.chunk_count + apply_r.chunk_count;
    uint32_t sent = 0;
    uint32_t naks = 0;
    set_progress(0, total, 0);
    set_ui_state(CIV_UI_STREAMING, "传输安装数据...");

    vTaskDelay(pdMS_TO_TICKS(500));
    s_inst_all_done = false;
    s_inst_done = false;
    s_inst_ok = false;
    s_log_seq_init = false;
    if (s_nak_q) xQueueReset(s_nak_q);

    const char *mode_pkt = "Mpersist";
    for (int k = 0; k < 3; k++) {
        eth_send_udp(CIV_INSTALLER_PORT, (const uint8_t *)mode_pkt, strlen(mode_pkt), pdMS_TO_TICKS(50));
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    char hdr[64];
    int hl = snprintf(hdr, sizeof(hdr), "A%u:%u:0:0:%u.%u.%u.%u",
                      (unsigned)tpl_r.chunk_count, (unsigned)apply_r.chunk_count,
                      s_local_ip[0], s_local_ip[1], s_local_ip[2], s_local_ip[3]);
    for (int k = 0; k < 3; k++) {
        eth_send_udp(CIV_INSTALLER_PORT, (const uint8_t *)hdr, (size_t)hl, pdMS_TO_TICKS(50));
        vTaskDelay(pdMS_TO_TICKS(100));
    }

    int consec_tx_err = 0;
    for (uint32_t i = 0; i < apply_r.chunk_count && !s_inst_all_done && !s_stop_req.load(); i++) {
        ChunkSendResult cr = send_one_chunk(&apply_r, &cache_owner, 'J', i);
        if (cr == CHUNK_READ_ERR) {
            push_log("安装脚本分片读取失败，中止传输");
            return false;
        }
        if (cr == CHUNK_TX_ERR) {
            if (++consec_tx_err >= 5) {
                push_log("安装脚本连续发送失败，中止传输");
                return false;
            }
        } else {
            consec_tx_err = 0;
        }
        sent++;
        if ((sent & 0x07u) == 0 || sent == total) set_progress(sent, total, naks);
        vTaskDelay(pdMS_TO_TICKS(3));
    }
    consec_tx_err = 0;
    for (uint32_t i = 0; i < tpl_r.chunk_count && !s_inst_all_done && !s_stop_req.load(); i++) {
        ChunkSendResult cr = send_one_chunk(&tpl_r, &cache_owner, 'T', i);
        if (cr == CHUNK_READ_ERR) {
            push_log("存档模板分片读取失败，中止传输");
            return false;
        }
        if (cr == CHUNK_TX_ERR) {
            if (++consec_tx_err >= 5) {
                push_log("存档模板连续发送失败，中止传输");
                return false;
            }
        } else {
            consec_tx_err = 0;
        }
        sent++;
        if ((sent & 0x0fu) == 0 || sent == total) set_progress(sent, total, naks);
        vTaskDelay(pdMS_TO_TICKS(3));
    }

    set_ui_state(CIV_UI_REPAIRING, "等待主机确认/补包...");
    const int64_t deadline = esp_timer_get_time() + 45LL * 1000 * 1000;
    consec_tx_err = 0;
    while (!s_inst_done && !s_stop_req.load() && esp_timer_get_time() < deadline) {
        eth_send_udp(CIV_INSTALLER_PORT, (const uint8_t *)"G", 1, pdMS_TO_TICKS(50));
        vTaskDelay(pdMS_TO_TICKS(150));
        uint32_t v = 0;
        while (s_nak_q && xQueueReceive(s_nak_q, &v, 0) == pdTRUE) {
            uint32_t kind = (v >> 16) & 0xffu;
            uint32_t idx = v & 0xffffu;
            ChunkSendResult cr = (kind == 0) ? send_one_chunk(&tpl_r, &cache_owner, 'T', idx)
                                             : send_one_chunk(&apply_r, &cache_owner, 'J', idx);
            if (cr == CHUNK_READ_ERR) {
                push_log("补包分片读取失败，中止传输");
                return false;
            }
            if (cr == CHUNK_TX_ERR) {
                if (++consec_tx_err >= 5) {
                    push_log("补包连续发送失败，中止传输");
                    return false;
                }
            } else {
                consec_tx_err = 0;
            }
            naks++;
            set_progress(sent, total, naks);
            vTaskDelay(pdMS_TO_TICKS(3));
        }
    }
    if (s_inst_done && s_inst_ok) {
        vTaskDelay(pdMS_TO_TICKS(2000));
        return true;
    }
    return false;
}

bool verify_assets_before_use() {
    set_ui_state(CIV_UI_VERIFYING, "校验模板完整性...");
    push_log("正在校验模板与脚本 SHA-256...");

    auto *host = passport_plugin_host();
    bool held = (host && host->storage_acquire) ? (host->storage_acquire(false) == ESP_OK) : false;
    struct StorageGuard {
        bool held;
        const passport_plugin_host_t *host;
        ~StorageGuard() {
            if (held && host && host->storage_release) host->storage_release();
        }
    } guard{held, host};

    uint8_t *cache = ws_civb_cache();
    struct Item {
        civ_blob_kind_t kind;
        const char *label;
        const uint8_t *builtin_ptr;
        size_t builtin_len;
        const char *path;
    };
    const Item items[2] = {
        {CIV_BLOB_KIND_TPL, "TPL", CIV_BUILTIN_TPL_PTR, CIV_BUILTIN_TPL_LEN, held ? CIV_BLOB_TPL_PATH : nullptr},
        {CIV_BLOB_KIND_APPLY, "JS", CIV_BUILTIN_APPLY_PTR, CIV_BUILTIN_APPLY_LEN, held ? CIV_BLOB_APPLY_PATH : nullptr},
    };
    for (const auto &it : items) {
        civ_digest_t expected{};
        if (!civ_digest_load_nvs(it.kind, &expected)) {
            civ_blob_default_digest(it.kind, &expected);
        }
        civ_verify_result_t res{};
        if (!civ_blob_verify_full(it.kind, it.builtin_ptr, it.builtin_len,
                                  it.path, cache, CIV_BLOB_CACHE_BYTES, &expected, &res)) {
            char msg[64];
            snprintf(msg, sizeof(msg), "校验失败(%s): %s", it.label, civ_verify_err_name(res.err));
            push_log(msg);
            set_ui_state(CIV_UI_ERROR, "模板校验失败！已阻止注入");
            if (xSemaphoreTake(s_state_mu, pdMS_TO_TICKS(50)) == pdTRUE) {
                s_snap.assets_verified = false;
                xSemaphoreGive(s_state_mu);
            }
            return false;
        }
    }
    if (xSemaphoreTake(s_state_mu, pdMS_TO_TICKS(50)) == pdTRUE) {
        s_snap.assets_verified = true;
        xSemaphoreGive(s_state_mu);
    }
    push_log("模板与脚本完整性校验通过");
    return true;
}

bool run_one_ldn_pass() {
    if (!s_keys_ready) {
        set_ui_state(CIV_UI_NO_KEYS, "请先在 /civ 上传 prod.keys");
        push_log("缺少 prod.keys");
        return false;
    }

    s_pass_busy = true;
    struct PassCleanupGuard {
        ~PassCleanupGuard() {
            esp_wifi_set_promiscuous(false);
            esp_wifi_internal_reg_rxcb(WIFI_IF_STA, nullptr);
            esp_wifi_disconnect();
            esp_wifi_stop();
            restore_stock_wpa_cb();
            tx_ring_clear();
            s_rx_state = ST_IDLE;
            s_locked = false;
            s_auth_ok = false;
            s_have_ip = false;
            s_got_frame = false;
            s_assoc_seen = false;
            s_pass_busy = false;
        }
    } pass_guard;

    if (!verify_assets_before_use()) {
        return false;
    }
    s_auth_ok = false;
    s_have_ip = false;
    s_got_frame = false;
    s_assoc_seen = false;
    s_locked = false;
    s_rx_state = ST_IDLE;

    install_ldn_hooks();
    restore_station_for_ldn();

    set_ui_state(CIV_UI_SCANNING, "扫描 1/6/11 信道...");
    push_log("开始扫描 Civ7 LDN 大厅");
    bool found = false;
    while (!found && !s_stop_req.load() && !s_req_cancel.load()) {
        s_got_frame = false;
        s_rx_state = ST_SCANNING;
        for (int r = 0; r < 6 && !s_got_frame && !s_stop_req.load() && !s_req_cancel.load(); r++) {
            for (int ch : kScanChannels) {
                esp_wifi_set_channel((uint8_t)ch, WIFI_SECOND_CHAN_NONE);
                vTaskDelay(pdMS_TO_TICKS(kDwellMs));
                if (s_got_frame || s_stop_req.load() || s_req_cancel.load()) break;
            }
        }
        if (s_got_frame) {
            if (civ_parse_advertisement(&s_keys, ws_frame(), (size_t)s_frame_len, &s_adv)) {
                esp_fill_random(s_client_random, sizeof(s_client_random));
                found = true;
            } else {
                push_log("广播帧解密失败，检查密钥");
                s_rx_state = ST_IDLE;
                return false;
            }
        }
    }
    if (!found) {
        push_log("已取消扫描");
        s_rx_state = ST_IDLE;
        return false;
    }

    if (!associate_and_auth()) {
        push_log("LDN 关联/认证失败");
        return false;
    }

    // Wait for our IP to appear in the host's updated LDN advertisement
    for (int i = 0; i < 15 && !s_have_ip; i++) {
        if (civ_find_participant_ip(&s_keys, ws_frame(), (size_t)s_frame_len,
                                    s_sta_mac, s_host_ip, s_local_ip,
                                    ws_scratch(), 32 + CIV_ADV_PAYLOAD_SIZE)) {
            s_have_ip = true;
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(300));
    }
    if (!s_have_ip) {
        push_log("未获取到 LDN IP");
        return false;
    }

    bool ok = send_civ7_chat() && run_udp_installer();
#if defined(CONFIG_PASSPORT_CIV_HOLD_LOBBY) && CONFIG_PASSPORT_CIV_HOLD_LOBBY
    if (ok) {
        push_log("HOLD_LOBBY: 保持大厅连接");
        s_locked = false;
        s_req_cancel = false;
        while (!s_stop_req.load() && !s_req_cancel.load()) {
            vTaskDelay(pdMS_TO_TICKS(100));
        }
    }
#endif
    if (ok) {
        set_ui_state(CIV_UI_DONE, "安装完成，重启游戏载入");
        push_log("安装完成！请重启 Civ7 并载入存档");
    } else {
        set_ui_state(CIV_UI_ERROR, "安装未完成，返回 N-Hole");
        push_log("传输中断或超时");
    }
    return ok;
}

void worker_task(void *) {
    while (!s_stop_req.load()) {
        if (!civ_nhole_running()) {
            if (civ_nhole_start() == ESP_OK) {
                set_ui_state(s_keys_ready ? CIV_UI_NHOLE : CIV_UI_NO_KEYS,
                             s_keys_ready ? "N-Hole 待机 · 确定键启动"
                                          : "N-Hole 待机 · 需上传密钥");
                push_log("N-Hole 热点已就绪 (192.168.4.1)");
            } else {
                set_ui_state(CIV_UI_ERROR, "N-Hole 启动失败");
                vTaskDelay(pdMS_TO_TICKS(500));
            }
        }

        if (s_req_ldn.exchange(false)) {
            s_req_cancel = false;
            civ_nhole_stop();
            (void)run_one_ldn_pass();
            s_req_cancel = false;
            s_req_ldn = false;
            vTaskDelay(pdMS_TO_TICKS(800));
            continue;
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    civ_nhole_stop();
    s_worker = nullptr;
    vTaskDelete(nullptr);
}

} // namespace

void civ_ldn_refresh_assets_info(void) {
    ensure_state_mu();
    bool ready = civ_keys_load_nvs(&s_keys);
    s_keys_ready = ready;

    civ_blob_info_t tpl_i{}, apply_i{};
    auto *host = passport_plugin_host();
    bool held = (host && host->storage_acquire) ? (host->storage_acquire(false) == ESP_OK) : false;
    civ_blob_inspect(CIV_BLOB_KIND_TPL, CIV_BUILTIN_TPL_PTR, CIV_BUILTIN_TPL_LEN,
                     held ? CIV_BLOB_TPL_PATH : nullptr, &tpl_i);
    civ_blob_inspect(CIV_BLOB_KIND_APPLY, CIV_BUILTIN_APPLY_PTR, CIV_BUILTIN_APPLY_LEN,
                     held ? CIV_BLOB_APPLY_PATH : nullptr, &apply_i);
    if (held && host && host->storage_release) host->storage_release();

    if (xSemaphoreTake(s_state_mu, pdMS_TO_TICKS(100)) == pdTRUE) {
        s_snap.keys_ready = ready;
        s_snap.keys_crc = ready ? s_keys.crc : 0;
        s_snap.tpl_info = tpl_i;
        s_snap.apply_info = apply_i;
        s_snap.chat_total = CHAT_LINE_COUNT;
        xSemaphoreGive(s_state_mu);
    }
}

bool civ_ldn_enter(void) {
    if (s_active.load()) return true;
    ensure_state_mu();
    memset(&s_snap, 0, sizeof(s_snap));
    civ_ldn_refresh_assets_info();

    esp_read_mac(s_factory_mac, ESP_MAC_WIFI_STA);
    WifiManager::GetInstance().StopConfigAp();
    WifiManager::GetInstance().StopStation();
    esp_wifi_stop();

    if (!s_wpa_backup_valid && wpa_cb) {
        memcpy(&s_stock_wpa_cb, wpa_cb, sizeof(struct wpa_funcs));
        s_wpa_backup_valid = true;
    }

    esp_fill_random(s_sta_mac, sizeof(s_sta_mac));
    s_sta_mac[0] = (uint8_t)((s_sta_mac[0] & 0xfcu) | 0x02u);

    if (!s_tx_mu) s_tx_mu = xSemaphoreCreateMutex();
    if (!s_nak_q) s_nak_q = xQueueCreate(256, sizeof(uint32_t));
    if (!s_log_q) s_log_q = xQueueCreate(kLogQueueSlots, kLogQueueItemBytes);
    if (s_nak_q) xQueueReset(s_nak_q);
    if (s_log_q) xQueueReset(s_log_q);

    s_stop_req = false;
    s_req_ldn = false;
    s_req_cancel = false;
    s_rx_state = ST_IDLE;
    s_pass_busy = false;
    s_locked = false;
    s_auth_ok = false;
    s_have_ip = false;
    s_got_frame = false;
    s_assoc_seen = false;
    s_welcome = false;
    s_inst_all_done = false;
    s_inst_done = false;
    s_inst_ok = false;
    s_log_seq_init = false;
    s_active = true;

    xTaskCreate(console_log_task, "civ-log", 3072, nullptr, 1, &s_log_task);
    s_worker = xTaskCreateStatic(worker_task, "civ-ldn",
                                 (uint32_t)(kWorkerStackBytes / sizeof(StackType_t)),
                                 nullptr, 4,
                                 (StackType_t *)(audio_workspace::storage + kOffStack),
                                 &s_worker_tcb);
    if (!s_worker) {
        s_active = false;
        for (int i = 0; i < 20 && s_log_task != nullptr; i++) {
            vTaskDelay(pdMS_TO_TICKS(20));
        }
        return false;
    }
    return true;
}

void civ_ldn_exit(void) {
    if (!s_active.load()) return;
    s_stop_req = true;
    s_req_cancel = true;
    for (int i = 0; i < 60 && s_worker != nullptr; i++) {
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    civ_nhole_stop();
    esp_wifi_set_promiscuous(false);
    esp_wifi_internal_reg_rxcb(WIFI_IF_STA, nullptr);
    esp_wifi_disconnect();
    esp_wifi_stop();
    restore_stock_wpa_cb();
    tx_ring_clear();

    esp_wifi_set_mode(WIFI_MODE_STA);
    wifi_config_t empty{};
    esp_wifi_set_config(WIFI_IF_STA, &empty);
    esp_wifi_set_mac(WIFI_IF_STA, s_factory_mac);

    s_active = false;
    s_rx_state = ST_IDLE;
    s_pass_busy = false;
    s_locked = false;
    for (int i = 0; i < 20 && s_log_task != nullptr; i++) {
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    vTaskDelay(pdMS_TO_TICKS(150));
    WifiManager::GetInstance().StartStation();
}

bool civ_ldn_trigger_or_cancel(void) {
    if (!s_active.load() || s_locked.load()) return false;
    if (s_rx_state == ST_SCANNING) {
        s_req_cancel = true;
        return true;
    }
    if (!s_pass_busy.load() && s_rx_state == ST_IDLE) {
        if (!s_keys_ready) {
            set_ui_state(CIV_UI_NO_KEYS, "请先在 /civ 上传 prod.keys");
            return false;
        }
        s_req_ldn = true;
        return true;
    }
    return false;
}

bool civ_ldn_is_locked(void) {
    return s_locked.load();
}

void civ_ldn_get_snapshot(civ_runtime_snapshot_t *out) {
    if (!out) return;
    ensure_state_mu();
    if (xSemaphoreTake(s_state_mu, pdMS_TO_TICKS(50)) == pdTRUE) {
        *out = s_snap;
        xSemaphoreGive(s_state_mu);
    }
    civ_nhole_get_counters(&out->nhole);
    out->locked = s_locked.load();
}

#endif /* ESP_PLATFORM */

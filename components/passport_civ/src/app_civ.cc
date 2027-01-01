#include "passport_civ.h"

#include "bsp_audio_workspace.h"
#include "bsp_button.h"
#include "bsp_display.h"
#include "civ_http.h"
#include "civ_ldn_radio.h"
#include "passport_plugin.h"

#include "lvgl.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {

constexpr int kVisibleLogRows = 6;

// Unique 17x17 pixel icon: globe/hex tile representing Civilization VII LDN
const char *const kCivIconRows[PASSPORT_PLUGIN_ICON_ROWS] = {
    ".................",
    "......#####......",
    "....##.....##....",
    "...#..#####..#...",
    "..#.##..#..##.#..",
    "..#.#...#...#.#..",
    ".#.#..#####..#.#.",
    ".#.#.#..#..#.#.#.",
    ".#.###.###.###.#.",
    ".#.#.#..#..#.#.#.",
    ".#.#..#####..#.#.",
    "..#.#...#...#.#..",
    "..#.##..#..##.#..",
    "...#..#####..#...",
    "....##.....##....",
    "......#####......",
    ".................",
};

enum ThemeRole : uint8_t {
    TR_BG = 0, TR_SURFACE = 1, TR_SURFACE_ALT = 2, TR_BORDER = 3,
    TR_TEXT = 4, TR_TEXT_DIM = 5, TR_ACCENT = 6, TR_DANGER = 7,
    TR_ON_ACCENT = 8, TR_SUCCESS = 9, TR_WARNING = 10, TR_SECONDARY = 11, TR_TERTIARY = 12,
};

uint32_t th_col(const passport_plugin_host_t *host, ThemeRole role, uint32_t fallback) {
    return (host && host->theme_color) ? host->theme_color(static_cast<uint8_t>(role)) : fallback;
}

lv_obj_t *s_screen = nullptr;
lv_obj_t *s_lbl_title = nullptr;
lv_obj_t *s_lbl_badge = nullptr;
lv_obj_t *s_lbl_status = nullptr;
lv_obj_t *s_lbl_nhole = nullptr;
lv_obj_t *s_lbl_assets = nullptr;
lv_obj_t *s_bar = nullptr;
lv_obj_t *s_lbl_prog = nullptr;
lv_obj_t *s_lbl_logs[kVisibleLogRows] = {};
lv_obj_t *s_lbl_hint = nullptr;
lv_timer_t *s_timer = nullptr;

std::atomic<bool> s_running{false};
std::atomic<int> s_scroll_back{0};
bool s_ws_owned = false;
uint32_t s_last_awake_ms = 0;
civ_runtime_snapshot_t *s_ui_snap = nullptr;

const char *state_badge_text(civ_ui_state_t st) {
    switch (st) {
        case CIV_UI_NHOLE: return "N-HOLE";
        case CIV_UI_VERIFYING: return "VERIFY";
        case CIV_UI_SCANNING: return "SCAN";
        case CIV_UI_ASSOCIATING: return "ASSOC";
        case CIV_UI_AUTHENTICATING: return "AUTH";
        case CIV_UI_SENDING_CHAT: return "CHAT";
        case CIV_UI_STREAMING: return "SEND";
        case CIV_UI_REPAIRING: return "ACK";
        case CIV_UI_DONE: return "DONE";
        case CIV_UI_ERROR: return "ERROR";
        case CIV_UI_NO_KEYS: return "NO KEY";
        default: return "IDLE";
    }
}

uint32_t state_badge_color(const passport_plugin_host_t *h, civ_ui_state_t st) {
    switch (st) {
        case CIV_UI_DONE: return th_col(h, TR_SUCCESS, 0x34D399);
        case CIV_UI_ERROR:
        case CIV_UI_NO_KEYS: return th_col(h, TR_DANGER, 0xEF4444);
        case CIV_UI_VERIFYING:
        case CIV_UI_SCANNING:
        case CIV_UI_ASSOCIATING:
        case CIV_UI_AUTHENTICATING:
        case CIV_UI_SENDING_CHAT:
        case CIV_UI_STREAMING:
        case CIV_UI_REPAIRING: return th_col(h, TR_WARNING, 0xFBBF24);
        default: return th_col(h, TR_ACCENT, 0x38BDF8);
    }
}

const char *short_src(civ_blob_source_t s) {
    if (s == CIV_BLOB_SRC_BUILTIN) return "内";
    if (s == CIV_BLOB_SRC_MISSING) return "缺";
    return "存";
}

void update_ui_locked() {
    const auto *h = passport_plugin_host();
    if (!h || !s_screen || !s_ui_snap) return;

    civ_runtime_snapshot_t &snap = *s_ui_snap;
    civ_ldn_get_snapshot(&snap);

    h->pixel_label_set_text(s_lbl_badge, state_badge_text(snap.state));
    lv_obj_set_style_text_color(s_lbl_badge, lv_color_hex(state_badge_color(h, snap.state)), 0);
    h->pixel_label_set_text(s_lbl_status, snap.status_line[0] ? snap.status_line : "初始化...");

    char buf[96];
    snprintf(buf, sizeof(buf), "AP: N-Hole  Q:%u OK:%u B:%u",
             (unsigned)snap.nhole.queries,
             (unsigned)snap.nhole.served,
             (unsigned)snap.nhole.blocked);
    h->pixel_label_set_text(s_lbl_nhole, buf);

    snprintf(buf, sizeof(buf), "KEY:%s  TPL:%s  JS:%s",
             snap.keys_ready ? "OK" : "NO",
             short_src(snap.tpl_info.source),
             short_src(snap.apply_info.source));
    h->pixel_label_set_text(s_lbl_assets, buf);

    if (snap.total_chunks > 0) {
        int pct = (int)((snap.sent_chunks * 100u) / snap.total_chunks);
        if (pct > 100) pct = 100;
        lv_bar_set_value(s_bar, pct, LV_ANIM_OFF);
        snprintf(buf, sizeof(buf), "%u / %u  NAK:%u",
                 (unsigned)snap.sent_chunks, (unsigned)snap.total_chunks, (unsigned)snap.nak_count);
    } else {
        lv_bar_set_value(s_bar, 0, LV_ANIM_OFF);
        snprintf(buf, sizeof(buf), "待传输  Chat:%u", (unsigned)snap.chat_total);
    }
    h->pixel_label_set_text(s_lbl_prog, buf);

    uint32_t total_logs = snap.log_write_idx;
    uint32_t avail = total_logs < CIV_LOG_RING_LINES ? total_logs : CIV_LOG_RING_LINES;
    int max_back = (avail > kVisibleLogRows) ? (int)(avail - kVisibleLogRows) : 0;
    int back = s_scroll_back.load();
    if (back > max_back) { back = max_back; s_scroll_back = back; }
    if (back < 0) { back = 0; s_scroll_back = 0; }

    int count = (int)(avail < kVisibleLogRows ? avail : kVisibleLogRows);
    for (int i = 0; i < kVisibleLogRows; i++) {
        if (i < count) {
            uint32_t age = (uint32_t)(back + (count - 1 - i));
            uint32_t logical = total_logs - 1u - age;
            uint32_t slot = logical % CIV_LOG_RING_LINES;
            h->pixel_label_set_text(s_lbl_logs[i], snap.logs[slot]);
        } else {
            h->pixel_label_set_text(s_lbl_logs[i], "");
        }
    }

    if (snap.locked) {
        h->pixel_label_set_text(s_lbl_hint, "大厅传输中 · 按键已锁定");
    } else if (snap.state == CIV_UI_SCANNING) {
        h->pixel_label_set_text(s_lbl_hint, "确定取消 · 上下翻日志 · 长按退出");
    } else {
        h->pixel_label_set_text(s_lbl_hint, "确定启动 · 上下翻日志 · 长按退出");
    }
}

void ui_timer_cb(lv_timer_t *) {
    if (!s_running.load()) return;
    const auto *h = passport_plugin_host();
    if (h && h->keep_awake) {
        uint32_t now = lv_tick_get();
        if (now - s_last_awake_ms > 5000u) {
            s_last_awake_ms = now;
            h->keep_awake();
        }
    }
    update_ui_locked();
}

void build_ui_locked() {
    const auto *h = passport_plugin_host();
    if (!h) return;

    const uint32_t c_bg = th_col(h, TR_BG, 0x101815);
    const uint32_t c_surf = th_col(h, TR_SURFACE, 0x1A2621);
    const uint32_t c_bdr = th_col(h, TR_BORDER, 0x2B4037);
    const uint32_t c_txt = th_col(h, TR_TEXT, 0xF8FAFC);
    const uint32_t c_dim = th_col(h, TR_TEXT_DIM, 0x94A3B8);
    const uint32_t c_acc = th_col(h, TR_ACCENT, 0x38BDF8);

    s_screen = lv_obj_create(nullptr);
    lv_obj_set_style_bg_color(s_screen, lv_color_hex(c_bg), 0);
    lv_obj_set_style_bg_opa(s_screen, LV_OPA_COVER, 0);
    lv_obj_remove_flag(s_screen, LV_OBJ_FLAG_SCROLLABLE);

    s_lbl_title = h->pixel_label(s_screen, "Civ7载入", h->font_20, c_txt);
    lv_obj_set_pos(s_lbl_title, 12, 8);

    s_lbl_badge = h->pixel_label(s_screen, "N-HOLE", h->font_16, c_acc);
    lv_obj_align(s_lbl_badge, LV_ALIGN_TOP_RIGHT, -12, 10);

    // Info card
    lv_obj_t *card = lv_obj_create(s_screen);
    lv_obj_set_size(card, 216, 72);
    lv_obj_set_pos(card, 12, 38);
    lv_obj_set_style_bg_color(card, lv_color_hex(c_surf), 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(card, lv_color_hex(c_bdr), 0);
    lv_obj_set_style_border_width(card, 1, 0);
    lv_obj_set_style_radius(card, 8, 0);
    lv_obj_set_style_pad_all(card, 8, 0);
    lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);

    s_lbl_status = h->pixel_label(card, "初始化...", h->font_16, c_txt);
    lv_obj_set_width(s_lbl_status, 198);
    lv_label_set_long_mode(s_lbl_status, LV_LABEL_LONG_DOT);
    lv_obj_set_pos(s_lbl_status, 0, 0);

    s_lbl_nhole = h->pixel_label(card, "AP: N-Hole", h->font_16, c_dim);
    lv_obj_set_width(s_lbl_nhole, 198);
    lv_label_set_long_mode(s_lbl_nhole, LV_LABEL_LONG_DOT);
    lv_obj_set_pos(s_lbl_nhole, 0, 20);

    s_lbl_assets = h->pixel_label(card, "KEY:-- TPL:-- JS:--", h->font_16, c_acc);
    lv_obj_set_width(s_lbl_assets, 198);
    lv_label_set_long_mode(s_lbl_assets, LV_LABEL_LONG_DOT);
    lv_obj_set_pos(s_lbl_assets, 0, 40);

    // Progress bar + readout
    s_bar = lv_bar_create(s_screen);
    lv_obj_set_size(s_bar, 216, 10);
    lv_obj_set_pos(s_bar, 12, 118);
    lv_bar_set_range(s_bar, 0, 100);
    lv_bar_set_value(s_bar, 0, LV_ANIM_OFF);
    lv_obj_set_style_bg_color(s_bar, lv_color_hex(c_surf), LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_bar, lv_color_hex(c_acc), LV_PART_INDICATOR);
    lv_obj_set_style_radius(s_bar, 5, LV_PART_MAIN);
    lv_obj_set_style_radius(s_bar, 5, LV_PART_INDICATOR);

    s_lbl_prog = h->pixel_label(s_screen, "待传输", h->font_16, c_dim);
    lv_obj_set_pos(s_lbl_prog, 14, 132);

    // Console log panel
    lv_obj_t *logbox = lv_obj_create(s_screen);
    lv_obj_set_size(logbox, 216, 134);
    lv_obj_set_pos(logbox, 12, 154);
    lv_obj_set_style_bg_color(logbox, lv_color_hex(c_surf), 0);
    lv_obj_set_style_bg_opa(logbox, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(logbox, lv_color_hex(c_bdr), 0);
    lv_obj_set_style_border_width(logbox, 1, 0);
    lv_obj_set_style_radius(logbox, 8, 0);
    lv_obj_set_style_pad_all(logbox, 6, 0);
    lv_obj_remove_flag(logbox, LV_OBJ_FLAG_SCROLLABLE);

    for (int i = 0; i < kVisibleLogRows; i++) {
        s_lbl_logs[i] = h->pixel_label(logbox, "", h->font_16, i == kVisibleLogRows - 1 ? c_txt : c_dim);
        lv_obj_set_width(s_lbl_logs[i], 202);
        lv_label_set_long_mode(s_lbl_logs[i], LV_LABEL_LONG_DOT);
        lv_obj_set_pos(s_lbl_logs[i], 0, i * 20);
    }

    s_lbl_hint = h->pixel_label(s_screen, "确定启动 · 上下翻日志 · 长按退出", h->font_16, c_dim);
    lv_obj_set_width(s_lbl_hint, 216);
    lv_obj_set_style_text_align(s_lbl_hint, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(s_lbl_hint, LV_LABEL_LONG_DOT);
    lv_obj_set_pos(s_lbl_hint, 12, 294);

    lv_screen_load(s_screen);
    update_ui_locked();
    s_timer = lv_timer_create(ui_timer_cb, 200, nullptr);
}

void civ_init(void) {}

void civ_start(void) {
    if (s_running.load()) return;
    s_ws_owned = audio_workspace::acquire(audio_workspace::Owner::Plugin);
    if (!s_ws_owned) return;
    s_ui_snap = static_cast<civ_runtime_snapshot_t *>(std::calloc(1, sizeof(civ_runtime_snapshot_t)));
    if (!s_ui_snap) {
        audio_workspace::release(audio_workspace::Owner::Plugin);
        s_ws_owned = false;
        return;
    }
    s_scroll_back = 0;
    s_running = true;
    s_last_awake_ms = lv_tick_get();

    const auto *h = passport_plugin_host();
    if (h && h->keep_awake) h->keep_awake();

    if (bsp_lvgl_lock(1000)) {
        build_ui_locked();
        bsp_lvgl_unlock();
    }

    civ_ldn_enter();
}

void civ_stop(void) {
    if (!s_running.load()) return;
    s_running = false;

    civ_ldn_exit();

    if (bsp_lvgl_lock(1000)) {
        if (s_timer) {
            lv_timer_delete(s_timer);
            s_timer = nullptr;
        }
        if (s_screen) {
            lv_obj_delete(s_screen);
            s_screen = nullptr;
        }
        if (s_ui_snap) {
            std::free(s_ui_snap);
            s_ui_snap = nullptr;
        }
        bsp_lvgl_unlock();
    }

    if (s_ws_owned) {
        audio_workspace::release(audio_workspace::Owner::Plugin);
        s_ws_owned = false;
    }
}

void civ_on_key(uint8_t btn, uint8_t event, uint16_t) {
    if (!s_running.load()) return;
    const auto *h = passport_plugin_host();
    if (h && h->keep_awake) h->keep_awake();

    // Mirrors main/apps/app_base.h (app_btn_event_t): CLICK=0, LONG=3
    constexpr uint8_t kEvtClick = 0;
    constexpr uint8_t kEvtLong = 3;
    if (event == kEvtClick) {
        if (btn == BSP_BTN_UP) {
            s_scroll_back = s_scroll_back.load() + 1;
        } else if (btn == BSP_BTN_DOWN) {
            int cur = s_scroll_back.load();
            if (cur > 0) s_scroll_back = cur - 1;
        } else if (btn == BSP_BTN_OK) {
            s_scroll_back = 0;
            civ_ldn_trigger_or_cancel();
        }
    } else if (event == kEvtLong && btn == BSP_BTN_OK) {
        if (!civ_ldn_is_locked() && h && h->switch_to_launcher) {
            h->switch_to_launcher();
        }
    }
}

bool civ_on_back(void) {
    if (civ_ldn_is_locked()) return true; // consume back while lobby/install is active
    return false;
}

const passport_plugin_t kCivPlugin = {
    .id = "civ",
    .name = "Civ7载入",
    .en_name = "Civ-Autoloader",
    .desc = "Switch 2 文明7 LDN 本地无线引导",
    .tag = "LDN",
    .theme_color = 0x38BDF8,
    .icon_rows = kCivIconRows,
    .caps = PASSPORT_PLUGIN_CAP_BALANCED_WIFI | PASSPORT_PLUGIN_CAP_OWNS_LONG_OK,
    .heap_largest = 0,
    .heap_free = 0,
    .mcp_alias = "civ",
    .web_path = "/civ",
    .web_title = "Civ7 载入配置",
    .web_subtitle = "上传 prod.keys 或替换存档模板",
    .init = civ_init,
    .start = civ_start,
    .stop = civ_stop,
    .on_key = civ_on_key,
    .prepare_stop = nullptr,
    .on_back = civ_on_back,
    .register_http = civ_http_register,
    .http_busy = civ_http_busy,
    .on_system_state = nullptr,
};

} // namespace

extern "C" int passport_civ_plugin_register(int base_app_id) {
    return passport_plugin_register(&kCivPlugin, base_app_id);
}

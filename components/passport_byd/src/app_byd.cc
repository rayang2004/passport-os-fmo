#include "passport_byd.h"

#include "byd_ble_transport.h"
#include "byd_http.h"

#include "bsp_button.h"
#include "bsp_display.h"
#include "passport_plugin.h"
#include "lvgl.h"

#include <atomic>
#include <cstdio>

namespace {

// Unique 17x17 pixel car-key icon
const char *const kBydIconRows[17] = {
    ".................",
    ".....#######.....",
    "....#.......#....",
    "...#..#####..#...",
    "...#.#.....#.#...",
    "...#..#####..#...",
    "....#.......#....",
    ".....###.###.....",
    ".......#.#.......",
    ".......###.......",
    ".......#.#.......",
    ".......#.##......",
    ".......#.#.......",
    ".......#.##......",
    ".......#.#.......",
    ".......###.......",
    ".................",
};

const char *const kActionLabels[BYD_ACT_COUNT] = {
    "解锁车辆",
    "锁定车辆",
    "读取锁态",
    "打开空调",
    "一键关窗",
    "车辆熄火",
};

std::atomic<bool> s_running{false};
std::atomic<int> s_sel{0};

lv_obj_t *s_screen = nullptr;
lv_obj_t *s_lbl_badge = nullptr;
lv_obj_t *s_lbl_lock = nullptr;
lv_obj_t *s_lbl_status = nullptr;
lv_obj_t *s_rows[BYD_ACT_COUNT]{};
lv_timer_t *s_timer = nullptr;

void update_ui_locked() {
    if (!s_screen) return;
    byd_snapshot_t snap{};
    byd_ble_get_snapshot(&snap);

    const char *fam_txt = snap.active_family == BYD_FAM_DK ? "DK"
                        : snap.active_family == BYD_FAM_LEGACY ? "LEG"
                                                               : "NO KEY";
    lv_label_set_text(s_lbl_badge, fam_txt);
    lv_obj_set_style_text_color(
        s_lbl_badge,
        snap.active_family == BYD_FAM_AUTO ? lv_color_hex(0xF59E0B) : lv_color_hex(0x38BDF8),
        0);

    const char *lock_txt = snap.lock_state == 1 ? "已锁"
                         : snap.lock_state == 0 ? "已解锁"
                                                : "未知";
    lv_label_set_text(s_lbl_lock, lock_txt);
    lv_obj_set_style_text_color(
        s_lbl_lock,
        snap.lock_state == 1 ? lv_color_hex(0x4ADE80)
        : snap.lock_state == 0 ? lv_color_hex(0xFACC15)
                               : lv_color_hex(0x94A3B8),
        0);

    int sel = s_sel.load();
    for (int i = 0; i < BYD_ACT_COUNT; ++i) {
        bool focused = (i == sel);
        lv_obj_set_style_bg_color(s_rows[i],
                                  focused ? lv_color_hex(0x0284C7) : lv_color_hex(0x1E293B), 0);
        lv_obj_set_style_border_color(s_rows[i],
                                      focused ? lv_color_hex(0x38BDF8) : lv_color_hex(0x334155), 0);
    }

    char footer[128];
    if (snap.rtt_ms > 0 && !snap.busy) {
        std::snprintf(footer, sizeof(footer), "[%s] %s (%lldms)",
                      snap.stage, snap.status_text, static_cast<long long>(snap.rtt_ms));
    } else {
        std::snprintf(footer, sizeof(footer), "[%s] %s", snap.stage, snap.status_text);
    }
    lv_label_set_text(s_lbl_status, footer);
    lv_obj_set_style_text_color(
        s_lbl_status,
        snap.last_ok ? lv_color_hex(0x4ADE80) : lv_color_hex(0xE2E8F0), 0);
}

void ui_timer_cb(lv_timer_t *) {
    if (!s_running.load()) return;
    update_ui_locked();
}

void build_ui_locked() {
    const auto *h = passport_plugin_host();
    const lv_font_t *f16 = (h && h->font_16) ? h->font_16 : &lv_font_montserrat_14;
    const lv_font_t *f20 = (h && h->font_20) ? h->font_20 : f16;

    s_screen = lv_obj_create(nullptr);
    lv_obj_set_style_bg_color(s_screen, lv_color_hex(0x0F172A), 0);
    lv_obj_set_style_bg_opa(s_screen, LV_OPA_COVER, 0);
    lv_obj_clear_flag(s_screen, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *title = lv_label_create(s_screen);
    lv_obj_set_style_text_font(title, f20, 0);
    lv_obj_set_style_text_color(title, lv_color_hex(0xF8FAFC), 0);
    lv_label_set_text(title, "BYD蓝牙车");
    lv_obj_set_pos(title, 12, 10);

    s_lbl_badge = lv_label_create(s_screen);
    lv_obj_set_style_text_font(s_lbl_badge, &lv_font_montserrat_14, 0);
    lv_obj_set_pos(s_lbl_badge, 140, 14);

    s_lbl_lock = lv_label_create(s_screen);
    lv_obj_set_style_text_font(s_lbl_lock, f16, 0);
    lv_obj_set_pos(s_lbl_lock, 184, 12);

    for (int i = 0; i < BYD_ACT_COUNT; ++i) {
        lv_obj_t *row = lv_obj_create(s_screen);
        lv_obj_set_size(row, 216, 32);
        lv_obj_set_pos(row, 12, 46 + i * 36);
        lv_obj_set_style_radius(row, 6, 0);
        lv_obj_set_style_border_width(row, 1, 0);
        lv_obj_set_style_pad_all(row, 0, 0);
        lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t *lbl = lv_label_create(row);
        lv_obj_set_style_text_font(lbl, f16, 0);
        lv_obj_set_style_text_color(lbl, lv_color_hex(0xF8FAFC), 0);
        lv_label_set_text(lbl, kActionLabels[i]);
        lv_obj_center(lbl);
        s_rows[i] = row;
    }

    s_lbl_status = lv_label_create(s_screen);
    lv_obj_set_width(s_lbl_status, 216);
    lv_label_set_long_mode(s_lbl_status, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_font(s_lbl_status, f16, 0);
    lv_obj_set_pos(s_lbl_status, 12, 268);

    lv_screen_load(s_screen);
    update_ui_locked();
    s_timer = lv_timer_create(ui_timer_cb, 200, nullptr);
}

void byd_init(void) {}

void byd_start(void) {
    if (s_running.load()) return;
    s_running = true;
    s_sel = 0;
    const auto *h = passport_plugin_host();
    if (h && h->keep_awake) h->keep_awake();

    if (bsp_lvgl_lock(200)) {
        build_ui_locked();
        bsp_lvgl_unlock();
    }
    byd_ble_enter();
}

void byd_stop(void) {
    if (!s_running.load()) return;
    s_running = false;
    byd_ble_exit();

    if (bsp_lvgl_lock(200)) {
        if (s_timer) {
            lv_timer_delete(s_timer);
            s_timer = nullptr;
        }
        if (s_screen) {
            lv_obj_delete(s_screen);
            s_screen = nullptr;
        }
        bsp_lvgl_unlock();
    }
}

void byd_on_key(uint8_t btn, uint8_t event, uint16_t) {
    if (!s_running.load()) return;
    const auto *h = passport_plugin_host();
    if (h && h->keep_awake) h->keep_awake();

    constexpr uint8_t kEvtClick = 0;
    constexpr uint8_t kEvtLong = 3;
    if (event == kEvtClick) {
        if (btn == BSP_BTN_UP) {
            int cur = s_sel.load();
            s_sel = (cur + BYD_ACT_COUNT - 1) % BYD_ACT_COUNT;
        } else if (btn == BSP_BTN_DOWN) {
            int cur = s_sel.load();
            s_sel = (cur + 1) % BYD_ACT_COUNT;
        } else if (btn == BSP_BTN_OK) {
            byd_snapshot_t snap{};
            byd_ble_get_snapshot(&snap);
            if (snap.busy) {
                byd_ble_cancel();
            } else {
                byd_ble_request_action(static_cast<byd_action_t>(s_sel.load()));
            }
        }
    } else if (event == kEvtLong && btn == BSP_BTN_OK) {
        byd_ble_cancel();
        if (h && h->switch_to_launcher) h->switch_to_launcher();
    }
}

const passport_plugin_t kBydPlugin = {
    .id = "byd",
    .name = "BYD蓝牙车",
    .en_name = "BYD BLE Key",
    .desc = "随身按需 BLE 控车 (Legacy + DK)",
    .tag = "BLE",
    .theme_color = 0x0EA5E9,
    .icon_rows = kBydIconRows,
    .caps = PASSPORT_PLUGIN_CAP_NONE,
    .heap_largest = 0,
    .heap_free = 0,
    .mcp_alias = "byd",
    .web_path = "/byd",
    .web_title = "BYD 蓝牙车控配置",
    .web_subtitle = "导入 Legacy / DK 蓝牙钥匙",
    .init = byd_init,
    .start = byd_start,
    .stop = byd_stop,
    .on_key = byd_on_key,
    .prepare_stop = nullptr,
    .on_back = nullptr,
    .register_http = byd_http_register,
    .http_busy = byd_http_busy,
    .on_system_state = nullptr,
};

}  // namespace

extern "C" int passport_byd_plugin_register(int base_app_id) {
    return passport_plugin_register(&kBydPlugin, base_app_id);
}

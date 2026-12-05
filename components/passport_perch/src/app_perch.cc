#include "passport_perch.h"
#include "passport_plugin.h"
#include "perch_ambient.h"
#include "perch_bird_data.h"
#include "perch_chorus.h"
#include "perch_synth.h"

#include "bsp_audio.h"
#include "bsp_audio_workspace.h"
#include "bsp_button.h"
#include "bsp_display.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lvgl.h"
#include "nvs.h"

#include <atomic>
#include <cstdio>
#include <cstring>

extern "C" const lv_font_t perch_font_16_extra;

namespace {

constexpr const char *TAG = "perch";

constexpr size_t kTaskStackBytes = 14 * 1024;
constexpr int kAudioBlockSamples = PERCH_AMBIENT_FRAME_SAMPLES;  // 480 == 20 ms @ 24 kHz
constexpr int kMeterBars = 12;
constexpr uint32_t kCodecIdleDeinitMs = 3000;
constexpr uint32_t kSleepFadeMs = 30000;  // 30s smooth perceptual fade-out for sleep aid

// Two independent browsing views so 2,423 single birds never bury the 4 core scenes:
//   View 0 (Soundscape): 4 items -> 0:清晨森林, 1:山涧溪流, 2:林间细雨, 3:群鸟合唱
//   View 1 (Catalog):    2423 single species (0..2422)
constexpr int kSoundscapeCount = PERCH_BED_COUNT + 1;  // 4
constexpr int kSoundscapeAllBirds = PERCH_BED_COUNT;   // 3

// Per-bed mix gain in Q8 (out of 256):
//   All three dense -18 LUFS ambient beds are kept gentle so birds stay clear in mix mode.
constexpr int32_t kBedMixGainQ8[PERCH_BED_COUNT] = {84, 96, 92};
constexpr int32_t kBedSoloGainQ8[PERCH_BED_COUNT] = {124, 128, 122};

constexpr uint8_t kSleepPresetsMin[] = {0, 15, 30, 45, 60};
constexpr int kSleepPresetCount = static_cast<int>(sizeof(kSleepPresetsMin));
constexpr int kMenuItems = 4;

enum AmbientPlayState : uint8_t {
    AMB_MIX = 0,       // Opus bed + Mindlin-Laje birds
    AMB_BED_ONLY = 1,  // Pure Opus ambient bed
    AMB_PAUSED = 2,    // Silenced
};

StaticTask_t s_task_tcb;
TaskHandle_t s_worker = nullptr;
std::atomic<bool> s_running{false};
std::atomic<bool> s_stop_req{false};
std::atomic<bool> s_ui_dirty{false};
std::atomic<int> s_pending_nav_delta{0};
std::atomic<int> s_pending_vol_delta{0};
std::atomic<bool> s_pending_cycle_mode{false};
std::atomic<bool> s_pending_toggle_catalog{false};
std::atomic<bool> s_pending_cycle_sleep{false};
std::atomic<uint32_t> s_vol_toast_until{0};
std::atomic<uint8_t> s_vol_toast_pct{0};
std::atomic<uint8_t> s_bed_level{0};

// Playback state (mutated by audio worker, read by UI)
std::atomic<bool> s_in_catalog{false};
std::atomic<int> s_soundscape_idx{0};   // 0..3
std::atomic<int> s_catalog_idx{0};      // 0..2422
std::atomic<uint8_t> s_amb_state{AMB_MIX};
std::atomic<uint8_t> s_sleep_preset{0}; // index into kSleepPresetsMin
std::atomic<uint32_t> s_sleep_end_ms{0};

// Menu state (owned by key handler / UI timer)
std::atomic<bool> s_menu_open{false};
std::atomic<int> s_menu_sel{0};

// UI objects (owned by LVGL lock)
lv_obj_t *s_screen = nullptr;
lv_obj_t *s_lbl_title = nullptr;
lv_obj_t *s_lbl_idx = nullptr;
lv_obj_t *s_lbl_mode = nullptr;
lv_obj_t *s_lbl_zh = nullptr;
lv_obj_t *s_lbl_en = nullptr;
lv_obj_t *s_lbl_now = nullptr;
lv_obj_t *s_lbl_hint = nullptr;
lv_obj_t *s_bars[kMeterBars] = {};
lv_obj_t *s_menu_box = nullptr;
lv_obj_t *s_menu_rows[kMenuItems] = {};
lv_obj_t *s_menu_labels[kMenuItems] = {};
lv_timer_t *s_ui_timer = nullptr;
lv_font_t s_perch_font{};

const lv_font_t *perch_font(const passport_plugin_host_t *host) {
    if (!host || !host->font_16) return &perch_font_16_extra;
    if (s_perch_font.get_glyph_dsc == nullptr) {
        s_perch_font = *host->font_16;
        s_perch_font.fallback = &perch_font_16_extra;
    }
    return &s_perch_font;
}

// Mirrors ui_color_role_t indices in main/ui/ui_palette.h
enum ThemeRole : uint8_t {
    TR_BG = 0, TR_SURFACE = 1, TR_SURFACE_ALT = 2, TR_BORDER = 3,
    TR_TEXT = 4, TR_TEXT_DIM = 5, TR_ACCENT = 6, TR_DANGER = 7,
    TR_ON_ACCENT = 8, TR_SUCCESS = 9, TR_WARNING = 10, TR_SECONDARY = 11, TR_TERTIARY = 12,
};

uint32_t th_col(const passport_plugin_host_t *host, ThemeRole role, uint32_t fallback) {
    return (host && host->theme_color) ? host->theme_color(static_cast<uint8_t>(role)) : fallback;
}
uint8_t s_bar_levels[kMeterBars] = {};
int s_shown_last_species = -2;
bool s_shown_paused = false;
uint32_t s_shown_sleep_sec = 0;

uint32_t now_ms() {
    return static_cast<uint32_t>(esp_timer_get_time() / 1000LL);
}

inline int16_t sat16(int32_t x) {
    if (x > 32767) return 32767;
    if (x < -32768) return -32768;
    return static_cast<int16_t>(x);
}

bool is_ambient_active() {
    return !s_in_catalog.load() && s_soundscape_idx.load() < PERCH_BED_COUNT;
}

bool is_paused_now() {
    if (is_ambient_active()) return s_amb_state.load() == AMB_PAUSED;
    return !perch_chorus_enabled();
}

uint32_t sleep_remaining_ms(uint32_t t) {
    uint32_t end = s_sleep_end_ms.load();
    if (end == 0) return 0;
    int32_t rem = static_cast<int32_t>(end - t);
    return rem > 0 ? static_cast<uint32_t>(rem) : 0u;
}

void nvs_load_state(bool &in_cat, int &sc_idx, int &cat_idx, perch_chorus_mode_t &mode, uint8_t &amb_st) {
    in_cat = false;
    sc_idx = 0;
    cat_idx = 0;
    mode = PERCH_MODE_CHORUS;
    amb_st = AMB_MIX;
    nvs_handle_t h = 0;
    if (nvs_open("perch", NVS_READONLY, &h) != ESP_OK) return;
    uint8_t ic = 0, m = 0, a = 0;
    int32_t s = 0, c = 0;
    if (nvs_get_u8(h, "in_cat", &ic) == ESP_OK) in_cat = (ic != 0);
    if (nvs_get_i32(h, "sc_idx", &s) == ESP_OK && s >= 0 && s < kSoundscapeCount) sc_idx = static_cast<int>(s);
    if (nvs_get_i32(h, "cat_idx", &c) == ESP_OK && c >= 0 && c < PERCH_SPECIES_COUNT) cat_idx = static_cast<int>(c);
    if (nvs_get_u8(h, "mode", &m) == ESP_OK && m <= PERCH_MODE_SOLO) mode = static_cast<perch_chorus_mode_t>(m);
    if (nvs_get_u8(h, "amb", &a) == ESP_OK && a <= AMB_BED_ONLY) amb_st = a;
    nvs_close(h);
}

void nvs_save_state(bool in_cat, int sc_idx, int cat_idx, perch_chorus_mode_t mode, uint8_t amb_st) {
    nvs_handle_t h = 0;
    if (nvs_open("perch", NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_u8(h, "in_cat", in_cat ? 1u : 0u);
    nvs_set_i32(h, "sc_idx", static_cast<int32_t>(sc_idx));
    nvs_set_i32(h, "cat_idx", static_cast<int32_t>(cat_idx));
    nvs_set_u8(h, "mode", static_cast<uint8_t>(mode));
    nvs_set_u8(h, "amb", amb_st == AMB_PAUSED ? static_cast<uint8_t>(AMB_MIX) : amb_st);
    nvs_commit(h);
    nvs_close(h);
}

void apply_view(bool in_cat, int sc_idx, int cat_idx, uint8_t amb_st, uint32_t t) {
    sc_idx = ((sc_idx % kSoundscapeCount) + kSoundscapeCount) % kSoundscapeCount;
    cat_idx = ((cat_idx % PERCH_SPECIES_COUNT) + PERCH_SPECIES_COUNT) % PERCH_SPECIES_COUNT;
    s_in_catalog.store(in_cat);
    s_soundscape_idx.store(sc_idx);
    s_catalog_idx.store(cat_idx);
    s_amb_state.store(amb_st);

    if (!in_cat && sc_idx < PERCH_BED_COUNT) {
        perch_ambient_select(static_cast<perch_ambient_bed_t>(sc_idx));
        if (!perch_chorus_all_birds()) perch_chorus_set_slot(0, t);
        perch_chorus_set_enabled(amb_st == AMB_MIX, t);
    } else if (!in_cat) {
        perch_ambient_select(PERCH_BED_NONE);
        perch_chorus_set_slot(0, t);
        perch_chorus_set_enabled(true, t);
    } else {
        perch_ambient_select(PERCH_BED_NONE);
        perch_chorus_set_slot(cat_idx + 1, t);
        perch_chorus_set_enabled(true, t);
    }
    s_ui_dirty.store(true);
}

void update_menu_locked() {
    const passport_plugin_host_t *host = passport_plugin_host();
    if (!host || !s_menu_box) return;
    bool open = s_menu_open.load();
    if (!open) {
        lv_obj_add_flag(s_menu_box, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    lv_obj_remove_flag(s_menu_box, LV_OBJ_FLAG_HIDDEN);

    bool in_cat = s_in_catalog.load();
    int sc = s_soundscape_idx.load();
    uint8_t amb_st = s_amb_state.load();
    bool paused = is_paused_now();

    char item0[48];
    if (!in_cat && sc < PERCH_BED_COUNT) {
        const char *cur = (amb_st == AMB_MIX) ? "音床+鸟" : (amb_st == AMB_BED_ONLY ? "纯音床" : "已暂停");
        snprintf(item0, sizeof(item0), "模式: %s", cur);
    } else if (!in_cat) {
        snprintf(item0, sizeof(item0), "状态: %s", paused ? "已暂停" : "播放中");
    } else {
        const char *cur = paused ? "已暂停" : (perch_chorus_mode() == PERCH_MODE_SOLO ? "独奏" : "合唱");
        snprintf(item0, sizeof(item0), "模式: %s", cur);
    }

    char item1[48];
    uint8_t sp = s_sleep_preset.load();
    uint32_t rem_s = sleep_remaining_ms(now_ms()) / 1000u;
    if (rem_s == 0) {
        snprintf(item1, sizeof(item1), "定时关机: 关闭");
    } else if (sp > 0 && sp < kSleepPresetCount) {
        snprintf(item1, sizeof(item1), "定时关机: %u分 (%02u:%02u)",
                 static_cast<unsigned>(kSleepPresetsMin[sp]),
                 static_cast<unsigned>(rem_s / 60u),
                 static_cast<unsigned>(rem_s % 60u));
    } else {
        snprintf(item1, sizeof(item1), "定时关机: %02u:%02u",
                 static_cast<unsigned>(rem_s / 60u),
                 static_cast<unsigned>(rem_s % 60u));
    }

    const char *item2 = in_cat ? "返回自然声景 (4景)" : "单鸟图鉴 (2423种)";
    const char *item3 = "返回播放";

    const char *texts[kMenuItems] = {item0, item1, item2, item3};
    int sel = s_menu_sel.load();
    const uint32_t c_surf = th_col(host, TR_SURFACE, 0x12221B);
    const uint32_t c_alt = th_col(host, TR_SURFACE_ALT, 0x1F4D3A);
    const uint32_t c_bdr = th_col(host, TR_BORDER, 0x1E3A2F);
    const uint32_t c_acc = th_col(host, TR_ACCENT, 0x34D399);
    const uint32_t c_txt = th_col(host, TR_TEXT, 0xFFFFFF);
    const uint32_t c_dim = th_col(host, TR_TEXT_DIM, 0xCBD5E1);
    for (int i = 0; i < kMenuItems; ++i) {
        host->pixel_label_set_text(s_menu_labels[i], texts[i]);
        bool active = (i == sel);
        lv_obj_set_style_bg_color(s_menu_rows[i], lv_color_hex(active ? c_alt : c_surf), 0);
        lv_obj_set_style_border_color(s_menu_rows[i], lv_color_hex(active ? c_acc : c_bdr), 0);
        lv_obj_set_style_text_color(s_menu_labels[i], lv_color_hex(active ? c_txt : c_dim), 0);
    }
}

void update_labels_locked() {
    const passport_plugin_host_t *host = passport_plugin_host();
    if (!host || !s_screen) return;

    char buf[64];
    bool in_cat = s_in_catalog.load();
    int sc = s_soundscape_idx.load();
    int cat = s_catalog_idx.load();
    uint8_t amb_st = s_amb_state.load();
    bool is_amb = !in_cat && sc < PERCH_BED_COUNT;
    bool paused = is_paused_now();
    uint32_t t = now_ms();
    uint32_t rem_s = sleep_remaining_ms(t) / 1000u;

    host->pixel_label_set_text(s_lbl_title, in_cat ? "单鸟图鉴" : "自然声景");

    const uint32_t c_dim = th_col(host, TR_TEXT_DIM, 0x94A3B8);
    const uint32_t c_acc = th_col(host, TR_ACCENT, 0x34D399);
    const uint32_t c_sec = th_col(host, TR_SECONDARY, 0x38BDF8);
    const uint32_t c_wrn = th_col(host, TR_WARNING, 0xFBBF24);

    if (rem_s > 0) {
        snprintf(buf, sizeof(buf), "定时 %02u:%02u",
                 static_cast<unsigned>(rem_s / 60u), static_cast<unsigned>(rem_s % 60u));
        lv_obj_set_style_text_color(s_lbl_idx, lv_color_hex(c_wrn), 0);
    } else if (!in_cat) {
        snprintf(buf, sizeof(buf), "%d / %d", sc + 1, kSoundscapeCount);
        lv_obj_set_style_text_color(s_lbl_idx, lv_color_hex(c_dim), 0);
    } else {
        snprintf(buf, sizeof(buf), "%04d / %d", cat + 1, PERCH_SPECIES_COUNT);
        lv_obj_set_style_text_color(s_lbl_idx, lv_color_hex(c_dim), 0);
    }
    host->pixel_label_set_text(s_lbl_idx, buf);

    const char *mode_txt = "暂停";
    uint32_t mode_col = c_dim;
    if (!paused) {
        if (is_amb) {
            if (amb_st == AMB_MIX) {
                mode_txt = (sc == 0) ? "风+鸟" : (sc == 1 ? "水+鸟" : "雨+鸟");
                mode_col = c_acc;
            } else {
                mode_txt = (sc == 0) ? "纯风声" : (sc == 1 ? "纯水声" : "纯雨声");
                mode_col = c_sec;
            }
        } else if (!in_cat) {
            mode_txt = "群鸟";
            mode_col = c_acc;
        } else if (perch_chorus_mode() == PERCH_MODE_SOLO) {
            mode_txt = "独奏";
            mode_col = c_wrn;
        } else {
            mode_txt = "合唱";
            mode_col = c_acc;
        }
    }
    host->pixel_label_set_text(s_lbl_mode, mode_txt);
    lv_obj_set_style_text_color(s_lbl_mode, lv_color_hex(mode_col), 0);

    if (is_amb) {
        auto bed = static_cast<perch_ambient_bed_t>(sc);
        host->pixel_label_set_text(s_lbl_zh, perch_ambient_name_zh(bed));
        host->pixel_label_set_text(s_lbl_en, perch_ambient_name_en(bed));
    } else {
        host->pixel_label_set_text(s_lbl_zh, perch_chorus_label_zh());
        host->pixel_label_set_text(s_lbl_en, perch_chorus_label_en());
    }

    uint32_t vol_until = s_vol_toast_until.load();
    uint32_t rem_ms = sleep_remaining_ms(t);
    if (vol_until != 0 && static_cast<int32_t>(vol_until - t) > 0) {
        snprintf(buf, sizeof(buf), "音量 %u%%", static_cast<unsigned>(s_vol_toast_pct.load()));
        host->pixel_label_set_text(s_lbl_now, buf);
    } else if (paused) {
        host->pixel_label_set_text(s_lbl_now, "已暂停 · 按确定打开菜单");
    } else if (rem_ms > 0 && rem_ms <= kSleepFadeMs) {
        snprintf(buf, sizeof(buf), "淡出关机中 %02us...", static_cast<unsigned>((rem_ms + 999u) / 1000u));
        host->pixel_label_set_text(s_lbl_now, buf);
    } else if (is_amb && amb_st == AMB_BED_ONLY) {
        host->pixel_label_set_text(s_lbl_now, "24kHz Opus 助眠自然音床");
    } else if (!in_cat) {
        int last_sp = perch_chorus_last_species();
        if (last_sp >= 0 && last_sp < PERCH_SPECIES_COUNT) {
            snprintf(buf, sizeof(buf), "正在鸣叫: %s", perch_species_name_zh(static_cast<uint16_t>(last_sp)));
            host->pixel_label_set_text(s_lbl_now, buf);
        } else {
            host->pixel_label_set_text(s_lbl_now, "自然声景播放中...");
        }
    } else {
        const perch_species_t *sp = &g_perch_species[cat];
        snprintf(buf, sizeof(buf), "%u 音节 · %u 鸣唱", sp->n_syllables, sp->n_songs);
        host->pixel_label_set_text(s_lbl_now, buf);
    }

    host->pixel_label_set_text(
        s_lbl_hint,
        in_cat ? "上下切鸟 · 长按音量 · 确定菜单(可回声景)"
               : "上下切4景 · 长按音量 · 确定菜单/定时");

    update_menu_locked();
    s_shown_last_species = perch_chorus_last_species();
    s_shown_paused = paused;
    s_shown_sleep_sec = rem_s;
}

void ui_timer_cb(lv_timer_t *) {
    const passport_plugin_host_t *host = passport_plugin_host();
    if (!s_screen || !host) return;
    if (host->screen_is_on && !host->screen_is_on()) return;

    uint32_t t = now_ms();
    bool paused = is_paused_now();
    uint32_t rem_s = sleep_remaining_ms(t) / 1000u;

    uint32_t vol_until = s_vol_toast_until.load();
    bool toast_expired = (vol_until != 0 && static_cast<int32_t>(t - vol_until) >= 0);
    if (toast_expired) s_vol_toast_until.store(0);

    bool tracks_last_bird = !s_in_catalog.load() &&
                            (s_soundscape_idx.load() == kSoundscapeAllBirds || s_amb_state.load() == AMB_MIX);
    if (s_ui_dirty.exchange(false) || toast_expired ||
        s_shown_paused != paused ||
        s_shown_sleep_sec != rem_s ||
        (tracks_last_bird && s_shown_last_species != perch_chorus_last_species())) {
        update_labels_locked();
    }

    if (s_menu_open.load()) return;

    uint8_t target[kMeterBars] = {};
    if (!paused) {
        uint8_t bed_lvl = is_ambient_active() ? s_bed_level.load() : 0u;
        if (bed_lvl > 4) {
            uint32_t step = t / 90u;
            for (int i = 0; i < kMeterBars; ++i) {
                uint32_t wave = ((step + static_cast<uint32_t>(i * 3)) % 8u);
                int tri = wave < 4u ? static_cast<int>(wave) : static_cast<int>(7u - wave);
                int v = (static_cast<int>(bed_lvl) * (5 + tri)) >> 4;
                if (v > 140) v = 140;
                target[i] = static_cast<uint8_t>(v);
            }
        }
        if (perch_chorus_enabled()) {
            perch_voice_info_t snap[PERCH_MAX_VOICES];
            int nv = perch_synth_snapshot(snap, PERCH_MAX_VOICES);
            for (int i = 0; i < nv; ++i) {
                int f = static_cast<int>(snap[i].f0_hz);
                int bin = (f - 400) * kMeterBars / 7200;
                if (bin < 0) bin = 0;
                if (bin >= kMeterBars) bin = kMeterBars - 1;
                uint8_t e = snap[i].env_q8;
                if (e > target[bin]) target[bin] = e;
                uint8_t side = static_cast<uint8_t>(e >> 1);
                if (bin > 0 && side > target[bin - 1]) target[bin - 1] = side;
                if (bin + 1 < kMeterBars && side > target[bin + 1]) target[bin + 1] = side;
            }
        }
    }

    constexpr int kMaxBarH = 52;
    for (int i = 0; i < kMeterBars; ++i) {
        uint8_t cur = s_bar_levels[i];
        cur = (target[i] > cur) ? target[i] : static_cast<uint8_t>((static_cast<uint16_t>(cur) * 195u) >> 8);
        s_bar_levels[i] = cur;
        int h = 4 + (static_cast<int>(cur) * (kMaxBarH - 4)) / 255;
        if (s_bars[i]) {
            lv_obj_set_height(s_bars[i], h);
            lv_obj_set_y(s_bars[i], kMaxBarH - h);
        }
    }
}

void build_ui_locked() {
    const passport_plugin_host_t *host = passport_plugin_host();
    if (!host) return;

    const uint32_t c_bg = th_col(host, TR_BG, 0x0B1410);
    const uint32_t c_grad = (host->theme_bg_grad) ? host->theme_bg_grad() : c_bg;
    const uint32_t c_surf = th_col(host, TR_SURFACE, 0x12221B);
    const uint32_t c_bdr = th_col(host, TR_BORDER, 0x224637);
    const uint32_t c_txt = th_col(host, TR_TEXT, 0xF8FAFC);
    const uint32_t c_dim = th_col(host, TR_TEXT_DIM, 0x94A3B8);
    const uint32_t c_acc = th_col(host, TR_ACCENT, 0x34D399);
    const uint32_t c_suc = th_col(host, TR_SUCCESS, 0x34D399);
    const uint32_t c_sec = th_col(host, TR_SECONDARY, 0x38BDF8);
    const uint32_t c_ter = th_col(host, TR_TERTIARY, 0xA78BFA);
    const uint32_t c_wrn = th_col(host, TR_WARNING, 0xFBBF24);

    s_screen = lv_obj_create(nullptr);
    lv_obj_set_style_bg_color(s_screen, lv_color_hex(c_bg), 0);
    if (c_grad != c_bg) {
        lv_obj_set_style_bg_grad_color(s_screen, lv_color_hex(c_grad), 0);
        lv_obj_set_style_bg_grad_dir(s_screen, LV_GRAD_DIR_VER, 0);
    }
    lv_obj_set_style_bg_opa(s_screen, LV_OPA_COVER, 0);
    lv_obj_remove_flag(s_screen, LV_OBJ_FLAG_SCROLLABLE);

    s_lbl_title = host->pixel_label(s_screen, "自然声景", host->font_16, c_acc);
    lv_obj_set_pos(s_lbl_title, 12, 10);

    s_lbl_idx = host->pixel_label(s_screen, "1 / 4", host->font_16, c_dim);
    lv_obj_align(s_lbl_idx, LV_ALIGN_TOP_RIGHT, -12, 10);

    lv_obj_t *line = lv_obj_create(s_screen);
    lv_obj_set_size(line, 216, 1);
    lv_obj_set_pos(line, 12, 34);
    lv_obj_set_style_bg_color(line, lv_color_hex(c_bdr), 0);
    lv_obj_set_style_bg_opa(line, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(line, 0, 0);
    lv_obj_set_style_pad_all(line, 0, 0);

    lv_obj_t *card = lv_obj_create(s_screen);
    lv_obj_set_size(card, 216, 124);
    lv_obj_set_pos(card, 12, 44);
    lv_obj_set_style_bg_color(card, lv_color_hex(c_surf), 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(card, lv_color_hex(c_acc), 0);
    lv_obj_set_style_border_width(card, 1, 0);
    lv_obj_set_style_radius(card, 8, 0);
    lv_obj_set_style_pad_all(card, 10, 0);
    lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);

    s_lbl_mode = host->pixel_label(card, "风+鸟", host->font_16, c_acc);
    lv_obj_align(s_lbl_mode, LV_ALIGN_TOP_RIGHT, 0, 0);

    const lv_font_t *f16 = perch_font(host);
    s_lbl_zh = host->pixel_label(card, "清晨森林", f16, c_txt);
    lv_obj_set_width(s_lbl_zh, 144);
    lv_label_set_long_mode(s_lbl_zh, LV_LABEL_LONG_DOT);
    lv_obj_set_pos(s_lbl_zh, 0, 4);

    s_lbl_en = host->pixel_label(card, "Forest Wind · Opus", f16, c_sec);
    lv_obj_set_width(s_lbl_en, 194);
    lv_label_set_long_mode(s_lbl_en, LV_LABEL_LONG_DOT);
    lv_obj_set_pos(s_lbl_en, 0, 38);

    s_lbl_now = host->pixel_label(card, "自然声景播放中...", f16, c_dim);
    lv_obj_set_width(s_lbl_now, 194);
    lv_label_set_long_mode(s_lbl_now, LV_LABEL_LONG_DOT);
    lv_obj_set_pos(s_lbl_now, 0, 74);

    lv_obj_t *viz = lv_obj_create(s_screen);
    lv_obj_set_size(viz, 216, 68);
    lv_obj_set_pos(viz, 12, 180);
    lv_obj_set_style_bg_color(viz, lv_color_hex(c_surf), 0);
    lv_obj_set_style_bg_opa(viz, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(viz, lv_color_hex(c_sec), 0);
    lv_obj_set_style_border_width(viz, 1, 0);
    lv_obj_set_style_radius(viz, 8, 0);
    lv_obj_set_style_pad_all(viz, 8, 0);
    lv_obj_remove_flag(viz, LV_OBJ_FLAG_SCROLLABLE);

    const uint32_t bar_colors[kMeterBars] = {
        c_suc, c_suc, c_acc, c_acc,
        c_sec, c_sec, c_sec, c_ter,
        c_ter, c_ter, c_wrn, c_wrn,
    };
    memset(s_bar_levels, 0, sizeof(s_bar_levels));
    for (int i = 0; i < kMeterBars; ++i) {
        lv_obj_t *bar = lv_obj_create(viz);
        lv_obj_set_size(bar, 11, 4);
        lv_obj_set_pos(bar, 4 + i * 16, 48);
        lv_obj_set_style_bg_color(bar, lv_color_hex(bar_colors[i]), 0);
        lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(bar, 0, 0);
        lv_obj_set_style_radius(bar, 3, 0);
        lv_obj_set_style_pad_all(bar, 0, 0);
        s_bars[i] = bar;
    }

    s_lbl_hint = host->pixel_label(s_screen, "", host->font_16, c_dim);
    lv_obj_set_width(s_lbl_hint, 216);
    lv_label_set_long_mode(s_lbl_hint, LV_LABEL_LONG_WRAP);
    lv_obj_set_pos(s_lbl_hint, 12, 260);

    // Overlay menu (hidden by default)
    s_menu_box = lv_obj_create(s_screen);
    lv_obj_set_size(s_menu_box, 216, 196);
    lv_obj_set_pos(s_menu_box, 12, 56);
    lv_obj_set_style_bg_color(s_menu_box, lv_color_hex(c_bg), 0);
    lv_obj_set_style_bg_opa(s_menu_box, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(s_menu_box, lv_color_hex(c_acc), 0);
    lv_obj_set_style_border_width(s_menu_box, 2, 0);
    lv_obj_set_style_radius(s_menu_box, 10, 0);
    lv_obj_set_style_pad_all(s_menu_box, 10, 0);
    lv_obj_remove_flag(s_menu_box, LV_OBJ_FLAG_SCROLLABLE);

    for (int i = 0; i < kMenuItems; ++i) {
        lv_obj_t *row = lv_obj_create(s_menu_box);
        lv_obj_set_size(row, 192, 38);
        lv_obj_set_pos(row, 0, i * 44);
        lv_obj_set_style_bg_color(row, lv_color_hex(c_surf), 0);
        lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(row, 1, 0);
        lv_obj_set_style_radius(row, 6, 0);
        lv_obj_set_style_pad_left(row, 10, 0);
        lv_obj_set_style_pad_top(row, 9, 0);
        lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
        s_menu_rows[i] = row;
        s_menu_labels[i] = host->pixel_label(row, "", host->font_16, c_dim);
    }
    lv_obj_add_flag(s_menu_box, LV_OBJ_FLAG_HIDDEN);

    update_labels_locked();
    lv_screen_load(s_screen);
    s_ui_timer = lv_timer_create(ui_timer_cb, 66, nullptr);
}

void audio_worker_task(void *) {
    int16_t bed_pcm[kAudioBlockSamples];
    int16_t bird_pcm[kAudioBlockSamples];
    int16_t mix_pcm[kAudioBlockSamples];
    bool codec_open = false;
    uint32_t paused_since = 0;
    bool state_dirty_nvs = false;
    uint32_t last_nvs_save = now_ms();

    auto open_codec = [&]() -> bool {
        if (codec_open) return true;
        if (bsp_audio_init_playback() != ESP_OK) {
            ESP_LOGW(TAG, "bsp_audio_init_playback failed");
            return false;
        }
        if (bsp_audio_set_format(PERCH_SAMPLE_RATE, 16, 1) != ESP_OK) {
            ESP_LOGW(TAG, "bsp_audio_set_format(24000) failed");
            bsp_audio_deinit();
            return false;
        }
        bsp_audio_set_volume(88);
        codec_open = true;
        return true;
    };

    auto close_codec = [&]() {
        if (!codec_open) return;
        bsp_audio_deinit();
        codec_open = false;
    };

    while (!s_stop_req.load()) {
        uint32_t t = now_ms();

        int vdelta = s_pending_vol_delta.exchange(0);
        if (vdelta != 0) {
            const passport_plugin_host_t *host = passport_plugin_host();
            int cur = (host && host->get_volume)
                          ? static_cast<int>(host->get_volume())
                          : static_cast<int>(bsp_audio_get_master_volume());
            int next = cur + vdelta;
            if (next < 0) next = 0;
            if (next > 100) next = 100;
            uint8_t pct = static_cast<uint8_t>(next);
            bsp_audio_set_master_volume(pct);
            if (codec_open) bsp_audio_set_volume(88);
            if (host && host->save_volume) host->save_volume(pct);
            s_vol_toast_pct.store(pct);
            s_vol_toast_until.store(t + 2000u);
            s_ui_dirty.store(true);
        }

        int delta = s_pending_nav_delta.exchange(0);
        if (delta != 0) {
            bool in_cat = s_in_catalog.load();
            int sc = s_soundscape_idx.load();
            int cat = s_catalog_idx.load();
            uint8_t amb_st = s_amb_state.load();
            if (amb_st == AMB_PAUSED) amb_st = AMB_MIX;
            if (in_cat) {
                apply_view(true, sc, cat + delta, amb_st, t);
            } else {
                apply_view(false, sc + delta, cat, amb_st, t);
            }
            paused_since = 0u;
            state_dirty_nvs = true;
        }

        if (s_pending_toggle_catalog.exchange(false)) {
            bool next_cat = !s_in_catalog.load();
            uint8_t amb_st = s_amb_state.load();
            if (amb_st == AMB_PAUSED) amb_st = AMB_MIX;
            apply_view(next_cat, s_soundscape_idx.load(), s_catalog_idx.load(), amb_st, t);
            paused_since = 0u;
            state_dirty_nvs = true;
        }

        if (s_pending_cycle_sleep.exchange(false)) {
            uint8_t next_p = static_cast<uint8_t>((s_sleep_preset.load() + 1u) % kSleepPresetCount);
            s_sleep_preset.store(next_p);
            if (next_p == 0) {
                s_sleep_end_ms.store(0);
            } else {
                uint32_t dur_ms = static_cast<uint32_t>(kSleepPresetsMin[next_p]) * 60000u;
                s_sleep_end_ms.store(t + dur_ms);
            }
            s_ui_dirty.store(true);
        }

        if (s_pending_cycle_mode.exchange(false)) {
            bool in_cat = s_in_catalog.load();
            int sc = s_soundscape_idx.load();
            if (!in_cat && sc < PERCH_BED_COUNT) {
                uint8_t next_st = static_cast<uint8_t>((s_amb_state.load() + 1u) % 3u);
                s_amb_state.store(next_st);
                perch_chorus_set_enabled(next_st == AMB_MIX, t);
                paused_since = (next_st == AMB_PAUSED) ? t : 0u;
                state_dirty_nvs = true;
            } else if (!in_cat) {
                bool next_on = !perch_chorus_enabled();
                perch_chorus_set_enabled(next_on, t);
                paused_since = next_on ? 0u : t;
            } else {
                if (!perch_chorus_enabled()) {
                    perch_chorus_set_mode(PERCH_MODE_CHORUS, t);
                    perch_chorus_set_enabled(true, t);
                    paused_since = 0u;
                } else if (perch_chorus_mode() == PERCH_MODE_CHORUS) {
                    perch_chorus_set_mode(PERCH_MODE_SOLO, t);
                    state_dirty_nvs = true;
                } else {
                    perch_chorus_set_enabled(false, t);
                    paused_since = t;
                }
            }
            s_ui_dirty.store(true);
        }

        // Check sleep timer expiration (runs even while screen is off)
        uint32_t sleep_end = s_sleep_end_ms.load();
        int32_t sleep_fade_q8 = 256;
        if (sleep_end != 0) {
            int32_t rem = static_cast<int32_t>(sleep_end - t);
            if (rem <= 0) {
                s_sleep_end_ms.store(0);
                s_sleep_preset.store(0);
                if (state_dirty_nvs) {
                    nvs_save_state(s_in_catalog.load(), s_soundscape_idx.load(), s_catalog_idx.load(),
                                   perch_chorus_mode(), s_amb_state.load());
                    state_dirty_nvs = false;
                }
                if (is_ambient_active()) s_amb_state.store(AMB_PAUSED);
                perch_chorus_set_enabled(false, t);
                perch_synth_panic();
                if (codec_open) {
                    // Flush one silent 20 ms frame before powering down PA/codec to avoid any click
                    memset(mix_pcm, 0, sizeof(mix_pcm));
                    bsp_audio_write(mix_pcm, sizeof(mix_pcm));
                }
                close_codec();
                paused_since = t;
                s_bed_level.store(0);
                s_ui_dirty.store(true);
                const passport_plugin_host_t *host = passport_plugin_host();
                if (host && host->power_off) {
                    ESP_LOGI(TAG, "Sleep timer expired; faded out and powering off");
                    host->power_off(nullptr);
                }
                ESP_LOGI(TAG, "Sleep timer expired; faded out and codec closed");
                continue;
            } else if (static_cast<uint32_t>(rem) < kSleepFadeMs) {
                // Quadratic (t^2) perceptual curve: smooth dB roll-off over the final 30s
                int32_t lin_q8 = static_cast<int32_t>((static_cast<uint32_t>(rem) * 256u) / kSleepFadeMs);
                sleep_fade_q8 = (lin_q8 * lin_q8) >> 8;
            }
        }

        if (state_dirty_nvs && (t - last_nvs_save >= 1500u)) {
            nvs_save_state(s_in_catalog.load(), s_soundscape_idx.load(), s_catalog_idx.load(),
                           perch_chorus_mode(), s_amb_state.load());
            state_dirty_nvs = false;
            last_nvs_save = t;
        }

        if (is_paused_now()) {
            s_bed_level.store(0);
            if (codec_open && paused_since != 0 && (t - paused_since >= kCodecIdleDeinitMs)) {
                close_codec();
            }
            vTaskDelay(pdMS_TO_TICKS(30));
            continue;
        }

        if (!open_codec()) {
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }

        const bool play_bed = is_ambient_active();
        const uint8_t amb_st = s_amb_state.load();
        const bool play_birds = !play_bed || (amb_st == AMB_MIX);
        const int bed_idx = s_soundscape_idx.load();

        if (play_bed) {
            perch_ambient_decode_frame(bed_pcm);
        } else {
            s_bed_level.store(0);
        }

        if (play_birds) {
            perch_chorus_tick(t);
            perch_synth_render(bird_pcm, kAudioBlockSamples);
        }

        int32_t bed_gain = play_bed ? (play_birds ? kBedMixGainQ8[bed_idx] : kBedSoloGainQ8[bed_idx]) : 0;
        int32_t bird_gain = 256;
        if (sleep_fade_q8 < 256) {
            bed_gain = (bed_gain * sleep_fade_q8) >> 8;
            bird_gain = (bird_gain * sleep_fade_q8) >> 8;
        }

        int32_t bed_peak = 0;
        for (int i = 0; i < kAudioBlockSamples; ++i) {
            int32_t m = 0;
            if (play_bed) {
                int32_t b = (static_cast<int32_t>(bed_pcm[i]) * bed_gain) >> 8;
                m += b;
                int32_t ab = b < 0 ? -b : b;
                if (ab > bed_peak) bed_peak = ab;
            }
            if (play_birds) {
                m += (static_cast<int32_t>(bird_pcm[i]) * bird_gain) >> 8;
            }
            mix_pcm[i] = sat16(m);
        }
        if (play_bed) {
            uint8_t lvl = static_cast<uint8_t>(bed_peak >> 7);
            uint8_t prev = s_bed_level.load();
            uint8_t dec = static_cast<uint8_t>((static_cast<uint16_t>(prev) * 220u) >> 8);
            s_bed_level.store(lvl > dec ? lvl : dec);
        }

        bsp_audio_write(mix_pcm, sizeof(mix_pcm));
    }

    if (state_dirty_nvs) {
        nvs_save_state(s_in_catalog.load(), s_soundscape_idx.load(), s_catalog_idx.load(),
                       perch_chorus_mode(), s_amb_state.load());
    }
    perch_synth_panic();
    perch_ambient_select(PERCH_BED_NONE);
    close_codec();
    s_running.store(false);
    s_worker = nullptr;
    vTaskDelete(nullptr);
}

void perch_start(void) {
    if (s_running.load()) return;

    if (!audio_workspace::acquire(audio_workspace::Owner::Plugin)) {
        ESP_LOGW(TAG, "audio_workspace busy");
        return;
    }

    if (!perch_ambient_init(audio_workspace::aux(), audio_workspace::kAuxBytes)) {
        ESP_LOGW(TAG, "perch_ambient_init failed");
    }

    perch_synth_init();
    uint32_t t = now_ms();
    perch_chorus_init(t, esp_random());

    bool saved_in_cat = false;
    int saved_sc = 0;
    int saved_cat = 0;
    perch_chorus_mode_t saved_mode = PERCH_MODE_CHORUS;
    uint8_t saved_amb = AMB_MIX;
    nvs_load_state(saved_in_cat, saved_sc, saved_cat, saved_mode, saved_amb);

    uint8_t intent_scene = 0;
    bool intent_birds = true;
    uint16_t intent_stop_min = 0;
    const passport_plugin_host_t *host = passport_plugin_host();
    if (host && host->take_soundscape_intent &&
        host->take_soundscape_intent(&intent_scene, &intent_birds, &intent_stop_min)) {
        saved_in_cat = false;
        saved_sc = (intent_scene < kSoundscapeCount) ? static_cast<int>(intent_scene) : 0;
        saved_amb = intent_birds ? AMB_MIX : AMB_BED_ONLY;
        ESP_LOGI(TAG, "Soundscape intent: scene=%d birds=%d stop=%u min",
                 saved_sc, intent_birds ? 1 : 0, static_cast<unsigned>(intent_stop_min));
    }

    apply_view(saved_in_cat, saved_sc, saved_cat, saved_amb, t);
    if (saved_in_cat) perch_chorus_set_mode(saved_mode, t);

    s_pending_nav_delta.store(0);
    s_pending_vol_delta.store(0);
    s_pending_cycle_mode.store(false);
    s_pending_toggle_catalog.store(false);
    s_pending_cycle_sleep.store(false);
    s_vol_toast_until.store(0);
    s_bed_level.store(0);
    if (intent_stop_min > 0) {
        uint8_t matched_preset = 0;
        for (int i = 1; i < kSleepPresetCount; ++i) {
            if (kSleepPresetsMin[i] == intent_stop_min) {
                matched_preset = static_cast<uint8_t>(i);
                break;
            }
        }
        s_sleep_preset.store(matched_preset);
        uint32_t end_ms = t + static_cast<uint32_t>(intent_stop_min) * 60000u;
        s_sleep_end_ms.store(end_ms == 0 ? 1u : end_ms);
    } else {
        s_sleep_preset.store(0);
        s_sleep_end_ms.store(0);
    }
    s_menu_open.store(false);
    s_menu_sel.store(0);
    s_stop_req.store(false);
    s_ui_dirty.store(true);

    if (bsp_lvgl_lock(200)) {
        build_ui_locked();
        bsp_lvgl_unlock();
    }

    static_assert(kTaskStackBytes <= audio_workspace::kRealtimeBytes);
    s_running.store(true);
    s_worker = xTaskCreateStatic(
        audio_worker_task,
        "perch_audio",
        kTaskStackBytes / sizeof(StackType_t),
        nullptr,
        5,
        reinterpret_cast<StackType_t *>(audio_workspace::storage),
        &s_task_tcb);
    if (!s_worker) {
        s_running.store(false);
        audio_workspace::release(audio_workspace::Owner::Plugin);
        ESP_LOGE(TAG, "failed to create perch_audio task");
    }
}

bool perch_prepare_stop(void) {
    s_stop_req.store(true);
    return true;
}

bool perch_on_back(void) {
    if (s_menu_open.exchange(false)) {
        s_ui_dirty.store(true);
        return true;  // Consume long-OK to close overlay menu
    }
    return false;     // Let Passport OS exit to launcher
}

void perch_stop(void) {
    s_stop_req.store(true);
    for (int i = 0; i < 60 && s_running.load(); ++i) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }

    if (bsp_lvgl_lock(200)) {
        if (s_ui_timer) {
            lv_timer_delete(s_ui_timer);
            s_ui_timer = nullptr;
        }
        s_screen = nullptr;
        s_lbl_title = s_lbl_idx = s_lbl_mode = s_lbl_zh = s_lbl_en = s_lbl_now = s_lbl_hint = nullptr;
        s_menu_box = nullptr;
        for (int i = 0; i < kMenuItems; ++i) {
            s_menu_rows[i] = nullptr;
            s_menu_labels[i] = nullptr;
        }
        for (int i = 0; i < kMeterBars; ++i) s_bars[i] = nullptr;
        bsp_lvgl_unlock();
    }

    audio_workspace::release(audio_workspace::Owner::Plugin);
}

void perch_on_key(uint8_t btn, uint8_t event, uint16_t) {
    constexpr uint8_t kEvtClick = 0;
    constexpr uint8_t kEvtLong = 3;

    if (s_menu_open.load()) {
        if (btn == BSP_BTN_UP && event == kEvtClick) {
            s_menu_sel.store((s_menu_sel.load() + kMenuItems - 1) % kMenuItems);
            s_ui_dirty.store(true);
        } else if (btn == BSP_BTN_DOWN && event == kEvtClick) {
            s_menu_sel.store((s_menu_sel.load() + 1) % kMenuItems);
            s_ui_dirty.store(true);
        } else if (btn == BSP_BTN_OK && event == kEvtClick) {
            int sel = s_menu_sel.load();
            if (sel == 0) {
                s_pending_cycle_mode.store(true);
            } else if (sel == 1) {
                s_pending_cycle_sleep.store(true);
            } else if (sel == 2) {
                s_pending_toggle_catalog.store(true);
                s_menu_open.store(false);
            } else {
                s_menu_open.store(false);
            }
            s_ui_dirty.store(true);
        }
        return;
    }

    if (btn == BSP_BTN_UP) {
        if (event == kEvtClick) {
            s_pending_nav_delta.fetch_sub(1);
        } else if (event == kEvtLong) {
            s_pending_vol_delta.fetch_add(10);
        }
    } else if (btn == BSP_BTN_DOWN) {
        if (event == kEvtClick) {
            s_pending_nav_delta.fetch_add(1);
        } else if (event == kEvtLong) {
            s_pending_vol_delta.fetch_sub(10);
        }
    } else if (btn == BSP_BTN_OK && event == kEvtClick) {
        s_menu_sel.store(0);
        s_menu_open.store(true);
        s_ui_dirty.store(true);
    }
}

constexpr const char *kPerchIconRows[PASSPORT_PLUGIN_ICON_ROWS] = {
    ".................",
    ".........###.....",
    "........#####....",
    ".......##.#.###..",
    ".......#######...",
    "......######.....",
    ".....########....",
    "....#########....",
    "...##########....",
    "..###########....",
    "....########.....",
    ".....######......",
    ".......#..#......",
    ".......#..#......",
    "......##.##......",
    ".................",
    ".................",
};

const passport_plugin_t kPerchPlugin = {
    .id = "perch",
    .name = "自然声景",
    .en_name = "PERCH",
    .desc = "助眠声景 · 2423 鸟鸣",
    .tag = "离线",
    .theme_color = 0x34D399,
    .icon_rows = kPerchIconRows,
    .caps = PASSPORT_PLUGIN_CAP_NONE,
    .heap_largest = 0,
    .heap_free = 0,
    .mcp_alias = "perch",
    .web_path = nullptr,
    .web_title = nullptr,
    .web_subtitle = nullptr,
    .init = nullptr,
    .start = perch_start,
    .stop = perch_stop,
    .on_key = perch_on_key,
    .prepare_stop = perch_prepare_stop,
    .on_back = perch_on_back,
    .register_http = nullptr,
    .http_busy = nullptr,
    .on_system_state = nullptr,
};

}  // namespace

extern "C" int passport_perch_plugin_register(int base_app_id) {
    return passport_plugin_register(&kPerchPlugin, base_app_id);
}

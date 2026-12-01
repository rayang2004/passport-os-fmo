#include "launcher/app_registry.h"
#include "passport_plugin.h"
#ifdef ESP_PLATFORM
#include "launcher/audio_focus.h"
#include "apps/radio/radio_player.h"
#endif
#include "launcher/timer_resume.h"
#include "bsp_memory.h"
#include "bsp_memory.h"
#include "lwip/sockets.h"
#include "launcher/launcher.h"
#include "launcher/wifi_setup.h"
#include "launcher/wake_gate.h"
#include "bsp_display.h"
#include "bsp_button.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_system.h"
#include "esp_attr.h"
#include "lvgl.h"
#include "ui_pixel.h"
#include "app_fonts.h"
#include "wifi_manager.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_pm.h"
#include "esp_heap_caps.h"
#include "boot_chime.h"
#include "ui_sfx.h"
#include "apps/reminders/reminder_service.h"
#include "apps/xiaozhi/app_xiaozhi.h"
#include <atomic>
#include <vector>

static const char *TAG = "app_registry";

// 外部 App 实例前向声明
extern const passport_app_t g_radio_app;
extern const passport_app_t g_podcast_app;
extern const passport_app_t g_audiobook_app;
extern const passport_app_t g_voice_app;
extern const passport_app_t g_xiaozhi_app;
extern const passport_app_t g_wifi_app;
extern const passport_app_t g_settings_app;
extern const passport_app_t g_home_app;
extern const passport_app_t g_game_app;
extern const passport_app_t g_tetris_app;
extern const passport_app_t g_stopwatch_app;
extern const passport_app_t g_sound_jump_app;
extern const passport_app_t g_muse_app;
extern const passport_app_t g_pomodoro_app;
extern const passport_app_t g_netease_app;
extern const passport_app_t g_reminders_app;
extern const passport_app_t g_lists_app;

namespace {

// 应用板块(Launcher 轮播)里展示的应用。
// 首页(APP_ID_HOME)**不在这里** —— 它是底座而非一张卡,改由
// app_registry_get_by_id() 单独寻址,这样 switch_to(APP_ID_HOME) 才不会找不到而黑屏。
// AI设备(AI设备/Codex 陪伴精灵)已于 2026-09-12 移除,见 docs/app-review-2026-09-12.md。
const passport_app_t *s_apps[] = {
    &g_xiaozhi_app,
    &g_radio_app,
    &g_netease_app,
#if !defined(CONFIG_PASSPORT_APP_PODCAST) || CONFIG_PASSPORT_APP_PODCAST
    &g_podcast_app,
#endif
#if !defined(CONFIG_PASSPORT_APP_AUDIOBOOK) || CONFIG_PASSPORT_APP_AUDIOBOOK
    &g_audiobook_app,
#endif
    &g_voice_app,
#if !defined(CONFIG_PASSPORT_APP_MUSE) || CONFIG_PASSPORT_APP_MUSE
    &g_muse_app,
#endif
    &g_pomodoro_app,
    &g_stopwatch_app,
    &g_reminders_app,
    &g_lists_app,
#if !defined(CONFIG_PASSPORT_APP_GAMES) || CONFIG_PASSPORT_APP_GAMES
    &g_tetris_app,
    &g_game_app,
    &g_sound_jump_app,
#endif
    &g_settings_app,   // 设置放最后(应用惯用收尾位置)
};

constexpr size_t kBuiltinAppCount = sizeof(s_apps) / sizeof(s_apps[0]);
passport_app_t s_plugin_wrappers[PASSPORT_MAX_PLUGINS]{};
const passport_app_t *s_active_apps[kBuiltinAppCount + PASSPORT_MAX_PLUGINS]{};
size_t s_app_count = 0;

void plugin_on_key_dispatch(passport_app_id_t id, uint8_t btn, app_btn_event_t event, uint16_t mv) {
    const passport_plugin_t *p = passport_plugin_find_by_app_id(id);
    if (p && p->on_key) p->on_key(btn, static_cast<uint8_t>(event), mv);
}
template <int Slot>
void plugin_on_key_slot(uint8_t btn, app_btn_event_t event, uint16_t mv) {
    plugin_on_key_dispatch(static_cast<passport_app_id_t>(APP_ID_PLUGIN_BASE + Slot), btn, event, mv);
}
using OnKeyFn = void (*)(uint8_t, app_btn_event_t, uint16_t);
constexpr OnKeyFn kPluginKeyTrampolines[PASSPORT_MAX_PLUGINS] = {
    plugin_on_key_slot<0>, plugin_on_key_slot<1>, plugin_on_key_slot<2>, plugin_on_key_slot<3>
};

void build_app_list() {
    s_app_count = 0;
    // Place built-in apps except Settings first, then registered plugins, then Settings last.
    for (size_t i = 0; i + 1 < kBuiltinAppCount; ++i) {
        s_active_apps[s_app_count++] = s_apps[i];
    }
    const size_t pcount = passport_plugin_count();
    for (size_t i = 0; i < pcount && i < PASSPORT_MAX_PLUGINS; ++i) {
        int app_id = -1;
        const passport_plugin_t *p = passport_plugin_at(i, &app_id);
        if (!p || app_id < APP_ID_PLUGIN_BASE || app_id >= APP_ID_PLUGIN_MAX) continue;
        const int slot = app_id - APP_ID_PLUGIN_BASE;
        passport_app_t &w = s_plugin_wrappers[slot];
        w.id = static_cast<passport_app_id_t>(app_id);
        w.name = p->name;
        w.en_name = p->en_name;
        w.desc = p->desc;
        w.tag = p->tag;
        w.theme_color = p->theme_color;
        w.init = p->init;
        w.start = p->start;
        w.stop = p->stop;
        w.on_key = kPluginKeyTrampolines[slot];
        w.prepare_stop = p->prepare_stop;
        w.on_back = p->on_back;
        s_active_apps[s_app_count++] = &w;
    }
    s_active_apps[s_app_count++] = s_apps[kBuiltinAppCount - 1]; // Settings last
}
bool feedback_allowed(passport_app_id_t id) {
#ifdef ESP_PLATFORM
    if (audio_focus::background_active()) return false;
#endif
    return id == APP_ID_HOME || id == APP_ID_LAUNCHER || id == APP_ID_SETTINGS ||
           id == APP_ID_WIFI || id == APP_ID_STOPWATCH || id == APP_ID_POMODORO || id == APP_ID_TETRIS || id == APP_ID_REMINDERS || id == APP_ID_LISTS;
}
std::atomic<passport_app_id_t> s_active_id{APP_ID_LAUNCHER};
wake_gate_t s_wake_gate{};
bool s_initialized[APP_ID_COUNT] = {};

// 2026-09-13:switch_to() 会被三个不同任务调用(input_task 按键/长按、
// main.cc 的串口命令任务、wifi_setup 的 connect_worker),而它内部是
// "stop 旧 App → start 新 App" 的多步序列 —— 并发执行会出现双 start、
// 双建任务、s_active_id 撕裂。这里用互斥量把整个切换串行化。
// 取锁用 3s 超时而不是死等:宁可丢一次切换,也不能把调用方永久挂住
// (参考 A2:C3 上任何无上界等待最终都会变成"按键没反应")。
SemaphoreHandle_t s_switch_mutex = nullptr;

struct SwitchGuard {
    bool owned = false;
    bool try_take(TickType_t wait = pdMS_TO_TICKS(3000)) {
        if (!s_switch_mutex) return false;
        owned = xSemaphoreTakeRecursive(s_switch_mutex, wait) == pdTRUE;
        return owned;
    }
    ~SwitchGuard() {
        if (owned && s_switch_mutex) xSemaphoreGiveRecursive(s_switch_mutex);
    }
};

// 按前台应用选择 Wi-Fi 省电档:流媒体/语音需要即时下行,保持 MIN modem sleep;
// 桌面/首页/设置等待机前台放宽到 MAX modem sleep(下行延迟可到 ~1s,对
// 天气/SNTP/上传服务无感),是待机电流的最大单项优化。
WifiPowerSaveLevel power_save_level_for(passport_app_id_t id) {
#ifdef ESP_PLATFORM
    if (audio_focus::breakin_active()) return WifiPowerSaveLevel::PERFORMANCE;
    if (audio_focus::background_active()) return WifiPowerSaveLevel::BALANCED;
#endif
    if (const passport_plugin_t *p = passport_plugin_find_by_app_id(id)) {
        if (p->realtime_wifi && p->realtime_wifi()) return WifiPowerSaveLevel::PERFORMANCE;
        return (p->caps & PASSPORT_PLUGIN_CAP_BALANCED_WIFI)
            ? WifiPowerSaveLevel::BALANCED : WifiPowerSaveLevel::LOW_POWER;
    }
    switch (id) {
        case APP_ID_RADIO:
        case APP_ID_PODCAST:
        case APP_ID_AUDIOBOOK:
        case APP_ID_NETEASE:
        case APP_ID_VOICE:
        case APP_ID_XIAOZHI:
        case APP_ID_MUSE:
            return WifiPowerSaveLevel::BALANCED;
        default:
            return WifiPowerSaveLevel::LOW_POWER;
    }
}

// 收音机/小智/Muse 的 TLS、解码与音频缓冲需要大块连续内存。C3 无 PSRAM,
// 这些应用退出后残留的小块(lwIP、Wi-Fi、启动器界面)会把堆切碎,再次进入时
// 总量够而最大连续块不够,表现为连接失败或运行中崩溃。碎片无法原地整理:
// 只有当前堆确实放不下目标应用,或上一次重型会话已出现过分配失败时,
// 才记下目标后软重启,开机直接进入该应用。
constexpr uint32_t kCleanLaunchMagic = 0x434c4e31; // "CLN1"
constexpr uint32_t kCleanTalkMagic = 0x54414c4b; // "TALK", same two RTC words
RTC_NOINIT_ATTR uint32_t s_clean_launch[2];
bool s_start_xiaozhi_conversation = false; // lifecycle mutex owns this intent

struct HeapNeed {
    size_t largest; // 单块连续需求加余量
    size_t free;    // 整个会话的总占用加余量
};
// rc.51 实测(堆追踪诊断版):收音机 MP3 解码器一次申请约 22.9 KiB,会话约占 34 KiB;
// 小智最大单块 12 KiB(任务栈);2026-11-07 实测(设备工具、提醒、清单后)会话峰值约 58 KiB,
// 会话内音乐搜索另有自身预检(24 KiB);Muse 工作任务栈 12 KiB 加 TLS 8 KiB。
HeapNeed heap_need(passport_app_id_t id) {
    if (const passport_plugin_t *p = passport_plugin_find_by_app_id(id)) {
        if (p->caps & PASSPORT_PLUGIN_CAP_HEAVY_HEAP) return {p->heap_largest, p->heap_free};
        return {0, 0};
    }
    switch (id) {
        case APP_ID_PODCAST:
        case APP_ID_AUDIOBOOK:
        case APP_ID_RADIO: return {24 * 1024, 48 * 1024};
        // Same MP3 decoder as Radio; logged-in requests add TLS only while it is closed.
        case APP_ID_NETEASE: return {24 * 1024, 48 * 1024};
        case APP_ID_XIAOZHI: return {16 * 1024, 64 * 1024};
        case APP_ID_MUSE: return {20 * 1024, 44 * 1024};
        default: return {0, 0};
    }
}

// 进入重型应用时记下分配失败计数;离开时若计数增加,说明该会话已在缺内存
// 状态下挣扎过,下一次进入重型应用直接换一个干净的堆。
unsigned s_failures_at_entry = 0;
bool s_heap_strained = false;
// 刚为某应用重启过:堆已是最干净的状态,即使仍不达标也不再重启,避免循环。
bool s_fresh_heap = false;

bool heavy_app(passport_app_id_t id) {
    if (const passport_plugin_t *p = passport_plugin_find_by_app_id(id)) {
        return (p->caps & PASSPORT_PLUGIN_CAP_HEAVY_HEAP) != 0;
    }
    return id == APP_ID_RADIO || id == APP_ID_PODCAST || id == APP_ID_AUDIOBOOK ||
           id == APP_ID_NETEASE || id == APP_ID_XIAOZHI || id == APP_ID_MUSE;
}

// 在旧应用 stop() 之后调用:此时测到的才是新应用可用的堆。
bool needs_clean_launch(passport_app_id_t id, size_t largest, size_t free) {
    if (!heavy_app(id)) return false;
    const HeapNeed need = heap_need(id);
    return s_heap_strained || largest < need.largest || free < need.free;
}

void show_clean_launch_notice(passport_app_id_t id);

[[noreturn]] void clean_launch(passport_app_id_t id) {
    const uint32_t magic = id == APP_ID_XIAOZHI && s_start_xiaozhi_conversation
        ? kCleanTalkMagic : kCleanLaunchMagic;
    s_clean_launch[0] = magic;
    s_clean_launch[1] = static_cast<uint32_t>(id) ^ magic;
    ESP_LOGW(TAG, "Restarting for a defragmented heap: target app=%d", (int)id);
    show_clean_launch_notice(id);
#ifdef ESP_PLATFORM
    timers_save_for_restart();
#endif
    esp_restart();
}

// 息屏与背光管理
std::atomic<bool> s_screen_on{true};
std::atomic<passport_app_id_t> s_pending_target{APP_ID_COUNT};
esp_pm_lock_handle_t s_display_awake_lock = nullptr;
std::atomic<int64_t> s_last_activity_us{0};
std::atomic<uint16_t> s_screen_timeout_seconds{60};
std::atomic<bool> s_breakin_holding{false};
std::atomic<bool> s_breakin_woke_screen{false};
std::atomic<int64_t> s_breakin_blank_at_us{0};
constexpr int64_t kBreakinPostHoldUs = 5000000LL;
#ifdef ESP_PLATFORM
uint8_t s_paused_media_ticks = 0;
bool s_media_wifi_lowered = false;
#endif

// 长按 OK 强制返回标志
bool s_ok_long_triggered = false;

// Keep the last image in the panel while releasing the old LVGL tree. This
// empty screen exists only to keep LVGL's active pointer valid; never draw it.
lv_obj_t *s_handoff_screen = nullptr;
std::atomic<bool> s_building_target{false};
uint32_t s_handoff_count = 0;
uint32_t s_handoff_flushes = 0;
uint32_t s_panel_flushes = 0;
// One-shot timing of the first visible frame after each switch (serial log).
std::atomic<int64_t> s_switch_started_us{0};
std::atomic<int> s_first_frame_stage{0}; // 0 idle, 1 waiting first flush, 2 waiting refresh end

void resume_target_refresh(lv_display_t *display) {
    if (!s_screen_on.load() || s_building_target.load() ||
        (s_handoff_screen && lv_screen_active() == s_handoff_screen)) return;
    if (auto *timer = lv_display_get_refr_timer(display)) {
        // A full invalidation may already be cached while the holder is active.
        // Re-invalidating then emits no REFR_REQUEST, so explicitly resume.
        lv_timer_resume(timer);
        lv_timer_ready(timer);
    }
}

void display_refresh_guard(lv_event_t *event) {
    auto *display = static_cast<lv_display_t *>(lv_event_get_target(event));
    const auto code = lv_event_get_code(event);
    if (code == LV_EVENT_REFR_REQUEST) {
        // LVGL's default REFR_REQUEST handler resumes this timer on every
        // invalidation. Pausing it once is insufficient; keep holding until a
        // real target is loaded, including targets built by another task.
        if (!s_screen_on.load() || s_building_target.load() ||
            (s_handoff_screen && lv_screen_active() == s_handoff_screen)) {
            if (auto *timer = lv_display_get_refr_timer(display)) lv_timer_pause(timer);
        }
    } else if (code == LV_EVENT_SCREEN_LOADED && !s_building_target.load() &&
               lv_screen_active() != s_handoff_screen) {
        // Async destinations can arrive after switch_to() has returned.
        resume_target_refresh(display);
    } else if (code == LV_EVENT_FLUSH_START) {
        ++s_panel_flushes;
        if (s_handoff_screen && lv_screen_active() == s_handoff_screen) {
            ++s_handoff_flushes;
            ESP_LOGE(TAG, "Unexpected empty handoff flush");
        } else if (s_first_frame_stage == 1) {
            s_first_frame_stage = 2;
            ESP_LOGI(TAG, "First target flush: +%lld ms",
                     (long long)((esp_timer_get_time() - s_switch_started_us) / 1000));
        }
    } else if (code == LV_EVENT_REFR_READY && s_first_frame_stage == 2) {
        s_first_frame_stage = 0;
        ESP_LOGI(TAG, "First target frame drawn: +%lld ms",
                 (long long)((esp_timer_get_time() - s_switch_started_us) / 1000));
    }
}

bool begin_screen_handoff() {
    if (!bsp_lvgl_lock(500)) return false;
    lv_obj_t *screen = lv_obj_create(nullptr);
    if (screen) {
        s_building_target = true;
        auto *old_handoff = s_handoff_screen;
        s_handoff_screen = screen;
        lv_obj_set_style_bg_color(screen, lv_color_hex(UI_BG), 0);
        lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, 0);
        lv_obj_remove_flag(screen, LV_OBJ_FLAG_SCROLLABLE);
        if (auto *timer = lv_display_get_refr_timer(nullptr)) lv_timer_pause(timer);
        lv_screen_load(screen);
        if (old_handoff) lv_obj_delete(old_handoff);
        ++s_handoff_count;
    }
    bsp_lvgl_unlock();
    return screen != nullptr;
}

void finish_screen_handoff() {
    // Arm here: an old-app frame can still be in flight right after handoff.
    s_first_frame_stage = 1;
    s_building_target = false;
    if (!bsp_lvgl_lock(500)) return;
    if (s_handoff_screen && lv_screen_active() != s_handoff_screen) {
        lv_obj_delete(s_handoff_screen);
        s_handoff_screen = nullptr;
        // Request a full target frame on the LVGL task, never render from the
        // input task or during the old application's slow network teardown.
        lv_obj_invalidate(lv_screen_active());
        resume_target_refresh(lv_display_get_default());
    } else {
        ESP_LOGI(TAG, "Keeping panel image until asynchronous target is loaded");
    }
    bsp_lvgl_unlock();
}

// Without this the panel freezes on the old app and then goes black, which
// reads as a crash. Draw one plain frame on the LVGL task and give the DMA
// flush time to land before the restart. The target is already recorded, so
// even a failure here still ends in the intended clean launch.
void show_clean_launch_notice(passport_app_id_t id) {
    if (!s_screen_on.load() || !bsp_lvgl_lock(500)) return;
    const passport_app_t *app = app_registry_get_by_id(id);
    s_building_target = false;
    lv_obj_t *screen = lv_obj_create(nullptr);
    if (screen) {
        lv_obj_set_style_bg_color(screen, lv_color_hex(UI_BG), 0);
        lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, 0);
        lv_obj_remove_flag(screen, LV_OBJ_FLAG_SCROLLABLE);
        char text[64];
        snprintf(text, sizeof(text), "正在整理内存\n马上打开 %s", app ? app->name : "应用");
        lv_obj_t *label = ui_pixel_label(screen, text, &buddy_font_16, UI_TEXT);
        lv_obj_set_width(label, 216);
        lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_line_space(label, 6, 0);
        lv_obj_align(label, LV_ALIGN_CENTER, 0, 0);
        lv_screen_load(screen);
        if (s_handoff_screen) { lv_obj_delete(s_handoff_screen); s_handoff_screen = nullptr; }
        if (auto *timer = lv_display_get_refr_timer(nullptr)) { lv_timer_resume(timer); lv_timer_ready(timer); }
    }
    bsp_lvgl_unlock();
    if (screen) vTaskDelay(pdMS_TO_TICKS(400));
}

} // namespace

void app_registry_init(void) {
#ifdef ESP_PLATFORM
    audio_focus::init();
#endif
    build_app_list();
    ESP_LOGI(TAG, "Initializing app registry with %u apps (%u plugins)...",
             (unsigned)s_app_count, (unsigned)passport_plugin_count());
    if (!s_switch_mutex) s_switch_mutex = xSemaphoreCreateRecursiveMutex();
    if (esp_pm_lock_create(ESP_PM_NO_LIGHT_SLEEP, 0, "display_on", &s_display_awake_lock) == ESP_OK)
        esp_pm_lock_acquire(s_display_awake_lock);
    bsp_lvgl_lock(-1);
    lv_display_add_event_cb(lv_display_get_default(), display_refresh_guard, LV_EVENT_REFR_REQUEST, nullptr);
    lv_display_add_event_cb(lv_display_get_default(), display_refresh_guard, LV_EVENT_FLUSH_START, nullptr);
    lv_display_add_event_cb(lv_display_get_default(), display_refresh_guard, LV_EVENT_SCREEN_LOADED, nullptr);
    lv_display_add_event_cb(lv_display_get_default(), display_refresh_guard, LV_EVENT_REFR_READY, nullptr);
    bsp_lvgl_unlock();
    s_last_activity_us.store(esp_timer_get_time(), std::memory_order_release);
    s_active_id = APP_ID_LAUNCHER;
    // 不在这里初始化/加载 Launcher 界面:开机直接由 main 走开机动画后进首页,
    // 提前加载会让应用页在开机时闪现一两帧。抽屉进入时 launcher_ui_show() 自建。
}

size_t app_registry_get_count(void) {
    if (!s_app_count) build_app_list();
    return s_app_count;
}

const passport_app_t *app_registry_get_by_index(size_t index) {
    if (!s_app_count) build_app_list();
    if (index >= s_app_count) return nullptr;
    return s_active_apps[index];
}

const passport_app_t *app_registry_get_by_id(passport_app_id_t id) {
    if (!s_app_count) build_app_list();
    // 首页不在 s_apps 轮播列表里,但仍必须能被 switch_to() 直接寻址。
    // 少了这个特判,切回首页会因为找不到 app 实例而停在过渡屏(黑屏)。
    if (id == APP_ID_HOME) return &g_home_app;
    if (id == APP_ID_WIFI) return &g_wifi_app; // hidden system setup, never a launcher card
    for (size_t i = 0; i < s_app_count; ++i) {
        if (s_active_apps[i] && s_active_apps[i]->id == id) {
            return s_active_apps[i];
        }
    }
    return nullptr;
}

passport_app_id_t app_registry_take_clean_launch(void) {
    const uint32_t magic = s_clean_launch[0];
    const auto id = static_cast<passport_app_id_t>(s_clean_launch[1] ^ magic);
    s_clean_launch[0] = s_clean_launch[1] = 0; // 一次性:目标应用崩溃时下次开机回首页
    if ((magic != kCleanLaunchMagic && magic != kCleanTalkMagic) ||
        esp_reset_reason() != ESP_RST_SW || !heavy_app(id) ||
        (magic == kCleanTalkMagic && id != APP_ID_XIAOZHI))
        return APP_ID_COUNT;
    s_start_xiaozhi_conversation = magic == kCleanTalkMagic;
    s_fresh_heap = true;
    return id;
}

passport_app_id_t app_registry_get_active(void) {
    return s_active_id;
}

bool app_registry_active_owns_long_ok(void) {
    const passport_plugin_t *p = passport_plugin_find_by_app_id(s_active_id.load());
    return p && (p->caps & PASSPORT_PLUGIN_CAP_OWNS_LONG_OK) != 0;
}

bool app_registry_switch_pending(void) {
    return s_pending_target.load() != APP_ID_COUNT || s_building_target.load();
}

void app_registry_switch_to(passport_app_id_t id) {
    // 串行化:见 s_switch_mutex 注释。取不到锁直接放弃本次切换并留日志,
    // 不做无上界等待。
    SwitchGuard guard;
    if (!guard.try_take()) {
        ESP_LOGE(TAG, "switch_to(%d): registry busy; switch dropped", (int)id);
        return;
    }

    // Another caller may have completed this same switch while we waited.
    // A request for the current app can arrive while it is already stopping
    // for a different destination. Honour that latest request by restarting it
    // after shutdown, rather than silently navigating to the abandoned target.
    if (s_active_id == id && s_pending_target == APP_ID_COUNT) return;

    if (id != APP_ID_WIFI && !wifi_setup_can_leave()) return;

    // Reject unknown destinations before touching the current screen.
    // 这个守卫在 2026-09-12 移除 AI设备 模块后加,防止残留 id 再次踩坑。
    const passport_app_t *next = app_registry_get_by_id(id);
    if (id != APP_ID_LAUNCHER && next == nullptr) {
        ESP_LOGE(TAG, "switch_to(%d): no app registered for this id; switch ignored", (int)id);
        return;
    }

    if (id != APP_ID_XIAOZHI) s_start_xiaozhi_conversation = false;
    const passport_app_t *current = app_registry_get_by_id(s_active_id);
    bool plugin_busy=false;
    for(size_t i=0;i<passport_plugin_count();++i){
        const auto *p=passport_plugin_at(i,nullptr);
        if(p&&p->http_busy&&p->http_busy()){plugin_busy=true;break;}
    }
#ifdef ESP_PLATFORM
    const bool focus_owns_leave = audio_focus::will_keep_background(s_active_id, id) ||
                                  audio_focus::will_suspend_for_exclusive(s_active_id, id);
#else
    const bool focus_owns_leave = false;
#endif
    if (plugin_busy || boot_chime_busy() || (!feedback_allowed(id) && !ui_sfx_prepare_stop()) ||
        (!focus_owns_leave && current && current->prepare_stop && !current->prepare_stop())) {
        if (s_pending_target.exchange(id) == APP_ID_COUNT)
            ESP_LOGI(TAG, "Deferring switch until current worker releases resources");
        return;
    }
    ESP_LOGI(TAG, "Switching app: %d -> %d", (int)s_active_id.load(), id);

    // Free old UI safely without replacing the physical panel image with a
    // loading/return page. The real destination supplies the next visible frame.
    const int64_t switch_started_us = esp_timer_get_time();
    s_switch_started_us = switch_started_us;
    if (!begin_screen_handoff()) {
        s_pending_target = id;
        ESP_LOGE(TAG, "Unable to prepare screen handoff; app switch cancelled safely");
        return;
    }
    s_pending_target = APP_ID_COUNT;

    // 1. 退出前一个 App 并清理资源（若音频应用切往轻量前台，则仅分离 UI 保持后台播放）
    if (s_active_id != APP_ID_LAUNCHER) {
        bool handled_by_focus = false;
#ifdef ESP_PLATFORM
        handled_by_focus = audio_focus::handle_leaving(s_active_id, id);
#endif
        if (!handled_by_focus) {
            const passport_app_t *prev = app_registry_get_by_id(s_active_id);
            if (prev && prev->stop) {
                ESP_LOGI(TAG, "Stopping app: %s", prev->name);
                prev->stop();
            }
        }
    } else {
        launcher_ui_hide();
    }

#ifdef ESP_PLATFORM
    audio_focus::prepare_entering(id);
#endif

    // Socket calls made by this long-lived caller lazily create a thread-local
    // semaphore. Once synchronous teardown has returned, no call is waiting on
    // it. Release it here so a tiny allocation cannot pin a session-sized hole.
    // Each background network task owns its own semaphore independently.
    lwip_socket_thread_cleanup();

    // 2. 打印当前可用空闲内存，确认清理效果
    uint32_t free_heap = esp_get_free_heap_size();
    ESP_LOGI(TAG, "Free heap after app stop: %u KB largest=%u minimum=%u",
             (unsigned)(free_heap / 1024),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
             (unsigned)esp_get_minimum_free_heap_size());

    if (heavy_app(s_active_id) && bsp_memory_failures() != s_failures_at_entry) {
        s_heap_strained = true;
    }
    const size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
#ifdef ESP_PLATFORM
    const bool reattaching = audio_focus::will_reattach(id);
#else
    const bool reattaching = false;
#endif
    if (!reattaching && !s_fresh_heap && needs_clean_launch(id, largest, free_heap)) clean_launch(id);
    s_fresh_heap = false;
    if (heavy_app(id) && !reattaching) s_failures_at_entry = bsp_memory_failures();

    bsp_memory_phase(next ? next->name : "launcher");
    s_active_id = id;
#ifdef ESP_PLATFORM
    s_paused_media_ticks = 0;
    s_media_wifi_lowered = false;
#endif
    // manager 未初始化时只记忆档位,StartStation 后自动生效(见 wifi_manager)
    WifiManager::GetInstance().SetPowerSaveLevel(power_save_level_for(id));

    // 3. 启动新目标（若返回正在后台播放的音频应用，则直接重新挂载 UI 无缝续听）
    if (id == APP_ID_LAUNCHER) {
        launcher_ui_show();
    } else if (next) {
        bool reattached = false;
#ifdef ESP_PLATFORM
        reattached = audio_focus::try_reattach(id);
#endif
        if (!reattached) {
            ESP_LOGI(TAG, "Starting app: %s", next->name);
            if (next->init && !s_initialized[id]) {
                next->init();
                s_initialized[id] = true;
            }
            if (next->start) next->start();
        }
    }
    if (id == APP_ID_XIAOZHI && s_start_xiaozhi_conversation) {
        s_start_xiaozhi_conversation = false;
        xiaozhi_app_request_conversation();
    }
    finish_screen_handoff();
#ifdef ESP_PLATFORM
    audio_focus::on_foreground_ready(id);
#endif
    lwip_socket_thread_cleanup();
    ESP_LOGI(TAG, "Target ready: app=%d elapsed_ms=%lld free=%u", id,
             (long long)((esp_timer_get_time() - switch_started_us) / 1000),
             (unsigned)esp_get_free_heap_size());
}

void app_registry_process_pending_switch(void) {
    SwitchGuard guard;
    if (!guard.try_take()) return;
    const auto target = s_pending_target.load();
    if (target != APP_ID_COUNT) app_registry_switch_to(target);
}

void app_registry_complete_setup(void) {
    SwitchGuard guard;
    if (!guard.try_take()) return;
    if (s_active_id == APP_ID_WIFI && s_pending_target == APP_ID_COUNT)
        app_registry_switch_to(APP_ID_HOME);
}

void app_registry_dispatch_key(uint8_t btn, app_btn_event_t event, uint16_t mv) {
    // Hold the same lifecycle lock as stop/start while calling app->on_key.
    // Recursive because a key handler may itself request an app switch.
    SwitchGuard guard;
    if (!guard.try_take()) return;
    int64_t now = esp_timer_get_time();
    ESP_LOGI(TAG, "Dispatch Key: btn=%d, evt=%d, mv=%u, cur_active=%d", btn, event, mv, (int)s_active_id.load());

    // DOUBLE is already resolved from two physical short presses. It may
    // include the waking press and must not be swallowed with its tail.
    const bool xiaozhi_shortcut = btn == BSP_BTN_OK && event == BTN_EVT_DOUBLE;
    if (xiaozhi_shortcut) s_wake_gate = {};
    if (wake_gate_consume(&s_wake_gate, event == BTN_EVT_PRESS)) return;

    // 1. 熄屏唤醒护栏：如果屏幕已休眠，第一按只点亮屏幕，不透传给业务
    if (!s_screen_on.load(std::memory_order_acquire)) {
        if (event == BTN_EVT_PRESS || event == BTN_EVT_CLICK || xiaozhi_shortcut) {
            // 先唤醒面板(SLPOUT+DISPON,内部含 120ms 稳定等待),再开背光,
            // 恢复 LVGL 刷新并补一次整屏重绘(睡眠期间的刷屏被面板丢弃过)。
            wake_gate_arm(&s_wake_gate);
            if (!bsp_lvgl_lock(500)) return;
            if (s_display_awake_lock) esp_pm_lock_acquire(s_display_awake_lock);
            bsp_display_power(true);
            bsp_display_backlight(100);
            s_screen_on.store(true, std::memory_order_release);
            s_breakin_woke_screen.store(false, std::memory_order_release);
            s_breakin_blank_at_us.store(0, std::memory_order_release);
            s_last_activity_us.store(now, std::memory_order_release);
#ifdef ESP_PLATFORM
            s_paused_media_ticks = 0;
            if (s_media_wifi_lowered) {
                s_media_wifi_lowered = false;
                WifiManager::GetInstance().SetPowerSaveLevel(power_save_level_for(s_active_id.load()));
            }
#endif
            {
                resume_target_refresh(lv_display_get_default());
                lv_obj_t *scr = lv_screen_active();
                if (scr) lv_obj_invalidate(scr);
                bsp_lvgl_unlock();
            }
            ESP_LOGI(TAG, "Screen woken up by key press");
            if (!xiaozhi_shortcut) return;
            s_wake_gate = {};
        }
    }

    s_breakin_woke_screen.store(false, std::memory_order_release);
    s_breakin_blank_at_us.store(0, std::memory_order_release);
    s_last_activity_us.store(now, std::memory_order_release);

    if (xiaozhi_shortcut) {
        s_ok_long_triggered = false;
        reminders::dismiss_for_navigation();
        // Already in Xiaozhi: request listening without toggling an active
        // conversation. A pending exit still goes through orderly teardown.
        if (s_active_id == APP_ID_XIAOZHI && s_pending_target == APP_ID_COUNT) {
            xiaozhi_app_request_conversation();
            return;
        }
        // Keep the request even while phone setup is committing data. The
        // input task retries through the same cooperative lifecycle gate.
        s_start_xiaozhi_conversation = true;
        s_pending_target = APP_ID_XIAOZHI;
        app_registry_switch_to(APP_ID_XIAOZHI);
        return;
    }

    if (reminders::intercept_key(btn,event)) return;
    const auto source = s_active_id.load();
    auto feedback = [&](ui_sfx_kind_t kind) {
        if (s_pending_target == APP_ID_COUNT && !boot_chime_busy() &&
            feedback_allowed(source) && feedback_allowed(s_active_id.load())) ui_sfx_play(kind);
    };

    // 2. 全局拦截:长按 OK = 整机统一的"返回",沿层级上移:
    //    子应用 → 应用板块 → 首页。首页已是顶层,长按无动作。
    //    Plugins with PASSPORT_PLUGIN_CAP_OWNS_LONG_OK (e.g., PTT) receive
    //    BTN_EVT_LONG / BTN_EVT_LONG_UP / BTN_EVT_RELEASE directly.
    const passport_plugin_t *active_plugin = passport_plugin_find_by_app_id(source);
    const bool owns_long_ok = active_plugin && (active_plugin->caps & PASSPORT_PLUGIN_CAP_OWNS_LONG_OK);
    if (btn == BSP_BTN_OK && event == BTN_EVT_LONG && !owns_long_ok) {
        const passport_app_t *app = app_registry_get_by_id(source);
        if (app && app->on_back) {
            s_ok_long_triggered = true;
            if (s_pending_target.load() != APP_ID_COUNT) return;
            if (app->on_back()) {
                feedback(UI_SFX_BACK);
                return;
            }
        }
        if (s_active_id == APP_ID_WIFI) {
            s_ok_long_triggered = true;
            if (wifi_setup_can_leave()) {
                feedback(UI_SFX_BACK);
                app_registry_switch_to(APP_ID_HOME);
            }
            return;
        }
        if (s_active_id == APP_ID_LAUNCHER) {
            ESP_LOGI(TAG, "Back: Launcher -> Home");
            s_ok_long_triggered = true;
            feedback(UI_SFX_BACK);
            app_registry_switch_to(APP_ID_HOME);
            return;
        }
        if (s_active_id != APP_ID_HOME) {
            ESP_LOGI(TAG, "Back: App -> Launcher");
            s_ok_long_triggered = true;
            feedback(UI_SFX_BACK);
            app_registry_switch_to(APP_ID_LAUNCHER);
            return;
        }
        // 首页是顶层:不拦不吞,首页 on_key 本身不消费长按 OK。
    }
    if (btn == BSP_BTN_OK && (event == BTN_EVT_RELEASE || event == BTN_EVT_LONG_UP)) {
        if (s_ok_long_triggered) {
            s_ok_long_triggered = false;
            return;
        }
    }

    // The old worker is already cancelling. Do not start another operation in
    // it while the input task waits for its cooperative shutdown.
    if (s_pending_target.load() != APP_ID_COUNT) return;

    const bool click = (btn == BSP_BTN_UP || btn == BSP_BTN_DOWN || btn == BSP_BTN_OK) && event == BTN_EVT_CLICK;
    const auto kind = btn == BSP_BTN_OK ? UI_SFX_CONFIRM : UI_SFX_NAV;
    // Home can defer navigation while its weather worker closes. Acknowledge
    // the gesture now; settings must first apply mute and the feedback toggle.
    if (click && source != APP_ID_SETTINGS) feedback(kind);
    if (source == APP_ID_HOME && event == BTN_EVT_LONG && btn != BSP_BTN_OK)
        feedback(UI_SFX_CONFIRM);

    // 3. 事件分发
    if (s_active_id == APP_ID_LAUNCHER) {
        launcher_ui_on_key(btn, event);
    } else {
        const passport_app_t *app = app_registry_get_by_id(s_active_id);
        if (app && app->on_key) {
            app->on_key(btn, event, mv);
        }
    }
    if (click && source == APP_ID_SETTINGS) feedback(kind);
}

void app_registry_tick(void) {
#ifdef ESP_PLATFORM
    audio_focus::tick();
#endif
    if (bsp_lvgl_lock(50)) {
        if (!s_building_target.load() && s_handoff_screen && lv_screen_active() != s_handoff_screen) {
            lv_obj_delete(s_handoff_screen);
            s_handoff_screen = nullptr;
            resume_target_refresh(lv_display_get_default());
        }
        bsp_lvgl_unlock();
    }

    const uint16_t timeout = s_screen_timeout_seconds.load(std::memory_order_acquire);
    if (!s_screen_on.load(std::memory_order_acquire)) {
#ifdef ESP_PLATFORM
        const passport_app_id_t fg = s_active_id.load(std::memory_order_acquire);
        const bool media_fg = (fg == APP_ID_RADIO || fg == APP_ID_PODCAST ||
                               fg == APP_ID_AUDIOBOOK || fg == APP_ID_NETEASE);
        if (media_fg && !audio_focus::background_active() && !audio_focus::breakin_active()) {
            const bool playing = (fg == APP_ID_NETEASE)
                ? audio_focus::is_app_playing(APP_ID_NETEASE)
                : radio_player_is_playing();
            if (!playing) {
                if (!s_media_wifi_lowered && ++s_paused_media_ticks >= 3) {
                    s_media_wifi_lowered = true;
                    ESP_LOGI(TAG, "Screen-off media app=%d paused; lowering Wi-Fi to LOW_POWER", (int)fg);
                    WifiManager::GetInstance().SetPowerSaveLevel(WifiPowerSaveLevel::LOW_POWER);
                }
            } else {
                s_paused_media_ticks = 0;
                if (s_media_wifi_lowered) {
                    s_media_wifi_lowered = false;
                    WifiManager::GetInstance().SetPowerSaveLevel(WifiPowerSaveLevel::BALANCED);
                }
            }
        }
#endif
        return;
    }
    if (!timeout || s_breakin_holding.load(std::memory_order_acquire)) return;

    const int64_t timeout_us = static_cast<int64_t>(timeout) * 1000000LL;
    const auto is_blank_due = [&](int64_t ts) -> bool {
        const int64_t blank_at = s_breakin_blank_at_us.load(std::memory_order_acquire);
        if (s_breakin_woke_screen.load(std::memory_order_acquire)) {
            return blank_at > 0 && ts >= blank_at;
        }
        const int64_t last = s_last_activity_us.load(std::memory_order_acquire);
        return (ts - last >= timeout_us) && (blank_at <= 0 || ts >= blank_at);
    };

    if (is_blank_due(esp_timer_get_time())) {
        // 持 LVGL 锁做息屏:与刷屏事务串行,避免 DISPOFF/SLPIN 插进 DMA 传输中间;
        // 睡眠期间顺手暂停 LVGL 刷新(往睡着的面板刷数据既费电又无意义)。
        if (bsp_lvgl_lock(200)) {
            if (s_breakin_holding.load(std::memory_order_acquire) || !is_blank_due(esp_timer_get_time())) {
                bsp_lvgl_unlock();
                return;
            }
            const bool quick_blank = s_breakin_woke_screen.exchange(false, std::memory_order_acq_rel);
            s_breakin_blank_at_us.store(0, std::memory_order_release);
            bsp_display_backlight(0);
            bsp_display_power(false); // DISPOFF+SLPIN 面板真睡眠,只关背光会有内容残影
            lv_timer_t *refr = lv_display_get_refr_timer(lv_display_get_default());
            if (refr) lv_timer_pause(refr);
            s_screen_on.store(false, std::memory_order_release);
            if (s_display_awake_lock) esp_pm_lock_release(s_display_awake_lock);
            bsp_lvgl_unlock();
            if (quick_blank) {
                ESP_LOGI(TAG, "Screen blanked 5s after voice break-in");
            } else {
                ESP_LOGI(TAG, "Screen blanked after %u seconds", (unsigned)timeout);
            }
        }
    }
}

void app_registry_keep_awake(void) {
    // 只续期不唤醒:屏幕已熄灭时刷新计时也无副作用(仍是熄灭态),
    // 下一次真正的按键依旧走"第一按仅唤醒"护栏。
    s_breakin_woke_screen.store(false, std::memory_order_release);
    s_breakin_blank_at_us.store(0, std::memory_order_release);
    s_last_activity_us.store(esp_timer_get_time(), std::memory_order_release);
}

bool app_registry_sound_notice(void) {
    if (reminders::alarm_active()) return false;
    SwitchGuard guard;
    // LVGL is already held: a blocking take would invert switch->LVGL order.
    if (!guard.try_take(0) || s_building_target.load() ||
        s_pending_target.load() != APP_ID_COUNT || boot_chime_busy() ||
        !feedback_allowed(s_active_id.load())) return false;
    if (esp_get_free_heap_size() < 12288 ||
        heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) < 6144) return false;
    return ui_sfx_alarm_tick();
}

bool app_registry_wake_for_notice(void) {
    // Caller owns the LVGL lock. Never expose a transition holder or start an
    // app from the system monitor's small stack just to display a reminder.
    if (s_building_target.load() || s_pending_target.load() != APP_ID_COUNT ||
        s_handoff_screen || !lv_screen_active()) return false;
    const bool breakin_notice = s_breakin_holding.load(std::memory_order_acquire);
    if (!s_screen_on.load(std::memory_order_acquire)) {
        if (s_display_awake_lock) esp_pm_lock_acquire(s_display_awake_lock);
        bsp_display_power(true);
        bsp_display_backlight(100);
        s_screen_on.store(true, std::memory_order_release);
        if (breakin_notice) {
            s_breakin_woke_screen.store(true, std::memory_order_release);
        }
#ifdef ESP_PLATFORM
        s_paused_media_ticks = 0;
        if (s_media_wifi_lowered) {
            s_media_wifi_lowered = false;
            WifiManager::GetInstance().SetPowerSaveLevel(power_save_level_for(s_active_id.load()));
        }
#endif
        resume_target_refresh(lv_display_get_default());
        lv_obj_invalidate(lv_screen_active());
        ESP_LOGI(TAG, "Screen woken for visual notice; foreground unchanged");
    }
    if (!breakin_notice) {
        s_breakin_woke_screen.store(false, std::memory_order_release);
        s_breakin_blank_at_us.store(0, std::memory_order_release);
        s_last_activity_us.store(esp_timer_get_time(), std::memory_order_release);
    }
    return true;
}

void app_registry_on_breakin_begin(void) {
    s_breakin_holding.store(true, std::memory_order_release);
    s_breakin_blank_at_us.store(0, std::memory_order_release);
}

void app_registry_on_breakin_end(void) {
    s_breakin_blank_at_us.store(esp_timer_get_time() + kBreakinPostHoldUs, std::memory_order_release);
    s_breakin_holding.store(false, std::memory_order_release);
}

void app_registry_set_screen_timeout(uint16_t seconds) {
    s_screen_timeout_seconds.store(seconds, std::memory_order_release);
    s_breakin_woke_screen.store(false, std::memory_order_release);
    s_breakin_blank_at_us.store(0, std::memory_order_release);
    s_last_activity_us.store(esp_timer_get_time(), std::memory_order_release);
}

uint16_t app_registry_get_screen_timeout(void) {
    return s_screen_timeout_seconds.load(std::memory_order_acquire);
}

bool app_registry_screen_is_on(void) { return s_screen_on.load(std::memory_order_acquire); }

bool app_registry_background_idle(void) {
    return !s_screen_on.load(std::memory_order_acquire) &&
           power_save_level_for(s_active_id.load()) == WifiPowerSaveLevel::LOW_POWER;
}

void app_registry_log_display_state(void) {
    if (!bsp_lvgl_lock(200)) return;
    ESP_LOGI(TAG, "Display: handoffs=%u placeholder_flushes=%u panel_flushes=%u waiting=%d",
        (unsigned)s_handoff_count, (unsigned)s_handoff_flushes, (unsigned)s_panel_flushes,
        s_handoff_screen && lv_screen_active() == s_handoff_screen);
    bsp_lvgl_unlock();
}

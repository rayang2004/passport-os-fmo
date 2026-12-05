// 首页(个人主页)应用。
//
// 小内存约束下的三条硬规矩(改动时请保持):
//   1. 头像索引静态存放；显示缓冲仅在首页分配，离开首页即释放;
//   2. 文件 IO(读头像)与网络 IO(拉天气)一律在**不持 LVGL 锁**时完成;
//   3. stop() 必须删屏,与 Launcher 的 launcher_ui_hide() 同理,C3 内部堆没有余量
//      同时容纳两个应用的界面。
//
// 2026-09-13 视觉精致化(全部为"对象拼画 + 低频动画",无 canvas/图片资源):
//   - 昼夜主题:任务里每小时核对,19 点~次日 6 点切夜景(ui_pixel 主题系统);
//   - 天气卡左侧画像素天气图标(晴/少云/阴/雾/雨/雪/雷),拉取中显示四点 spinner;
//   - 无头像空态换全机吉祥物(会眨眼的像素小电视),替代灰色剪影;
//   - 底部白字加墨色错位硬阴影,压在草地上也清晰。
//
// 2026-09-13 晚 · 首页版式重构(上中下三层,用户定稿):
//   顶部:像素块大时钟(5×7 字模拼块,真·像素粗体,直接画在天空上)+ 日期行;
//   中部:组合卡 = 左头像(橙框) + 右侧 天气图标/短语 + 城市 + 温度 + 湿度·风级一行
//        (原两张统计卡降维合并进这一行);
//   底部:名牌卡 = 姓名(20px 标题字) + 个性签名,浮在天空上,草地只留按键提示。
//
// 2026-09-13 深夜 · 绿磷光锁屏改版(参照用户提供的复古终端风参考图):
//   整页黑底 + 磷光绿单色,三列布局:
//   左卡(104×202):人像区(96×140,头像经亮度阈值转 A8 单色) + 姓名 + 签名;
//   右列(120 宽):点阵时钟卡(5×7 字模,每格画 4×4 光点) / 日期+城市+Wi-Fi 卡 /
//                天气卡(单色图标 + 温度 + 短语 + 分隔线 + 风向·风级);
//   底部:240×108 A8 艺术底图全宽出血(tools/gen_band_art.py 生成,内置两张,
//        长按上键切换),电池悬浮在底图右上,按键提示压在底图下缘黑条上。
//   美术显示走 LVGL A8 快速路径(alpha 蒙版 + image_recolor 纯色),已核对
//   lv_draw_sw_img.c:233 与 lv_draw_sw_blend_to_rgb565.c。
#include "apps/home/app_home.h"
#include "launcher/audio_focus.h"

#include "apps/home/band_art.h"
#include "apps/home/home_calendar.h"
#include "apps/home/home_clock.h"
#include "apps/home/home_profile.h"
#include "apps/home/home_upload.h"
#include "apps/home/home_weather.h"
#include "apps/voice/time_sync.h"
#include "launcher/app_registry.h"
#include "bsp_display.h"
#include "fonts/app_fonts.h"   // buddy_font_16:首页中文动态文本全靠它
#include "ui_pixel.h"
#include "ui/pixel_scene.h"
#include "wifi_manager.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lvgl.h"

extern "C" {
#include "bsp_battery.h"
}

#include <algorithm>
#include <ctime>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

namespace {

constexpr char kTag[] = "app_home";

// A8 artwork encodes highlights: keep a dark home scene even in the light theme.
#define kBg (ui_theme_color_on_dark(UI_COLOR_BG))
#define kPhos (ui_theme_color_on_dark(UI_COLOR_TEXT))
#define kPhosDim (ui_theme_color_on_dark(UI_COLOR_TEXT_DIM))
#define kPhosBorder (ui_theme_color_on_dark(UI_COLOR_BORDER))
#define kClock (UI_ACCENT)
#define kBand (UI_SECONDARY)
#define kTemperature (UI_TERTIARY)
#define kWeatherAccent (UI_SUCCESS)

// 兼容既有更新函数的语义色:磷光风格里"强调/在线"都是亮绿,弱化都是暗绿。
#define kText (kPhos)
#define kSub (kPhosDim)
#define kMuted (kPhosDim)
#define kAccent (kPhos)
#define kOnline (kPhos)
#define kOffline (kPhosDim)

// 版式栅格:所有元素都挂在这几个常量上,改一个边距整屏跟着走,不再散落硬编码。
constexpr int kMargin = 12;
constexpr int kContentW = 240 - kMargin * 2;  // 216
constexpr int kInfoLeft = 120; // Visible left edge of time, date and location pin.
constexpr int kClockSlotOffset[5] = {0, 26, 53, 60, 86};

constexpr int64_t kWeatherFirstDelayMs = 15000;
// 亮屏时天气每 15 分钟自动刷新(Open-Meteo 当前值本身按 15 分钟更新);
// 空气质量模型更新慢,保持 30 分钟,不增加 TLS 请求次数。
constexpr int64_t kWeatherPeriodMs = 900000;
constexpr int64_t kAirPeriodMs = 1800000;
// 失败(信号差/热点刚连上)后先 30 秒快速重试两次,仍失败再每 2 分钟一次,
// 避免亮屏的一分钟内一直显示"暂无",也不在断网时频繁握手。
constexpr int64_t kWeatherQuickRetryMs = 30000;
constexpr int kWeatherQuickRetries = 2;
constexpr int64_t kWeatherRetryMs = 120000;
// 超过 2 小时的天气在风级行改为显示"几小时前更新",户外断网时不把旧数据当实时。
constexpr int64_t kWeatherStaleSec = 7200;
constexpr int64_t kUploadTimeoutMs = 600000;

// Only the Home worker owns this state. Keep deadlines across app visits so a
// fresh sample does not cause another pair of TLS requests on every return.
struct WeatherSchedule {
    static constexpr unsigned Weather = 1, Air = 2, Both = Weather | Air;
    int64_t weather_due_ms = -1, air_due_ms = -1;
    int weather_failures = 0;
    char lat[HOME_COORD_MAX]{}, lon[HOME_COORD_MAX]{};

    unsigned due(int64_t now, int64_t entered, bool force, const home_profile_t &profile) const {
        if (!profile.lat[0] || !profile.lon[0]) return 0;
        if (force || (lat[0] && (std::strcmp(lat, profile.lat) || std::strcmp(lon, profile.lon)))) return Both;
        if (weather_due_ms < 0 && air_due_ms < 0) return now - entered >= kWeatherFirstDelayMs ? Both : 0;
        return (weather_due_ms <= now ? Weather : 0u) | (air_due_ms <= now ? Air : 0u);
    }

    void begin(unsigned requests, int64_t now, const home_profile_t &profile) {
        std::snprintf(lat, sizeof(lat), "%s", profile.lat);
        std::snprintf(lon, sizeof(lon), "%s", profile.lon);
        // An interrupted request stays due when the next Home worker starts.
        if (requests & Weather) weather_due_ms = now;
        if (requests & Air) air_due_ms = now;
    }

    void finish(unsigned request, int64_t now, esp_err_t result) {
        if (request == Air) {
            air_due_ms = now + kAirPeriodMs;
            return;
        }
        if (result == ESP_OK) {
            weather_failures = 0;
            weather_due_ms = now + kWeatherPeriodMs;
            return;
        }
        ++weather_failures;
        weather_due_ms = now + (weather_failures <= kWeatherQuickRetries
                                ? kWeatherQuickRetryMs : kWeatherRetryMs);
    }
};
WeatherSchedule s_weather_schedule;

std::atomic<bool> s_home_active{false};
// 界面存活开关:home_task 每轮持锁刷新前检查,stop() 删屏前置 false。
// 解决"stop 超时后任务仍活着却去写已删除 label"这一类的 use-after-free。
std::atomic<bool> s_ui_alive{false};
std::atomic<bool> s_force_weather{false};
int64_t s_manual_weather_ms = -30000;
TaskHandle_t s_task_handle = nullptr;
std::atomic<bool> s_worker_running{false};
uint8_t s_detail_mode = 0;

lv_obj_t *s_screen = nullptr;
lv_obj_t *s_lbl_date = nullptr;
lv_obj_t *s_wifi_bars[3] = {nullptr, nullptr, nullptr};
ui_pixel_battery_t s_batt = {nullptr, nullptr};
lv_obj_t *s_band_img = nullptr;        // 底部艺术底图

// ---- 首页左列:迷你月历 + 中国公共假期倒计时 ----
int s_today_year = 0;
int s_today_month = 0;
int s_today_day = 0;
bool s_today_valid = false;
lv_obj_t *s_lbl_cal_ym = nullptr;
lv_obj_t *s_lbl_hol_title = nullptr;
lv_obj_t *s_lbl_hol_days = nullptr;
lv_obj_t *s_lbl_hol_date = nullptr;

// ---- 全屏交互日历视图 (按上键呼出, 按需创建/关闭即释放) ----
bool s_cal_open = false;
int s_cal_view_year = 2026;
int s_cal_view_month = 12;
lv_obj_t *s_cal_overlay = nullptr;
lv_obj_t *s_cal_grid = nullptr;
lv_obj_t *s_cal_lbl_ym = nullptr;
lv_obj_t *s_cal_hol_lines[3] = {nullptr, nullptr, nullptr};

// ---- 像素点阵时钟:4 个数字槽 + 冒号槽(槽 2),5×7 字模,每格一个 4×4 光点 ----
lv_obj_t *s_clk_slots[5] = {nullptr, nullptr, nullptr, nullptr, nullptr};
lv_obj_t *s_clk_colon[2] = {nullptr, nullptr};   // 冒号两点,每秒呼吸
char s_clk_slot_char[5] = {0, 0, 0, 0, 0};       // 各槽当前字符,变化才重绘
bool s_clk_colon_on = false;

lv_obj_t *s_wicon_zone = nullptr;    // Weather glyph: 22×22, drawn without child objects.
lv_obj_t *s_lbl_city = nullptr;
lv_obj_t *s_lbl_wtext = nullptr;
lv_obj_t *s_lbl_temp = nullptr;
lv_obj_t *s_lbl_humidity = nullptr;  // 湿度 (网格第 1 行左)
lv_obj_t *s_lbl_wind = nullptr;      // 风向 (网格第 1 行右)
lv_obj_t *s_lbl_feels = nullptr;     // 体感 (网格第 2 行左)
lv_obj_t *s_lbl_stat = nullptr;      // 状态 (网格第 2 行右)
lv_obj_t *s_lbl_footer = nullptr;

// 底部艺术底图:0=城市夜景 1=山湖月色(均内置 flash);将来可扩展用户上传槽。
uint8_t s_band_index = 0;
lv_image_dsc_t s_band_dsc[2];

// Weather artwork is drawn in the existing zone; no retained blocks or bitmap.
uint16_t s_wicon_code = 0;
bool s_wicon_visible = false;
uint8_t s_spin_phase = 0;
bool s_wicon_spinning = false;
bool s_weather_fetching = false;

// Compact 3x5 pixel digits (bit 2 = left, bit 0 = right) for mini & full calendars.
constexpr uint8_t kTinyDigits[10][5] = {
    {7, 5, 5, 5, 7}, // 0
    {2, 6, 2, 2, 7}, // 1
    {7, 1, 7, 4, 7}, // 2
    {7, 1, 7, 1, 7}, // 3
    {5, 5, 7, 1, 1}, // 4
    {7, 4, 7, 1, 7}, // 5
    {7, 4, 7, 5, 7}, // 6
    {7, 1, 2, 2, 2}, // 7
    {7, 5, 7, 5, 7}, // 8
    {7, 5, 7, 1, 7}, // 9
};

void draw_tiny_num(pixel_scene::Ink &ink, int cx, int cy, int num, int scale, uint32_t color) {
    const int d0 = num / 10;
    const int d1 = num % 10;
    const int dw = 3 * scale;
    const int dh = 5 * scale;
    const int gap = scale;
    const int total_w = d0 ? (dw * 2 + gap) : dw;
    int x0 = cx - total_w / 2;
    const int y0 = cy - dh / 2;
    auto put_digit = [&](int d, int ox) {
        for (int r = 0; r < 5; ++r) {
            uint8_t bits = kTinyDigits[d][r];
            for (int c = 0; c < 3; ++c) {
                if (bits & (4 >> c)) ink.box(ox + c * scale, y0 + r * scale, scale, scale, color);
            }
        }
    };
    if (d0) {
        put_digit(d0, x0);
        put_digit(d1, x0 + dw + gap);
    } else {
        put_digit(d1, x0);
    }
}

void current_local_ymd(int &year, int &month, int &day, bool &valid) {
    valid = home_clock_valid();
    if (!valid) {
        year = 2026;
        month = 12;
        day = 0;
        return;
    }
    time_t now = std::time(nullptr) + time_sync_tz_offset_sec();
    struct tm tm_buf{};
    gmtime_r(&now, &tm_buf);
    year = tm_buf.tm_year + 1900;
    month = tm_buf.tm_mon + 1;
    day = tm_buf.tm_mday;
}

// ---- 天气像素图标:WMO 码 → 方块拼画,与整机"积木"图标语言同源 ----
void update_weather_labels(const home_profile_t *prof);  // 定义在本段之后

lv_obj_t *px_container(lv_obj_t *parent, int x, int y, int w, int h) {
    lv_obj_t *o = lv_obj_create(parent);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_pos(o, x, y);
    lv_obj_set_size(o, w, h);
    lv_obj_set_style_bg_opa(o, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(o, 0, 0);
    lv_obj_set_style_pad_all(o, 0, 0);
    return o;
}

lv_obj_t *px_block(lv_obj_t *parent, int x, int y, int w, int h, uint32_t color) {
    lv_obj_t *o = lv_obj_create(parent);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_pos(o, x, y);
    lv_obj_set_size(o, w, h);
    lv_obj_set_style_radius(o, 0, 0);
    lv_obj_set_style_border_width(o, 0, 0);
    lv_obj_set_style_pad_all(o, 0, 0);
    lv_obj_set_style_bg_color(o, lv_color_hex(color), 0);
    return o;
}

// Stepped contours share a one-pixel edge and two-pixel accents at native size.
void wicon_cloud(pixel_scene::Ink &ink, int x, int y) {
    const uint32_t edge = kPhos;
    ink.box(x + 8, y, 5, 1, edge);
    ink.box(x + 6, y + 1, 2, 2, edge);
    ink.box(x + 13, y + 1, 2, 2, edge);
    ink.box(x + 3, y + 3, 4, 1, edge);
    ink.box(x + 15, y + 3, 2, 1, edge);
    ink.box(x + 1, y + 4, 2, 1, edge);
    ink.box(x + 17, y + 4, 2, 1, edge);
    ink.box(x, y + 5, 1, 4, edge);
    ink.box(x + 19, y + 5, 1, 4, edge);
    ink.box(x + 1, y + 9, 2, 1, edge);
    ink.box(x + 17, y + 9, 2, 1, edge);
    ink.box(x + 3, y + 10, 14, 1, edge);
    ink.box(x + 4, y + 8, 12, 1, kPhosDim);
}

void draw_weather_icon_event(lv_event_t *event) {
    if (!s_wicon_visible) return;
    pixel_scene::Ink ink(event);
    if (s_wicon_spinning) {
        static constexpr int dots[4][2] = {{10, 3}, {16, 9}, {10, 15}, {4, 9}};
        for (int i = 0; i < 4; ++i)
            ink.box(dots[i][0], dots[i][1], 3, 3, i == s_spin_phase ? kPhos : kPhosDim);
        return;
    }
    const uint32_t sun = ui_theme_is_multicolor()
        ? ui_theme_color_on_dark(UI_COLOR_WARNING) : kPhos;
    const uint32_t water = ui_theme_is_multicolor()
        ? ui_theme_color_on_dark(UI_COLOR_SECONDARY) : kPhos;
    const uint16_t code = s_wicon_code;
    if (code == 0) {
        // Open solar disc with eight short, balanced rays.
        ink.box(8, 6, 6, 2, sun); ink.box(8, 14, 6, 2, sun);
        ink.box(6, 8, 2, 6, sun); ink.box(14, 8, 2, 6, sun);
        ink.box(10, 1, 2, 3, sun); ink.box(10, 18, 2, 3, sun);
        ink.box(1, 10, 3, 2, sun); ink.box(18, 10, 3, 2, sun);
        ink.box(3, 3, 2, 2, sun); ink.box(17, 3, 2, 2, sun);
        ink.box(3, 17, 2, 2, sun); ink.box(17, 17, 2, 2, sun);
        return;
    }
    if (code == 1 || code == 2) {
        // The sun peeks above the cloud; keep the foreground outline clear.
        ink.box(14, 3, 4, 1, sun); ink.box(13, 4, 1, 2, sun);
        ink.box(18, 4, 1, 3, sun); ink.box(16, 0, 1, 2, sun);
        ink.box(20, 2, 2, 1, sun); ink.box(20, 6, 2, 1, sun);
        wicon_cloud(ink, 1, 8);
        return;
    }
    const bool fog = code == 45 || code == 48;
    const bool rain = (code >= 51 && code <= 67) || (code >= 80 && code <= 82);
    const bool snow = (code >= 71 && code <= 77) || code == 85 || code == 86;
    const bool thunder = code >= 95;
    wicon_cloud(ink, 1, fog || rain || snow || thunder ? 2 : 5);
    if (fog) {
        ink.box(3, 16, 11, 1, kPhosDim); ink.box(16, 16, 3, 1, kPhosDim);
        ink.box(5, 19, 13, 1, kPhosDim);
    } else if (rain) {
        for (int x : {5, 11, 17}) {
            ink.box(x, 16, 1, 2, water); ink.box(x - 1, 18, 1, 2, water);
        }
    } else if (snow) {
        for (int x : {6, 15}) {
            ink.box(x, 16, 1, 5, water); ink.box(x - 2, 18, 5, 1, water);
        }
    } else if (thunder) {
        ink.box(11, 14, 3, 2, sun); ink.box(9, 16, 4, 2, sun);
        ink.box(11, 18, 2, 1, sun); ink.box(10, 19, 2, 2, sun);
    }
}

void wicon_clear(void) {
    s_wicon_visible = false;
    s_wicon_spinning = false;
    if (s_ui_alive.load() && s_wicon_zone) lv_obj_invalidate(s_wicon_zone);
}

void weather_icon_draw(uint16_t code) {
    s_wicon_code = code;
    s_wicon_visible = true;
    s_wicon_spinning = false;
    if (s_wicon_zone) lv_obj_invalidate(s_wicon_zone);
}

void weather_spinner_draw(void) {
    s_spin_phase = 0;
    s_wicon_visible = true;
    s_wicon_spinning = true;
    if (s_wicon_zone) lv_obj_invalidate(s_wicon_zone);
}

void weather_icon_spin_tick(void) {
    if (!s_wicon_spinning || !s_ui_alive.load() || !s_wicon_zone) return;
    s_spin_phase = (s_spin_phase + 1) & 3;
    lv_obj_invalidate(s_wicon_zone);
}

// 天气区整体刷新:文字行 + 左侧图标。调用方需已持 LVGL 锁。
void refresh_weather_ui(void) {
    if (!s_ui_alive.load() || s_screen == nullptr) return;
    home_profile_t prof;
    home_profile_get(&prof);
    update_weather_labels(&prof);
    if (prof.lat[0] == '\0') {
        wicon_clear();                       // 未设城市:只留文字提示
    } else if (s_weather_fetching) {
        weather_spinner_draw();
    } else {
        home_weather_t w;
        if (home_weather_get(&w) && w.valid) {
            weather_icon_draw(w.code);
        } else {
            wicon_clear();                   // 无数据:不画,文字会提示"获取中"
        }
    }
}

// ---- 点阵时钟 ----
// 5×7 字模(行位掩码,bit4=最左列),每个点亮格画一个 4×4 光点(格距 5),
// 呈现 LED 点阵质感,与磷光锁屏参考图一致。不依赖任何字体文件。
constexpr int kCell = 5;             // 格距 → 数字 25×35
constexpr int kDot = 4;              // 光点边长(留 1px 缝出点阵感)
constexpr int kDigitW = 5 * kCell;   // 25
constexpr int kClockH = 7 * kCell;   // 35
constexpr uint8_t kDashGlyphIdx = 10;
const uint8_t kDigitGlyphs[11][7] = {
    {0x1F, 0x11, 0x11, 0x11, 0x11, 0x11, 0x1F},  // 0
    {0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E},  // 1
    {0x1F, 0x01, 0x01, 0x1F, 0x10, 0x10, 0x1F},  // 2
    {0x1F, 0x01, 0x01, 0x0F, 0x01, 0x01, 0x1F},  // 3
    {0x11, 0x11, 0x11, 0x1F, 0x01, 0x01, 0x01},  // 4
    {0x1F, 0x10, 0x10, 0x1F, 0x01, 0x01, 0x1F},  // 5
    {0x1F, 0x10, 0x10, 0x1F, 0x11, 0x11, 0x1F},  // 6
    {0x1F, 0x01, 0x02, 0x04, 0x04, 0x04, 0x04},  // 7
    {0x1F, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x1F},  // 8
    {0x1F, 0x11, 0x11, 0x1F, 0x01, 0x01, 0x1F},  // 9
    {0x00, 0x00, 0x00, 0x0E, 0x00, 0x00, 0x00},  // '-' 占位
};

// Draw the same pixel glyph directly. A digit no longer owns 10-25 child
// objects, and a minute change no longer frees/reallocates their styles.
void draw_digit_event(lv_event_t *event) {
    auto *slot = static_cast<lv_obj_t *>(lv_event_get_target(event));
    const char c = *static_cast<const char *>(lv_event_get_user_data(event));
    lv_area_t origin;
    lv_obj_get_coords(slot, &origin);
    lv_draw_rect_dsc_t ink;
    lv_draw_rect_dsc_init(&ink);
    ink.bg_color = lv_color_hex(kClock);
    ink.bg_opa = LV_OPA_COVER;
    int idx = kDashGlyphIdx;
    if (c >= '0' && c <= '9') idx = c - '0';
    // The panel is refreshed in 12-row bands; only queue dots inside this band.
    lv_layer_t *layer = lv_event_get_layer(event);
    const lv_area_t clip = layer->_clip_area;
    for (int r = 0; r < 7; ++r) {
        const int y = origin.y1 + r * kCell;
        if (y > clip.y2) break;
        if (y + kDot - 1 < clip.y1) continue;
        for (int col = 0; col < 5; ++col) {
            if (kDigitGlyphs[idx][r] & (0x10 >> col)) {
                const int x = origin.x1 + col * kCell;
                const lv_area_t dot = {x, y, x + kDot - 1, y + kDot - 1};
                lv_draw_rect(layer, &ink, &dot);
            }
        }
    }
}

// 数字槽重绘 + 日期 + 冒号每秒呼吸(时钟区唯一的逐秒动作,只动 opa 不重排)
void update_clock_labels() {
    char hh[3] = "--";
    char mm[3] = "--";
    char date_buf[24];
    const bool valid = home_clock_valid();
    if (valid) {
        char time_buf[8];
        home_clock_format_time(time_buf, sizeof(time_buf));
        hh[0] = time_buf[0];
        hh[1] = time_buf[1];
        mm[0] = time_buf[3];
        mm[1] = time_buf[4];
        char ymd[16];
        char week[8];
        home_clock_format_date(ymd, sizeof(ymd));
        home_clock_format_weekday(week, sizeof(week));
        std::snprintf(date_buf, sizeof(date_buf), "%s %s", ymd, week);
    } else {
        // 未校时一律显示占位符。时间只能来自 SNTP 或 PC 校时,设备自己没有可信来源。
        std::snprintf(date_buf, sizeof(date_buf), "等待校时");
    }

    // The leading '1' and unsynchronized dash have one empty pixel column.
    // Shift the whole clock as a group so its visible ink starts at kInfoLeft,
    // retaining the existing spacing between digits and colon.
    const int clock_inset = (hh[0] == '1' || hh[0] == '-') ? kCell : 0;
    for (int i = 0; i < 5; ++i) {
        const int x = kInfoLeft + kClockSlotOffset[i] - clock_inset;
        if (s_clk_slots[i] && lv_obj_get_x(s_clk_slots[i]) != x)
            lv_obj_set_x(s_clk_slots[i], x);
    }
    const char digits[4] = {hh[0], hh[1], mm[0], mm[1]};
    const int slot_map[4] = {0, 1, 3, 4};   // 槽 2 是冒号
    for (int i = 0; i < 4; ++i) {
        const int slot = slot_map[i];
        if (s_clk_slots[slot] && s_clk_slot_char[slot] != digits[i]) {
            s_clk_slot_char[slot] = digits[i];
            lv_obj_invalidate(s_clk_slots[slot]);
        }
    }
    ui_pixel_label_set_text(s_lbl_date, date_buf);
    lv_font_glyph_dsc_t first_glyph{};
    const uint32_t first_codepoint = valid ? static_cast<uint8_t>(date_buf[0]) : 0x7b49; // 等
    const int date_inset = lv_font_get_glyph_dsc(&buddy_font_16, &first_glyph, first_codepoint, 0)
        ? first_glyph.ofs_x : 0;
    // The subset glyph for 等 also has one transparent column inside its box.
    lv_obj_set_x(s_lbl_date, kInfoLeft - date_inset - (valid ? 0 : 1));

    s_clk_colon_on = !s_clk_colon_on;
    for (lv_obj_t *dot : s_clk_colon) {
        if (dot) {
            lv_obj_set_style_opa(dot, s_clk_colon_on ? LV_OPA_COVER : LV_OPA_30, 0);
        }
    }
}

// 电量画成一个 24×12 的迷你电池:外框 + 按 SOC 伸缩的内条 + 右侧百分比数字。
// 比单纯的 "78%" 多占了两个对象,但一眼能读出剩余量,是值得的。
// 顶栏电池与 Wi-Fi 信号都用共享像素构件,与 Launcher/AI语音 顶栏一致。
void update_battery_label() {
    ui_pixel_battery_set_on_dark(&s_batt, bsp_battery_soc());

    const bool connected = WifiManager::GetInstance().IsConnected();
    int bars = 0;
    uint32_t color = kOffline;
    if (connected) {
        const int rssi = WifiManager::GetInstance().GetRssi();
        bars = rssi >= -60 ? 3 : (rssi >= -75 ? 2 : 1);
        color = kOnline;
    }
    ui_pixel_wifi_bars_set(s_wifi_bars, bars, color);
}

// 天气拆三段:城市(弱) / 天气短语(次) / 温度(强调色 + 20px 数字)。
// 温度用 montserrat 而不是中文字库,是因为 "24°" 这种字形的数字比中文点阵细腻得多。
void update_weather_labels(const home_profile_t *prof) {
    if (!s_ui_alive.load() || s_lbl_city == nullptr) return;
    char pm_line[32];
    home_air_quality_label(WifiManager::GetInstance().IsConnected(), pm_line, sizeof(pm_line));
    if (s_lbl_stat) lv_label_set_text(s_lbl_stat, pm_line);
    if (prof->lat[0] == '\0') {
        lv_label_set_text(s_lbl_city, "未设城市");
        lv_label_set_text(s_lbl_wtext, "");
        lv_label_set_text(s_lbl_temp, "--");
        if (s_lbl_humidity) lv_label_set_text(s_lbl_humidity, "湿度 --");
        if (s_lbl_feels) lv_label_set_text(s_lbl_feels, "体感 --");
        return;
    }
    home_weather_t w;
    const bool ok = home_weather_get(&w);
    lv_label_set_text(s_lbl_city, prof->city);
    if (ok && w.valid) {
        lv_label_set_text(s_lbl_wtext, home_weather_code_text(w.code));
        char t[12];
        std::snprintf(t, sizeof(t), "%d°", static_cast<int>(w.temp_c));
        lv_label_set_text(s_lbl_temp, t);

        char h[20];
        std::snprintf(h, sizeof(h), "湿度 %u%%", (unsigned)w.humidity);
        if (s_lbl_humidity) lv_label_set_text(s_lbl_humidity, h);

        int feels = static_cast<int>(w.temp_c);
        if (w.temp_c >= 25 && w.humidity > 60) {
            feels += (w.humidity - 60) / 12;
        } else if (w.temp_c < 15 && w.wind_kmh > 15) {
            feels -= (w.wind_kmh - 15) / 10;
        }
        char f[20];
        std::snprintf(f, sizeof(f), "体感 %d°", feels);
        if (s_lbl_feels) lv_label_set_text(s_lbl_feels, f);

    } else {
        lv_label_set_text(s_lbl_wtext, s_weather_fetching ? "更新" : "暂无");
        lv_label_set_text(s_lbl_temp, "--");
        if (s_lbl_humidity) lv_label_set_text(s_lbl_humidity, "湿度 --");
        if (s_lbl_feels) lv_label_set_text(s_lbl_feels, "体感 --");
    }
}

// 天气卡风级行:风向 + 蒲福风级 (例如:北风 3级)。
void update_wind_line() {
    if (!s_ui_alive.load() || s_lbl_wind == nullptr) return;
    if (s_lbl_stat) {
        char line[32];
        home_air_quality_label(WifiManager::GetInstance().IsConnected(), line, sizeof(line));
        ui_pixel_label_set_text(s_lbl_stat, line);
    }
    home_weather_t w;
    if (home_weather_get(&w) && w.valid) {
        char line[40];
        const int64_t now = static_cast<int64_t>(std::time(nullptr));
        const bool unknown_age = w.updated_at == 0 || !home_clock_valid();
        const bool stale = unknown_age
            ? !WifiManager::GetInstance().IsConnected()
            : now - static_cast<int64_t>(w.updated_at) >= kWeatherStaleSec;
        if (stale) {
            char age[24];
            home_weather_age_text(w.updated_at, unknown_age ? 0 : now, age, sizeof(age));
            if (unknown_age) std::snprintf(line, sizeof(line), "%s", age);
            else std::snprintf(line, sizeof(line), "%s更新", age);
        } else {
            std::snprintf(line, sizeof(line), "%s %d级",
                          home_weather_wind_dir_text(w.wind_dir),
                          home_weather_beaufort(w.wind_kmh));
        }
        ui_pixel_label_set_text(s_lbl_wind, line);
    } else {
        ui_pixel_label_set_text(s_lbl_wind, "风向 --");
    }
}

// 底部一行在"操作提示 / 上传提示 / 详情"之间轮换(下键切换),
// 上传模式优先级最高 —— 那时用户正盯着手机扫码,必须立刻看到 URL。
// 按键提示用暗色退后(与其他页面一致);IP/PM2.5/上传地址等信息行保持亮色。
void footer_set(const char *text, const lv_font_t *font, uint32_t color) {
    if (lv_obj_get_style_text_font(s_lbl_footer, LV_PART_MAIN) != font)
        lv_obj_set_style_text_font(s_lbl_footer, font, 0);
    ui_pixel_text_color(s_lbl_footer, color);
    ui_pixel_label_set_text(s_lbl_footer, text);

}

void update_footer_label() {
    if (home_upload_active()) {
        footer_set(home_upload_url(), &lv_font_montserrat_14, kPhos);
        return;
    }

    if (s_detail_mode == 1) {
        footer_set("长按上换图 · 长按下设置", &buddy_font_16, kPhosDim);
        return;
    }
    if (s_detail_mode == 2) {
        if (!WifiManager::GetInstance().IsConnected()) {
            footer_set("未连接无线网络", &buddy_font_16, kPhos);
            return;
        }
        home_weather_t w;
        const bool ok = home_weather_get(&w);
        const std::string ip = WifiManager::GetInstance().GetIpAddress();
        char line[48];
        char age[24] = "暂无天气";
        if (ok && w.valid) {
            home_weather_age_text(w.updated_at,
                                  home_clock_valid() ? static_cast<int64_t>(std::time(nullptr)) : 0,
                                  age, sizeof(age));
        }
        std::snprintf(line, sizeof(line), "%s · 确定刷新", age);
        footer_set(line, &buddy_font_16, kPhos);
        return;
    }
    if (s_detail_mode == 3) {
        home_air_quality_t air;
        if (WifiManager::GetInstance().IsConnected() && home_air_quality_get(&air)) {
            char line[48];
            std::snprintf(line, sizeof(line), "PM2.5 %u.%u ug/m3",
                          (unsigned)(air.pm25_x10 / 10), (unsigned)(air.pm25_x10 % 10));
            footer_set(line, &lv_font_montserrat_14, kPhos);
        } else {
            footer_set("PM2.5 暂无数据", &buddy_font_16, kPhos);
        }
        return;
    }
    if (s_detail_mode == 4) {
        footer_set("Open-Meteo/CAMS 估算", &buddy_font_16, kPhos);
        return;
    }
    footer_set("上日历 · 下详情 · 确定应用", &buddy_font_16, kPhosDim);
}

void apply_profile(const home_profile_t *prof) {
    (void)prof;
    refresh_weather_ui();
}

void update_calendar_and_holiday() {
    int y = 0, m = 0, d = 0;
    bool valid = false;
    current_local_ymd(y, m, d, valid);

    const bool date_changed = (y != s_today_year || m != s_today_month || d != s_today_day || valid != s_today_valid);
    if (!date_changed && s_lbl_cal_ym != nullptr) return;

    s_today_year = y;
    s_today_month = m;
    s_today_day = d;
    s_today_valid = valid;

    if (s_lbl_cal_ym) {
        char ym[24];
        if (valid) {
            std::snprintf(ym, sizeof(ym), "%04d.%02d", y, m);
        } else {
            std::snprintf(ym, sizeof(ym), "日历");
        }
        ui_pixel_label_set_text(s_lbl_cal_ym, ym);
    }

    if (s_lbl_hol_title && s_lbl_hol_days && s_lbl_hol_date) {
        home_holiday_countdown_t cd{};
        if (valid && home_cal_next_holiday(y, m, d, &cd) && cd.valid) {
            char line1[24], line2[24], line3[24];
            if (cd.active_now) {
                std::snprintf(line1, sizeof(line1), "%s假期", cd.holiday.name);
                std::snprintf(line2, sizeof(line2), "放假中");
                std::snprintf(line3, sizeof(line3), "%02u/%02u 共%u天",
                              (unsigned)cd.holiday.month, (unsigned)cd.holiday.day,
                              (unsigned)cd.holiday.duration);
            } else {
                std::snprintf(line1, sizeof(line1), "距%s", cd.holiday.name);
                std::snprintf(line2, sizeof(line2), "%ld 天", (long)cd.days_until);
                std::snprintf(line3, sizeof(line3), "%02u/%02u %u天",
                              (unsigned)cd.holiday.month, (unsigned)cd.holiday.day,
                              (unsigned)cd.holiday.duration);
            }
            ui_pixel_label_set_text(s_lbl_hol_title, line1);
            ui_pixel_label_set_text(s_lbl_hol_days, line2);
            ui_pixel_label_set_text(s_lbl_hol_date, line3);
        } else {
            ui_pixel_label_set_text(s_lbl_hol_title, "公共假期");
            ui_pixel_label_set_text(s_lbl_hol_days, "-- 天");
            ui_pixel_label_set_text(s_lbl_hol_date, "等待校时");
        }
    }

    if (s_screen) lv_obj_invalidate(s_screen);
}

lv_obj_t *make_label(lv_obj_t *parent, const lv_font_t *font, uint32_t color,
                     lv_text_align_t align) {
    lv_obj_t *label = lv_label_create(parent);
    lv_obj_set_style_text_font(label, font, 0);
    lv_obj_set_style_text_color(label, lv_color_hex(color), 0);
    lv_obj_set_style_text_align(label, align, 0);
    return label;
}

// Home cards + compact left-column mini-calendar drawn without retained child objects.
void draw_passport_details(lv_event_t *event) {
    pixel_scene::Ink ink(event);
    const ui_theme_t theme = ui_theme_get();
    const uint32_t surface = ui_theme_color(UI_COLOR_SURFACE);
    const uint32_t acc = ui_theme_color(UI_COLOR_ACCENT);
    const uint32_t sec = ui_theme_color(UI_COLOR_SECONDARY);
    const uint32_t ter = ui_theme_color(UI_COLOR_TERTIARY);
    const uint32_t suc = ui_theme_color(UI_COLOR_SUCCESS);
    const uint32_t wrn = ui_theme_color(UI_COLOR_WARNING);

    // Subtle Cyber Tokyo background grid (full area down to footer)
    if (theme == UI_THEME_NEON) {
        for (int gx = 20; gx < 240; gx += 20) ink.box(gx, 26, 1, 265, 0x0E162B);
        for (int gy = 40; gy < 292; gy += 20) ink.box(0, gy, 240, 1, 0x0E162B);
    }

    int rad = 6;
    int bw = 1;
    uint32_t b_cal = kPhosBorder, b_hol = kPhosBorder, b_clk = kPhosBorder, b_wx = kPhosBorder;
    if (theme == UI_THEME_NEON) {
        rad = 6; bw = 1;
        b_cal = acc; b_hol = sec; b_clk = acc; b_wx = sec;
    } else if (theme == UI_THEME_STUDIO) {
        rad = 6; bw = 1;
    } else if (theme == UI_THEME_AURORA) {
        rad = 8; bw = 1;
    } else if (theme == UI_THEME_ARCADE) {
        rad = 0; bw = 2;
        b_cal = acc; b_hol = wrn; b_clk = sec; b_wx = suc;
    }

    // Left column (x=4..110): Mini Calendar (top) + Holiday Countdown (bottom)
    ink.rbox(4, 30, 106, 144, surface, rad, b_cal, bw);
    ink.rbox(4, 180, 106, 106, surface, rad, b_hol, bw);
    // Right column (x=114..236): Clock/Date/City (top) + Weather (bottom)
    ink.rbox(114, 30, 122, 110, surface, rad, b_clk, bw);
    ink.rbox(114, 146, 122, 140, surface, rad, b_wx, bw);

    // Theme-specific luminous top highlight rims / technical corner accents
    if (theme == UI_THEME_AURORA) {
        ink.box(14, 30, 86, 1, acc);
        ink.box(14, 180, 86, 1, wrn);
        ink.box(124, 30, 102, 1, sec);
        ink.box(124, 146, 102, 1, ter);
    } else if (theme == UI_THEME_NEON) {
        ink.box(10, 30, 24, 2, acc);
        ink.box(206, 30, 24, 2, sec);
        ink.box(206, 146, 24, 2, acc);
    } else if (theme == UI_THEME_STUDIO) {
        ink.box(10, 30, 14, 2, acc);
        ink.box(120, 30, 14, 2, acc);
        ink.box(120, 146, 14, 2, suc);
    }

    // Mini calendar header underline + weekday tick dots (Mon..Sun)
    ink.box(10, 54, 94, 1, kPhosBorder);
    for (int col = 0; col < 7; ++col) {
        const uint32_t wcol = (col >= 5) ? kBand : kPhosDim;
        ink.box(12 + col * 13 + 3, 60, 5, 2, wcol);
    }

    // Mini 7x6 monthly calendar grid (x=11..102, y=68..164, spacious 16px rows)
    const int cyear = s_today_valid ? s_today_year : 2026;
    const int cmonth = s_today_valid ? s_today_month : 12;
    const int cday = s_today_valid ? s_today_day : 0;
    const int first_w = home_cal_weekday_mon0(cyear, cmonth, 1);
    const int dim = home_cal_days_in_month(cyear, cmonth);
    for (int d = 1; d <= dim; ++d) {
        const int idx = first_w + (d - 1);
        const int row = idx / 7;
        const int col = idx % 7;
        if (row >= 6) break;
        const int cell_x = 11 + col * 13;
        const int cell_y = 69 + row * 16;
        const bool is_today = (d == cday);
        const home_cal_day_kind_t kind = home_cal_day_kind(cyear, cmonth, d, nullptr);
        const uint32_t hol_col = (theme == UI_THEME_NEON || theme == UI_THEME_AURORA || theme == UI_THEME_ARCADE) ? wrn : acc;
        const uint32_t work_col = sec;
        if (is_today) {
            ink.rbox(cell_x, cell_y, 12, 13, kClock, rad > 0 ? 3 : 0);
            draw_tiny_num(ink, cell_x + 6, cell_y + 6, d, 1, kBg);
        } else if (kind == HOME_CAL_DAY_HOLIDAY) {
            ink.box(cell_x + 2, cell_y + 12, 8, 1, hol_col);
            draw_tiny_num(ink, cell_x + 6, cell_y + 6, d, 1, hol_col);
        } else if (kind == HOME_CAL_DAY_WORKDAY) {
            ink.box(cell_x + 10, cell_y, 2, 2, work_col);
            draw_tiny_num(ink, cell_x + 6, cell_y + 6, d, 1, work_col);
        } else {
            uint32_t col_txt = (col >= 5) ? kWeatherAccent : kPhosDim;
            draw_tiny_num(ink, cell_x + 6, cell_y + 6, d, 1, col_txt);
        }
    }

    // Holiday countdown accent strip + glowing days pill inside bottom-left card
    const uint32_t strip_col = (theme == UI_THEME_NEON || theme == UI_THEME_ARCADE) ? wrn : kBand;
    ink.rbox(11, 190, 4, 16, strip_col, rad > 0 ? 2 : 0);
    const uint32_t pill_bg = ui_theme_color(UI_COLOR_SURFACE_ALT);
    const uint32_t pill_bdr = (theme == UI_THEME_NEON || theme == UI_THEME_ARCADE) ? wrn : acc;
    ink.rbox(11, 214, 92, 28, pill_bg, rad > 0 ? 6 : 0, pill_bdr, 1);
    if (theme == UI_THEME_ARCADE) {
        ink.box(11, 276, 92, 3, kPhosBorder);
        ink.box(11, 276, 58, 3, wrn);
    } else if (theme == UI_THEME_STUDIO) {
        ink.box(11, 276, 92, 2, kPhosBorder);
        ink.box(11, 276, 46, 2, acc);
    }

    // 9x12 outlined map pin for city name (aligned to kInfoLeft)
    const uint32_t pin = sec;
    ink.box(kInfoLeft + 2, 115, 5, 1, pin);
    ink.box(kInfoLeft + 1, 116, 1, 1, pin); ink.box(kInfoLeft + 7, 116, 1, 1, pin);
    ink.box(kInfoLeft + 0, 117, 1, 4, pin); ink.box(kInfoLeft + 8, 117, 1, 4, pin);
    ink.box(kInfoLeft + 3, 118, 3, 2, kPhosDim);
    ink.box(kInfoLeft + 1, 121, 1, 1, pin); ink.box(kInfoLeft + 7, 121, 1, 1, pin);
    ink.box(kInfoLeft + 2, 122, 1, 1, pin); ink.box(kInfoLeft + 6, 122, 1, 1, pin);
    ink.box(kInfoLeft + 3, 123, 1, 1, pin); ink.box(kInfoLeft + 5, 123, 1, 1, pin);
    ink.box(kInfoLeft + 4, 124, 1, 3, pin);
    // Weather card internal divider
    ink.box(121, 188, 108, 1, kPhosBorder);
}

void create_ui() {
    s_screen = lv_obj_create(nullptr);
    lv_obj_set_style_pad_all(s_screen, 0, 0);
    lv_obj_clear_flag(s_screen, LV_OBJ_FLAG_SCROLLABLE);
    ui_pixel_background(s_screen);

    // ---- 状态栏 (y0..24):Wi-Fi 信号 + 电池,回到最顶部 ----
    ui_pixel_top_bar(s_screen);
    ui_pixel_wifi_bars_create(s_screen, UI_STATUS_WIFI_X, 18, s_wifi_bars);
    s_batt = ui_pixel_battery_create(s_screen, UI_STATUS_BATTERY_X, 6, kPhos, &lv_font_montserrat_14);

    lv_obj_t *passport = ui_pixel_label(s_screen, "PASSPORT", &lv_font_montserrat_14, kPhosDim);
    lv_obj_set_pos(passport, 42, 4);

    lv_obj_add_event_cb(s_screen, draw_passport_details, LV_EVENT_DRAW_MAIN, nullptr);

    // ---- 左侧区:迷你月历标题 + 中国公共假期倒计时 (占满 y30..286) ----
    s_lbl_cal_ym = make_label(s_screen, &lv_font_montserrat_14, kPhos, LV_TEXT_ALIGN_CENTER);
    lv_obj_set_size(s_lbl_cal_ym, 96, 16);
    lv_obj_set_pos(s_lbl_cal_ym, 9, 36);
    lv_label_set_text(s_lbl_cal_ym, "2026.12");

    s_lbl_hol_title = make_label(s_screen, &buddy_font_16, kBand, LV_TEXT_ALIGN_LEFT);
    lv_obj_set_size(s_lbl_hol_title, 84, 20);
    lv_label_set_long_mode(s_lbl_hol_title, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_pos(s_lbl_hol_title, 20, 188);
    lv_label_set_text(s_lbl_hol_title, "公共假期");

    s_lbl_hol_days = make_label(s_screen, &buddy_font_16, kClock, LV_TEXT_ALIGN_CENTER);
    lv_obj_set_size(s_lbl_hol_days, 88, 22);
    lv_label_set_long_mode(s_lbl_hol_days, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_pos(s_lbl_hol_days, 13, 219);
    lv_label_set_text(s_lbl_hol_days, "-- 天");

    s_lbl_hol_date = make_label(s_screen, &buddy_font_16, kPhosDim, LV_TEXT_ALIGN_CENTER);
    lv_obj_set_size(s_lbl_hol_date, 90, 20);
    lv_label_set_long_mode(s_lbl_hol_date, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_pos(s_lbl_hol_date, 12, 250);
    lv_label_set_text(s_lbl_hol_date, "等待校时");

    // Clock sits comfortably inside the top-right card (y=42..77)
    for (int i = 0; i < 5; ++i) {
        s_clk_slots[i] = px_container(s_screen, kInfoLeft + kClockSlotOffset[i], 42,
                                      i == 2 ? 4 : kDigitW, kClockH);
        if (i != 2) lv_obj_add_event_cb(s_clk_slots[i], draw_digit_event,
                                       LV_EVENT_DRAW_MAIN, &s_clk_slot_char[i]);
    }
    s_clk_colon[0] = px_block(s_clk_slots[2], 0, 7, 4, 4, kClock);
    s_clk_colon[1] = px_block(s_clk_slots[2], 0, 21, 4, 4, kClock);

    // Date and city inside top-right card
    s_lbl_date = make_label(s_screen, &buddy_font_16, kPhos, LV_TEXT_ALIGN_LEFT);
    lv_obj_set_width(s_lbl_date, 110);
    lv_obj_set_pos(s_lbl_date, kInfoLeft, 87);

    s_lbl_city = make_label(s_screen, &buddy_font_16, kPhosDim, LV_TEXT_ALIGN_LEFT);
    lv_obj_set_pos(s_lbl_city, kInfoLeft + 13, 112);
    lv_obj_set_size(s_lbl_city, 96, 20);
    lv_label_set_long_mode(s_lbl_city, LV_LABEL_LONG_MODE_DOTS);

    // ---- 右下环境气象区 (x114..236, y146..286, 宽松边距不压线) ----
    s_wicon_zone = px_container(s_screen, 122, 158, 22, 22);
    lv_obj_add_event_cb(s_wicon_zone, draw_weather_icon_event, LV_EVENT_DRAW_MAIN, nullptr);
    s_lbl_temp = make_label(s_screen, &lv_font_montserrat_20, kTemperature, LV_TEXT_ALIGN_LEFT);
    lv_obj_set_pos(s_lbl_temp, 148, 157);
    lv_obj_set_size(s_lbl_temp, 42, 24);
    lv_label_set_long_mode(s_lbl_temp, LV_LABEL_LONG_MODE_CLIP);

    s_lbl_wtext = make_label(s_screen, &buddy_font_16, kWeatherAccent, LV_TEXT_ALIGN_LEFT);
    lv_obj_set_pos(s_lbl_wtext, 190, 160);
    lv_obj_set_size(s_lbl_wtext, 44, 20);
    lv_obj_set_style_text_letter_space(s_lbl_wtext, 0, 0);
    lv_label_set_long_mode(s_lbl_wtext, LV_LABEL_LONG_MODE_DOTS);

    s_lbl_humidity = make_label(s_screen, &buddy_font_16, kPhosDim, LV_TEXT_ALIGN_LEFT);
    lv_obj_set_pos(s_lbl_humidity, 122, 198);
    lv_obj_set_size(s_lbl_humidity, 108, 20);
    lv_label_set_long_mode(s_lbl_humidity, LV_LABEL_LONG_MODE_DOTS);

    s_lbl_wind = make_label(s_screen, &buddy_font_16, kPhosDim, LV_TEXT_ALIGN_LEFT);
    lv_obj_set_pos(s_lbl_wind, 122, 224);
    lv_obj_set_size(s_lbl_wind, 108, 20);
    lv_label_set_long_mode(s_lbl_wind, LV_LABEL_LONG_MODE_DOTS);

    s_lbl_stat = make_label(s_screen, &buddy_font_16, kPhosDim, LV_TEXT_ALIGN_LEFT);
    lv_obj_set_pos(s_lbl_stat, 122, 250);
    lv_obj_set_size(s_lbl_stat, 108, 20);
    lv_label_set_long_mode(s_lbl_stat, LV_LABEL_LONG_MODE_DOTS);

    s_lbl_feels = nullptr;

    lv_label_set_text(s_lbl_temp, "--");
    lv_label_set_text(s_lbl_wtext, "");
    lv_label_set_text(s_lbl_humidity, "湿度 --");
    lv_label_set_text(s_lbl_stat, "PM2.5 --");
    ui_pixel_label_set_text(s_lbl_wind, "风向 --");

    // 底部城市剪影已移除，让四张信息卡片拥有完整舒展空间
    s_band_img = nullptr;

    // ---- 按键提示:底黑条 + 1px 细分隔线 + 提拉 6px 安全边距 ----
    px_block(s_screen, 0, 292, 240, 1, kPhosBorder);
    lv_obj_t *strip = px_block(s_screen, 0, 293, 240, 27, kBg);
    lv_obj_set_style_bg_opa(strip, LV_OPA_COVER, 0);
    s_lbl_footer = make_label(s_screen, &buddy_font_16, kPhosDim, LV_TEXT_ALIGN_CENTER);
    lv_obj_set_width(s_lbl_footer, kContentW);
    lv_obj_align(s_lbl_footer, LV_ALIGN_BOTTOM_MID, 0, -6);
    lv_label_set_long_mode(s_lbl_footer, LV_LABEL_LONG_MODE_DOTS);
    lv_label_set_text(s_lbl_footer, "上日历 · 下详情 · 确定应用");
}

// ---- 全屏交互日历视图 (按上键呼出, 替代原名片展示) ----
void draw_full_calendar_grid(lv_event_t *event) {
    pixel_scene::Ink ink(event);
    const uint32_t surface = ui_theme_color_on_dark(UI_COLOR_SURFACE);
    ink.rbox(0, 0, 224, 166, surface, 8, kPhosBorder, 1);

    // Subtle separator below weekday row
    ink.box(6, 22, 212, 1, kPhosBorder);

    const int first_w = home_cal_weekday_mon0(s_cal_view_year, s_cal_view_month, 1);
    const int dim = home_cal_days_in_month(s_cal_view_year, s_cal_view_month);
    for (int d = 1; d <= dim; ++d) {
        const int idx = first_w + (d - 1);
        const int row = idx / 7;
        const int col = idx % 7;
        if (row >= 6) break;
        const int cx = 18 + col * 31;
        const int cy = 36 + row * 22;
        const bool is_today = s_today_valid &&
                              s_cal_view_year == s_today_year &&
                              s_cal_view_month == s_today_month &&
                              d == s_today_day;
        const home_cal_day_kind_t kind = home_cal_day_kind(s_cal_view_year, s_cal_view_month, d, nullptr);
        const uint32_t work_col = ui_theme_is_multicolor() ? 0xF87171u : kClock;
        if (is_today) {
            ink.rbox(cx - 12, cy - 9, 24, 18, kClock, 4);
            draw_tiny_num(ink, cx, cy, d, 2, kBg);
        } else if (kind == HOME_CAL_DAY_HOLIDAY) {
            ink.rbox(cx - 12, cy - 9, 24, 18, kBg, 4, kBand, 1);
            draw_tiny_num(ink, cx, cy, d, 2, kBand);
        } else if (kind == HOME_CAL_DAY_WORKDAY) {
            ink.rbox(cx - 12, cy - 9, 24, 18, kBg, 4, work_col, 1);
            ink.box(cx + 8, cy - 8, 3, 3, work_col);
            draw_tiny_num(ink, cx, cy, d, 2, work_col);
        } else {
            const uint32_t col_txt = (col >= 5) ? kWeatherAccent : kPhos;
            draw_tiny_num(ink, cx, cy, d, 2, col_txt);
        }
    }
}

void refresh_calendar_overlay() {
    if (!s_cal_overlay) return;
    char ym[32];
    std::snprintf(ym, sizeof(ym), "%04d年%02d月", s_cal_view_year, s_cal_view_month);
    if (s_cal_lbl_ym) ui_pixel_label_set_text(s_cal_lbl_ym, ym);

    home_holiday_countdown_t upcoming[3]{};
    const int ref_y = s_today_valid ? s_today_year : s_cal_view_year;
    const int ref_m = s_today_valid ? s_today_month : s_cal_view_month;
    const int ref_d = s_today_valid ? s_today_day : 1;
    const int n = home_cal_upcoming_holidays(ref_y, ref_m, ref_d, upcoming, 3);
    for (int i = 0; i < 3; ++i) {
        if (!s_cal_hol_lines[i]) continue;
        if (i < n && upcoming[i].valid) {
            char line[48];
            const home_holiday_t &h = upcoming[i].holiday;
            if (upcoming[i].active_now) {
                std::snprintf(line, sizeof(line), "%s %02u/%02u · 放假中(%u天)",
                              h.name, (unsigned)h.month, (unsigned)h.day, (unsigned)h.duration);
            } else {
                std::snprintf(line, sizeof(line), "%s %02u/%02u · 还有%ld天",
                              h.name, (unsigned)h.month, (unsigned)h.day, (long)upcoming[i].days_until);
            }
            ui_pixel_label_set_text(s_cal_hol_lines[i], line);
        } else {
            ui_pixel_label_set_text(s_cal_hol_lines[i], "");
        }
    }
    if (s_cal_grid) lv_obj_invalidate(s_cal_grid);
}

void open_calendar_view() {
    if (!s_screen || s_cal_open) return;
    s_cal_view_year = s_today_valid ? s_today_year : 2026;
    s_cal_view_month = s_today_valid ? s_today_month : 12;
    s_cal_open = true;

    s_cal_overlay = px_container(s_screen, 0, 0, 240, 320);
    lv_obj_set_style_bg_color(s_cal_overlay, lv_color_hex(kBg), 0);
    lv_obj_set_style_bg_opa(s_cal_overlay, LV_OPA_COVER, 0);

    s_cal_lbl_ym = make_label(s_cal_overlay, &buddy_font_16, kClock, LV_TEXT_ALIGN_LEFT);
    lv_obj_set_pos(s_cal_lbl_ym, 12, 8);
    lv_obj_set_size(s_cal_lbl_ym, 120, 20);

    lv_obj_t *tag = make_label(s_cal_overlay, &buddy_font_16, kBand, LV_TEXT_ALIGN_RIGHT);
    lv_obj_set_pos(tag, 132, 8);
    lv_obj_set_size(tag, 96, 20);
    lv_label_set_text(tag, "休/班 假期");

    s_cal_grid = px_container(s_cal_overlay, 8, 32, 224, 166);
    lv_obj_add_event_cb(s_cal_grid, draw_full_calendar_grid, LV_EVENT_DRAW_MAIN, nullptr);

    static const char *const kWeekLabels[7] = {"一", "二", "三", "四", "五", "六", "日"};
    for (int col = 0; col < 7; ++col) {
        lv_obj_t *wl = make_label(s_cal_grid, &buddy_font_16, col >= 5 ? kBand : kPhosDim, LV_TEXT_ALIGN_CENTER);
        lv_obj_set_size(wl, 28, 18);
        lv_obj_set_pos(wl, 4 + col * 31, 3);
        lv_label_set_text(wl, kWeekLabels[col]);
    }

    lv_obj_t *hcard = px_container(s_cal_overlay, 8, 204, 224, 82);
    lv_obj_set_style_bg_color(hcard, lv_color_hex(ui_theme_color_on_dark(UI_COLOR_SURFACE)), 0);
    lv_obj_set_style_bg_opa(hcard, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(hcard, lv_color_hex(kPhosBorder), 0);
    lv_obj_set_style_border_width(hcard, 1, 0);
    lv_obj_set_style_radius(hcard, 6, 0);

    for (int i = 0; i < 3; ++i) {
        s_cal_hol_lines[i] = make_label(hcard, &buddy_font_16, i == 0 ? kBand : kPhos, LV_TEXT_ALIGN_LEFT);
        lv_obj_set_size(s_cal_hol_lines[i], 208, 22);
        lv_obj_set_pos(s_cal_hol_lines[i], 8, 8 + i * 24);
        lv_label_set_long_mode(s_cal_hol_lines[i], LV_LABEL_LONG_MODE_DOTS);
    }

    px_block(s_cal_overlay, 0, 292, 240, 1, kPhosBorder);
    lv_obj_t *foot = make_label(s_cal_overlay, &buddy_font_16, kPhosDim, LV_TEXT_ALIGN_CENTER);
    lv_obj_set_width(foot, kContentW);
    lv_obj_align(foot, LV_ALIGN_BOTTOM_MID, 0, -6);
    lv_label_set_text(foot, "上/下切月 · 确定返回首页");

    refresh_calendar_overlay();
}

void close_calendar_view() {
    if (!s_cal_open) return;
    s_cal_open = false;
    if (s_cal_overlay) {
        lv_obj_delete(s_cal_overlay);
        s_cal_overlay = nullptr;
    }
    s_cal_grid = nullptr;
    s_cal_lbl_ym = nullptr;
    for (lv_obj_t *&l : s_cal_hol_lines) l = nullptr;
    if (s_screen) lv_obj_invalidate(s_screen);
}

// 长按上键:循环切换底部艺术底图(城市夜景 → 山湖月色;将来加入用户上传槽)。
void band_art_next(void) {
    s_band_index = (s_band_index + 1) % 2;
    if (s_band_img) {
        lv_image_set_src(s_band_img, &s_band_dsc[s_band_index]);
    }
}

void home_task(void *arg) {
    (void)arg;
    const int64_t start_ms = esp_timer_get_time() / 1000;
    int64_t upload_started_ms = 0;
    bool upload_ps_high = false; // 上传模式是否已切 BALANCED 省电档
    bool clock_on = false;
    uint32_t last_profile_ver = home_profile_version();
    home_profile_t prof;
    home_profile_get(&prof);

    while (s_home_active.load()) {
        const int64_t now_ms = esp_timer_get_time() / 1000;

        if (bsp_lvgl_lock(1000)) {
            if (s_ui_alive.load() && app_registry_screen_is_on() && !s_cal_open) {
                update_clock_labels();
                update_calendar_and_holiday();
                update_battery_label();
                update_wind_line();
                // 底部行每秒重算:上传模式下它会把刚拿到的 IP 补进 URL,
                // 避免"Wi-Fi 刚连上还没拿到地址"时显示成空的 http://。
                update_footer_label();
                weather_icon_spin_tick();
            }
            bsp_lvgl_unlock();
        }

        // Wi-Fi 就绪才跑 SNTP;断开即停,避免 lwIP 一直重试。
        const bool connected = WifiManager::GetInstance().IsConnected();
        if (connected && !clock_on) {
            home_clock_start();
            clock_on = true;
        } else if (!connected && clock_on) {
            home_clock_stop();
            clock_on = false;
        }

        // 资料变化(城市/坐标):更新天气。
        const uint32_t profile_ver = home_profile_version();
        if (profile_ver != last_profile_ver) {
            last_profile_ver = profile_ver;
            char previous_lat[HOME_COORD_MAX], previous_lon[HOME_COORD_MAX];
            std::snprintf(previous_lat, sizeof(previous_lat), "%s", prof.lat);
            std::snprintf(previous_lon, sizeof(previous_lon), "%s", prof.lon);
            home_profile_get(&prof);
            if (std::strcmp(previous_lat, prof.lat) || std::strcmp(previous_lon, prof.lon))
                s_force_weather.store(true);
            if (bsp_lvgl_lock(1000)) {
                if (s_ui_alive.load()) {
                    apply_profile(&prof);
                }
                bsp_lvgl_unlock();
            }
        }

        // 首次进入延迟 15s;跨页面复用样本,到期自动刷新,手动刷新或换城市立即请求。
        // 熄屏期间不发请求(省电);亮屏后若已到期,下一轮循环立即刷新。
        home_profile_get(&prof);
        // 后台电台/网易云正在播流时跳过首页 30 KB HTTPS 天气握手，避免与解码器抢堆；
        // 首页仍即时显示缓存天气，等后台音频停止后下一轮自动刷新。
        const unsigned requests = connected && app_registry_screen_is_on() && !audio_focus::background_active()
            ? s_weather_schedule.due(now_ms, start_ms, s_force_weather.load(), prof) : 0;
        if (requests) {
            s_force_weather.store(false);
            s_weather_schedule.begin(requests, now_ms, prof);
            // 拉取期间天气卡左侧转四点 spinner(每秒转一格),结束后按结果换图标
            s_weather_fetching = true;
            if (bsp_lvgl_lock(1000)) {
                refresh_weather_ui();
                bsp_lvgl_unlock();
            }
            // 首页平时用 MAX modem sleep(约 1 秒才收一次下行),TLS 多次往返会
            // 把建连拖到接近超时。请求期间临时切到 MIN modem,结束即恢复;
            // 应用切换会等本任务退出后再设置下一个应用的档位。
            WifiManager::GetInstance().SetPowerSaveLevel(WifiPowerSaveLevel::BALANCED);
            if (requests & WeatherSchedule::Weather) {
                const auto result = home_weather_refresh(prof.lat, prof.lon); // 阻塞数秒,不持锁
                if (s_home_active.load()) s_weather_schedule.finish(WeatherSchedule::Weather, esp_timer_get_time() / 1000, result);
            }
            if (s_home_active.load() && (requests & WeatherSchedule::Air)) {
                const auto result = home_air_quality_refresh(prof.lat, prof.lon);
                if (s_home_active.load()) s_weather_schedule.finish(WeatherSchedule::Air, esp_timer_get_time() / 1000, result);
            }
            WifiManager::GetInstance().SetPowerSaveLevel(
                (home_upload_active() || audio_focus::background_active())
                    ? WifiPowerSaveLevel::BALANCED : WifiPowerSaveLevel::LOW_POWER);
            s_weather_fetching = false;
            if (!s_home_active.load()) break;
            // 无论成败都要刷新一次:成功换天气图标,失败把 spinner 撤下来
            if (bsp_lvgl_lock(1000)) {
                refresh_weather_ui();
                bsp_lvgl_unlock();
            }
        }

        // 动态同步中国法定节假日(含调休):每 7 天最多一次, 仅在亮屏+连网+无后台音频时静默拉取。
        static int64_t s_hol_sync_retry_ms = 0;
        if (connected && home_clock_valid() && app_registry_screen_is_on() &&
            !audio_focus::background_active() && now_ms >= s_hol_sync_retry_ms) {
            const int64_t epoch = static_cast<int64_t>(std::time(nullptr));
            int cy = 0, cm = 0, cd = 0;
            bool cv = false;
            current_local_ymd(cy, cm, cd, cv);
            if (cv) {
                const bool need_cur = home_cal_needs_sync(cy, epoch);
                const bool need_next = home_cal_needs_sync(cy + 1, epoch);
                if (need_cur || need_next) {
                    s_hol_sync_retry_ms = now_ms + 60000;
                    WifiManager::GetInstance().SetPowerSaveLevel(WifiPowerSaveLevel::BALANCED);
                    bool updated = false;
                    if (need_cur && s_home_active.load()) updated |= home_cal_sync_year(cy, epoch);
                    if (need_next && s_home_active.load()) updated |= home_cal_sync_year(cy + 1, epoch);
                    WifiManager::GetInstance().SetPowerSaveLevel(
                        (home_upload_active() || audio_focus::background_active())
                            ? WifiPowerSaveLevel::BALANCED : WifiPowerSaveLevel::LOW_POWER);
                    if (updated && s_home_active.load() && bsp_lvgl_lock(1000)) {
                        if (s_ui_alive.load()) {
                            s_today_year = 0;  // force redraw
                            update_calendar_and_holiday();
                            if (s_cal_open) refresh_calendar_overlay();
                        }
                        bsp_lvgl_unlock();
                    }
                }
            }
        }

        // 上传模式期间恢复即时下行(手机/设备往返都要快),结束时回到待机省电档。
        // 用电平变化检测,按键开启与 10 分钟自动超时两条路径都覆盖。
        const bool upload_active = home_upload_active();
        if (upload_active != upload_ps_high) {
            upload_ps_high = upload_active;
            WifiManager::GetInstance().SetPowerSaveLevel(
                upload_active ? WifiPowerSaveLevel::BALANCED : WifiPowerSaveLevel::LOW_POWER);
        }

        // 上传模式 10 分钟自动关闭,避免 httpd 长期占着内存。
        if (home_upload_active()) {
            if (upload_started_ms == 0) {
                upload_started_ms = now_ms;
            } else if (now_ms - upload_started_ms >= kUploadTimeoutMs) {
                home_upload_stop();
                upload_started_ms = 0;
            }
        } else {
            upload_started_ms = 0;
        }

        // 1s 周期拆成 10×100ms:stop() 后 ≤100ms 内退出任务,应用切换不再
        // 等满一秒 —— 切入小智/收音机时的过渡黑屏时间显著缩短。
        for (int i = 0; i < 10 && s_home_active.load(); ++i) {
            vTaskDelay(pdMS_TO_TICKS(100));
        }
    }

    s_task_handle = nullptr;
    s_worker_running.store(false);
    vTaskDelete(NULL);
}

void home_init() {
    home_profile_init();
    home_weather_init();
    home_cal_sync_init();
    // 只有 voice 应用调过 time_sync_init();首页自己调一次保证时区已载入(幂等 NVS 读)。
    time_sync_init();

    // 内置底图(A8,数据在 flash,零 RAM 占用)
    const uint8_t *band_data[2] = {kBandArtCity, kBandArtMountain};
    for (int i = 0; i < 2; ++i) {
        s_band_dsc[i].header.magic = LV_IMAGE_HEADER_MAGIC;
        s_band_dsc[i].header.cf = LV_COLOR_FORMAT_A8;
        s_band_dsc[i].header.flags = 0;
        s_band_dsc[i].header.w = BAND_ART_W;
        s_band_dsc[i].header.h = BAND_ART_H;
        s_band_dsc[i].header.stride = BAND_ART_W;
        s_band_dsc[i].data_size = BAND_ART_W * BAND_ART_H;
        s_band_dsc[i].data = band_data[i];
    }

    ESP_LOGI(kTag, "Home app subsystems ready");
}

void home_start() {
    ESP_LOGI(kTag, "Starting Home app");
    home_weather_allow_requests();
    s_home_active.store(true);
    s_ui_alive.store(true);
    s_detail_mode = 0;
    s_cal_open = false;
    s_today_year = s_today_month = s_today_day = 0;
    s_today_valid = false;

    home_profile_t prof;
    home_profile_get(&prof);

    bsp_lvgl_lock(-1);
    if (!s_screen) create_ui();
    apply_profile(&prof);
    update_clock_labels();
    update_calendar_and_holiday();
    update_battery_label();
    update_wind_line();
    update_footer_label();
    lv_scr_load(s_screen);
    bsp_lvgl_unlock();

    // 栈给 8192 而不是文档里的 4096:本任务内会跑 HTTPS(mbedTLS 握手调用链很深),
    // 4KB 栈在证书校验阶段有溢出风险;另外天气图标走 LVGL TJPEG decoder_info
    // (文件源),它把 4KB 的 TJPGD_WORKBUFF_SIZE 放在栈上(lv_tjpgd.c:110),
    // 6144 在换工具链后实测爆栈(Stack protection fault,2026-09-13)。
    s_worker_running.store(true);
    BaseType_t created = xTaskCreate(home_task, "home_app", 8192, NULL, 4, &s_task_handle);
    if (created != pdPASS) {
        s_worker_running.store(false);
        s_task_handle = nullptr;
        ESP_LOGE(kTag, "Failed to create home task; free heap: %u KB",
                 (unsigned)(esp_get_free_heap_size() / 1024));
        return;
    }
    ESP_LOGI(kTag, "Home app started; free heap: %u KB",
             (unsigned)(esp_get_free_heap_size() / 1024));
}

bool home_prepare_stop() {
    s_home_active.store(false);
    s_ui_alive.store(false);
    home_weather_cancel_requests();
    return !s_worker_running.load();
}

void home_stop() {
    ESP_LOGI(kTag, "Stopping Home app");
    s_home_active.store(false);
    home_weather_cancel_requests();
    // 先撤掉 UI 开关:home_task 持锁刷新前会看它,避免"删屏后任务还在写标签"。
    s_ui_alive.store(false);

    // Registry calls this only after prepare_stop reports completion. Never
    // delete a task inside DNS/TLS: it may still own heap or socket locks.
    if (!home_prepare_stop()) return;

    home_upload_stop();
    home_clock_stop();

    bsp_lvgl_lock(-1);
    s_cal_open = false;
    s_cal_overlay = nullptr;
    s_cal_grid = nullptr;
    s_cal_lbl_ym = nullptr;
    for (lv_obj_t *&l : s_cal_hol_lines) l = nullptr;
    if (s_screen) {
        lv_obj_delete(s_screen);
    }
    s_screen = nullptr;
    s_lbl_date = nullptr;
    s_lbl_cal_ym = nullptr;
    s_lbl_hol_title = nullptr;
    s_lbl_hol_days = nullptr;
    s_lbl_hol_date = nullptr;
    for (lv_obj_t *&bar : s_wifi_bars) bar = nullptr;
    s_batt = {nullptr, nullptr};
    s_band_img = nullptr;
    for (lv_obj_t *&slot : s_clk_slots) slot = nullptr;
    for (lv_obj_t *&dot : s_clk_colon) dot = nullptr;
    std::memset(s_clk_slot_char, 0, sizeof(s_clk_slot_char));
    s_wicon_zone = nullptr;
    s_wicon_visible = false;
    s_wicon_spinning = false;
    s_lbl_city = nullptr;
    s_lbl_wtext = nullptr;
    s_lbl_temp = nullptr;
    s_lbl_humidity = nullptr;
    s_lbl_wind = nullptr;
    s_lbl_feels = nullptr;
    s_lbl_stat = nullptr;
    s_lbl_footer = nullptr;
    bsp_lvgl_unlock();

    ESP_LOGI(kTag, "Home app stopped. Free heap: %u KB",
             (unsigned)(esp_get_free_heap_size() / 1024));
}

bool home_on_back() {
    if (!s_cal_open) return false;
    bsp_lvgl_lock(-1);
    close_calendar_view();
    bsp_lvgl_unlock();
    return true;
}

void home_on_key(uint8_t btn, app_btn_event_t event, uint16_t mv) {
    (void)mv;

    // 手机设置与首次开机共用同一个热点入口。
    if (btn == BSP_BTN_DOWN && event == BTN_EVT_LONG) {
        app_registry_switch_to(APP_ID_WIFI);
        return;
    }

    // 长按 UP = 切换底部艺术底图。
    if (btn == BSP_BTN_UP && event == BTN_EVT_LONG) {
        if (s_cal_open) return;
        bsp_lvgl_lock(-1);
        band_art_next();
        bsp_lvgl_unlock();
        return;
    }

    if (event != BTN_EVT_CLICK) return;

    // 全屏日历交互: 上/下切月, 确定返回首页
    if (s_cal_open) {
        bsp_lvgl_lock(-1);
        if (btn == BSP_BTN_UP) {
            if (--s_cal_view_month < 1) {
                s_cal_view_month = 12;
                --s_cal_view_year;
            }
            refresh_calendar_overlay();
        } else if (btn == BSP_BTN_DOWN) {
            if (++s_cal_view_month > 12) {
                s_cal_view_month = 1;
                ++s_cal_view_year;
            }
            refresh_calendar_overlay();
        } else if (btn == BSP_BTN_OK) {
            close_calendar_view();
        }
        bsp_lvgl_unlock();
        return;
    }

    // OK 短按 = 打开应用板块。
    if (btn == BSP_BTN_OK) {
        if (s_detail_mode == 2) {
            const int64_t now = esp_timer_get_time() / 1000;
            bsp_lvgl_lock(-1);
            if (now - s_manual_weather_ms >= 30000 && WifiManager::GetInstance().IsConnected()) {
                s_manual_weather_ms = now;
                s_force_weather.store(true);
                footer_set("正在更新天气", &buddy_font_16, kPhos);
            } else {
                footer_set("请稍后再试", &buddy_font_16, kPhos);
            }
            bsp_lvgl_unlock();
            return;
        }
        ESP_LOGI(kTag, "Opening app drawer from Home");
        app_registry_switch_to(APP_ID_LAUNCHER);
        return;
    }

    // UP 短按 = 打开全屏交互日历 + 中国假期倒计时。
    if (btn == BSP_BTN_UP) {
        bsp_lvgl_lock(-1);
        open_calendar_view();
        bsp_lvgl_unlock();
        return;
    } else if (btn == BSP_BTN_DOWN) {
        // 操作提示、手势、网络/天气、PM2.5 单位及数据来源。
        s_detail_mode = static_cast<uint8_t>((s_detail_mode + 1) % 5);
    } else {
        return;
    }

    bsp_lvgl_lock(-1);
    update_footer_label();
    bsp_lvgl_unlock();
}

}  // namespace

const passport_app_t g_home_app = {
    .id = APP_ID_HOME,
    .name = "首页",
    .en_name = "HOME",
    .desc = "时钟 · 日历 · 假期 · 天气",
    .tag = "直连",
    .theme_color = 0xDDB36C,
    .init = home_init,
    .start = home_start,
    .stop = home_stop,
    .on_key = home_on_key,
    .prepare_stop = home_prepare_stop,
    .on_back = home_on_back,
};

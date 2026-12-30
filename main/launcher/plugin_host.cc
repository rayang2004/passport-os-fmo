#include "launcher/plugin_host.h"

#include "sdkconfig.h"
#include "passport_plugin.h"
#include "apps/app_base.h"
#include "apps/home/home_clock.h"
#include "apps/home/home_profile.h"
#include "apps/home/home_upload.h"
#include "apps/voice/time_sync.h"
#include "fonts/app_fonts.h"
#include "launcher/app_registry.h"
#include "launcher/audio_focus.h"
#include "launcher/power.h"
#include "launcher/settings.h"
#include "ui/ui_palette.h"
#include "ui_pixel.h"
#include "voice_intent.h"
#include <cstring>

#if defined(CONFIG_PASSPORT_PLUGIN_FMO) && CONFIG_PASSPORT_PLUGIN_FMO
extern "C" int passport_fmo_plugin_register(int base_app_id);
#endif
#if defined(CONFIG_PASSPORT_PLUGIN_CIV_AUTOLOADER) && CONFIG_PASSPORT_PLUGIN_CIV_AUTOLOADER
extern "C" int passport_civ_plugin_register(int base_app_id);
#endif
#if defined(CONFIG_PASSPORT_PLUGIN_PERCH) && CONFIG_PASSPORT_PLUGIN_PERCH
extern "C" int passport_perch_plugin_register(int base_app_id);
#endif
#if defined(CONFIG_PASSPORT_PLUGIN_NEWS) && CONFIG_PASSPORT_PLUGIN_NEWS
extern "C" int passport_news_plugin_register(int base_app_id);
#endif
#if defined(CONFIG_PASSPORT_PLUGIN_BYD) && CONFIG_PASSPORT_PLUGIN_BYD
extern "C" int passport_byd_plugin_register(int base_app_id);
#endif

namespace {

void host_switch_to_home(void) { app_registry_switch_to(APP_ID_HOME); }
void host_switch_to_launcher(void) { app_registry_switch_to(APP_ID_LAUNCHER); }
void host_switch_to_wifi_setup(void) { app_registry_switch_to(APP_ID_WIFI); }

int32_t host_tz_offset_sec(void) {
    return static_cast<int32_t>(time_sync_tz_offset_sec());
}

void host_clock_format_time(char *buf, size_t cap) {
    home_clock_format_time(buf, cap);
}

uint32_t host_theme_color(uint8_t role) {
    return ui_theme_color(static_cast<ui_color_role_t>(role));
}

bool host_take_soundscape_intent(uint8_t *scene_out, bool *birds_out, uint16_t *stop_minutes_out) {
    int plugin_id = -1;
    if (!passport_plugin_find_by_alias("perch", &plugin_id) || plugin_id < 0) return false;
    const auto intent = voice_intent::take(static_cast<passport_app_id_t>(plugin_id));
    if (intent.source != voice_intent::Source::Soundscape) return false;
    uint8_t scene = 0;  // 0:rain, 1:ocean, 2:wind/forest, 3:stream, 4:birds, 5:fire
    if (!std::strcmp(intent.name, "ocean")) scene = 1;
    else if (!std::strcmp(intent.name, "wind") || !std::strcmp(intent.name, "forest")) scene = 2;
    else if (!std::strcmp(intent.name, "stream")) scene = 3;
    else if (!std::strcmp(intent.name, "birds")) scene = 4;
    else if (!std::strcmp(intent.name, "fire")) scene = 5;
    if (scene_out) *scene_out = scene;
    if (birds_out) *birds_out = intent.soundscape_birds;
    if (stop_minutes_out) *stop_minutes_out = intent.stop_minutes;
    return true;
}

const passport_plugin_host_t s_host = {
    .font_16 = &buddy_font_16,
    .font_20 = &ui_font_20,
    .pixel_label = ui_pixel_label,
    .pixel_label_set_text = ui_pixel_label_set_text,
    .switch_to_home = host_switch_to_home,
    .switch_to_launcher = host_switch_to_launcher,
    .switch_to_wifi_setup = host_switch_to_wifi_setup,
    .keep_awake = app_registry_keep_awake,
    .wake_for_notice = app_registry_wake_for_notice,
    .screen_is_on = app_registry_screen_is_on,
    .power_off = power_off,
    .get_volume = settings_get_volume,
    .save_volume = settings_save_volume,
    .tz_offset_sec = host_tz_offset_sec,
    .clock_valid = home_clock_valid,
    .clock_running = home_clock_running,
    .clock_start = home_clock_start,
    .clock_stop = home_clock_stop,
    .clock_format_time = host_clock_format_time,
    .storage_acquire = home_profile_storage_acquire,
    .storage_release = home_profile_storage_release,
    .http_token_ok = home_upload_token_ok,
    .audio_focus_begin_breakin = audio_focus::begin_breakin,
    .audio_focus_end_breakin = audio_focus::end_breakin,
    .take_soundscape_intent = host_take_soundscape_intent,
    .theme_color = host_theme_color,
    .theme_bg_grad = ui_theme_bg_grad,
};

} // namespace

void passport_plugin_host_init(void) {
    passport_plugin_set_host(&s_host);
#if defined(CONFIG_PASSPORT_PLUGIN_FMO) && CONFIG_PASSPORT_PLUGIN_FMO
    passport_fmo_plugin_register(APP_ID_PLUGIN_BASE);
#endif
#if defined(CONFIG_PASSPORT_PLUGIN_CIV_AUTOLOADER) && CONFIG_PASSPORT_PLUGIN_CIV_AUTOLOADER
    passport_civ_plugin_register(APP_ID_PLUGIN_BASE);
#endif
#if defined(CONFIG_PASSPORT_PLUGIN_PERCH) && CONFIG_PASSPORT_PLUGIN_PERCH
    passport_perch_plugin_register(APP_ID_PLUGIN_BASE);
#endif
#if defined(CONFIG_PASSPORT_PLUGIN_NEWS) && CONFIG_PASSPORT_PLUGIN_NEWS
    passport_news_plugin_register(APP_ID_PLUGIN_BASE);
#endif
#if defined(CONFIG_PASSPORT_PLUGIN_BYD) && CONFIG_PASSPORT_PLUGIN_BYD
    passport_byd_plugin_register(APP_ID_PLUGIN_BASE);
#endif
}

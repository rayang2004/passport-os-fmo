// 头像风格与主题色阶：只依赖 ui_theme_t 枚举，供固件和主机测试共用。
#include "ui_palette.h"

static const uint32_t s_portrait_theme_palettes[UI_THEME_COUNT][4] = {
    {0x19314A, 0x297899, 0x66D9F5, 0xE8FCFF},
    {0x343740, 0x646978, 0xA8AEB8, 0xF4F1EA},
    {0x1A3554, 0x356C8C, 0x79C7D9, 0xECF8FF},
    {0x352B63, 0x5B4A9E, 0x998BE0, 0xFFF7E0},
};

uint32_t ui_theme_portrait_theme_color(ui_theme_t theme, uint8_t level)
{
    if ((unsigned)theme >= UI_THEME_COUNT) theme = UI_THEME_NEON;
    return s_portrait_theme_palettes[theme][level > 3 ? 3 : level];
}

const char *ui_theme_name(ui_theme_t theme)
{
    switch (theme) {
        case UI_THEME_STUDIO: return "工业仪表";
        case UI_THEME_AURORA: return "极光深空";
        case UI_THEME_ARCADE: return "复古掌机";
        default: return "赛博霓虹";
    }
}

size_t ui_portrait_style_count(void)
{
    return UI_THEME_COUNT + 1;
}

bool ui_portrait_style_valid(uint8_t id)
{
    return id < UI_THEME_COUNT + 1;
}

ui_portrait_style_t ui_portrait_style_get(size_t index)
{
    ui_portrait_style_t style = {.id = 0, .label = "", .palette = {0, 0, 0, 0}};
    if (index >= ui_portrait_style_count()) return style;
    style.id = (uint8_t)index;
    if (index == 0) {
        style.label = "原图";
        return style;
    }
    const ui_theme_t theme = (ui_theme_t)(index - 1);
    style.label = ui_theme_name(theme);
    for (uint8_t level = 0; level < 4; ++level)
        style.palette[level] = ui_theme_portrait_theme_color(theme, level);
    return style;
}

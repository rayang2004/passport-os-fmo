set(NEWS_SRCS "")
if(CONFIG_PASSPORT_PLUGIN_NEWS)
    set(NEWS_SRCS "src/app_news.cc")
endif()

idf_component_register(
    SRCS ${NEWS_SRCS}
    INCLUDE_DIRS "include"
    REQUIRES
        passport_plugin_api
        bsp
        esp_http_client
        esp-tls
        esp_http_server
        esp_audio_codec
        json
        lvgl__lvgl
        nvs_flash
        esp_timer
)

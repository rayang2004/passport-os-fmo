set(PERCH_SRCS "")
set(PERCH_EMBED_FILES "")
if(CONFIG_PASSPORT_PLUGIN_PERCH)
    set(PERCH_SRCS
        "src/perch_bird_data.c"
        "src/perch_calibration.c"
        "src/perch_synth.cc"
        "src/perch_chorus.cc"
        "src/perch_ambient.cc"
        "src/perch_font_16_extra.c"
        "src/app_perch.cc"
    )
    set(PERCH_EMBED_FILES
        "assets/forest_rain.pamb"
        "assets/ocean_waves.pamb"
        "assets/forest_wind.pamb"
        "assets/mountain_stream.pamb"
        "assets/birdsong_chorus.pamb"
        "assets/fireplace_crackling.pamb"
        "assets/scene_rain.pi8"
        "assets/scene_ocean.pi8"
        "assets/scene_wind.pi8"
        "assets/scene_stream.pi8"
        "assets/scene_birds.pi8"
        "assets/scene_fire.pi8"
    )
endif()

idf_component_register(
    SRCS ${PERCH_SRCS}
    INCLUDE_DIRS "include"
    PRIV_INCLUDE_DIRS "src"
    EMBED_FILES ${PERCH_EMBED_FILES}
    REQUIRES
        passport_plugin_api
        bsp
        esp_audio_codec
        lvgl__lvgl
        nvs_flash
        esp_timer
)

if(CONFIG_PASSPORT_PLUGIN_PERCH)
    set_source_files_properties("src/perch_synth.cc" PROPERTIES COMPILE_OPTIONS "-O2")
endif()

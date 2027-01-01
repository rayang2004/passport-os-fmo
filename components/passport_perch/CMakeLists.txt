set(PERCH_SRCS "")
set(PERCH_EMBED_FILES "")
set(PERCH_EXTRA_REQUIRES "")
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
    if(CONFIG_PASSPORT_PERCH_EXT_ASSETS)
        list(APPEND PERCH_SRCS "src/perch_res_store.c")
        list(APPEND PERCH_EXTRA_REQUIRES spi_flash esp_partition)
    else()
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
        ${PERCH_EXTRA_REQUIRES}
)

if(CONFIG_PASSPORT_PLUGIN_PERCH)
    set_source_files_properties("src/perch_synth.cc" PROPERTIES COMPILE_OPTIONS "-O2")
    if(CONFIG_PASSPORT_PERCH_EXT_ASSETS)
        target_compile_definitions(${COMPONENT_LIB} PRIVATE PERCH_HAS_EXT_ASSETS=1)
        if(NOT CMAKE_BUILD_EARLY_EXPANSION)
            idf_build_get_property(python PYTHON)
            set(perch_res_bin "${CMAKE_BINARY_DIR}/perch_res.bin")
            set(perch_packer "${CMAKE_CURRENT_SOURCE_DIR}/tools/pack_perch_res.py")
            set(perch_assets_dir "${CMAKE_CURRENT_SOURCE_DIR}/assets")
            file(GLOB perch_asset_inputs "${perch_assets_dir}/*.pi8" "${perch_assets_dir}/*.pamb")
            add_custom_command(
                OUTPUT "${perch_res_bin}"
                COMMAND "${python}" "${perch_packer}"
                    --assets-dir "${perch_assets_dir}"
                    --output "${perch_res_bin}"
                DEPENDS "${perch_packer}" ${perch_asset_inputs}
                COMMENT "Packing Perch external resource partition (perch_res.bin)"
                VERBATIM
            )
            add_custom_target(passport_perch_res_bin ALL DEPENDS "${perch_res_bin}")
            add_dependencies(${COMPONENT_LIB} passport_perch_res_bin)
            esptool_py_flash_target_image(flash perch_res 0x620000 "${perch_res_bin}")
        endif()
    else()
        target_compile_definitions(${COMPONENT_LIB} PRIVATE PERCH_HAS_EXT_ASSETS=0)
    endif()
endif()

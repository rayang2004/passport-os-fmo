set(CIV_SRCS "")
set(CIV_EMBED_FILES "")
if(CONFIG_PASSPORT_PLUGIN_CIV_AUTOLOADER)
    set(CIV_SRCS
        "src/civ_crypto.c"
        "src/civ_keys.c"
        "src/civ_blob_store.c"
        "src/civ_nhole.c"
        "src/civ_protocol.c"
        "src/civ_ldn_radio.cc"
        "src/civ_http.cc"
        "src/app_civ.cc"
    )
    if(CONFIG_PASSPORT_CIV_EMBED_ASSETS)
        set(CIV_EMBED_FILES
            "assets/civ_tpl.civb"
            "assets/civ_apply.civb"
        )
    endif()
endif()

idf_component_register(
    SRCS ${CIV_SRCS}
    INCLUDE_DIRS "include"
    PRIV_INCLUDE_DIRS "src"
    EMBED_FILES ${CIV_EMBED_FILES}
    REQUIRES
        passport_plugin_api
        bsp
        esp-wifi-connect
        esp_wifi
        esp_netif
        esp_event
        esp_timer
        nvs_flash
        wpa_supplicant
        mbedtls
        lwip
        esp_http_server
        spiffs
        json
        lvgl__lvgl
        esp_driver_usb_serial_jtag
)

if(CONFIG_PASSPORT_PLUGIN_CIV_AUTOLOADER AND NOT CMAKE_BUILD_EARLY_EXPANSION)
    if(CONFIG_PASSPORT_CIV_EMBED_ASSETS)
        target_compile_definitions(${COMPONENT_LIB} PRIVATE CIV_HAS_EMBEDDED_ASSETS=1)
    else()
        target_compile_definitions(${COMPONENT_LIB} PRIVATE CIV_HAS_EMBEDDED_ASSETS=0)
        set(civ_spiffs_dir "${CMAKE_CURRENT_BINARY_DIR}/spiffs_image")
        file(MAKE_DIRECTORY "${civ_spiffs_dir}")
        configure_file("${CMAKE_CURRENT_SOURCE_DIR}/assets/civ_tpl.civb" "${civ_spiffs_dir}/civ_tpl.bin" COPYONLY)
        configure_file("${CMAKE_CURRENT_SOURCE_DIR}/assets/civ_apply.civb" "${civ_spiffs_dir}/civ_apply.bin" COPYONLY)
        spiffs_create_partition_image(storage "${civ_spiffs_dir}" FLASH_IN_PROJECT)
    endif()

    idf_build_get_property(python PYTHON)
    set(civ_setup_html "${CMAKE_CURRENT_SOURCE_DIR}/civ_setup.html")
    set(civ_setup_gz "${CMAKE_CURRENT_BINARY_DIR}/civ_setup.html.gz")
    add_custom_command(
        OUTPUT "${civ_setup_gz}"
        COMMAND "${python}" -c "import gzip,sys;open(sys.argv[2],'wb').write(gzip.compress(open(sys.argv[1],'rb').read(),9,mtime=0))"
            "${civ_setup_html}" "${civ_setup_gz}"
        DEPENDS "${civ_setup_html}"
        COMMENT "Compressing Civ-Autoloader plugin setup page"
        VERBATIM
    )
    add_custom_target(passport_civ_setup_page_gz DEPENDS "${civ_setup_gz}")
    add_dependencies(${COMPONENT_LIB} passport_civ_setup_page_gz)
    target_add_binary_data(${COMPONENT_LIB} "${civ_setup_gz}" BINARY)
endif()

set(BYD_SRCS "")
if(CONFIG_PASSPORT_PLUGIN_BYD)
    set(BYD_SRCS
        "src/byd_legacy_frames.c"
        "src/byd_legacy_crypto.c"
        "src/byd_ble_dk_codec.c"
        "src/ble_vehicle.c"
        "src/byd_key_store.c"
        "src/byd_ble_transport.cc"
        "src/byd_http.cc"
        "src/app_byd.cc"
    )
endif()

idf_component_register(
    SRCS ${BYD_SRCS}
    INCLUDE_DIRS "include"
    PRIV_INCLUDE_DIRS "src"
    REQUIRES
        passport_plugin_api
        bsp
        esp-wifi-connect
        esp_wifi
        bt
        mbedtls
        nvs_flash
        esp_timer
        esp_http_server
        json
        lvgl__lvgl
)

if(CONFIG_PASSPORT_PLUGIN_BYD AND NOT CMAKE_BUILD_EARLY_EXPANSION)
    idf_build_get_property(python PYTHON)
    set(byd_setup_html "${CMAKE_CURRENT_SOURCE_DIR}/byd_setup.html")
    set(byd_setup_gz "${CMAKE_CURRENT_BINARY_DIR}/byd_setup.html.gz")
    add_custom_command(
        OUTPUT "${byd_setup_gz}"
        COMMAND "${python}" -c "import gzip,sys;open(sys.argv[2],'wb').write(gzip.compress(open(sys.argv[1],'rb').read(),9,mtime=0))"
            "${byd_setup_html}" "${byd_setup_gz}"
        DEPENDS "${byd_setup_html}"
        COMMENT "Compressing BYD BLE plugin setup page"
        VERBATIM
    )
    add_custom_target(passport_byd_setup_page_gz DEPENDS "${byd_setup_gz}")
    add_dependencies(${COMPONENT_LIB} passport_byd_setup_page_gz)
    target_add_binary_data(${COMPONENT_LIB} "${byd_setup_gz}" BINARY)
endif()

idf_component_register(SRCS "main.c" "market.c" "weather.c" "weather_icon.c" "location.c" "purifier.c"
                            "voice/voice.c" "voice/audio.c" "voice/relay.c" "dashboard.c" INCLUDE_DIRS "."
    REQUIRES esp_wifi esp_event esp_netif esp_http_client mbedtls nvs_flash json protocomm
             app_update esp_app_format bootloader_support esp_http_server esp_timer esp_driver_gpio esp_driver_i2s
             esp_hw_support esp_driver_i2c pthread)

set(philips_header "${CMAKE_CURRENT_BINARY_DIR}/philips_protocol.h")
add_custom_command(OUTPUT "${philips_header}"
    COMMAND "${PYTHON}" "${PROJECT_DIR}/tools/philips_protocol.py" "${philips_header}"
    DEPENDS "${PROJECT_DIR}/tools/philips_protocol.py"
    VERBATIM)
target_sources(${COMPONENT_LIB} PRIVATE "${philips_header}")
target_include_directories(${COMPONENT_LIB} PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")

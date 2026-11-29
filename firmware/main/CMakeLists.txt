idf_component_register(
    SRCS "main.c" "voice_client.c" "board_ui.c" "wifi_setup.c"
    INCLUDE_DIRS "."
    EMBED_TXTFILES "wifi_setup.html"
    PRIV_REQUIRES bootloader_support esp_driver_gpio esp_driver_i2c esp_driver_i2s esp_driver_tsens esp_event esp_hw_support
                  esp_http_client esp_http_server esp_netif esp_pm esp_timer esp_wifi json lwip mbedtls nvs_flash
)

include("${CMAKE_CURRENT_LIST_DIR}/../patches/codec_i2s.cmake")
strands_patch_codec_i2s()

set(cloud_settings "${CMAKE_CURRENT_SOURCE_DIR}/cloud_settings.h")
if(NOT EXISTS "${cloud_settings}")
    message(FATAL_ERROR "Copy main/cloud_settings.example.h to main/cloud_settings.h, then set your HTTPS /voice URL and device token.")
endif()
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${cloud_settings}")
file(STRINGS "${cloud_settings}" cloud_url REGEX "^[ \t]*#[ \t]*define[ \t]+STRANDS_CLOUD_URL[ \t]+")
if(NOT cloud_url MATCHES "^[ \t]*#[ \t]*define[ \t]+STRANDS_CLOUD_URL[ \t]+\"https://[A-Za-z0-9.-]+(:[0-9]+)?(/[A-Za-z0-9._~%/-]+)?/voice\"[ \t]*(//.*)?$")
    message(FATAL_ERROR "Set STRANDS_CLOUD_URL in main/cloud_settings.h to the full HTTPS endpoint ending in /voice.")
endif()

string(TIMESTAMP STRANDS_BUILD_EPOCH "%s" UTC)
target_compile_definitions(${COMPONENT_LIB} PRIVATE STRANDS_BUILD_EPOCH=${STRANDS_BUILD_EPOCH})

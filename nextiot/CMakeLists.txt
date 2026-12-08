# NextIoT for ESP-IDF. The Ed25519 check is shared with the Arduino library:
# in the repository it is in ../../arduino, in the released zip next to this
# file.
set(ed25519_dir "${CMAKE_CURRENT_LIST_DIR}")
if(NOT EXISTS "${ed25519_dir}/NextIoTEd25519.cpp")
    set(ed25519_dir "${CMAKE_CURRENT_LIST_DIR}/../../arduino")
endif()

idf_component_register(
    SRCS
        "src/core.cpp"
        "src/control.cpp"
        "src/http.cpp"
        "src/mqtt.cpp"
        "src/ota.cpp"
        "src/protocol.cpp"
        "src/settings.cpp"
        "src/setup.cpp"
        "${ed25519_dir}/NextIoTEd25519.cpp"
    INCLUDE_DIRS "include"
    PRIV_INCLUDE_DIRS "src" "${ed25519_dir}"
    REQUIRES esp_event esp_netif nvs_flash
    PRIV_REQUIRES esp_http_client esp-tls mbedtls json mqtt app_update esp_wifi esp_http_server
                  esp_timer driver spi_flash lwip
)

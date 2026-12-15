add_library(usermod_tg_assistant INTERFACE)

target_sources(usermod_tg_assistant INTERFACE
    ${CMAKE_CURRENT_LIST_DIR}/tg_assistant.c
)

# The TLS headers are not exported through the idf:: aliases in a usermod, so the paths
# are listed explicitly.
target_include_directories(usermod_tg_assistant INTERFACE
    ${CMAKE_CURRENT_LIST_DIR}
    ${IDF_PATH}/components/esp-tls
    ${IDF_PATH}/components/mbedtls/esp_crt_bundle/include
    ${IDF_PATH}/components/mbedtls/port/include
)

target_link_libraries(usermod_tg_assistant INTERFACE
    __idf_esp-tls
    __idf_nvs_flash
    __idf_lwip
    __idf_mbedtls
    __idf_esp_common
    __idf_freertos
    __idf_esp_timer
    __idf_heap
    usermod_tg_audio
)

target_link_libraries(usermod INTERFACE usermod_tg_assistant)

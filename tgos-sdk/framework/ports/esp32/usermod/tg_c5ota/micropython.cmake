add_library(usermod_tg_c5ota INTERFACE)

target_sources(usermod_tg_c5ota INTERFACE
    ${CMAKE_CURRENT_LIST_DIR}/tg_c5ota.c
)

target_include_directories(usermod_tg_c5ota INTERFACE
    ${CMAKE_CURRENT_LIST_DIR}
)

# esp_hosted provides esp_hosted_slave_ota_* (host/api/include/esp_hosted_ota.h).
# The component-manager keeps the vendor prefix, so the CMake target is
# __idf_espressif__esp_hosted (library libespressif__esp_hosted.a).
target_link_libraries(usermod_tg_c5ota INTERFACE
    __idf_espressif__esp_hosted
    idf::app_update
    idf::bootloader_support
    idf::esp_app_format
)

target_link_libraries(usermod INTERFACE usermod_tg_c5ota)

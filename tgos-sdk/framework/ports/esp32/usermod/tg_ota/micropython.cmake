add_library(usermod_tg_ota INTERFACE)

target_sources(usermod_tg_ota INTERFACE
    ${CMAKE_CURRENT_LIST_DIR}/tg_ota.c
)

target_include_directories(usermod_tg_ota INTERFACE
    ${CMAKE_CURRENT_LIST_DIR}
)

target_link_libraries(usermod_tg_ota INTERFACE
    idf::app_update
    idf::bootloader_support
    idf::esp_partition
)

target_link_libraries(usermod INTERFACE usermod_tg_ota)

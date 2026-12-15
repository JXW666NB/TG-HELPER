add_library(usermod_tg_shell INTERFACE)

target_sources(usermod_tg_shell INTERFACE
    ${CMAKE_CURRENT_LIST_DIR}/tg_shell.c
)

# tg_display.h / tg_input.h live in the sibling modules
target_include_directories(usermod_tg_shell INTERFACE
    ${CMAKE_CURRENT_LIST_DIR}
    ${CMAKE_CURRENT_LIST_DIR}/../tg_display
    ${CMAKE_CURRENT_LIST_DIR}/../tg_input
)

target_link_libraries(usermod_tg_shell INTERFACE
    usermod_tg_display
    usermod_tg_input
    __idf_espressif__esp_wifi_remote
    idf::esp_timer
    idf::nvs_flash
)

target_link_libraries(usermod_tg_shell INTERFACE usermod_tg_kws)
target_link_libraries(usermod INTERFACE usermod_tg_shell)

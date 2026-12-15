add_library(usermod_tg_portal INTERFACE)

target_sources(usermod_tg_portal INTERFACE
    ${CMAKE_CURRENT_LIST_DIR}/tg_portal.c
)

target_include_directories(usermod_tg_portal INTERFACE
    ${CMAKE_CURRENT_LIST_DIR}
    ${CMAKE_CURRENT_LIST_DIR}/../tg_shell
    ${CMAKE_CURRENT_LIST_DIR}/../tg_display
    ${CMAKE_CURRENT_LIST_DIR}/../tg_rec
)

target_link_libraries(usermod_tg_portal INTERFACE
    __idf_espressif__esp_wifi_remote
    idf::esp_netif
    idf::esp_http_server
    idf::nvs_flash
    idf::esp_event
    usermod_tg_shell
    usermod_tg_display
    usermod_tg_rec
    usermod_tg_audio
    usermod_tg_kws
)

target_link_libraries(usermod INTERFACE usermod_tg_portal)



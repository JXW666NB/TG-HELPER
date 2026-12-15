add_library(usermod_tg_lan INTERFACE)

target_sources(usermod_tg_lan INTERFACE
    ${CMAKE_CURRENT_LIST_DIR}/tg_lan.c
)

target_include_directories(usermod_tg_lan INTERFACE
    ${CMAKE_CURRENT_LIST_DIR}
)

target_link_libraries(usermod_tg_lan INTERFACE
    idf::esp_wifi
    idf::esp_netif
    idf::esp_event
    idf::esp_http_server
    idf::lwip
    idf::esp_timer
    idf::mbedtls
)

target_link_libraries(usermod INTERFACE usermod_tg_lan)

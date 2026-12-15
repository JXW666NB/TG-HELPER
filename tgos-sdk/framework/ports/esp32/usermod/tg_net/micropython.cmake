add_library(usermod_tg_net INTERFACE)

target_sources(usermod_tg_net INTERFACE
    ${CMAKE_CURRENT_LIST_DIR}/tg_net.c
)

target_include_directories(usermod_tg_net INTERFACE
    ${CMAKE_CURRENT_LIST_DIR}
)

target_link_libraries(usermod_tg_net INTERFACE
    __idf_espressif__esp_wifi_remote
    idf::esp_netif
    idf::nvs_flash
    idf::freertos
    idf::esp_common
)

target_link_libraries(usermod INTERFACE usermod_tg_net)

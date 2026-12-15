add_library(usermod_tg_sdcard INTERFACE)

target_sources(usermod_tg_sdcard INTERFACE
    ${CMAKE_CURRENT_LIST_DIR}/tg_sdcard.c
)

target_include_directories(usermod_tg_sdcard INTERFACE
    ${CMAKE_CURRENT_LIST_DIR}
)

target_link_libraries(usermod_tg_sdcard INTERFACE
    idf::esp_common
    idf::freertos
    idf::driver
    idf::esp_hw_support
    idf::sdmmc
    usermod
)

target_link_libraries(usermod INTERFACE usermod_tg_sdcard)

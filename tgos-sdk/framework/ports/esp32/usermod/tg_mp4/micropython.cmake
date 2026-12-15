add_library(usermod_tg_mp4 INTERFACE)

target_sources(usermod_tg_mp4 INTERFACE
    ${CMAKE_CURRENT_LIST_DIR}/tg_mp4.c
)

target_include_directories(usermod_tg_mp4 INTERFACE
    ${CMAKE_CURRENT_LIST_DIR}
)

target_link_libraries(usermod_tg_mp4 INTERFACE
    idf::esp_common
    idf::freertos
    usermod
)

target_link_libraries(usermod INTERFACE usermod_tg_mp4)

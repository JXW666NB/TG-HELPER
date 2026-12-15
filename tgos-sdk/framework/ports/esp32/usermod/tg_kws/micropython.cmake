add_library(usermod_tg_kws INTERFACE)

target_sources(usermod_tg_kws INTERFACE
    ${CMAKE_CURRENT_LIST_DIR}/tg_kws.c
)

target_include_directories(usermod_tg_kws INTERFACE
    ${CMAKE_CURRENT_LIST_DIR}
    ${CMAKE_CURRENT_LIST_DIR}/../tg_audio
)

target_link_libraries(usermod_tg_kws INTERFACE
    idf::esp_common
    idf::freertos
    idf::heap
    usermod_tg_audio
)

target_link_libraries(usermod INTERFACE usermod_tg_kws)

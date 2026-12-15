add_library(usermod_tg_recmgr INTERFACE)

target_sources(usermod_tg_recmgr INTERFACE
    ${CMAKE_CURRENT_LIST_DIR}/tg_recmgr.c
)

target_include_directories(usermod_tg_recmgr INTERFACE
    ${CMAKE_CURRENT_LIST_DIR}
    ${CMAKE_CURRENT_LIST_DIR}/..
)

target_link_libraries(usermod_tg_recmgr INTERFACE
    idf::esp_common
    idf::freertos
    usermod_tg_audio
    usermod_tg_devmgr
    usermod_tg_storage
)

target_link_libraries(usermod INTERFACE usermod_tg_recmgr)

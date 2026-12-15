add_library(usermod_tg_mem INTERFACE)

target_sources(usermod_tg_mem INTERFACE
    ${CMAKE_CURRENT_LIST_DIR}/tg_mem.c
)

target_include_directories(usermod_tg_mem INTERFACE
    ${CMAKE_CURRENT_LIST_DIR}
)

target_link_libraries(usermod_tg_mem INTERFACE
    idf::esp_common
    idf::freertos
    usermod
)

target_link_libraries(usermod INTERFACE usermod_tg_mem)

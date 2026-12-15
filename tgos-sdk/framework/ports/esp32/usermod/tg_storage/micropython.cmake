add_library(usermod_tg_storage INTERFACE)

target_sources(usermod_tg_storage INTERFACE
    ${CMAKE_CURRENT_LIST_DIR}/tg_storage.c
)

target_include_directories(usermod_tg_storage INTERFACE
    ${CMAKE_CURRENT_LIST_DIR}
)

target_link_libraries(usermod_tg_storage INTERFACE
    idf::freertos
    idf::esp_common
)

target_link_libraries(usermod INTERFACE usermod_tg_storage)

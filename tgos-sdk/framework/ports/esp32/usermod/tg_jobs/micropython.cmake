add_library(usermod_tg_jobs INTERFACE)

target_sources(usermod_tg_jobs INTERFACE
    ${CMAKE_CURRENT_LIST_DIR}/tg_jobs.c
)

target_include_directories(usermod_tg_jobs INTERFACE
    ${CMAKE_CURRENT_LIST_DIR}
)

target_link_libraries(usermod_tg_jobs INTERFACE
    idf::esp_common
    idf::freertos
    idf::esp_timer
    usermod
)

target_link_libraries(usermod INTERFACE usermod_tg_jobs)

add_library(usermod_tg_cam INTERFACE)

target_sources(usermod_tg_cam INTERFACE
    ${CMAKE_CURRENT_LIST_DIR}/tg_cam.c
)

target_include_directories(usermod_tg_cam INTERFACE
    ${CMAKE_CURRENT_LIST_DIR}
)

target_link_libraries(usermod_tg_cam INTERFACE
    __idf_espressif__esp_video
    __idf_freertos
    __idf_heap
    __idf_esp_driver_jpeg
)

target_link_libraries(usermod INTERFACE usermod_tg_cam)

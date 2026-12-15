# tg_vision: JPEG + base64 for the assistant's eyes
#
# The JPEG encoder ships as a prebuilt archive whose target is created inside its own component,
# which is not visible from here, so the archive is linked by path.
set(TG_JPEG_LIB
    ${CMAKE_SOURCE_DIR}/managed_components/espressif__esp_new_jpeg/lib/${IDF_TARGET}/libesp_new_jpeg.a)

add_library(usermod_tg_vision INTERFACE)
target_sources(usermod_tg_vision INTERFACE
    ${CMAKE_CURRENT_LIST_DIR}/tg_vision.c
)
target_include_directories(usermod_tg_vision INTERFACE
    ${CMAKE_CURRENT_LIST_DIR}
    ${CMAKE_SOURCE_DIR}/managed_components/espressif__esp_new_jpeg/include
)
target_link_libraries(usermod_tg_vision INTERFACE
    usermod
    ${TG_JPEG_LIB}
)
target_link_libraries(usermod INTERFACE usermod_tg_vision)

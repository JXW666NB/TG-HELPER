add_library(usermod_tg_dec INTERFACE)

set(H264_COMPONENT "${CMAKE_SOURCE_DIR}/managed_components/espressif__esp_h264")

target_sources(usermod_tg_dec INTERFACE
    ${CMAKE_CURRENT_LIST_DIR}/tg_dec.c
)

target_include_directories(usermod_tg_dec INTERFACE
    ${CMAKE_CURRENT_LIST_DIR}
    ${CMAKE_CURRENT_LIST_DIR}/../tg_h264
    ${CMAKE_CURRENT_LIST_DIR}/../tg_mp4
    ${H264_COMPONENT}/interface/include
    ${H264_COMPONENT}/sw/include
    ${H264_COMPONENT}/port/include
)

target_link_libraries(usermod_tg_dec INTERFACE
    idf::esp_common
    idf::freertos
    ${CMAKE_BINARY_DIR}/esp-idf/espressif__esp_h264/libespressif__esp_h264.a
    usermod
)

target_link_libraries(usermod INTERFACE usermod_tg_dec)

add_library(usermod_tg_h264 INTERFACE)

set(H264_COMPONENT "${CMAKE_SOURCE_DIR}/managed_components/espressif__esp_h264")

target_sources(usermod_tg_h264 INTERFACE
    ${CMAKE_CURRENT_LIST_DIR}/tg_h264.c
)

target_include_directories(usermod_tg_h264 INTERFACE
    ${CMAKE_CURRENT_LIST_DIR}
    ${H264_COMPONENT}/interface/include
    ${H264_COMPONENT}/sw/include
    ${H264_COMPONENT}/port/include
)

# Link the component's own archive explicitly. Referencing it by target name did not carry its library
# search path into this plain INTERFACE library, and the link failed with "cannot find -lespressif__esp_h264"
# even though the archive had been built and was sitting in the build tree.
target_link_libraries(usermod_tg_h264 INTERFACE
    idf::esp_common
    idf::freertos
    ${CMAKE_BINARY_DIR}/esp-idf/espressif__esp_h264/libespressif__esp_h264.a
    usermod
)

target_link_libraries(usermod INTERFACE usermod_tg_h264)

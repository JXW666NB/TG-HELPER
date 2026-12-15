add_library(usermod_tg_audio INTERFACE)

target_sources(usermod_tg_audio INTERFACE
    ${CMAKE_CURRENT_LIST_DIR}/tg_audio.c
    ${CMAKE_CURRENT_LIST_DIR}/tg_audio_out.c
)

target_include_directories(usermod_tg_audio INTERFACE
    ${CMAKE_CURRENT_LIST_DIR}
    ${CMAKE_CURRENT_LIST_DIR}/../tg_input
    ${CMAKE_CURRENT_LIST_DIR}/../../components/esp_codec_dev/include
    ${CMAKE_CURRENT_LIST_DIR}/../../components/esp_codec_dev/device/include
    ${CMAKE_CURRENT_LIST_DIR}/../../components/esp_codec_dev/interface
)

target_link_libraries(usermod_tg_audio INTERFACE
    idf::esp_driver_i2s
    idf::esp_driver_gpio
    __idf_esp_codec_dev
    idf::freertos
    idf::esp_common
    usermod_tg_input
)

target_link_libraries(usermod INTERFACE usermod_tg_audio)

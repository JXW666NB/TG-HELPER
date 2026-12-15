add_library(usermod_tg_input INTERFACE)

target_sources(usermod_tg_input INTERFACE
    ${CMAKE_CURRENT_LIST_DIR}/tg_input.c
    ${CMAKE_CURRENT_LIST_DIR}/paj7620.c
    ${CMAKE_CURRENT_LIST_DIR}/paj7620_gesture.c
    ${CMAKE_CURRENT_LIST_DIR}/mpu6050.c
)

target_include_directories(usermod_tg_input INTERFACE
    ${CMAKE_CURRENT_LIST_DIR}
)

target_link_libraries(usermod_tg_input INTERFACE
    idf::esp_driver_i2c
    idf::esp_driver_gpio
    idf::newlib
    idf::esp_timer
    m
)

target_link_libraries(usermod INTERFACE usermod_tg_input)

add_library(usermod_tg_display INTERFACE)

target_sources(usermod_tg_display INTERFACE
    ${CMAKE_CURRENT_LIST_DIR}/tg_display.c
)

# The usermod root is included so headers can be written as "tg_devmgr/tg_devmgr.h" even in the slim (lamp) build,
# where not every module directory is on the include path.
target_include_directories(usermod_tg_display INTERFACE
    ${CMAKE_CURRENT_LIST_DIR}
    ${CMAKE_CURRENT_LIST_DIR}/../tg_board
    ${CMAKE_CURRENT_LIST_DIR}/..
)

# SPI master driver
target_link_libraries(usermod_tg_display INTERFACE
    idf::esp_driver_spi
    idf::esp_driver_gpio
)

target_link_libraries(usermod INTERFACE usermod_tg_display)

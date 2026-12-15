add_library(usermod_tg_bt INTERFACE)

target_sources(usermod_tg_bt INTERFACE
    ${CMAKE_CURRENT_LIST_DIR}/tg_bt.c
)

target_include_directories(usermod_tg_bt INTERFACE
    ${CMAKE_CURRENT_LIST_DIR}
)

# esp_hosted provides esp_hosted_bt_controller_init/enable (esp_hosted_misc.h)
target_link_libraries(usermod_tg_bt INTERFACE
    __idf_espressif__esp_hosted
)

target_link_libraries(usermod INTERFACE usermod_tg_bt)

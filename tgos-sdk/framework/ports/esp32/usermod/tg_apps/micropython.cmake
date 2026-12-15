# tg_apps: native (C) system applications
add_library(usermod_tg_apps INTERFACE)
target_sources(usermod_tg_apps INTERFACE
    ${CMAKE_CURRENT_LIST_DIR}/tg_apps.c
)
target_include_directories(usermod_tg_apps INTERFACE
    ${CMAKE_CURRENT_LIST_DIR}
)
target_link_libraries(usermod_tg_apps INTERFACE
    usermod
)
target_link_libraries(usermod INTERFACE usermod_tg_apps)

# tg_pkg: the .tgp package installer (no Python bindings; used by the console).
add_library(usermod_tg_pkg INTERFACE)

target_sources(usermod_tg_pkg INTERFACE
    ${CMAKE_CURRENT_LIST_DIR}/tg_pkg.c
)

target_include_directories(usermod_tg_pkg INTERFACE
    ${CMAKE_CURRENT_LIST_DIR}
    ${MICROPY_DIR}/lib/uzlib
)

target_link_libraries(usermod INTERFACE usermod_tg_pkg)


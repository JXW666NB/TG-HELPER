add_library(usermod_tg_sr INTERFACE)

target_sources(usermod_tg_sr INTERFACE
    ${CMAKE_CURRENT_LIST_DIR}/tg_sr.c
)

target_include_directories(usermod_tg_sr INTERFACE
    ${CMAKE_CURRENT_LIST_DIR}
    ${CMAKE_CURRENT_LIST_DIR}/../tg_audio
)

# esp-sr is a managed component, hence the espressif__ prefix on its target.
target_link_libraries(usermod_tg_sr INTERFACE
    __idf_espressif__esp-sr
    __idf_freertos
    __idf_heap
    usermod_tg_audio
)

target_link_libraries(usermod INTERFACE usermod_tg_sr)

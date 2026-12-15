# tg_rec: video recording (H.264 + audio into AVI)
add_library(usermod_tg_rec INTERFACE)
target_sources(usermod_tg_rec INTERFACE
    ${CMAKE_CURRENT_LIST_DIR}/tg_rec.c
)
target_include_directories(usermod_tg_rec INTERFACE
    ${CMAKE_CURRENT_LIST_DIR}
)
target_link_libraries(usermod_tg_rec INTERFACE
    usermod
    esp_muxer
)
target_link_libraries(usermod INTERFACE usermod_tg_rec)

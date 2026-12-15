# TG 智能台灯 L2 - slim TGOS core, grown in stages.
#
# Stage 1: device registry, memory helpers, display driver and the C boot hook that paints the panel self-test.
include(${CMAKE_CURRENT_LIST_DIR}/../tg_devmgr/micropython.cmake)
include(${CMAKE_CURRENT_LIST_DIR}/../tg_mem/micropython.cmake)
include(${CMAKE_CURRENT_LIST_DIR}/../tg_display/micropython.cmake)
include(${CMAKE_CURRENT_LIST_DIR}/../tg_lan/micropython.cmake)

# 唤醒词方案已放弃（esp-sr 从 flash 读模型会触发 RWDT 复位），台灯改用编码器按钮触发 AI 对话。
# 这里保留 usermod_tg_audio 这个别名，眼镜模块如果哪天重新加进来也不用改 cmake。
add_library(usermod_tg_audio INTERFACE)
target_link_libraries(usermod_tg_audio INTERFACE usermod_tg_board_l2)

# The panel is 160x128 on the lamp (the glasses use 160x80); tg_display.h takes these from the build.
add_compile_definitions(TG_DISP_W=160 TG_DISP_H=128)

add_library(usermod_tg_board_l2 INTERFACE)
target_sources(usermod_tg_board_l2 INTERFACE
    ${CMAKE_CURRENT_LIST_DIR}/tg_board_l2_boot.c
    ${CMAKE_CURRENT_LIST_DIR}/tg_l2_ui.c
    ${CMAKE_CURRENT_LIST_DIR}/tg_l2_lamp.c
      ${CMAKE_CURRENT_LIST_DIR}/tg_l2_audio.c
      ${CMAKE_CURRENT_LIST_DIR}/tg_l2_ai.c
      ${CMAKE_CURRENT_LIST_DIR}/tg_l2_music.c
  )
target_include_directories(usermod_tg_board_l2 INTERFACE
    ${CMAKE_CURRENT_LIST_DIR}
    ${CMAKE_CURRENT_LIST_DIR}/..
    ${CMAKE_CURRENT_LIST_DIR}/../../managed_components/espressif__cjson/cJSON
    ${IDF_PATH}/components/esp-tls
    ${IDF_PATH}/components/mbedtls/esp_crt_bundle/include
)
target_link_libraries(usermod_tg_board_l2 INTERFACE usermod_tg_display idf::driver idf::esp-tls idf::mbedtls __idf_espressif__cjson)
target_link_libraries(usermod INTERFACE usermod_tg_board_l2)

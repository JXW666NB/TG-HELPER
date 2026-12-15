# Top-level user C modules for TGOS.
# Build with -DUSER_C_MODULES=<this dir> (the build script does that).

# Board selection: the lamp build (TGOS_BOARD=L2) only needs the display/audio/assistant core - the P4-only
# camera, encoder and C5-hosted Wi-Fi modules are left out. The glasses build keeps the full list.
if(TGOS_BOARD STREQUAL "L2")
    include(${CMAKE_CURRENT_LIST_DIR}/tg_board/micropython_l2.cmake)
    return()
endif()

include(${CMAKE_CURRENT_LIST_DIR}/tg_devmgr/micropython.cmake)
include(${CMAKE_CURRENT_LIST_DIR}/tg_display/micropython.cmake)
include(${CMAKE_CURRENT_LIST_DIR}/tg_ota/micropython.cmake)
include(${CMAKE_CURRENT_LIST_DIR}/tg_c5ota/micropython.cmake)
include(${CMAKE_CURRENT_LIST_DIR}/tg_bt/micropython.cmake)
include(${CMAKE_CURRENT_LIST_DIR}/tg_ble/micropython.cmake)
include(${CMAKE_CURRENT_LIST_DIR}/tg_input/micropython.cmake)
include(${CMAKE_CURRENT_LIST_DIR}/tg_shell/micropython.cmake)
include(${CMAKE_CURRENT_LIST_DIR}/tg_portal/micropython.cmake)
include(${CMAKE_CURRENT_LIST_DIR}/tg_rec/micropython.cmake)
include(${CMAKE_CURRENT_LIST_DIR}/tg_recmgr/micropython.cmake)
include(${CMAKE_CURRENT_LIST_DIR}/tg_apps/micropython.cmake)
include(${CMAKE_CURRENT_LIST_DIR}/tg_vision/micropython.cmake)
# include(${CMAKE_CURRENT_LIST_DIR}/tg_h264/micropython.cmake)   # disabled: see tg_sr_unload measurement
include(${CMAKE_CURRENT_LIST_DIR}/tg_jobs/micropython.cmake)
include(${CMAKE_CURRENT_LIST_DIR}/tg_mem/micropython.cmake)
# include(${CMAKE_CURRENT_LIST_DIR}/tg_dec/micropython.cmake)   # disabled with tg_h264
include(${CMAKE_CURRENT_LIST_DIR}/tg_mp4/micropython.cmake)
include(${CMAKE_CURRENT_LIST_DIR}/tg_sdcard/micropython.cmake)
include(${CMAKE_CURRENT_LIST_DIR}/tg_storage/micropython.cmake)
include(${CMAKE_CURRENT_LIST_DIR}/tg_pkg/micropython.cmake)
include(${CMAKE_CURRENT_LIST_DIR}/tg_net/micropython.cmake)
include(${CMAKE_CURRENT_LIST_DIR}/tg_audio/micropython.cmake)
include(${CMAKE_CURRENT_LIST_DIR}/tg_kws/micropython.cmake)
include(${CMAKE_CURRENT_LIST_DIR}/tg_sr/micropython.cmake)
include(${CMAKE_CURRENT_LIST_DIR}/tg_cam/micropython.cmake)

include(${CMAKE_CURRENT_LIST_DIR}/tg_assistant/micropython.cmake)


include(boards/mpconfigboard_esp32s3_common.cmake)

# 8 MB PSRAM (octal) is what esp-sr needs for the wake engine; adjust the variant if the board ships 2/4 MB.
list(APPEND SDKCONFIG_DEFAULTS
    boards/sdkconfig.flash_qio_80m
    boards/sdkconfig.spiram_oct
    boards/TGOS_S3_L2/sdkconfig.tgos_l2
)

# Marks the L2 build for the usermod CMake and the C sources (see usermod/tg_board).
set(TGOS_BOARD "L2" CACHE STRING "TGOS target board")
add_compile_definitions(TGOS_BOARD_L2=1)

list(APPEND MICROPY_DEF_BOARD
    MICROPY_HW_BOARD_NAME="TGOS S3 L2 lamp"
)

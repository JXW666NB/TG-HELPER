# TGOS 新板模板：复制到 framework/ports/esp32/boards/TGOS_<NAME>/ 后修改。
# 参考：boards/TGOS_S3_L2（ESP32-S3）、boards/TGOS_P4（ESP32-P4，带 C5_WIFI 变体）。

# 二选一（按芯片选公共配置）：
include(boards/mpconfigboard_esp32s3_common.cmake)
# include(boards/mpconfigboard_esp32p4_common.cmake)

list(APPEND SDKCONFIG_DEFAULTS
    # S3 可选预设（按模块/板子实际情况删改）：
    boards/sdkconfig.flash_qio_80m
    boards/sdkconfig.spiram_oct
    # 本板配置（把 sdkconfig.template 复制为 sdkconfig.<name> 并改名）：
    boards/TGOS_<NAME>/sdkconfig.<name>
)

# 板型标识：用于 usermod 组件裁剪与 tg_board.h 选择（示例名 MYDEV）
set(TGOS_BOARD "MYDEV" CACHE STRING "TGOS target board")
add_compile_definitions(TGOS_BOARD_MYDEV=1)

# 屏幕几何：必须与 tg_board_mydev.h 的 TG_W/TG_H 一致
add_compile_definitions(TG_DISP_W=160 TG_DISP_H=128)

list(APPEND MICROPY_DEF_BOARD
    MICROPY_HW_BOARD_NAME="TGOS <NAME>"
)

# TGOS 新设备板级模板

把本目录复制为 `framework/ports/esp32/boards/TGOS_<NAME>/`，按你的硬件改：

1. `mpconfigboard.cmake`：选芯片公共配置（S3 用 `mpconfigboard_esp32s3_common.cmake`，P4 用 `mpconfigboard_esp32p4_common.cmake`）；设置 `TGOS_BOARD`、编译宏 `TGOS_BOARD_<NAME>`、屏幕宽高 `TG_DISP_W/TG_DISP_H`、`SDKCONFIG_DEFAULTS`、板名。
2. `mpconfigboard.h`：板名/MCU 名、REPL/USB/I2S/WiFi/BT 等板级开关。
3. `sdkconfig.template`：改名为 `sdkconfig.<name>`，按芯片/Flash/PSRAM/分区表/外设调整（只写与上游默认不同的项；参考 `TGOS_P4/sdkconfig.tgos_p4`、`TGOS_S3_L2/sdkconfig.tgos_l2`）。
4. `partitions.template.csv`：改名为 `partitions-<name>.csv`，按实际 Flash 大小规划（参考 `TGOS_P4/partitions-tgos.csv` 32MB、`TGOS_S3_L2/partitions-tgos-l2.csv` 16MB）。
5. `tg_board_mydev.h`：复制到 `framework/ports/esp32/usermod/tg_board/`，填屏幕/音频/输入/摄像头等引脚；并在 `tg_board.h` 增加 `#elif defined(TGOS_BOARD_MYDEV)` 分支。
6. 在 `usermod/micropython.cmake`（或你自己的精简清单，参考 `tg_board/micropython_l2.cmake`）挂接需要的组件与板级 C 文件。
7. 构建：`.\tools\build.ps1 -Board TGOS_<NAME> -MpyPath <mpy> -IdfPath <idf>`（从 `framework/ports/esp32/boards/` 拷贝后即可用板名构建）。

更详细的适配步骤见 `docs/PORTING.md`。

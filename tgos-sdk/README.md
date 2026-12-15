# TGOS SDK — 物联网设备 / 智能终端固件框架

**TGOS = RTOS 内核（ESP-IDF / FreeRTOS） + MicroPython 内核 融合的嵌入式固件框架。**
ESP-IDF 提供实时任务、驱动、Wi-Fi/BLE、协议栈、OTA 与硬件加速；MicroPython 提供 Python 应用运行时；TGOS 自研的 `usermod/tg_*` 组件把屏幕、音频、输入、联网、存储、设备管理、AI 助手等能力封装成 C 组件与 MicroPython 模块，并自带 C 系统 UI（`tg_shell`）与 Python 应用宿主（`tg_apps`）。

> 一套代码，板级配置驱动：改板级头文件、`sdkconfig`、分区表和组件清单，就能适配不同芯片、屏幕、控制器与外设。
> 本目录是一个**框架 + 参考板级配置 + 构建脚本 + 文档**，不是某个成品设备的整包源码；ESP-IDF 与 MicroPython 本体按脚本拉取/复用，不随包重复分发。

---

## 1. 这套框架里有什么

| 层次 | 内容 | 位置 |
|---|---|---|
| 实时内核 / 驱动 / 协议栈 | ESP-IDF **v5.5.6**（FreeRTOS、Wi-Fi、BLE、mbedTLS、I2S、SPI、SD、CSI、H.264 等） | 外部依赖（`-IdfPath` 或自动检测） |
| Python 运行时 | MicroPython（基线提交 `cbe3d6ae2c8c90a0860d271d1f2eb5a8caf2e958`）+ TGOS 的 qstr / 构建补丁 | 脚本拉取 + `framework/` 覆盖 |
| TGOS C 组件（usermod） | `tg_shell` `tg_display` `tg_audio` `tg_input` `tg_apps` `tg_devmgr` `tg_storage` `tg_sdcard` `tg_net` `tg_lan` `tg_portal` `tg_ble` `tg_bt` `tg_ota` `tg_c5ota` `tg_cam` `tg_vision` `tg_mp4` `tg_h264` `tg_dec` `tg_image` `tg_jobs` `tg_mem` `tg_pkg` `tg_rec` `tg_recmgr` `tg_kws` `tg_sr` `tg_assistant` `tg_board` | `framework/ports/esp32/usermod/` |
| TGOS Python 模块 | `tgos_boot` `tgos_host` `tg_tools` `tg_pc_link` `tg_ble_svc` `https` `websocket` `mqtt` 等 | `framework/ports/esp32/modules/` |
| 板级配置 | 屏幕尺寸/引脚/外设、Kconfig、分区表、变体（WiFi 协处理器） | `framework/ports/esp32/boards/TGOS_P4/`、`TGOS_S3_L2/` |
| 应用规范 | Python APP（`/sd/Apps/<id>/app.py`）与原生页规范 | `framework/TGOS_APP_DESIGN.md`、`docs/APP_DEVELOPMENT.md` |
| 构建脚本 | 拉取/覆盖/构建/刷机（Windows PowerShell） | `tools/` |
| 适配模板 | 新板级目录模板（屏幕/引脚/分区/Kconfig） | `examples/boards/TGOS_TEMPLATE/` |
| 网关 N1（ESP32 经典版） | 独立 ESP-IDF 工程：UDP 发现/绑定、子设备注册表、`/gateway/*`、SSD1306 OLED | `gateways/N1/` |

## 2. 已提供的参考设备（三套不同芯片 / 屏幕 / 外设）

| 参考设备 | 芯片 | 无线 | 屏幕 | 主要外设 | 板级目录 |
|---|---|---|---|---|---|
| **TG GLASS ULTRA 智能眼镜** | ESP32-P4 | ESP32-C5（ESP-Hosted over SDIO） | 0.96" ST7735S，160×80 | ES8311 音频、OV5647 摄像头、PAJ7620 手势 + MPU6050、SD 卡、32 MB PSRAM / 32 MB Flash | `ports/esp32/boards/TGOS_P4`（变体 `C5_WIFI`） |
| **TG 智能台灯 L2** | ESP32-S3 | 片上 Wi-Fi | 1.8" ST7735S，160×128 | MAX98357A + INMP441、WS2812、舵机、编码器按键 | `ports/esp32/boards/TGOS_S3_L2` |
| **TG 智能网关 N1** | ESP32 经典版 / ESP32-S3 / ESP32-C3（4MB/8MB） | 片上 Wi-Fi | 0.96" SSD1306 OLED，128×64（I²C，S3/C3 自动探测引脚） | 无（纯网关 + 时钟/天气/设备/网络四页中文 UI，内嵌 GB2312 字库） | `gateways/N1/`（独立 ESP-IDF 工程，不跑 MicroPython；N1-0.4.0 三目标） |

两者共用同一套 usermod：`TGOS_BOARD=L2` 时裁剪掉 P4 专用的摄像头/编码/C5-Hosted 组件，只保留显示、音频、设备管理、LAN 等核心（见 `usermod/micropython.cmake` 与 `tg_board/micropython_l2.cmake`）。

N1 是**独立 ESP-IDF 工程**（`gateways/N1/`）：只负责 TGOS 局域网发现/绑定、子设备注册表与按名字转发、OLED 状态显示；不依赖 MicroPython。TGH 绑定 N1 后只保留这一条网关绑定，台灯等子设备由 N1 接管（入网/密钥/在线检测），TG Home 与 AI 只需按设备名控制 —— 详见 [`gateways/N1/README.md`](gateways/N1/README.md)。

## 3. 快速开始

### 前置环境（已验证）

- Windows 10/11 x64、PowerShell 5.1+、Git；
- **ESP-IDF v5.5.6** 及工具链（本机验证路径：`D:\esp\esp-idf-5.5.6`、`D:\esp\espressif`）；
- MicroPython 基线源码树（本机验证路径：`D:\esp\micropython`；或由 `setup.ps1` 自动拉取）。

### 1）准备源码树

```powershell
# 方式 A：复用本机已有的 MicroPython 树（会把 framework/ 覆盖进去，原有不同文件自动备份 .pre-tgos.bak）
.\tools\setup.ps1 -MpyPath D:\esp\micropython -IdfPath D:\esp\esp-idf-5.5.6

# 方式 B：从零拉取（克隆 MicroPython 基线提交 → 覆盖 TGOS → 初始化必要子模块）
.\tools\setup.ps1 -WorkDir D:\tgos-work
```

`setup.ps1` 会：拉取/检查 MicroPython 基线 → 应用 `framework/` 覆盖层 → 初始化 `lib/berkeley-db-1.xx`、`lib/micropython-lib` 等必要子模块 → 输出 IDF/MicroPython 路径。
ESP-IDF 不随包分发；若本机没有，请用乐鑫官方安装器安装 **v5.5.6**（或 `git clone -b v5.5.6 https://github.com/espressif/esp-idf.git` 后运行 `install.ps1`）。

### 2）构建

```powershell
# 眼镜（ESP32-P4 + C5 Wi-Fi 协处理器）
.\tools\build.ps1 -Board TGOS_P4 -Variant C5_WIFI -MpyPath D:\esp\micropython -IdfPath D:\esp\esp-idf-5.5.6

# 台灯（ESP32-S3，片上 Wi-Fi）
.\tools\build.ps1 -Board TGOS_S3_L2 -MpyPath D:\esp\micropython -IdfPath D:\esp\esp-idf-5.5.6
```

### 3）烧录

```powershell
.\tools\build.ps1 -Board TGOS_P4 -Variant C5_WIFI -MpyPath D:\esp\micropython -IdfPath D:\esp\esp-idf-5.5.6 -Flash -Port COM8
```

首次构建会由 ESP-IDF Component Manager 拉取 `ports/esp32/managed_components`（esp-sr、esp_codec_dev、esp_video 等，约 0.5 GB，需联网）；`mpy-cross` 已提供预编译 Windows 可执行文件（`tools/prebuilt/mpy-cross.exe`，可用 `-MpyCross` 覆盖）。

> 详细构建参数、环境变量模板、常见坑见 [`docs/BUILD.md`](docs/BUILD.md)；屏幕/芯片/外设适配见 [`docs/PORTING.md`](docs/PORTING.md)；整体设计见 [`docs/ARCHITECTURE.md`](docs/ARCHITECTURE.md)。

## 4. 适配新设备：改哪里

1. **板级目录**：复制 `examples/boards/TGOS_TEMPLATE/` 到 `framework/ports/esp32/boards/<你的板名>/`；填写 `mpconfigboard.cmake`（芯片公共配置、`TGOS_BOARD`、屏幕宽高）、`mpconfigboard.h`、`sdkconfig.<板名>`、分区表。
2. **引脚/外设**：在 `framework/ports/esp32/usermod/tg_board/tg_board_<设备>.h` 定义屏幕/音频/输入/摄像头等引脚，并在 `tg_board.h` 里按 `TGOS_BOARD_*` 选择；板级专有初始化写成 `tg_board_<设备>_*.c`，在 `usermod/micropython.cmake`（或 `tg_board/micropython_l2.cmake` 这类裁剪清单）里挂接。
3. **屏幕**：`TG_W/TG_H`、`TG_PIN_*` 在板级头文件里改；当前显示驱动为 ST7735S 初始化序列（`usermod/tg_display/tg_display.c`），换 ST7789/ILI9341 等只需替换该控制器的初始化/偏移/反色/MADCTL 逻辑，上层 `tg_shell` 与 Python 绘图 API 不变。
4. **外设/控制器**：按组件边界加 C 文件 + `micropython.cmake`（`target_sources` / `target_include_directories` / `target_link_libraries`），不碰上层应用。
5. **构建**：`build.ps1 -Board <你的板名>`；`-Variant` 仅在该板定义了 `mpconfigvariant_*.cmake` 时需要。

## 5. 目录结构

```
tgos-sdk/
├─ README.md                 本文件
├─ UPSTREAM.txt              基线版本记录（MicroPython 提交 / ESP-IDF 版本）
├─ VERSION                   SDK 版本
├─ LICENSE                   TGOS SDK 许可（MIT）
├─ THIRD_PARTY_NOTICES.md    第三方组件声明
├─ framework/                ← 覆盖到 MicroPython 源码树的 TGOS 文件（repo 相对路径）
│  ├─ MANIFEST.txt           覆盖文件清单（apply-overlay 使用）
│  ├─ CHECKSUMS.sha256       完整性校验
│  ├─ TGOS_APP_DESIGN.md     TGOS 应用设计规范（Python APP / 原生页）
│  ├─ ports/esp32/usermod/   TGOS C 组件（tg_*）
│  ├─ ports/esp32/boards/    TGOS_P4、TGOS_S3_L2 板级配置
│  ├─ ports/esp32/modules/   TGOS Python 模块
│  ├─ ports/esp32/components/esp_codec_dev 等
│  ├─ py/                    qstr 预处理 / MicroPython 构建补丁
│  └─ tools/                 TGOS 开发/演示工具（apps、btprobe、c5fw、tgp_pack…）
├─ docs/                     架构、构建、移植、应用开发文档
├─ tools/                    setup.ps1 / apply-overlay.ps1 / build.ps1 / prebuilt/mpy-cross.exe
├─ gateways/N1/              网关 N1（ESP32 经典版 + SSD1306，独立 ESP-IDF 工程）
└─ examples/boards/TGOS_TEMPLATE/  新设备板级配置模板
```

## 6. 许可与第三方

- TGOS SDK 自研部分：MIT（见 `LICENSE`）。
- MicroPython：MIT；ESP-IDF：Apache-2.0；`esp_codec_dev`、`esp-sr` 等 Espressif 组件：Apache-2.0（各自文件头/`LICENSE` 为准）；`zl38063` 固件等第三方文件保留其原始许可。
- 详见 `THIRD_PARTY_NOTICES.md`。ESP-IDF 与 MicroPython 本体不随本包分发，由使用者按其许可各自获取。

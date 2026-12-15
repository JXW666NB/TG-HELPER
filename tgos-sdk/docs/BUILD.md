# 构建与刷机（BUILD）

> 本文件同时是 `tools/build.ps1` 的说明。脚本里的环境变量与实测成功的构建命令一致；本机（Windows 10/11）验证路径：ESP-IDF `D:\esp\esp-idf-5.5.6`、工具 `D:\esp\espressif`、MicroPython `D:\esp\micropython`。

## 1. 环境要求

| 项 | 要求 | 说明 |
|---|---|---|
| 系统 | Windows 10/11 x64（脚本为 PowerShell；Linux/macOS 可按 §4 手工命令移植） | |
| ESP-IDF | **v5.5.6**（ESP32-P4 / ESP32-S3 支持） | 官方安装器或 git clone + `install.ps1`；需要 `IDF_TOOLS_PATH` 下工具链（riscv32-esp-elf / xtensa-esp-elf、cmake、ninja 等） |
| MicroPython | 基线提交 `cbe3d6ae2c8c90a0860d271d1f2eb5a8caf2e958` + 本包 `framework/` 覆盖 | `setup.ps1` 自动克隆/覆盖 |
| Git | 任意较新版本 | 拉取 MicroPython 与子模块 |
| Python | 3.9+（ESP-IDF 自带 Python 环境即可） | `idf.py` 由 IDF Python 执行 |
| mpy-cross | 预编译 `tools/prebuilt/mpy-cross.exe`（或自备 `MICROPY_MPYCROSS`） | 官方 mpy-cross 需与 MicroPython 源码匹配；预编译即本基线版本 |
| 网络 | 首次构建需联网拉 `managed_components`（约 0.5 GB） | 已配置 `IDF_COMPONENT_MANAGER=1`；离线时需提前准备组件缓存 |

## 2. 脚本用法

### 2.1 `setup.ps1` — 准备源码树

```powershell
# 复用已有 MicroPython 树（把 framework/ 覆盖进去；不同的原文件备份为 *.pre-tgos.bak）
.\tools\setup.ps1 -MpyPath D:\esp\micropython -IdfPath D:\esp\esp-idf-5.5.6

# 从零准备：克隆 MicroPython 基线 → 覆盖 TGOS → 初始化必要子模块
.\tools\setup.ps1 -WorkDir D:\tgos-work -IdfPath D:\esp\esp-idf-5.5.6

# 其它选项
.\tools\setup.ps1 -WorkDir D:\tgos-work -Force        # 重新覆盖（已存在则覆盖）
.\tools\setup.ps1 -WorkDir D:\tgos-work -SkipSubmodules  # 子模块自己准备
```

参数：`-MpyPath`（已有源码树）、`-WorkDir`（默认 `tgos-sdk\.work`）、`-IdfPath`（仅记录/输出；不 clone IDF）、`-BaseCommit`（默认锁定提交）、`-Force`（强制重新覆盖）、`-SkipSubmodules`。

它会做：

1. 检查/克隆 MicroPython（`https://github.com/micropython/micropython.git`）到基线提交；
2. 按 `framework/MANIFEST.txt` 覆盖/新增文件（`tools/apply-overlay.ps1` 可单独执行）；
3. 初始化必要子模块（`lib/berkeley-db-1.xx`、`lib/micropython-lib`）；
4. 写入 `.tgos-sdk-overlay` 标记并打印后续构建命令。

> **ESP-IDF 不自动下载**（体积大、需安装工具链）。请先安装 v5.5.6；`build.ps1` 会按 `-IdfPath` → `$env:IDF_PATH` → `D:\esp\esp-idf-5.5.6` 顺序查找。

### 2.2 `apply-overlay.ps1` — 单独覆盖

```powershell
.\tools\apply-overlay.ps1 -MpyPath D:\esp\micropython           # 默认只覆盖差异文件
.\tools\apply-overlay.ps1 -MpyPath D:\esp\micropython -Force    # 全部重写
.\tools\apply-overlay.ps1 -MpyPath D:\esp\micropython -DryRun   # 只看会改什么
```

覆盖前会把已存在且内容不同的文件备份为 `<文件>.pre-tgos.bak`（避免丢原始 MicroPython 文件）；新文件直接写入。可用 `tools\verify-framework.ps1` 校验 `framework/` 完整性（SHA256）。

### 2.3 `build.ps1` — 构建 / 刷机

```powershell
# 眼镜（ESP32-P4 + C5 WiFi 协处理器；变体必须为 C5_WIFI）
.\tools\build.ps1 -Board TGOS_P4 -Variant C5_WIFI -MpyPath D:\esp\micropython -IdfPath D:\esp\esp-idf-5.5.6

# 台灯（ESP32-S3，无变体）
.\tools\build.ps1 -Board TGOS_S3_L2 -MpyPath D:\esp\micropython -IdfPath D:\esp\esp-idf-5.5.6

# 构建并烧录（端口按实际改；眼镜常用 COM8，台灯常用 COM6）
.\tools\build.ps1 -Board TGOS_P4 -Variant C5_WIFI -MpyPath D:\esp\micropython -IdfPath D:\esp\esp-idf-5.5.6 -Flash -Port COM8

# 只看参数/环境（不实际构建）
.\tools\build.ps1 -Board TGOS_P4 -Variant C5_WIFI -MpyPath D:\esp\micropython -IdfPath D:\esp\esp-idf-5.5.6 -DryRun
```

常用参数：

| 参数 | 说明 |
|---|---|
| `-Board` | 板级目录名（默认 `TGOS_P4`；必须存在于 `<MpyPath>\ports\esp32\boards\`） |
| `-Variant` | 板级变体（如 `C5_WIFI`）；`TGOS_P4` 缺省即 `C5_WIFI`；`TGOS_S3_L2` 不传 |
| `-MpyPath` | MicroPython 源码树（默认 `$env:TGOS_MPY_PATH` → `tgos-sdk\.work\micropython` → `D:\esp\micropython`） |
| `-IdfPath` | ESP-IDF 路径（默认 `$env:IDF_PATH` → `D:\esp\esp-idf-5.5.6`） |
| `-ToolsPath` | IDF 工具目录（默认 `$env:IDF_TOOLS_PATH` → `D:\esp\espressif`） |
| `-BuildDir` | 构建目录（默认 `<MpyPath>\build-<Board>`） |
| `-MpyCross` | mpy-cross 可执行文件（默认 `tools\prebuilt\mpy-cross.exe`，其次 `<MpyPath>\mpy-cross\build\mpy-cross.exe`） |
| `-Flash` / `-Port` | 构建后调用 `idf.py -p <Port> flash` |
| `-Clean` | 删除构建目录后全量重建（`-BuildDir` 必须显式给出或确认） |
| `-Menuconfig` | 先 `idf.py menuconfig` 再构建 |
| `-DryRun` | 打印解析后的命令与环境变量，不执行 |

脚本自动做的环境准备（与实测构建一致）：

- 设置 `IDF_PATH`、`IDF_TOOLS_PATH`、`IDF_PYTHON_ENV_PATH`（在 `tools\python_env\` 下自动找 `idf5.5_py3.12_env` 等）、`ESP_IDF_VERSION=5.5`、`IDF_VER=v5.5.6`、`ESP_ROM_ELF_DIR`（在 `tools\esp-rom-elfs\` 下找）；
- 把工具链（riscv32-esp-elf / xtensa-esp-elf）、cmake、ninja、idf-exe、python_env\Scripts、`IDF\tools` 加入 `PATH`；
- 设置 `MICROPY_MPYCROSS`、`CL=/utf-8`、`PYTHONUTF8=1`、`IDF_COMPONENT_MANAGER=1`、`IDF_CCACHE_ENABLE=0`、`NINJAFLAGS=-j 2`（可按机器调整）、`TMP/TEMP`；
- 调用 `idf.py -C <MpyPath>\ports\esp32 -B <BuildDir> -D MICROPY_BOARD=<Board> [-D MICROPY_BOARD_VARIANT=<Variant>] -D USER_C_MODULES=<MpyPath>/ports/esp32/usermod build`。
- 每次重新配置都要带 `-D MICROPY_BOARD` / `-D MICROPY_BOARD_VARIANT` / `-D USER_C_MODULES`，否则 CMake 可能回落到默认板（脚本总会带上）。

### 2.4 `tools/verify-framework.ps1`

校验 `framework/` 文件与 `CHECKSUMS.sha256` 一致（发布/拷贝后自检）。

## 3. 手工构建（不经脚本 / 其它系统）

```powershell
$idf = "D:\esp\esp-idf-5.5.6"; $mp = "D:\esp\micropython"
$env:IDF_PATH = $idf; $env:IDF_TOOLS_PATH = "D:\esp\espressif"
$env:IDF_PYTHON_ENV_PATH = "D:\esp\espressif\python_env\idf5.5_py3.12_env"
$env:ESP_IDF_VERSION = "5.5"; $env:IDF_VER = "v5.5.6"
$env:ESP_ROM_ELF_DIR = "D:\esp\espressif\tools\esp-rom-elfs\20260528\"
$env:MICROPY_MPYCROSS = "$mp\mpy-cross\build\mpy-cross.exe"
$env:CL = "/utf-8"; $env:PYTHONUTF8 = "1"
$env:IDF_COMPONENT_MANAGER = "1"; $env:IDF_CCACHE_ENABLE = "0"; $env:NINJAFLAGS = "-j 2"
$env:TMP = "D:\temp\tmp-l2"; $env:TEMP = "D:\temp\tmp-l2"
$env:PATH = @(
  "D:\esp\espressif\tools\riscv32-esp-elf\esp-14.2.0_20260121\riscv32-esp-elf\bin",
  "D:\esp\espressif\tools\cmake\3.30.2\bin",
  "D:\esp\espressif\tools\ninja\1.12.1",
  "D:\esp\espressif\tools\idf-exe\1.0.3",
  "D:\esp\espressif\python_env\idf5.5_py3.12_env\Scripts",
  "$idf\tools"
) -join ";" | ForEach-Object { $_ + ";" + $env:PATH }
$pyidf = "D:\esp\espressif\python_env\idf5.5_py3.12_env\Scripts\python.exe"
& $pyidf "$idf\tools\idf.py" -C "$mp\ports\esp32" -B "$mp\build-tgos-556" `
    -D MICROPY_BOARD=TGOS_P4 -D MICROPY_BOARD_VARIANT=C5_WIFI `
    -D USER_C_MODULES="$mp/ports/esp32/usermod" build
```

台灯：把 `TGOS_P4`/`C5_WIFI` 换成 `TGOS_S3_L2`（无变体），`-B` 用 `build-tgos-l2`，工具链用 `xtensa-esp-elf`（脚本会自动同时挂两种工具链）。
更简单的做法：`tgos_build.ps1` 是眼镜构建的原始脚本（硬编码路径），可参考。

## 4. 刷机注意事项（踩过的坑）

1. **不要用管道截断 esptool 输出**（如 `| Select-Object -First N`）：管道会提前关闭导致镜像只写一半，设备黑屏。用 `*>` 重定向日志文件，结束后确认出现 `Hash of data verified` / `Done`。`build.ps1 -Flash` 不会截断输出。
2. **串口探针会复位设备**：打开 COM 口会拉 DTR/RTS，板子重启一次；只想看状态用 HTTP（`/ctl` 等），不要反复开合串口。
3. 刷机前确认端口/芯片：眼镜 P4（`esp32p4`，32 MB Flash）、台灯 S3（`esp32s3`，16 MB Flash）；用 `build.ps1 -Flash -Port COMx` 时由 `idf.py` 按 sdkconfig 选择参数。
4. 更换分区表/Flash 大小后，首次烧录建议整片擦除/烧录 bootloader+分区表+app（`idf.py flash` 会写全部镜像）；只写 app 时注意偏移与分区表一致。
5. 串口日志里的 `rst:0x1 (POWERON)` 可能是探针复位，不一定是固件崩溃。

## 5. 常见问题

| 现象 | 原因/处理 |
|---|---|
| `micropython-lib not initialized` | 子模块没初始化：`git -C <MpyPath> submodule update --init --depth 1 lib/micropython-lib`（或重跑 `setup.ps1` 不加 `-SkipSubmodules`） |
| `Could not find a package configuration file provided by ...` / 组件缺失 | 首次配置需联网让 Component Manager 拉 `ports/esp32/managed_components`；检查 `IDF_COMPONENT_MANAGER=1` 与网络/代理，或准备离线组件缓存 |
| `mpy-cross` 相关错误 / 编码错误 | 设置 `CL=/utf-8`；`MICROPY_MPYCROSS` 指向 `tools\prebuilt\mpy-cross.exe` |
| CMake 报 `IDF_VER`/`ESP_IDF_VERSION` | 脚本会自动设置；手工构建时设 `ESP_IDF_VERSION=5.5`、`IDF_VER=v5.5.6` |
| 构建目录残留旧配置（改了板/变体不生效） | 用新 `-BuildDir` 或 `-Clean`；确认 `-D MICROPY_BOARD...` 每次带上 |
| 内存不足/链接失败 | 看是否同时启用了所有 P4 组件；精简板参考 `tg_board/micropython_l2.cmake`；调整 PSRAM/任务栈 |
| 刷机后黑屏 | 先看串口日志；确认分区表/Flash 大小/lcd 引脚与 `tg_board` 一致；确认是整包烧录 |

更完整的环境记录与历史坑见 `framework/docs/build-flash.md`、`framework/docs/audio.md`、`framework/docs/filesystem.md`。

# TG 智能网关 N1（ESP32 经典版 / ESP32-S3 / ESP32-C3 + SSD1306 128×64，固件 N1-0.4.0）

N1 是 TGOS 生态里的 **局域网设备中枢 / 网关**：电脑（TG Helper）只绑定 N1 一台设备；台灯 L2 等 TGOS 设备由 N1 负责发现、入网（join/bind）、密钥保管、在线检测与按名字转发控制。PC 不保存子设备 IP、端口或密钥。

> 与眼镜 / 台灯不同，N1 是独立的 **ESP-IDF 原生工程**（不跑 MicroPython），因为它的职责只有网络、注册表与 OLED 状态显示；不需要 MicroPython 运行时。
>
> **N1-0.4.0 起同一套源码支持三个目标**：ESP32 经典版、ESP32-S3 Super Mini、ESP32-C3 Super Mini。
> - ESP32 经典版：原 N1 板（OLED SDA=21 / SCL=22），已实机验证。
> - **ESP32-S3 Super Mini：已实机验证**（N1-0.4.0：启动/Wi-Fi/UDP/TGH 绑定/接管台灯 L2/控制；OLED 当时未接，无屏路径已跑通，接屏路径见下）。
> - **ESP32-C3 Super Mini：同一源码 `set-target esp32c3` 编译通过**；本机没有 C3 板，**尚未实机验证**（引脚自动探测逻辑与 S3 共用，C3 板接上后如屏不亮请把 SDA/SCL 接线告诉我）。

## 1. 角色

| 角色 | 说明 |
|---|---|
| **设备角色**（对电脑） | 和台灯相同的 TGOS 发现/入职/绑定协议：UDP 9999 广播 `kind="gateway"`、端口 1225 提供 `/info` `/bind` `/unbind`；绑定后每次开机用 `key_id` 对暗号（`tg_accept`）。 |
| **网关角色**（对子设备） | 维护子设备注册表（名称/类型/IP/密钥，最多 8 台，存 NVS `tgos_hub`）；扫描/接管子设备、按名字转发 `/cmd`、代理 `/state`、移除时让子设备 `/unbind`。 |

## 2. 硬件与接线

### 2.1 三种板子

| 板子 | 芯片 / Flash | USB / 串口 | 烧录偏移 | OLED I2C |
|---|---|---|---|---|
| **ESP32 经典版**（原 N1） | ESP32-D0WD-V3，4 MB | CH340（如 `COM17`） | bootloader `0x1000` | 固定 **SDA=GPIO21 / SCL=GPIO22** |
| **ESP32-S3 Super Mini** | ESP32-S3（QFN56），**8 MB** | 原生 USB-Serial/JTAG（如 `COM18`） | bootloader **`0x0`** | **自动探测**（优先 GPIO8/9、5/6、6/7、4/5…） |
| **ESP32-C3 Super Mini** | ESP32-C3，4 MB | 原生 USB-Serial/JTAG | bootloader **`0x0`** | **自动探测**（优先 GPIO8/9、5/6、6/7、4/5…） |

- SSD1306 128×64 OLED：地址 **0x3C**（自动探测也会试 0x3D），3.3 V 供电，SDA/SCL 接对应 GPIO
- **没有接 OLED 也能工作**：串口打印 `no OLED, gateway still running`，网关 / HTTP / UDP 功能照常
- 接线：`VCC→3.3V`、`GND→GND`、`SDA→所选 GPIO`、`SCL→所选 GPIO`
  - **推荐接法（C3/S3 Super Mini）**：`SDA=GPIO8`、`SCL=GPIO9`（自动探测第一候选；GPIO9 同时是 BOOT 键，外接 OLED 上拉不影响正常启动）
  - 备选：`SDA=GPIO5 / SCL=GPIO6`（不占 8/9，避开板载 LED/BOOT）；自动探测候选：`{8,9} {5,6} {6,7} {4,5} {3,4} {2,3} {1,2} {0,1} {10,9}`，S3 还含 `{11,12} {13,14} {15,16} {17,18} {21,18}`，C3 还含 `{10,8} {20,21}`
  - 也可以直接在 `main/n1_main.c` 把 `OLED_SDA/OLED_SCL` 改成固定引脚（`-1` 表示自动探测）
- **S3 Super Mini 蓝灯**：板上蓝色小灯在仅 USB 供电、未接电池时会**高速爆闪**，属电池/充电指示电路（社区已知，程序关不掉），不是 N1 固件行为；N1 代码不驱动任何 LED，I2C 自动探测只在开机扫描约 0.6 s
- **不要同时给两台 `网关N1` 上电**：新旧 N1 同名会同时出现在扫描结果里；换板后旧 N1 请断电/收好

### 2.2 OLED UI（`main/n1_ui.c`，`N1-0.3.0` 起中文版）

128×64 单色屏没有图形库，全部用像素/线段/圆角/七段数字等小图元自绘，带开机动画与左右滑动转场。**界面中文化 + 内嵌 GB2312 点阵字库**：

- 字库：`main/tg_font_cn12.h`（12×12，中文正文/设备名/状态）+ `main/tg_font_cn16.h`（16×16，页面标题/启动副标题/星期/空态主文案）
  - **GB2312 全字库 7445 字**（6763 汉字 + 682 符号），UTF-8 文本按码点查表；ASCII/数字/时间仍用 5×7 点阵 + 七段大数字
  - 生成脚本：`tools/gen_cn_fonts.py`（从 Windows `simhei.ttf` 栅格化 + 居中 + 二值化；如需换成思源黑体等 OFL 字体，改脚本里的 `FONT_PATH` 重新生成即可）
  - GB2312 覆盖不到的极少数生僻字 / emoji 会显示 `?`；设备名为空时回退为 `LAMP #1` 这类 `KIND #N`

| 页面 | 内容 |
|---|---|
| **启动画面** | `TGOS` 大字 + `N1` 徽标 + `智能网关` + 进度条（约 2.2 秒） |
| **时钟** | 大号七段数字 `HH:MM`（冒号闪烁）、`周二 12/15`（16×16 星期 + 日期）、底部 `1 台设备` + `已连接/未绑定` + 家/设备图标；顶部「TGOS N1」徽标 + 信号图标 + 页指示点 |
| **天气** | 大号温度（`-1°C` / `12°C`）、中文天气状况（`阴/多云/晴/小雨/中雨/大雨/阵雨/小雪/大雪/雷阵雨/雾/霾/大风`，未识别时回退英文）、`湿度 35%`、`风速 8KM/H`；数据来自 `wttr.in`（10 分钟刷新，失败显示 `暂无天气 / 联网后自动获取` 并 60 秒重试） |
| **设备** | 中文设备名（如 `台灯L2`、`客厅灯`）卡片：在线实心点 / 离线空心点、`在线/离线`；最多显示 3 张卡片，右上角 `在线数/总数` 显示总台数；空态显示 `暂无设备` + `在 TG Home 中添加`（未绑定时为 `请先配对 N1`） |
| **网络** | `WiFi` SSID、`IP`、`信号`（dBm + 信号条）、`网关 已连接/未绑定` |

自动轮播：时钟 7s → 天气 5s → 设备 5s → 网络 5s → 时钟；仅当画面像素变化时才刷 I²C，转场为 8 帧滑动（约 200ms）。
时钟使用 SNTP（`ntp.aliyun.com` / `cn.pool.ntp.org`，时区 `CST-8`）；OLED 亮度对比度沿用 SSD1306 初始化值。
预览图见 [`ui-preview.png`](ui-preview.png)（与固件 `n1_ui.c` 相同的布局/字体/图元绘制；实际屏幕为实时数据）。

## 3. 构建与烧录（三目标）

环境：ESP-IDF **v5.5.6**（`IDF_PATH=D:\esp\esp-idf-5.5.6`，工具链在 `D:\esp\espressif`）。

```powershell
$idf = 'D:\esp\esp-idf-5.5.6'; $tools = 'D:\esp\espressif'
$env:IDF_PATH = $idf; $env:IDF_TOOLS_PATH = $tools
$env:IDF_PYTHON_ENV_PATH = "$tools\python_env\idf5.5_py3.12_env"
$env:ESP_IDF_VERSION = '5.5'; $env:IDF_VER = 'v5.5.6'
$env:ESP_ROM_ELF_DIR = "$tools\tools\esp-rom-elfs\20260528\"
$env:IDF_COMPONENT_MANAGER = '0'
$env:TMP = 'D:\temp\buildtmp'; $env:TEMP = 'D:\temp\buildtmp'
$env:PATH = (@("$tools\tools\xtensa-esp-elf\esp-14.2.0_20260121\xtensa-esp-elf\bin",
               "$tools\tools\riscv32-esp-elf\esp-14.2.0_20260121\riscv32-esp-elf\bin",
               "$tools\tools\cmake\3.30.2\bin", "$tools\tools\ninja\1.12.1",
               "$tools\tools\idf-exe\1.0.3") -join ';') + ';' + $env:PATH
$pyidf = "$tools\python_env\idf5.5_py3.12_env\Scripts\python.exe"

# 选目标（只需一次；之后 build 即可）
& $pyidf "$idf\tools\idf.py" -C "<本目录>" set-target esp32     # 经典 ESP32
# & $pyidf "$idf\tools\idf.py" -C "<本目录>" set-target esp32s3  # S3 Super Mini (8MB)
# & $pyidf "$idf\tools\idf.py" -C "<本目录>" set-target esp32c3  # C3 Super Mini (4MB)
& $pyidf "$idf\tools\idf.py" -C "<本目录>" build
```

`sdkconfig.defaults` 为公共项；`sdkconfig.defaults.esp32` / `.esp32s3` / `.esp32c3` 由 IDF 按目标自动叠加（Flash 大小、USB-Serial/JTAG 控制台）。**分区统一用 `partitions.csv`**：nvs `0x9000`(24K)、phy_init `0xf000`(4K)、factory app `0x10000`(**3 MB**)。

烧录（按 `build/flash_args`；**S3/C3 的 bootloader 在 `0x0`，不是 `0x1000`**）：

```powershell
# 经典 ESP32（4MB）
& $pyidf -m esptool --chip esp32 -p COM17 -b 460800 --before default_reset --after hard_reset `
    write_flash --flash_mode dio --flash_freq 40m --flash_size 4MB `
    0x1000  build\bootloader\bootloader.bin `
    0x8000  build\partition_table\partition-table.bin `
    0x10000 build\tgos_n1.bin

# ESP32-S3 Super Mini（8MB，如 COM18）
& $pyidf -m esptool --chip esp32s3 -p COM18 -b 460800 --before default_reset --after hard_reset `
    write_flash --flash_mode dio --flash_freq 80m --flash_size 8MB `
    0x0     build\bootloader\bootloader.bin `
    0x8000  build\partition_table\partition-table.bin `
    0x10000 build\tgos_n1.bin

# ESP32-C3 Super Mini（4MB，端口按实际 COM 口）
& $pyidf -m esptool --chip esp32c3 -p COMx -b 460800 --before default_reset --after hard_reset `
    write_flash --flash_mode dio --flash_freq 80m --flash_size 4MB `
    0x0     build\bootloader\bootloader.bin `
    0x8000  build\partition_table\partition-table.bin `
    0x10000 build\tgos_n1.bin
```

N1-0.3.0 起中文字库使 app 约 1.3–1.4 MB，原来的 1 MB 单 app 分区放不下：**从旧固件升级时必须先烧一次 `0x8000` 的分区表**（NVS `0x9000` 不受影响，Wi-Fi/绑定/子设备保留），再刷 `0x10000` app；之后只刷 app 即可。
换新板（S3/C3）时，除 bootloader/分区表/app 外，还要写 `0x9000` 的 Wi-Fi NVS（见下节）。S3 Super Mini 的 8 MB Flash 只用前面需要的区域（分区表仍是 3 MB app）。

## 4. 配网（Wi-Fi 凭据写 NVS）

N1 **没有 AP 配网页面**；Wi-Fi SSID/密码通过 NVS 命名空间 `tgos_lan` 的 `ssid` / `pass` 提供（与台灯 L2 一致）。
注意：固件用 `nvs_get_blob` 读取，**CSV 必须用 `hex2bin` 编码**（`data,string` 会写成 NVS string，`nvs_get_blob` 返回类型不匹配，设备会报 `no wifi credentials`）。

```powershell
# 把 esp8266 / 82663232 换成你的 2.4G Wi-Fi（不支持 5G-only）
$csv = 'D:\temp\n1_nvs.csv'
$lines = @(
  'key,type,encoding,value',
  'tgos_lan,namespace,,',
  'ssid,data,hex2bin,65737038323636',
  'pass,data,hex2bin,3832363633323332'
)
$lines | Set-Content -LiteralPath $csv -Encoding ascii
& $pyidf "$idf\components\nvs_flash\nvs_partition_generator\vs_partition_gen.py" generate $csv D:\temp\n1_nvs.bin 0x6000
& $pyidf -m esptool --chip esp32s3 -p COM18 -b 460800 --before default_reset --after hard_reset `
    write_flash --flash_mode dio --flash_freq 80m --flash_size 8MB 0x9000 D:\temp\n1_nvs.bin
```

> 快捷生成 hex：`python -c "print(b'你的SSID'.hex())"`、`python -c "print(b'你的密码'.hex())"`。
> 写入 NVS 时**不要整片擦除**（`erase_flash` 会清掉 Wi-Fi 与绑定/子设备）；重刷 app 仅写 `0x10000` 即可保留。
> 新板先写 NVS 再启动：C3/S3 上写 `0x9000` 的 `n1_nvs.bin`（只含 Wi-Fi 凭据，未绑定、0 子设备），随后在 TGH 里绑定并把台灯转交给它。

## 5. 网关 HTTP API（TCP 80）

| 接口 | 说明 |
|---|---|
| `GET /id` | 自身信息：`name/kind/fw/ip/port/bound/key_id/children` |
| `GET /gateway/devices` | 子设备列表：`[{name,kind,ip,online,key_id}]`（列出前会探测子设备 `/id` 更新在线状态） |
| `POST /gateway/adopt {"ip":"..."}` | 让 N1 去 join+bind 指定设备（N1 生成并保管密钥），返回子设备信息 |
| `POST /gateway/route {"name":"台灯L2","cmd":"brightness=80"}` | 按名字找子设备并转发 `/cmd` |
| `GET /gateway/state?name=台灯L2` | 代理查询子设备 `/state`（支持 URL 编码中文名） |
| `POST /gateway/remove {"name":"..."}` | 解绑子设备（调子设备 `/unbind`，让它恢复广播）+ 从注册表移除 |

绑定端口（TCP 1225）：`GET /info`、`POST /bind {"key":"...","pc":"..."}`、`POST /unbind`；UDP 9999：`TGOS-DISCOVER`/`TGH-DISCOVER` 应答、`tg_join` → `tg_join_ack`、`tg_accept`；作为网关还会对子设备公告按 `key_id` 回 `tg_accept`。

## 6. 与 TG Helper / TG Home 的配合

1. TGH 绑定 N1：TG Home → 设备 → 「📡 自动扫描 TGOS 设备」→ 扫描 → 对「网关N1」点「连接 / 确认绑定网关」。
2. 把台灯转交给 N1：再次扫描 → 对「台灯L2」点「⤵ 转交给 N1」。
   - N1 自己完成 join+bind（密钥只存 N1）；TGH 删除台灯直连记录，只保留 N1 一条绑定（`~/.tgh_tgos.json`）。
   - 台灯自动出现在 TG Home 设备面板（协议 `tgos`，参数为 `gateway_ip/name/via=gateway`），预设按钮来自台灯自述 profile。
3. 控制：TG Home 卡片 / 自由指令 / `POST /api/devices/台灯L2/control` / AI `control_complex_device("台灯L2","亮度 80%")`，全部经 N1 `/gateway/route` 按名字转发。
4. 其他：`POST /api/web/iot/tgos/gateway/refresh` 刷新子设备；`POST /api/web/iot/tgos/gateway/remove` 移出；`POST /api/web/iot/tgos/route` 直接按名字控制；`GET /api/web/iot/tgos/devices` 返回网关 + 子设备（子设备带 `via:"gateway"`）。
5. **换板迁移（旧 N1 → S3/C3 N1）**：旧 N1 断电 → 新 N1 写 Wi-Fi NVS 并启动 → TGH 解绑旧 N1（若还留着旧记录）→ 绑定新 N1 → 把台灯转交给新 N1。TGH 的 `~/.tgh_tgos.json` 只保留新 N1 一条；旧 N1 与新 N1 同名 `网关N1`，不要让两台同时上电。

## 7. 已知限制 / 待办

- **OLED 未接/接线不符时**：只打印 `no OLED, gateway still running`（S3/C3 自动探测会试完候选引脚）；网关仍工作。若接屏后仍 `no OLED`：检查 VCC 3.3V/GND/SDA/SCL、屏幕地址 0x3C；把实际 SDA/SCL 引脚写进 `main/n1_main.c` 的 `OLED_SDA/OLED_SCL` 重编（自动探测候选见 2.1）。
- **C3 实机**：C3 目标编译通过但本机无 C3 板，尚未实机验证；首次上电若 OLED 不亮或启动异常请把串口日志发我（USB-Serial/JTAG 115200）。
- **S3 蓝灯**：S3 Super Mini 未接电池时蓝灯高速闪属板载电池/充电指示电路，非固件（见 2.1）。
- **字库**：GB2312 7445 字（常用字 + 符号）；极少数生僻字/emoji 显示 `?`。当前点阵从 Windows `simhei.ttf` 生成；若用于公开发布且担心字体授权，可用 `tools/gen_cn_fonts.py` 换成思源黑体等 OFL 字体重新生成（脚本仅改 `FONT_PATH` 即可），或直接替换两个 `tg_font_cn*.h`。
- **配网**：没有 AP 配网，改 Wi-Fi 需重新生成 NVS 并写 `0x9000`。
- **天气**：`wttr.in` 按公网 IP 自动定位，可能和实际城市有偏差；如需固定城市/换数据源，可在 `weather_task()` 里把 URL 改成 `/?format=...` 并加城市参数。天气依赖 N1 能访问外网（DNS + HTTP 80）；首次失败会 60 秒后重试。
- **设备页**：最多显示 3 张子设备卡片，右上角 `在线数/总数` 给出总台数；超过 3 台其余不在屏上逐条列出（TG Home 有完整列表）。
- **子设备上限**：8 台；子设备必须是实现了 TGOS `/id` `/cmd` `/state` `/bind` `/unbind` + UDP 9999 的设备（台灯 L2 已实测）。
- NVS 中保存的 Wi-Fi/绑定/子设备在重刷 app 时保留；整片擦除后需重新配网、重新绑定 N1 与转交子设备。

## 8. 版本记录

- **N1-0.4.0**：三目标支持（ESP32 / ESP32-S3 / ESP32-C3）；C3/S3 OLED I2C 引脚自动探测（`ssd1306_init_auto`）；`sdkconfig.defaults.<target>`；S3 实机验证（8MB，COM18），C3 编译验证；TGH 迁移台灯流程实测。
- **N1-0.3.1**：修复 12×12 字模解码位测试（`0x8000>>c` → `1u << (size-1-c)`），底部小字完整显示。
- **N1-0.3.0**：GB2312 12/16 点阵字库 + 全中文 UI；app 增大到 1.31 MB，改 3 MB 自定义分区。
- **N1-0.2.0**：新版 OLED UI（时钟 / 天气 wttr.in / 设备 / 网络）。
- **N1-0.1.x**：N1 网关基础（UDP 发现/绑定、子设备注册表、HTTP 代理、闪存 NVS）。

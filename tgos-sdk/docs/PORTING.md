# 适配新设备 / 新屏幕 / 新芯片 / 外设（PORTING）

> 核心思想：**上层组件不动，板级配置 + 少量板级 C 代码适配硬件**。
> 现有两个已验证参考：`TGOS_P4`（ESP32-P4 眼镜）与 `TGOS_S3_L2`（ESP32-S3 台灯）。新板子从 `examples/boards/TGOS_TEMPLATE/` 抄起。

## 1. 新增一块板：文件清单

在 `framework/ports/esp32/boards/TGOS_<NAME>/` 下准备：

| 文件 | 作用 | 参考 |
|---|---|---|
| `mpconfigboard.cmake` | 选择芯片公共配置（`boards/mpconfigboard_esp32p4_common.cmake` 或 `..._esp32s3_common.cmake`）、追加 `SDKCONFIG_DEFAULTS`、设置 `TGOS_BOARD` 与编译宏、板名 | `TGOS_S3_L2/mpconfigboard.cmake`、`TGOS_P4/mpconfigboard.cmake` |
| `mpconfigboard.h` | 板名/MCU 名、是否启用 UART REPL/I2S/蓝牙/WiFi、SDMMC 槽位等板级宏 | 两板同名文件 |
| `sdkconfig.<name>` | 本板 Kconfig 覆盖：Flash 大小、分区表路径、PSRAM、摄像头/视频、Wi-Fi、esp-sr 等 | `TGOS_P4/sdkconfig.tgos_p4`、`TGOS_S3_L2/sdkconfig.tgos_l2` |
| `partitions-*.csv` | 分区表（Flash 布局、OTA、model、storage 等） | `TGOS_P4/partitions-tgos.csv`、`TGOS_S3_L2/partitions-tgos-l2.csv` |
| `board.json`（可选） | MicroPython 板卡元数据（变体、特性） | `TGOS_P4/board.json` |

### 1.1 `mpconfigboard.cmake` 模板要点

```cmake
include(boards/mpconfigboard_esp32s3_common.cmake)   # P4 则用 mpconfigboard_esp32p4_common.cmake

list(APPEND SDKCONFIG_DEFAULTS
    boards/sdkconfig.flash_qio_80m      # S3 可选预设
    boards/sdkconfig.spiram_oct
    boards/TGOS_<NAME>/sdkconfig.<name>
)

# 板型标识：usermod/micropython.cmake 与 C 代码用它裁剪/选择板级实现
set(TGOS_BOARD "MYDEV" CACHE STRING "TGOS target board")
add_compile_definitions(TGOS_BOARD_MYDEV=1)

# 屏幕几何（tg_display 用它分配帧缓冲；具体引脚在 tg_board_<device>.h）
add_compile_definitions(TG_DISP_W=160 TG_DISP_H=128)

list(APPEND MICROPY_DEF_BOARD
    MICROPY_HW_BOARD_NAME="TGOS <NAME>"
)
```

> P4 变体（如 `C5_WIFI`）在 `boards/TGOS_P4/mpconfigvariant_*.cmake`：追加 Wi-Fi 公共配置与引脚覆盖（`sdkconfig.p4_wifi_common`、`sdkconfig.p4_wifi_c5`、`sdkconfig.tgos_c5_pins`）。需要外部 Wi-Fi 协处理器时按同样方式写 `mpconfigvariant_<X>.cmake`。

### 1.2 引脚 / 外设集中到 `tg_board`

`usermod/tg_board/tg_board.h`：

```c
#if defined(TGOS_BOARD_L2)
#include "tg_board_l2.h"
#elif defined(TGOS_BOARD_MYDEV)
#include "tg_board_mydev.h"
#else
#include "tg_board_p4_glasses.h"
#endif
```

`tg_board_mydev.h` 里定义（参考 `tg_board_p4_glasses.h`、`tg_board_l2.h`）：

```c
#define TG_W 160
#define TG_H 80
#define TG_PIN_SCL 20
#define TG_PIN_SDA 21
#define TG_PIN_CS  22
#define TG_PIN_DC  23
#define TG_PIN_RST (-1)   /* 接板级复位则填引脚 */
#define TG_PIN_BL  (-1)   /* 有背光控制脚填引脚；tg_display 会驱动它 */
/* 其余：I2C（手势/IMU）、I2S（麦克风/功放）、摄像头、SD、按键/编码器等 */
```

各驱动直接 `#include "tg_board.h"` 取这些宏，**不要**在驱动里写死引脚。

### 1.3 板级代码挂接

- 全量板（带摄像头/视频等，如眼镜）：`usermod/micropython.cmake` 里按需 `include(.../tg_xxx/micropython.cmake)`；
- 精简板（如台灯）：仿照 `usermod/tg_board/micropython_l2.cmake`，只 `include` 需要的组件，板级 C 文件放进 `target_sources`，并给 `usermod` 加链接；
- 若某组件只适用于特定板，把源文件放进条件分支（参考 `esp32_common.cmake` 中 `TGOS_BOARD STREQUAL "L2"` 时跳过 `main/tg_ble.c` 的写法）。

### 1.4 启动顺序

屏幕/UI 越早越好，慢外设后置。台灯的做法可参考 `tg_board_l2_boot.c`：

1. 最早初始化显示 + UI 任务（即使某个外设初始化卡住，也能看到屏幕/日志）；
2. 其余外设（I2S、RMT/WS2812、编码器…）放到 late init 任务；
3. 避免在初始化阶段长时间关中断/死等。

## 2. 换屏幕

当前 `tg_display` 内置 **ST7735S** 驱动（眼镜 160×80 横屏、台灯 160×128 横屏），通过初始化序列 + `MADCTL` + 反色/背光等参数适配两块面板；`tg_shell`、Python 绘图 API、截图、字库与上层应用都与具体面板无关。

### 换同系列/不同尺寸 ST7735S

1. 在板级头文件设置 `TG_W` / `TG_H`（横屏宽高）；在板级 `mpconfigboard.cmake` 设置 `TG_DISP_W` / `TG_DISP_H`（两者必须一致，`tg_display.h` 用 `TG_DISP_*` 分配帧缓冲）；
2. 改 `TG_PIN_SCL/SDA/CS/DC/RST/BL`；确认 SPI 频率（眼镜 40 MHz）与 MADCTL/反色/offset；
3. 若面板需要不同初始化序列或行列偏移，改 `usermod/tg_display/tg_display.c` 的 `lcd_init` 区域（`lcd_cmd` / `lcd_cmd_data`）。

### 换其它控制器（ST7789、ILI9341、GC9A01 等）

`tg_display.c` 的面板相关代码集中在：初始化命令表、`ST_MADCTL`/`ST_INVON`/`ST_INVOFF`、行列地址窗口（`CASET/RASET`）与像素写入。步骤：

1. 保留上层接口（`tg_disp_open`、`tg_disp_fb`、`tg_disp_flush`、MicroPython 绘图模块）；
2. 增加控制器初始化函数（不同寄存器序列、颜色格式 RGB565、是否需要 `RAMWR` 前后处理、偏移/扫描方向）；
3. 颜色顺序/反色按面板调（BGR 位、`INVON`）；`tg_display` 已有像素字节序修正的注释可参考；
4. 大分辨率（>160×128）要评估帧缓冲与 SPI 带宽（RGB565×W×H；例如 320×240≈150 KB，SPI 40 MHz 全屏约 60 ms，需局部刷新/双缓冲策略）。

## 3. 换芯片

MicroPython 的 ESP32 端口支持 ESP32/C2/C3/C5/C6/H2/P4/S2/S3。TGOS 目前**实测** P4（眼镜）与 S3（台灯），其它芯片的适配路径：

1. 选 `boards/mpconfigboard_esp32<chip>_common.cmake` 作为基类；写板级目录；
2. 确认 Flash/PSRAM 配置（`sdkconfig` 里 flash size、PSRAM 类型；PSRAM 对音频/模型/帧缓冲很关键）；
3. 确认 IDF 目标支持的外设（例如 P4 有 H.264/CSI/ESP-Hosted；S3 有原生 Wi-Fi；C3/C6 资源较小，需裁剪 usermod 组件清单，参考台灯 `micropython_l2.cmake` 的裁剪方式）；
4. 不需要的能力直接从 usermod 清单去掉（省 Flash/RAM/启动时间）；
5. 用 `build.ps1 -Board <你的板>` 构建（脚本自动按板级目录/IDF target 配置）。

> 当前 usermod 中仍有部分眼镜专有依赖（esp_video/esp-sr/esp_hosted 等由 `idf_component.yml` 按 target 规则引入）；低资源芯片请按 `TGOS_BOARD` 分支裁剪组件并检查 `main/idf_component.yml` 的 target 规则。

## 4. 换音频 / 输入 / 摄像头 / 其它控制器

| 能力 | 现有实现 | 适配要点 |
|---|---|---|
| 音频输出 | ES8311（P4 眼镜，I2C+I2S，`tg_audio`/`tg_audio_out`）；台灯 MAX98357A（I2S 直推） | 引脚在 `tg_board`；codec 初始化/采样率/音量/限幅走 `tg_audio`/`tg_audio_out`；保持“单写者”和优先级（提示音/助手/应用） |
| 麦克风 | 眼镜 I2S 数字麦/ES8311；台灯 INMP441 | 唯一读者在 `tg_audio` Hub（`tg_l2_audio.c` 是台灯 I2S 初始化示例）；唤醒/录音从 Hub 订阅 |
| 手势/动作 | PAJ7620（手势）+ MPU6050（IMU 头动） | I2C 引脚/地址在 `tg_board` 与 `tg_input`；事件名 `left/right/up/down/forward/away/back` 等，`tg_shell` 统一消费 |
| 显示 | ST7735S | 见 §2 |
| 摄像头 | OV5647（P4，CSI） | `tg_cam`/`tg_vision`；不同 sensor 改 `tg_cam.c` 初始化/格式；内存/带宽评估（800×800 JPEG） |
| 存储 | SD 卡（SDMMC） | `mpconfigboard.h` 的 SDMMC 槽位/宽度；`tg_sdcard` 挂载点、目录约定（`/sd/Apps` 等）；分区表留 storage 分区 |
| 灯/舵机/RGB | 台灯 `tg_l2_lamp.c`（PWM/舵机、WS2812/RMT） | 板级 C 文件直接实现（参考台灯）；通过 `tg_devmgr` 注册设备与能力，上层用 `iot_control`/TGOS 协议控制 |
| 按键/编码器 | 台灯编码器按键（`tg_board_l2_*.c`） | 板级 GPIO + 事件队列；触发灯 AI 对话（`tg_l2_ai.c`）或自定义动作 |
| 电源/电池 | 按板级实现 | 低功耗/休眠/电量检测放板级；注意外设断电时序与屏幕优先 |

## 5. 新板联调 checklist

1. 能启动到屏（或串口日志）——先确认 Flash/分区/PSRAM；
2. 串口日志 `tg_devmgr` 注册成功、`tg_display` 就绪、`tg_shell` 首屏；
3. `tg_input` 事件能收到（串口/页面响应）；
4. `tg_audio` 提示音/电平正常（单读者、无复位）；
5. `tg_net`/`tg_lan` 能连上，`/id`、`/state`、`/cmd`、`/ctl` 可达；
6. `tg_apps` 能扫描 `/sd/Apps` 并运行示例应用（`tools/apps`、`tools/badplayer` 等）；
7. 按需启用 `tg_sr`/`tg_assistant`（模型分区、Wi-Fi、API Key）；
8. 做功耗/温升/长稳测试；确认看门狗/任务栈/PSRAM 余量。

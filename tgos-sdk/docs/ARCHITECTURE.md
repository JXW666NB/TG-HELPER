# TGOS 架构说明（RTOS 内核 + MicroPython 内核融合）

> 目标读者：要基于 TGOS 做新设备/新终端、或给框架加组件的开发者。
> 本文描述**当前代码真实结构**；具体 API 以 `framework/ports/esp32/usermod/` 源码为准。

## 1. 总体结构

```
┌───────────────────────────────────────────────────────────────────────┐
│ 应用层          Python APP（/sd/Apps/<id>/app.py）  C 原生页（tg_shell 页面）│
├───────────────────────────────────────────────────────────────────────┤
│ TGOS 服务层     tg_shell（系统 UI/手势/唤醒→助手）  tg_assistant（AI 对话）  │
│                tg_apps（Python 应用宿主）  tg_devmgr（设备/能力注册）        │
│                tg_portal（AP 配网/控制台）  tg_lan / tg_net（设备联网/TGOS）  │
│                tg_audio（混音/输出管理/麦克风 Hub）  tg_display（帧缓冲/绘制）  │
│                tg_input（手势/IMU）  tg_storage / tg_sdcard  tg_ota / tg_c5ota │
│                tg_cam / tg_vision / tg_mp4 / tg_jobs / tg_pkg / tg_rec / tg_mem │
├───────────────────────────────────────────────────────────────────────┤
│ 运行时          MicroPython 解释器（FreeRTOS 任务，主线程 + 线程/GIL）        │
│                + usermod 暴露的 C 模块（tg_audio / tg_display / tg_rec…）     │
├───────────────────────────────────────────────────────────────────────┤
│ 实时内核/驱动   ESP-IDF v5.5.6：FreeRTOS、I2S、SPI、I2C、SDMMC、CSI、Wi-Fi、  │
│                BLE(NimBLE)、ESP-Hosted(C5)、mbedTLS、esp-sr、esp_codec_dev… │
├───────────────────────────────────────────────────────────────────────┤
│ 硬件            ESP32-P4（眼镜，C5 协处理器） / ESP32-S3（台灯） / 其它 IDF 支持芯片 │
└───────────────────────────────────────────────────────────────────────┘
```

**融合方式**：`ports/esp32` 作为 ESP-IDF 组件注册，MicroPython 以 FreeRTOS 任务运行；与它并列的 C 系统任务（`tg_shell`、`tg_audio` 音频 Hub/输出管理器、`tg_assistant`、`tg_sr` 唤醒、`tg_portal` HTTP 服务等）直接跑在内核上，不经过 Python 解释器。`usermod/tg_*` 通过 `micropython.cmake` / `USER_C_MODULES` 编进固件，并把需要的头文件/库链接进去。

这样做的结果：

- 显示、音频、输入、AI 对话等**时间敏感/并发复杂**的路径走 C 任务，不受 Python GC/解释器影响；
- 开发者写业务应用时用 Python（`/sd/Apps`），改 UI/交互/协议时可以直接改 C 组件；
- 关掉/换掉某个组件只改 `usermod/micropython.cmake`（台灯就是裁剪版：`TGOS_BOARD=L2`）。

## 2. 启动流程（典型）

以眼镜（TGOS_P4）为例；台灯有独立的板级启动钩子（`usermod/tg_board/tg_board_l2_boot.c`），思路一致：**屏幕优先，慢外设后置**。

1. 上电 → ESP-IDF 启动（bootloader → app），初始化 PSRAM 等基础硬件；
2. 板级启动：`tg_board` 引脚/板级钩子（台灯在 `tg_board_l2_boot.c` 先点屏并启动 UI 任务，其他外设放到 late init）；
3. 设备注册：`tg_devmgr` 注册各能力/设备（`tg_board` 的 `tg_panel_desc`、`tg_audio`、`tg_input`…）；
4. 存储：`tg_storage` / `tg_sdcard` 挂载 SD 卡，扫描 `/sd/Apps` 与配置；
5. 显示与系统 UI：`tg_display` 打开 SPI 面板 + 影子帧缓冲；`tg_shell` 启动 UI 任务、开机引导动画、页面（Home/时钟/设置/相机/音乐/记录/助手…）；
6. 输入：`tg_input` 打开手势/IMU 传感器，事件入队供 `tg_shell` 消费；
7. 音频：`tg_audio` 打开 codec/I2S，启动**唯一**的音频 Hub（读 I2S RX）与输出管理器（混音/限幅/重采样/写 I2S TX）；唤醒引擎 `tg_sr` 与录音从 Hub 的订阅环取数据；
8. 网络：P4 经 ESP-Hosted（C5，SDIO）提供 Wi-Fi/BLE；S3/纯芯片板走 `tg_lan`（片上 Wi-Fi，读简单配置文件、UDP 发现、`/id /state /cmd`）；`tg_portal` 提供 AP 配网与 HTTP 控制台（`/ctl` 等）；
9. MicroPython 启动：解释器任务运行启动脚本/`main.py`（`ports/esp32/modules/tgos_boot.py` 等），提供 REPL/WebREPL（`tgos_webrepl_client.py`）与 C 模块；
10. 应用宿主：`tg_apps` 把 `/sd/Apps/<id>/app.py` 装进菜单，按 `start/tick/event/stop` 契约调度；
11. 助手：`tg_sr` 唤醒 → `tg_shell` 打开助手页 → `tg_assistant` 录音/ASR/LLM（流式）/TTS（流式 PCM 边收边播）；可调用设备工具、把任务委派给 TG HELPER（PC 端）。

> 组件之间大部分通过注册表（`tg_devmgr`）、共享任务/队列/环形缓冲协作；**音频、显示、麦克风都强调“单写者/单读者”**，详见各组件文件头注释。

## 3. 组件清单（usermod/tg_*）

| 组件 | 职责（摘要） |
|---|---|
| `tg_board` | 板级引脚/配置汇总（`tg_board.h` 选择 `tg_board_p4_glasses.h` / `tg_board_l2.h`）；台灯板级启动/UI/灯控/音频/AI 在 `tg_board_l2_*.c`、`tg_l2_*.c` |
| `tg_devmgr` | 设备/能力注册与查询 |
| `tg_display` | SPI 面板驱动（ST7735S）、RGB565 影子帧缓冲、C 绘制 API + MicroPython 模块、截图、中文字库（`tg_cn_font.h`） |
| `tg_shell` | C 系统 UI：页面/菜单/动画/手势/引导/唤醒处理/助手页/远程控制 |
| `tg_input` | 手势传感器 PAJ7620（手势：left/right/up/down/forward/away 等）与 MPU6050（头动/姿态模式） |
| `tg_audio` / `tg_audio_out` | 音频输出管理器（多流、优先级、音量/限幅、重采样、I2S 写入）、麦克风 Hub（唯一读 I2S RX）、录音/电平、提示音 |
| `tg_sr` | 唤醒词（当前：MultiNet 中文模型 + 自定义 TGAI 拼音短语；esp-sr） |
| `tg_kws` | 早期自研关键词唤醒（保留代码，未作为主路径） |
| `tg_assistant` | 眼镜端 AI 助手：录音→云端 ASR→流式 LLM→流式 TTS（PCM 环形缓冲 + 音频流播放）、设备工具调用、PC 委派、打断/清空 |
| `tg_apps` | Python 应用宿主：扫描 `/sd/Apps`、菜单项、`start/tick/event/stop`、资源仲裁 |
| `tg_storage` / `tg_sdcard` | 存储抽象 / SD 卡挂载与文件 |
| `tg_net` / `tg_lan` | P4 侧联网（Hosted）/ 无协处理器设备原生 Wi-Fi + UDP 发现（9999，`TGH-DISCOVER`/`TGOS-DISCOVER`）+ `/id /state /cmd` 控制面 |
| `tg_portal` | AP 配网门户与 HTTP 控制台（`/ctl`、`/`、配网、远程控制等），C 实现 |
| `tg_ble` / `tg_bt` / `tg_c5ota` | BLE 服务（P4 经 Hosted）/ BT 控制器 / C5 协处理器 OTA |
| `tg_ota` | P4 固件 OTA（双分区/回滚相关，见 `partitions-tgos.csv`） |
| `tg_cam` / `tg_vision` | OV5647 摄像头采集 / JPEG 编码与拍照取图（800×800 等） |
| `tg_mp4` / `tg_h264` / `tg_dec` / `tg_image` | 媒体播放、H.264 编解码、图片/图标资产（`icon565.py`、`icons/`） |
| `tg_jobs` / `tg_pkg` / `tg_mem` / `tg_rec` / `tg_recmgr` | 任务/包管理/内存统计与分配/录音与录音管理 |
| `tg_lan` | 见上 |

MicroPython 模块（`ports/esp32/modules/`）：`tgos_boot.py`（启动引导）、`tgos_host.py`（宿主接口）、`tg_tools.py`（工具封装）、`tg_pc_link.py`（PC 桥接）、`tg_ble_svc.py`、`https.py`、`websocket.py`、`mqtt.py`。

板级/构建补丁（`py/` 与 `ports/esp32/`）：`qstr_preprocess.py` + `makeqstrdefs.py`/`mkrules.cmake` 调整（qstr 预处理/构建）；`esp32_common.cmake` 支持 usermod 的 INTERFACE include 过滤与 `tg_ble.c` 条件编译；`main/idf_component.yml` 声明 esp-sr/esp_video/esp_muxer/cjson 等依赖；`lockfiles/` 固定组件版本。

## 4. 关键设计约束（改代码前必读）

1. **一个 I2S 通道只有一个读者**：麦克风数据由 `tg_audio` 的 Hub 统一读，唤醒引擎与录音机从订阅环取；多任务直接读 I2S 会导致复位（实测）。
2. **音频只走 `tg_audio_out`**：业务代码不直接写 codec；优先级/音量/限幅/重采样在输出管理器一处处理（例如 TTS 24 kHz 源 → 16 kHz 硬件）。
3. **屏幕单写者**：`tg_display` 影子帧缓冲 + 单一 UI 任务写屏；应用通过 MicroPython 绘图/`tg_shell` 页面绘制，避免多任务交错 SPI。
4. **应用资源契约**：一个应用同时只能占屏幕、音频、麦克风；先申请、用完归还、还不上就退出（见 `TGOS_APP_DESIGN.md`）。
5. **PSRAM 是主内存**：大缓冲（模型、音频环、帧缓冲、JSON、字体）优先 PSRAM；内部 RAM 留给中断/IDF/小任务。`tg_mem` 提供统计与分配封装。
6. **任务栈/看门狗**：耗时操作需要让出/重置看门狗；详见各组件注释与 `docs/build-flash.md` 的坑记录。
7. **板级裁剪用 CMake**：P4 专用组件（摄像头/编码/C5/BLE Hosted）只在眼镜清单；S3 台灯用 `tg_board/micropython_l2.cmake`。新增板子照此写自己的 `TGOS_BOARD` 分支。

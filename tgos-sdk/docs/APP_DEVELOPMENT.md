# TGOS 应用开发指南（APP_DEVELOPMENT）

> 完整规范（含动画、音频仲裁、退出通道、图标、内存/存储限制与踩坑）见 `framework/TGOS_APP_DESIGN.md`；本文件是开发者快速入口与硬件/系统能力速查。

## 1. 两种应用形态

| 形态 | 位置 | 技术栈 | 适用 |
|---|---|---|---|
| Python 应用 | SD 卡 `/sd/Apps/<id>/app.py` | MicroPython + `tg_display`/`tg_audio`/`tg_input` 等模块 | 业务应用、工具、小游戏、面板、媒体控制等 |
| C 原生页 | `usermod/` 内新增组件/页面（如 `tg_shell` 页面、`tg_l2_ui.c`） | C + ESP-IDF + usermod API | 需要紧耦合系统/硬件/性能的页面（助手页、相机页、灯控页等） |

## 2. Python 应用契约（摘要）

目录：

```
/sd/Apps/<id>/
├── app.py        必需；导入名固定为 app
├── app.json      可选：{"name": "菜单显示名", "version": "1.0"}
├── name.txt      可选纯文本显示名（优先于 app.json）
├── id            系统写：菜单排序编号（整数）；缺失时扫描会自动补写
└── icon.tgi      建议：32×32 RGB565 + 透明掩码
```

生命周期（全部可选，但建议实现）：

| 函数 | 调用时机 | 约束 |
|---|---|---|
| `start()` | 进入应用一次 | 建流、分配缓冲、画首帧；**≤200 ms** |
| `tick()` | 每 ~20 ms | 只做增量工作与绘制；**单次 ≤15 ms** |
| `event(ev)` | 手势事件（字符串，如 `left/right/up/down/forward/away/back`） | 返回 `True` 表示请求离开应用 |
| `stop()` | 离开时必定调用（含崩溃后） | 关流、释放缓冲、清屏 |

最小示例：

```python
import tg_display, tg_audio

def start():
    tg_display.fill(0)
    tg_display.text(8, 8, "Hello TGOS", 0xFFFF, 0x0000)
    tg_display.flush()

def tick():
    pass

def event(ev):
    return ev in ("away", "back", "right")

def stop():
    tg_display.fill(0)
    tg_display.flush()
```

> 具体模块函数名/参数以 `usermod/tg_display`、`tg_audio`、`tg_input` 的 MicroPython 绑定为准；编写前先看 `tools/apps/`、`tools/badplayer/`、`tools/btscan/` 等现成示例。

## 3. 资源仲裁（关键规则）

**一个应用同时只能占用三样资源：屏幕、音频、麦克风。** 先申请、用后必须能还；还不上就退出。系统页/助手/提示音优先级更高。完整规则、动画/退出/存储/内存限制见 `framework/TGOS_APP_DESIGN.md`，新增/修改应用前必读。

容量上限（当前实现）：存储侧最多 16 个应用、菜单 24 项、控制台列表 16 项；超出的应用装了也不显示。

## 4. 设备联网、控制与 TGOS 生态

- **Wi-Fi 配网**：`tg_portal` 提供 AP 配网门户与 HTTP 控制台（`/ctl` 等）；眼镜经 ESP-Hosted（C5）联网，台灯/S3 走 `tg_lan` 原生 Wi-Fi（读配置文件、UDP 9999 发现、`/id /state /cmd`）。
- **局域网发现**：UDP 9999，`TGH-DISCOVER` / `TGOS-DISCOVER`（与 TG HELPER `lan_discovery.py` 兼容）；设备在 discovery 响应中上报类型、能力/控制项等。
- **设备控制**：`tg_devmgr` 注册设备/能力；TG HELPER 通过 TGOS 协议/设备控制面读写（灯：开关、亮度、角度、颜色等）；具体字段以 `tg_lan.c`、`tg_portal.c`、`tg_devmgr.c` 与 TG HELPER 的 `TG Home API 调用文档.docx` 为准。
- **PC 任务委派**：眼镜/台灯助手可通过 `pc_delegate` 把任务交给 PC 端 TG HELPER 执行（`tg_lan` 的 PC 桥接地址/密钥由 TGH `/bind` 下发或自动发现写入；对应 `tgos_host.py`/`tg_pc_link.py`）。
- **AI 助手**：`tg_assistant`（眼镜）/ `tg_l2_ai.c`（台灯）在本机完成录音→云端 ASR→LLM（OpenAI 兼容，工具调用）→TTS（流式 PCM 边收边播）；API Key/模型/音色在 NVS/配置中，**不要把 Key 写进源码或提交到仓库**。

## 5. 调试与资产

- 串口日志：115200 8N1；看 `tg_*` 标签；也可通过 `idf.py monitor`（注意串口复位）。
- 截图/像素工具：`tg_display` 的截图能力 + `tools/apps/audtest`、`tools/badplayer` 等演示。
- 图标生成：`usermod/tg_image/icontool.py`（32×32 RGB565 + 透明掩码 `.tgi`）。
- 手机/PC 控制与测试脚本：`tools/phone_link/`、`tools/netprobe/`、`tools/btscan/`、`tools/btprobe/`。
- C5 协处理器固件与蓝牙扫描问题记录：`tools/c5fw/README.md`。

# TGOS 开发者框架（tgos-sdk）

TG HELPER v0.2.6 起随仓库附带 [`tgos-sdk/`](../../tgos-sdk/README.md)：一套 **RTOS（ESP-IDF / FreeRTOS）+ MicroPython 内核融合** 的物联网设备 / 智能终端固件框架，与 TG 智能眼镜（ESP32-P4）和 TG 智能台灯 L2（ESP32-S3）用的是同一套代码。

## 快速入口

| 文档 | 内容 |
|---|---|
| [`tgos-sdk/README.md`](../../tgos-sdk/README.md) | 框架概览、目录、快速开始、参考设备 |
| [`docs/ARCHITECTURE.md`](../../tgos-sdk/docs/ARCHITECTURE.md) | 架构、启动流程、组件清单、关键约束 |
| [`docs/PORTING.md`](../../tgos-sdk/docs/PORTING.md) | 适配新芯片 / 屏幕 / 控制器 / 外设 |
| [`docs/BUILD.md`](../../tgos-sdk/docs/BUILD.md) | 环境、脚本、构建/刷机、常见问题 |
| [`docs/APP_DEVELOPMENT.md`](../../tgos-sdk/docs/APP_DEVELOPMENT.md) | Python 应用、资源仲裁、TGOS 设备联网与控制 |
| [`gateways/N1/README.md`](../../tgos-sdk/gateways/N1/README.md) | 网关 N1（ESP32 经典版 / S3 / C3 + OLED）固件、配网、网关 API 与 TG Home 联调 |

## 在 TG HELPER 里

侧边栏 → **AI 硬件** → **🧩 TGOS 开发者框架** 卡片：

- 查看 SDK 版本 / 框架文件数 / 参考板级 / 文档数量 / 路径；
- 一键打开 `tgos-sdk/` 目录；
- 一键打开框架说明、适配指南、构建说明。

## 三条命令开始构建

```powershell
cd tgos-sdk
.\tools\setup.ps1 -MpyPath D:\esp\micropython -IdfPath D:\esp\esp-idf-5.5.6
.\tools\build.ps1 -Board TGOS_P4 -Variant C5_WIFI -MpyPath D:\esp\micropython -IdfPath D:\esp\esp-idf-5.5.6
```

台灯：`-Board TGOS_S3_L2`（无 `-Variant`）。刷机加 `-Flash -Port COM8`（端口按实际改）。

> 发布包（`TG HELPER V0.2.6` 目录 / zip）里 `tgos-sdk/` 与 `TG_HELPER.exe` 并列；单独拿到 exe 时 SDK 也内嵌在 exe 中（`TGOS_SDK_DIR` 可覆盖定位）。

## 网关 N1

N1 是 TGOS 生态的局域网中枢（经典 ESP32 + SSD1306 128×64，独立 ESP-IDF 工程）：

- 电脑只在 TG Home 绑定 N1；台灯 L2 等设备「转交给 N1」后由 N1 负责入网、密钥、在线检测与按名字转发；
- TG Home → 设备 → 「📡 自动扫描 TGOS 设备」里可绑定网关、转交设备、刷新/移除子设备；
- AI 仍用 `query_devices` / `control_complex_device(设备名, 指令)`，TGH 自动经 N1 `/gateway/route` 转发。

**TG Home 网关文件夹（N1 及 gateway 类设备）**：

- N1 在 TG Home 设备页/仪表盘显示为**文件夹卡片**（文件夹图标 + 子设备数量）；点击打开**悬浮面板**，平铺展示 N1 下挂设备卡片；
- 面板内卡片与外面卡片一样可操控：预设按钮（开/关、亮度、抬头…）、底部自定义指令输入框 + 发送（复杂设备走 `/api/web/devices/<name>/control`，布尔设备自定义指令走 `/api/web/iot/tgos/route`）；
- 外面设备卡片左上角与面板内子设备卡片左上角都有 **≡ 三条杠**：**长按约 0.4 秒**后拖动；
  - 外面 **TGOS** 设备拖到 **N1 文件夹卡片**上松手 → 真正交给 N1：`/api/web/iot/tgos/adopt`（N1 join+bind、保管密钥，控制经 `/gateway/route`）；
  - 外面 **非 TGOS** 设备（串口/UDP/TCP/MQTT/手动设备，如大疆TT）拖到 N1 卡片 → `POST /api/web/iot/tgos/gateway/attach`：只写入 TGH 归属 JSON `~/.tgh_gateway_groups.json`，设备挂进 N1 文件夹并标 `PC 代管`；**N1 不参与执行**，按钮/自定义指令仍由电脑按原协议完成（N1 没有串口等协议栈；本质是归属分组 JSON）；
  - 面板内子设备拖到**面板外**松手 → 移出文件夹：TGOS 子设备走 `POST /api/web/iot/tgos/gateway/release`（N1 `/gateway/remove` → 子设备 `/unbind` → 电脑 join+bind，密钥改由电脑保管；失败会尽量放回网关）；非 TGOS 设备走 `POST /api/web/iot/tgos/gateway/detach`（只删归属分组，恢复外面独立卡片）；
  - 拖到别处松手取消；非 TGOS 挂入文件夹不需要 N1 在线（N1 离线时文件夹显示离线，但 PC 代管设备仍可执行）；删除/改名设备会同步清理/更新归属分组；解绑网关会清掉它的归属分组；
  - 拖拽有跟随卡片、N1 高亮、底部提示与结果 toast；丢弃后自动刷新文件夹与外层卡片；
- N1 离线时网关接口最多等 4 秒，超时用上次缓存/子设备参数显示离线文件夹，避免设备页被 N1 探测卡住十几秒。

N1 的 OLED 已中文化（内嵌 GB2312 12×12 + 16×16 点阵字库，7445 字）：设备页显示真实中文名（如「台灯L2」）、状态「在线/离线」；时钟显示 `周二 12/15`、`已连接`；天气/网络/启动页也为中文。

N1-0.4.0 起同一套源码支持 **ESP32 经典版 / ESP32-S3 Super Mini / ESP32-C3 Super Mini**：S3 版已实机验证（8MB Flash，原生 USB，OLED I2C 引脚自动探测）；C3 版编译通过、尚无 C3 板实机验证；经典版保持 SDA21/SCL22。换板流程、烧录偏移与分区见 N1 README。

固件、接线与配网见 [`tgos-sdk/gateways/N1/README.md`](../../tgos-sdk/gateways/N1/README.md)。

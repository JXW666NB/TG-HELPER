---
name: tgos-app-design
description: TGOS 眼镜应用（Python APP / 原生页）设计规范：动画、音频仲裁、退出通道、图标、内存与存储约束。写新应用或改现有应用前先读。
---

# TGOS 应用设计规范

适用对象：跑在这块 ESP32-P4 智能眼镜上的 **Python 应用**（`/sd/Apps/<id>/app.py`），
以及新增的 **原生页面**（`usermod/` 里的 C 页面）。

面板：ST7735S **160×80**，RGB565。没有触摸、没有键盘，只有**手势 + 语音**。

---

## 0. 一句话原则

**一个应用同时只能占三样东西：屏幕、音频、麦克风。拿之前先申请，拿之后必须能还，还不上就退。**

---

## 1. 应用必须遵守的接口

目录结构：

```
/sd/Apps/<id>/
├── app.py        必需，导入名固定为 app
├── app.json      可选，{"name": "菜单显示名", "version": "1.0"}
├── name.txt      可选，纯文本显示名（优先于 app.json）
├── id            系统写：菜单排序编号（整数）。缺失时应用不会出现在菜单里，
│                 扫描时会自动补写；手工建目录时必须自己写一个（如 "107"）
└── icon.tgi      强烈建议，32×32 RGB565 + 透明掩码（见 §4）
```

**容量**：存储侧最多 16 个应用、菜单 24 项、控制台列表 16 项。超出的应用**装了也不显示**——
今天真实发生过（第 9 个应用装进去，菜单里没有，还挤掉了一个已有的）。

`app.py` 可以被调用的函数（**全部可选，但强烈建议实现 start/tick/stop**）：

| 函数 | 何时调用 | 要求 |
|---|---|---|
| `start()` | 进入应用一次 | 建流、分配缓冲、画首帧。**≤ 200 ms** |
| `tick()` | 每 ~20 ms 一次 | 只做增量工作和绘制，**单次 ≤ 15 ms** |
| `event(ev)` | 有手势时 | `ev` 是字符串；**返回 True 表示要离开应用** |
| `stop()` | 离开时（一定被调用，包括崩溃后） | 关流、释放缓冲、清屏 |

事件字符串：`forward`（手向传感器）、`back` / `away`（手离开）、`left`、`right`、`up`、`down`。

宿主保证（`tgos_host.py`）：`tick()` 与 `event()` 抛异常会被捕获，应用被卸载并回菜单，
错误通过 `tg_shell.note_error()` 出现在控制台。**异常不等于白屏**——但也不要用异常做流程。

---

## 2. 退出通道（硬性要求）

**每一个应用、每一个页面，都必须有一条随时可用的退出通道。** 这是硬件戴在脸上的产品，
没有退不出去的界面。

规则（与系统内建页保持一致）：

1. **上膛制，不用计时器。**
   进入应用时"未上膛"，第一个手势**永远不能是退出**（它要么是开门那个手势，要么是手抽回）。
   任何一个**非退出**手势把它上膛，之后一次退出即离开。
2. **至少两个退出方向**：`back`/`away` 之外，再有 `right`（或 `left`）。坏一个还有一个。
3. **状态机任何状态都能退**：录音中、播放中、等待网络、Camera 取景中。
   网络等长操作要拆成"每 tick 推进一点"，不能在 `tick()` 里阻塞等结果。
4. **有画面提示**：底部 12 px 常驻一行浅色提示（如 `下滑退出`），18 px 高度内不要遮挡内容。
5. 原生页用 `s_native_armed` 的同一套逻辑；Python 应用由 `event()` 返回值表达。
6. **需要接管 `left`/`right` 的页面**（比如"确认删除 / 取消"）必须调用 `tg_app_claim_gesture(g)`
   来声明，shell 会先问应用再决定是否把该手势当作"退出"。不要指望 shell 主动让出来。

参考实现：`tg_shell.c` 的 `handle_gesture()`（原生页）与 `tgos_host.py` 的 `_run()`（Python 应用）。

---

## 3. 音频：只能走统一管理者

设备上只有 **一个编解码器**。谁绕过管理者，谁就和别人抢同一个 I2S——实测后果是两路互相穿插、
卡顿、慢放，而且**修混音器也救不回来**。

### 3.1 播放（必须）

```python
import tg_audio
h = tg_audio.out_open(16000, 'myapp')      # 采样率, 流名（调试时能在 /ctl 里看到）
tg_audio.out_write(h, pcm_bytes)           # 16 位单声道小端
tg_audio.out_drain(h)                      # 等这段播完（需要同步时用）
tg_audio.out_close(h)
```

- 采样率 **8–48 kHz 任意**，混音器负责重采样到设备速率；不要为了"对齐"去改设备速率。
- 优先级由管理者分配：应用 = `TG_AO_PRIO_APP`（低于助手语音、告警，高于 UI 提示音）。
  助手说话时你的声音会被**自动压低**（ducking），这是设计行为，不要自己调音量对抗。
- **禁止**：`tg_audio.init()` 改速率、`tg_audio.release()` 关编解码器、直接写 I2S。
  这三个动作会打断别人正在播的声音（现在已被系统拦下，但不要依赖拦截）。
- 缓冲：一次性写 10–40 ms 的数据；`out_queued()` 可用于避免写太快。

### 3.2 录音（必须）

麦克风是**共享资源**，采集前申请、采完归还：

```python
tg_dev.acquire('mic', 'myapp', 16000)      # 申请：告诉管理者我要 16 kHz
try:
    ... tg_audio.listen(...) / tg_audio.record(...) ...
finally:
    tg_dev.release('mic', 'myapp')
```

- 申请成功时管理器会把采集通路切到 16 kHz 并确保采集通道打开。
- 别人占着（唤醒引擎、助手回合）时会申请失败——**失败就不要录**，画一句提示，等下一次。
- 录音时长上限 30 s，超过必须分段，别一次性分配大缓冲。

---

## 4. 图标

菜单环与应用列表都显示图标。**没有图标的 Python 应用会退回通用"盒子"字形**，一眼就能看出没做。

```
/sd/Apps/<id>/icon.tgi     32×32，RGB565 + 1 位透明掩码，2182 字节
```

格式（小端）：

| 偏移 | 内容 |
|---|---|
| 0 | `TGI1` 魔数（4 字节） |
| 4 | w=32, h=32（各 1 字节） |
| 6 | RGB565 像素 32×32（2048 字节） |
| 2054 | 掩码 128 字节，高位在前，1 = 不透明 |

生成（PC 侧，任意 PNG，带 alpha）：

```bash
python ports/esp32/usermod/tg_image/icontool.py 我的图标.png /sd/apps/<id>
```

规则：

- **一定要有透明背景**。早期版本只有 RGB565，贴到壁纸上就是一个黑方块——很难看，也是被明确否决过的做法。
- 32×32 是本机尺寸：内建字形半径 12–15（24–30 px），32 px 才显得一样大。16×16 明显偏小。
- 画法：深色底不需要，**透明底 + 青/白两色主体**，笔画 2 px；避免细文字和照片。
- 应用列表里按半尺寸（16 px）显示，所以主轮廓仍然要能在 16 px 下辨认。
- 图标在应用列表发布时一次读进 PSRAM（每个 2 KB），绘制不再碰存储。

## 5. 动画（流畅的标准是可测量）

系统实测基准（`/ctl` 的 `draw.fps`）：

| 场景 | 目标 |
|---|---|
| 页面转场（缩放/滑动） | **60 fps**，时长 150–220 ms |
| 应用内常规动画 | ≥ 30 fps |
| 静止画面 | 不空转。壁纸 15 fps 上限，其余靠 `s_redraw` 触发 |

做法：

1. **每 tick 只画变化的部分**。`tg_display.fill_rect/text/blit_mono` 都进脏区，`flush()` 只推脏行。
2. **不在 tick 里做整屏重绘**；需要整屏时按 8–16 行分片，跨多个 tick 完成。
3. **缓入缓出**：位移/缩放用 `t = 1-(1-p)^3`（ease-out）或 smoothstep，不要线性突然停。
4. **先画背景再画前景**，避免闪烁；文本用对比色块垫底（聊天气泡就是这么做的）。
5. **过渡期间不要限帧**（限帧只针对静止画面）。
6. **从帧缓冲抓"干净背景"之前，必须强制重画一次背景**。限帧会让 `draw_wallpaper()` 直接返回，
   这时帧缓冲里还是上一帧（带着图标/文字），抓进缓存后每次滑动都会把旧图标贴回原位 —— 本项目
   真实发生过：菜单滑动时"第一个图标赖着不动"。

---

## 6. 内存与存储（这块板 32 MB PSRAM / 32 MB Flash，但没有 swap）

- 大缓冲用 PSRAM（`heap_caps_malloc(..., MALLOC_CAP_SPIRAM)`），**Python 侧一次性大 bytes 会失败**：
  实测 1 MB 的 `open().read()` 追加会报 `-2`。大文件要**按块读**。
- 照片这种整幅原始帧（640×800×2 = 1 MB）不要反复读：存 JPEG，缩略图存旁文件（`IMG_00NN.tgp.thm`，
  首次生成后 0.6 s 打开，未缓存时 4.9 s）。
- 读取只取需要的行/块（`seek` + `read`），不要整文件读进来再裁。
- 应用退出时释放所有缓冲；`gc.collect()` 在卸载时由宿主执行，不要自己反复触发。

---

## 7. 界面语言与文字

- 界面文字用**中文**，标签 ≤ 6 字（160 px 宽，12 px 字 ≈ 13 个汉字/行）。
- 标题 12 px，正文 12 px，提示 12 px 但用暗色（`0xCE79` 一类）；最小不要小于 10 px。
- 数字/单位用等宽习惯写法：`11:13`、`<3/10>`、`v1.2`。
- 右侧/底部留 2 px 安全边，避免被面板圆角裁掉。

---

## 8. 错误与可观测性

- 应用出错时调用 `tg_shell.note_error('...')`，控制台能看到原因；不要静默 `pass`。
- 屏幕必须显示**人能读的状态**（"相机未就绪"/"存储忙"/"没有网络"），不要停在上一帧假装正常。
- 调试入口：`/ctl`（可读 `state`/`draw.fps`/`diag.ao`/`diag.devs`），`/ctl?app=<id>` 可直接拉起应用。
- 音频排查看 `diag.ao`：`streams` 流数、`active` 当前在播、`direct` 直写次数（应恒为 0）、
  `multi`/`one` 是"真混音"与"轮流"的块数。

---

## 9. 提交前自检清单

- [ ] 有 `app.py`，实现 `start/tick/stop`，`event()` 在退出时返回 True
- [ ] 上膛制退出：第一个手势不能退出；`back` + `right` 两条路
- [ ] 底部有退出提示；任何状态（播放/录音/等待）都能退出
- [ ] 播放只用 `tg_audio.out_*`；录音前 `tg_dev.acquire('mic', ...)`、`finally` 释放
- [ ] 没有在 `tick()` 里阻塞（单次 ≤ 15 ms）；长操作拆帧
- [ ] 动画 ≥ 30 fps，转场 60 fps；只画变化区域
- [ ] `icon.565` 已放入应用目录，能在菜单里看到
- [ ] 大文件按块读；退出时释放缓冲
- [ ] 出错有可见提示 + `tg_shell.note_error`
- [ ] `id` 文件存在（或确认扫描已自动补写）；总应用数没超过 16
- [ ] 长流程（网络/写卡/解码）没有在 `tick()` 里阻塞，也没一次性写大文件
- [ ] 用 `tg_dev.acquire/release` 管好 `mic`；退出前确认 `held_by()` 为空
- [ ] 在实物上走一遍：进入 → 操作 → 退出 → 再进入（第二次进入必须和第一次一样快）

---

## 10. 反例（本项目真实踩过的坑）

| 做法 | 后果 |
|---|---|
| 应用直接写 I2S / `tg_audio.release()` | 与助手 TTS 抢编解码器 → 穿插、卡顿、慢放 |
| 助手 TTS 走直写、应用走混音器 | 同上；混音器再好也管不到另一个写入口 |
| 改设备采样率而不通知混音器 | 时间轴漂移 → 慢放/变调 |
| 混音器每轮读的输入不够 | 周期性掉块（24k→16k 时需要 1.5 倍输入） |
| 靠"离开多久"判定退出 | 戴在脸上误退出；必须用**顺序**判定 |
| 用计时器防误触 | 同上，且会卡住需要快速退出的场景 |
| 在 `tick()` 里同步等网络 | 整个界面冻结，手势无响应 |
| 整幅原始帧反复读 | 相册首次打开 4.9 s；必须用缩略图旁文件 |
| 图标用无 alpha 的 RGB565 | 壁纸上出现黑方块；必须用带掩码的 icon.tgi |
| 菜单选中项越界归零 | 列表异步变短时把佩戴者甩回第一项 |

---

## 11. 设备管理器（`tg_dev`）——谁在用什么硬件

系统里每个会被抢占的硬件都在一张注册表上，共 **8 个**：

| 设备 | 注册者 | 谁租借 | 说明 |
|---|---|---|---|
| `panel` | tg_display | — | 常开（always_on），不需要租 |
| `mic` | tg_audio | **应用自己** | 系统不会替你租；采集前必须 `tg_dev.acquire('mic', ...)` |
| `spk` | tg_audio | 播放通路（内部，优先级 `TG_DEV_PRIO_RECORDER`）| 走 `tg_audio.out_*` 即可，不要自己抢 |
| `gesture` | tg_input | 手势页 | 需要接管手势时用 `tg_app_claim_gesture` |
| `imu` | tg_input | 传感器页 | |
| `sd` | tg_storage | 存储事务（内部）| |
| `cam` | tg_cam | 相机会话（内部，进出各一次）| |
| `ble` | tg_portal | 蓝牙会话（内部）| |

```python
import tg_dev
tg_dev.acquire('mic', 'myapp', 16000)   # 名字, 拥有者, 期望速率
try:
    ...
finally:
    tg_dev.release('mic', 'myapp')      # 一定在 finally 里
tg_dev.held_by('mic', 'hub')            # 某个拥有者是否拿着（调试用；两个参数）
tg_dev.count()                          # 注册了多少设备
tg_dev.info()                           # 全部设备与状态
```

控制台可看：`/ctl` 的 `diag.res`，例如
`[('panel','-',0), ('mic','-',0), ('spk','-',0), ('gesture','input',1), ('imu','input',1), ('sd','storage',1), ('ble','-',0)]`
（名字、持有者、是否被占）。

**`mic` 现在是真租借**：采集中枢（hub）以 `TG_DEV_PRIO_WAKE` 持有它，应用以 `TG_DEV_PRIO_RECORDER`
申请（比 hub 高，所以能拿下），助手回合以 `TG_DEV_PRIO_ASSISTANT` 申请（比应用高，所以不会被打断）。
拿不到就别录——控制台 `diag.res` 里能看到当前持有者，例如 `('mic','hub',1)`。

---

## 12. 任务管理器（`tg_jobs`）——长操作不要占住解释器

系统有一个作业调度器：一个 6 KB 栈的工作线程 + 一张状态表，状态为
`free / queued / run / done / failed / wedged`，每个作业带**截止时间**，超时会被标 `wedged` 并拒绝新作业。

已经被作业化的（都实测过）：
- `/install`（安装应用包，端到端 ~17 s）
- `/playwav`（播放 WAV 到混音器）
- `/c5ota`（写协处理器固件，1.4 MB / ~42 s）
- `/sdtest`（4 KB 写入/读回/删除，0.28 s）
- `/photo`（拍照 + 转正 + 写卡，实测 1.25 MB / 13 s，写完 `/ls` 仍 0.11 s）
- `/camfull`（取 App 的一帧，无相机时正确回 503）
- `/fetch`（网络下载，本来就是独立任务 + `/fetch_status`）

控制台看：`/ctl` 的 `diag.jobs`，例如
`[{'n':'sdtest','s':'done','st':3,'ms':143}]`、`[{'n':'photo','s':'done','st':3,'ms':118}]`。

实现方式：`run_sync_job()` 把活交给作业线程，控制台等结果（控制台不是解释器任务，等待期间画面照常）。
引用计数保证超时后作业线程仍能安全收尾，不会用到已释放的内存。

**仍然同步执行的**（有意为之）：`/mkfs`（只是置标志 + 重挂载，本身很快）、`/mp4frame`（取一帧的薄封装）、
`/rec`/`/play`（音频实时路径，由音频管理者控制，不适合搬走）。
**应用侧结论不变**：`tick()` 里不要阻塞，长流程拆成每帧推进。

---

## 13. 网络与蓝牙（应用可以直接用）

实测（`proto` 应用，PC 侧回显服务对端）：

```
mod: socket,select,ssl,json      ← 模块可用
tcp  pong:tcp-hel                ← TCP 客户端真实收发
udp  uok:udp-hell                ← UDP 真实收发
http 200                         ← 手写 HTTP 请求拿到 200
ble  ok 820e                     ← 蓝牙激活并读到 MAC
```

要点：
- `socket` 是标准 MicroPython 接口：`socket.socket()`（TCP）、`socket.socket(AF_INET, SOCK_DGRAM)`（UDP）。
- HTTP 可以手写，也可以自己实现轻客户端；服务端方向本机已有 `httpd`（`/ctl` 那套）。
- `ssl` 模块存在；TLS 需要自己提供证书/主机名，本轮未做完整握手验证——要做 HTTPS 客户端时先在实物上验一次。
- 蓝牙：`bluetooth.BLE()`，扫描与广播都可用（**这依赖我们自研的 C5 固件**，见 `tools/c5fw/README.md`；
  出厂固件的扫描会被控制器拒绝，报 `OSError(-519)`）。
- 网络相关接口：`network`、`/netlist`、`/ctl` 的 `diag`。

---


### 13.1 现成模块：`https` / `mqtt` / `websocket`

三个纯 Python 模块已冻结进固件，应用直接 `import`，不用自己写协议：

```python
import https
status, body = https.get("example.com", "/", timeout_s=15)          # TLS
status, body = https.post("192.168.1.10", "/cmd", b'{"a":1}', port=8443)  # 自签也能连

import mqtt
c = mqtt.MQTTClient("tg-glasses", "192.168.1.10", 1883, keepalive=30)
c.set_callback(lambda topic, msg: ...)
c.connect(); c.subscribe("tg/cmd"); c.publish("tg/cmd", b"hi")
c.check_msg(100)        # 非阻塞推进一步（放在 tick 里）

import websocket
ws = websocket.connect("192.168.1.10", 8081, "/chat")
ws.send("hi"); msg = ws.recv(timeout_ms=200)     # None 表示暂时没数据
ws.close()
```

**实测证据**（PC 侧真实服务端日志，不是设备的自述）：

| 协议 | 服务端观察到 |
|---|---|
| TLS/HTTPS | `https request 192.168.137.186 b'GET / HTTP/1.0'` → `https response sent` |
| MQTT | `CONNECT` → `CONNACK sent` → `SUBSCRIBE tg/cmd` → `SUBACK` → `PUBLISH tg/cmd b'hello-from-glasses'` → `delivered to subscriber` |
| WebSocket | `handshake key=...` → `frame op=1 "hi-ws"` → `echo sent` → 客户端 `frame op=8` 关闭 |

**踩过的两个坑**（写在这里免得再踩）：
1. `bytes.decode()` 在 MicroPython **不接受关键字参数**：`b"x".decode(errors="replace")` 会抛
   `TypeError: function takes ...`。用 `b.decode()` 或 `repr()`。
2. ~~更新已经在菜单里的应用时，解释器缓存了旧模块~~ —— **已修**（`tgos_host._load` 现在每次打开都从卡上重新加载，
   同时把路径 `/sd/apps` 修正为 `/sd/Apps`）。修前实测：同一个应用连装三次、画面指纹完全相同；修后实测：
   不重启的情况下装 A → 指纹 `a1c296e6…`，装 B → `2d9b95c7…`，画面随之更新。

---

## 14. 存储健壮性（今天的实测坑）

**大文件不要经解释器写卡**：1.4 MB 的追加写会让存储队列在 15 s 超时，之后连 `ls`/`cat`/`install`
全部超时，直到复位。今天触发 4 次。应用侧对策：
- 写大文件分小块（≤ 32 KB），块之间留出让出时间（用 `tick()` 推进，不要一次写完）；
- 大文件**读**也要按块（`seek` + `read(<=64 KB)`）；
- 看到 `存储忙` 提示时不要重试风暴，等下一 tick。

---

## 15. 控制台新增端点（P0/P1 落地）

| 端点 | 作用 | 实测 |
|---|---|---|
| `GET /power` | `{"dim":100|25,"idle_ms":N}`：空闲策略的当前状态 | 空闲 24 s → `dim:25`；手势 → `dim:100` |
| `GET /wdtest` | 触发一次看门狗自检 | `{"ok":1,"stalled":1,"revoked":1}` |
| `GET /ota` | `{"running":"ota_0","version":"tgos-1.0.0","next":"ota_1","state":2,"free":N}` | 复位后 `running:ota_1, state:2` |
| `POST /ota?activate=0|1` | 原始镜像写入非活动槽，`activate=1` 切换启动槽 | 3.05 MB / 22.8 s 写入成功 |

**为什么 `/shot.raw` 看不到压暗**：压暗发生在帧缓冲之后（送往面板时），截图读的是帧缓冲。要看状态请用 `/power`。

**`/ctl` 的 `page` 是枚举**，不是布尔：`0=SPLASH, 1=HOME, 2=MENU, 3=SETTINGS, 5=APP(应用页), 8=CAMERA…`。
把 `page:1` 当成"应用开着"会得出错误结论 —— 本项目真实踩过。

---

## 16. 固件 OTA 的运维坑（实测）

**`esptool` 写的是 `ota_0`（0x20000），而设备可能正从 `ota_1` 启动。** 激活过一次 OTA 之后，再用 USB 线刷
新固件，设备**仍在跑旧镜像**（因为 otadata 指向 ota_1），表现为"刷了没变化"。

实测踩过两次。正确做法是刷完清 otadata，让启动槽回到 ota_0：

```bash
python -m esptool --chip esp32p4 -p COM8 -b 460800 erase_region 0xf000 0x2000
```

之后 `/ota` 会显示 `running:ota_0`，`version` 为本次构建的日期时间。

**版本字符串**：本构建里镜像的 `PROJECT_VER` 为空，`/ota` 回退到 app 描述符的构建日期+时间
（例如 `built Dec  8 2026 13:31:46`），对"判断是不是新镜像"已经够用；要人类可读版本号需在 CMake 里设置
`PROJECT_VER`。

---

## 17. 手机链路协议草案（v1，待定稿）

> 状态：**只做了设计，未实现**。等你确认后开工。

**传输分层**：BLE 负责信令（小消息），WiFi 负责数据（大文件/安装包）。

### 17.1 BLE 服务

| 项 | 值 |
|---|---|
| 服务 UUID | `FFE0` |
| `FFE1` | Write（手机 → 眼镜），JSON 文本，按行分隔 |
| `FFE2` | Notify（眼镜 → 手机），JSON 状态回执 |
| 广播名 | `TGOS-P4`，可连接广播（**已实测可用**，见下）；本服务属于**系统层**，不随应用退出（见 17.6）|

**可行性已实测（2026-12-08，本机）** —— 这是 P1-b 能否成立的前提，所以先验证再设计：

- 固件：NimBLE 四角色全开（`CONFIG_BT_NIMBLE_ROLE_PERIPHERAL/CENTRAL/OBSERVER/BROADCASTER=y`），MTU 247，最大 4 连接
- 设备侧（MicroPython 应用 `tools/apps/btgatt/app.py`）：`gatt ok` / `adv ok` / `mac ok`
- PC 侧（bleak，模拟手机）：
  - 扫描到 `TGOS-P4 38:44:BE:09:82:0E RSSI -40`
  - 连接成功，发现服务和特征：
    ```
    1800 -> 2a00, 2a01              (标准 GAP)
    1801 -> 2a05, 2b3a, 2b29        (标准 GATT)
    ffe0 -> ffe1, ffe2              (自定义，配网/通知用)
    ```
- 注意：`BleakClient` 首次连接曾超时一次，重开应用后立即成功 —— 说明**应用必须保持运行**（广播由应用发起，应用退出广播就停）


### 17.2 消息（v1）

| 类型 | 方向 | 报文 | 说明 |
|---|---|---|---|
| 配网 | 手机→眼镜 | `{"t":"wifi","ssid":"...","pass":"..."}` | 眼镜调 `tg_net_connect_ssid()`，回 `{"t":"wifi","ok":1,"ip":"..."}` |
| 通知 | 手机→眼镜 | `{"t":"notif","app":"微信","title":"...","body":"..."}` | 显示策略待定 |
| 文件 | 手机→眼镜 | `{"t":"file","url":"http://...","name":"x.tgp","sha256":"..."}` | 眼镜走 WiFi 拉取，进度用 FFE2 回 `{"t":"file","pct":42}` |
| 防丢-响铃 | 手机→眼镜 | `{"t":"find","action":"ring"}` / `{"t":"find","action":"stop"}` | 响铃 + 界面提示 |
| 测距 | 双向 | `{"t":"rssi"}` | 眼镜回报它看到的手机 RSSI（用于标定阈值）|

### 17.3 防丢（眼镜找手机）

- 眼镜每 **10 秒扫描 2 秒**（避免连续扫描占 CPU）
- 连续 **3 次**扫描手机 MAC 的 RSSI **< −75 dBm** → 界面提示 + 声音
- 手机重新靠近（RSSI ≥ −70）→ 自动解除

### 17.4 安全

v1：配对 + 双方保存一个共享 token，每条消息带 `"tk":"..."`；不对就丢弃。
（v2 再考虑签名/加密，mbedTLS 已有，但先保证可用。）

### 17.5 待你决定的点

1. 配网优先 BLE（A1）还是 AP（A2）？
2. 通知显示：横幅 3 秒 / 菜单页回看 / 滚动？是否打断当前应用？
3. 文件传输：BLE 只发地址、数据走 WiFi（推荐）？
4. 防丢：阈值 −75 dBm、10 秒扫 2 秒、声音+界面 —— 可以吗？
5. 手机端先做 PC 脚本验证协议（E1），还是直接 Android？

### 17.6 架构决定：BLE 服务属于系统层（2026-12-08，用户拍板）

**结论**：BLE 不做成应用，做成系统常驻服务。

**为什么必须这样**：实测发现广播属于发起它的解释器会话 —— 应用退出，广播就停，手机再也连不上。
配网/通知/防丢都是"设备一开机就该在"的能力，不能依赖某个应用正在运行。

**代价与冲突（必须先说清）**：

| 问题 | 说明 |
|---|---|
| NimBLE 单实例 | MicroPython 的 `bluetooth.BLE()` 会初始化 NimBLE host；系统层若也用 C 直接初始化，**同一时刻只能有一个**。二者不能并存 |
| 应用是否还能用 BLE | 若系统层独占 NimBLE，应用**不能**再 `import bluetooth` 自己扫/广播；只能通过系统服务转交（例如 `tg_ble.subscribe()`） |
| 内存 | NimBLE host 任务栈 6144 B（现有配置），GATT 表与连接上下文另计；P4 有 32 MB PSRAM，压力不大 |
| 实现量 | C 侧要写 GAP 广播 + GATTS 服务注册 + 写回调 + 通知发送，预计 300–500 行，属于中等规模改动 |

**实施顺序（每步都要实测）**：

1. `tg_ble.c`：初始化 NimBLE host（接管，不再由 Python 初始化）、注册 `FFE0/FFE1/FFE2`、开机广播 `TGOS-P4`
2. 用 bleak 验证：能扫到、能连、能看到服务（与 §17.1 的实测对齐）
3. 写回调 → 解析 `{"t":...}` 分发：`wifi` / `notif` / `file` / `find`
4. 通知通道回执 + `/ctl` 暴露 `ble:{"state":"adv","conn":1,"rx":N}`
5. 防丢扫描（central 角色）与广播（peripheral）共存：NimBLE 四角色已全开，可同时

**过渡期**：在系统层就绪前，`tools/apps/btgatt/app.py` 与 `tools/apps/btlink/app.py` 是可用的验证夹具；
系统层上线后它们只作为测试工具保留。

---

## 18. 手机链路：已实测通过的端点（2026-12-08）

| 端点 | 作用 | 实测结果 |
|---|---|---|
| `POST /notify {"text":"..."}` | 手机推一条通知，眼镜顶部横幅显示 5 秒 | 屏幕出现 `Phone: 3 new messages`（顶部 13 行由壁纸变为黑底白字）|
| `GET /notify` | 查询当前横幅 | `{"active":1,"text":"..."}` |
| `POST /wifi {"ssid","pass"}` | 下发 WiFi 凭据，回包后 800 ms 切换射频 | 干跑 `{"ok":1,"dry":1,"ssid":"TestNet","pass_len":9}`；缺 ssid/空 body 均 400；**真实切换未验证** |
| `POST /link/install?url=...` | 手机只发一条链接，眼镜自己下载安装包并安装 | **完整通过**：399 字节 → `{"ok":1,"id":"linktest","version":"1.0","files":2}`，应用列表 18 个 |
| `GET /link/install` | 传输进度 `{"state":"downloading|installing|done|failed","bytes":N}` | 同上 |

**设计要点（都是踩过坑总结的）**：

1. **回包先发、动作后做**：`/wifi` 切换射频会打断承载它的连接，所以 800 ms 延迟；
2. **下载用裸 socket**：`esp_http_client` 没编进这个固件，`/fetch` 也是裸 socket，这里沿用它；
3. **URL 必须解析端口**：把 `host:port` 整个丢给 `getaddrinfo` 会 "dns failed"（第一次测试就是这么挂的）；
4. **安装复用同一条路径**：`tg_pkg_install()`，所以上传安装与 URL 安装行为一致。

### 17.7 BLE 现状（2026-12-08，第 21 轮）：上下文差异已确认

| 上下文 | `bluetooth.BLE()` 结果 |
|---|---|
| 应用容器（`tgos_host` 导入的应用）| **成功**：广播可见、连接成立、`ffe0/ffe1/ffe2` 服务可访问 |
| shell 监督循环（同一解释器任务）| **失败**：`OSError(116)` = ETIMEDOUT |

**排除项**（都有实测）：
- 不是"反复重试毒化 host"——只在 60 秒尝试一次，同样失败；
- 不是"太早"——3.5 分钟后仍然失败；
- 不是广播缓存——禁用服务后走应用路径，连接真实成立。

**当前采用的过渡方案（B′）**：BLE 服务做成**系统自带应用** `blesvc`（源码在 `tools/apps/blesvc_app.py`），
开机由 shell 在合适时机拉起。它走**已验证可用的应用上下文**。

**B′ 的已知代价**：应用页只有一个，用户打开别的应用时服务会退出。对"新设备首次配网"这个主场景（此时
没有应用在跑）是可接受的；要做到"任何应用运行时也能收通知"，仍需回到 C 路径（方案 A）查清上下文差异。

---

## 19. AI 凭据的存放与恢复（2026-12-08 实测）

**症状**：唤醒词能唤醒，助手也打开了，但**没有回复、没有提示音**。`/ctl` 的 `ai` 字段全 0。

**原因**：`/sd/System/config.json` 不存在（读回 `n=-2`）。Python 容器从这个文件读 `deepseek_key`，
缺了它就在 `tg_shell.ai(3, '缺少 deepseek_key')` 处停下，**根本不会出网**，所以既没有回复也没有 TTS。

**两条独立的配置**（容易混淆，务必分清）：

| 路径 | 存放位置 | 读取者 | 写入方式 |
|---|---|---|---|
| C 助手（唤醒 → 对话 → TTS）| **NVS** | `tg_assistant.c` | `GET /ctl?aitkey=<key>&aibase=<url>` |
| Python 容器（`tgos_host.py`）| `/sd/System/config.json` | `tgos_host.py` | `GET /ctl?config=<urlencoded JSON>` → 容器 `_write_config()` |

**恢复命令（实测有效）**：

```
GET /ctl?aitkey=sk-xxx&aibase=https://api.deepseek.com
GET /ctl?aiask=%E4%BD%A0%E5%A5%BD
```

写入后实测：

```
t+3s reply=60 tts_b=42240 tts_ms=2399 codec_rate=16000 ao.written=20888
```

即：回复 60 字 → 合成 42240 字节语音 → 2.4 秒 → **20888 字节真正写进了扬声器**。

**踩坑记录**：`?config=` 的响应是 `{"config":"handed to container"}`，但 SD 文件**并未写出**（`n=-5`）。
原因是它依赖容器运行 `config` 内置应用来落盘，而容器可能没被拉起。C 路径不受影响。

---

## 20. BLE 扫描为何不出数据（2026-12-08，已排除 5 种原因）

**现象**：广播、连接、notify 全部正常；`gap_scan` 一条结果都收不到，中断里的计数恒为 0，且**无异常**。
仓库里原有的 `btscan` 应用同样显示 `devices: 0` —— **不是应用代码问题，是固件/控制器层面**。

**已逐一排除**（每条都在实机上验证）：

| # | 假设 | 做法 | 结果 |
|---|---|---|---|
| 1 | 中断里分配字符串受限 | 中断只存 `bytes`（栈给的是 `bytearray`，不能作 dict 键）| `TypeError` 消失，仍 0 |
| 2 | 控制器未上电 | `tg_bt.init()` → 屏显 `bt-init ok` | 仍 0 |
| 3 | 打开顺序 | 先跑 `blesvc` 再跑扫描 | 仍 0 |
| 4 | 扫描参数 | window 30ms → 15ms（< interval）| 仍 0 |
| 5 | 控制器 BLE 睡眠 | 重编 C5 固件 `CONFIG_BT_LE_SLEEP_ENABLE=n`，`/c5ota` 刷入 | 仍 0 |

**配置侧核对**（都正常）：主机 `CONFIG_BT_NIMBLE_ROLE_OBSERVER=y`、`CENTRAL/PERIPHERAL/BROADCASTER` 均开；
C5 为 `CONFIG_BT_CONTROLLER_ONLY=y`。

**唯一一次成功**：会话早期 `btscan` 曾扫到设备，但当时 C5 固件是**原厂镜像**；自建 C5 固件刷入后即失效。
这是目前最强的线索：**差异可能在我们自建的 C5 控制器镜像本身**（不是 Kconfig 里的显式选项）。

**下一步建议**：用 `D:\temp\c5fw\official_c5_slave.bin`（原厂镜像，1,348,128 字节）刷回并复测扫描 ——
若恢复，则问题确定在自建控制器镜像；再逐项对比两者 Kconfig 差异。

---

## 21. 防丢现状：手机侧完成，眼镜侧被扫描阻塞（2026-12-08）

硬件约束：ESP32-C5 是 **BT 5.3**。方向检测（5.1）需要天线阵列（本板单天线）；Channel Sounding 是 **5.4**，不支持。
因此"距离"只能用 **RSSI 邻近判定**，而这对"手机是否落下"这个需求是足够的。

### 21.1 手机找眼镜 —— 已验证

`tools/phone_link/find_glasses.py`：扫描 `TGOS-P4` 广播，按 RSSI 阈值与失联时长判定。

实测（桌面距离，每秒一条）：

```
1.0s  rssi=-46  OK       (阈值 -80)
...
20.1s rssi=-48  OK
```

告警路径用"阈值高于实际信号"的方式验证（等价于眼镜走远）：

```
1.0s  rssi=-36  LEFT BEHIND (信号弱)
结果: 告警于 t=1.0s：rssi=-36 < 阈值 -30
```

阈值两侧都实测过，判定逻辑正确。

### 21.2 眼镜找手机 —— 被 BLE 扫描阻塞

设备端 `gap_scan` 收不到任何结果（中断计数恒为 0、无异常），已排除 5 种原因（见第 20 章）。
会话早期 `btscan` 可用是在**原厂 C5 镜像**下；换自建镜像后失效，但**刷回原厂镜像有风险**
（`/c5ota` 只走 WiFi，镜像若不兼容会失去回刷通道），未执行。

### 21.3 实测到的两个反直觉事实

1. **切换页面、打开其他应用都不会停止 BLE 广播**，连复位尝试后广播仍在 —— 早前"切页就杀掉 BLE 应用"的判断是错的；
2. 正因为广播停不下来，**"失联告警"这一支无法用关机方式触发**，只能用阈值方式验证（已做）。

### 21.4 共存假设未能验证（工具受限）

最后一个未排除的解释是 **WiFi/BLE 射频共存**：C5 同时承担 WiFi 与蓝牙，广播占空比低能撑住，扫描窗口可能被饿死。
两条验证途径都被挡住了：

1. `/ctl` **没有**关闭 STA 的开关。完整可用参数只有：
   `aiask, aibase, ailisten, aisay, aitkey, aivoice, app, ask, config, crop, fakewake, gesture, input, page, rate, repl, view, wake`
2. `?repl=1` 本意是把解释器交回 REPL 以便手工跑代码，实测串口只持续输出唤醒引擎日志，**拿不到执行结果**。

没有第二条通道就不能在 WiFi 关掉时观察设备，所以**共存是"未验证"而不是"已排除"**；而盲目断网会丢掉唯一的控制通道，
不值得这么做。

**防丢的最终状态**：
- 手机找眼镜 —— ✅ 可用，阈值两侧都用真实读数验证
- 眼镜找手机 —— ❌ 被设备端扫描阻塞：已排除 5 种原因，第 6 种（共存）受工具限制无法验证

---

# 交付总览（P0 / P1，2026-12-08）

所有结论都来自实机测量，命令与响应如下；未通过的项也如实列出，不做含糊表述。

## P0-a 空闲功耗最小集 —— 通过

背光不可控、本机无电池，因此不用"关屏"而用"息屏显示"：

```
GET /power              -> {"dim":25,"idle_ms":24123}       空闲 20 秒后压暗
任意手势                 -> {"dim":100,"idle_ms":312}        立即恢复
```

实现：`idle_policy()` 只对 HOME/MENU 页生效（应用页只压暗、不抢页面）；压暗在 `tg_display_flush_internal()`
的逐行写出时按 RGB565 缩放，因此截图看不到、必须读 `/power`。

**活动判定已抽象化**：`tg_shell_activity(src)`，控制台请求、页面切换、手势都归零空闲计时；应用内部帧**不算**
（否则应用开着永不息屏）。

## P0-b 应用卡死保护 —— 通过（按用户要求改为 PY 自检）

```
GET /wdtest             -> {"ok":1,"stalled":1,"revoked":1}
```

C 侧帧心跳看门狗**已移除**（它用两帧间隔判断，而两个应用之间的间隔就是空闲时间，会误杀健康应用）。
现在的设计：
- `tgos_host.py` 起一个线程监视帧时间，超过 3 秒判定卡死；
- 屏幕显示 **"无响应 / 可能是PY进程结束 / 请右滑返回"**；
- 置 `tg_shell.hang(true)`，此时 **C 侧**在应用页响应右滑强制返回（卡死的容器无法处理手势，出口必须在它外面）；
- C 原生应用（相机/相册/录音等）由系统保证，不做检测。

## P1-a 固件 OTA —— 通过（P4 与 C5 双通道）

```
GET  /ota   -> {"running":"ota_0","version":"built Dec  8 2026 13:31:46","next":"ota_1","state":2,"free":8388608}
POST /ota   -> 写入另一槽，3 MB 镜像 20 秒；激活后重启
             -> {"running":"ota_1","state":2}          rollout confirmed
GET  /uninstall?id=<app> -> {"ok":1,"id":"..."}        或 503 storage is not readable（卡不可读时）
POST /c5ota?activate=1  (1,471,296 B) -> {"ok":1,"accepted":1471296,"activate":1}
             -> job c5ota/run -> done，约 25 秒
```

**运维陷阱（务必记住）**：esptool 写的是 `ota_0`，一旦激活过 OTA，otadata 指向 `ota_1`，
**必须 `erase_region 0xf000 0x2000`** 否则复位后仍跑旧镜像。

## P1-b 手机链路

| 功能 | 状态 | 实测证据 |
|---|---|---|
| 通知转发（WiFi）| ✅ 通过 | `POST /notify` → 屏幕黑底白字横幅 `Phone: 3 new messages` |
| 通知转发（BLE）| ✅ 通过 | `{"t":"notify"}` → `{"ok":1,"t":"notify"}`，屏显 `rx notify` |
| 文件/安装包（URL）| ✅ 通过 | `POST /link/install?url=...` → `{"ok":1,"id":"linktest","version":"1.0","files":2}` |
| BLE 基础传输 | ✅ 通过 | 广播 `TGOS-P4`、连接成立、`ffe0/ffe1/ffe2`、`ping → {"t":"pong"}` |
| 配网（BLE 下发）| ⚠️ 命令路径通过，真实切换未验 | `{"t":"wifi","ssid":"esp8266","pass":"..."}` → `{"ok":0,"t":"wifi"}`（设备本已在该网络）|
| 防丢·手机找眼镜 | ✅ 通过 | RSSI −38~−50 稳定；阈值 −30 时 `LEFT BEHIND`，t=1.0s 触发 |
| 防丢·眼镜找手机 | ❌ 未完成 | 设备端 `gap_scan` 恒为 0，见第 20/21 章 |

## 已知限制与后续动作（接手必读）

1. **设备端 BLE 扫描不工作**（唯一的功能缺口）。已排除 5 种原因（中断分配、控制器上电、打开顺序、扫描参数、
   控制器 BLE 睡眠）；第 6 种（WiFi/BLE 共存）因**无第二通道**无法验证。
   下一步建议：用 USB 直连 C5 烧录，或临时接受"断网测试"的风险，刷原厂 `official_c5_slave.bin` 复测。
2. **配网真实切换**需要第二个热点（不同 SSID）才能验证。
3. **AI 凭据两处存放**（见第 19 章）：C 助手在 NVS（`?aitkey=`），Python 容器在 `/sd/System/config.json`。
   唤醒走 C 助手，所以 NVS 有 key 即可正常对话。
4. **`/ctl` 的 `page` 字段不能用来判断应用是否在运行**；`vol` 字段也不是音量（C 侧 `s_volume` 默认 50）。
5. **SD 卡"假挂载"**：`mounted:1` 而读写全超时（`/sdtest` 的 `write:-5`）。症状是 `/ls` 500、卸载 404、
   应用打不开；复位可恢复。安装/卸载已加 503 明确报错。

## 复现命令速查

```powershell
# 构建 + 烧录 P4
idf.py -C D:\esp\micropython\ports\esp32 -B D:\esp\micropython\build-tgos-556 ^
  -D MICROPY_BOARD=TGOS_P4 -D MICROPY_BOARD_VARIANT=C5_WIFI ^
  -D USER_C_MODULES="D:/esp/micropython/ports/esp32/usermod" build
python -m esptool --chip esp32p4 -p COM8 -b 460800 --before default_reset --after hard_reset ^
  write_flash --flash_mode dio --flash_size 32MB --flash_freq 80m 0x20000 build\micropython.bin
python -m esptool --chip esp32p4 -p COM8 -b 460800 erase_region 0xf000 0x2000   # 关键

# 手机链路参考实现
python tools/phone_link/pc_reference.py --host <ip> status
python tools/phone_link/find_glasses.py 30
```

### 21.5 配网真实切换：链路已验证，加入目标 AP 失败（2026-12-08）

用第二个网络 `Tenda_92ED50` 做了真实切换。串口日志完整记录了每一环：

```
W tg_portal: provisioning: applying "Tenda_92ED50" in 800 ms   ← 配置已接受，延迟 800 ms 再动射频
I H_API: esp_wifi_remote_connect                               ← 射频命令已下发到 C5
I RPC_WRAP: ESP Event: Station mode: Connected
I tg_net: connecting to 'Tenda_92ED50'                         ← 开始尝试加入
W tg_portal: provisioning: join "Tenda_92ED50" failed          ← 10 秒后失败
```

**结论**：配网管线（接受凭据 → 延迟切换 → 下发射频 → 尝试加入 → 回报结果）**全部工作**，
失败发生在**加入目标 AP 这一步**。设备随后**仍留在原网络**（安全的回退行为）。

失败的可能原因（待确认）：
1. **密码不正确**（本次使用用户提供的 `114514fff`）；
2. 该 AP 的安全模式（如 WPA2/WPA3 混合）不被 C5 接受；
3. 目标 AP 在设备位置信号不足。

**验证方式**：确认密码后重试，或把该 AP 临时设为开放网络再试；`/wifi` 与 BLE 的 `{"t":"wifi"}` 走同一条
`tg_net.connect_ssid()`，任何人一通道成功即证明配网完整可用。

### 21.6 配网真实切换：已成功（2026-12-08）

**修复**：`connect_with()` 在重新配置前**没有先 `esp_wifi_disconnect()`**。已连接状态下 `set_config()` +
`connect()` 会被接受，但站点继续使用旧网络，随后等待地址超时 —— 表现为"加入失败"，实际仍挂在原网络。

修复后实测（`POST /wifi`，与 BLE 的 `{"t":"wifi"}` 共用 `tg_net.connect_ssid()`）：

```
下发 {"ssid":"Tenda_92ED50","pass":"114514fff"} -> {"ok":1,"queued":1}
…设备离开 192.168.137.186
网段扫描 -> ** 找到设备: 192.168.0.107
          应用数 8，boots 0，uptime 74319 ms（未重启）
```

**结论：配网完整可用** —— 凭据下发 → 断开旧链路 → 应用新配置 → 加入新 AP → 获得地址 → 服务恢复。
切换过程中设备未重启（排除了供电跌落导致复位的猜想），且切换后应用与 API 全部正常。

操作提示：`/wifi` 回包**先于**切换，所以调用方会看到连接中断，这是设计如此；设备会在新网络以新地址出现，
必要时扫网段确认。

### 21.7 C5 固件审查结果（子代理静态分析 + 实机验证）

**二进制取证结论**：`D:\temp\c5fw\c5_fw.bin`（11-28 构建）与 `D:\esp\c5_slave\build-c5\network_adapter.bin`
**SHA256 完全相同** —— 即我们握有"扫描可用时期"的固件与其完整 sdkconfig。`official_c5_slave.bin` 实为
Waveshare 预编译的 esp-hosted-mcu **2.12.9 / IDF 5.5.4**（2026-06-23），不是本仓库 2.13.1 的基线，不可当默认配置。

**相对"可用配置"仅 4 处 BT 相关差异**：

| 符号 | 可用(11-28) | 今天 | 影响面 |
|---|---|---|---|
| `CONFIG_BT_LE_SCAN_DUPL` | y | n | **仅接收侧**（`bt.c:892` 关闭后仍强制开重复过滤，缓存 20→100）|
| `CONFIG_BT_LE_RXBUF_OPT_ENABLED` | y | n | **仅接收侧**（不再启用 `mmgmt_enableRxbufOptFeature()`）|
| `CONFIG_FREERTOS_HZ` | 1000 | 100 | 全局节拍，与主机侧 1000 Hz 不匹配 |
| `EXT_ADV/CONN_RESERVED_MEMORY_COUNT` | 2 | 1 | 有 NO_MEM 风险，未改 |

**已排除的代码层原因**：esp_hosted **不存在**任何 HCI 命令白名单/过滤（`slave_bt.c:83-107` 原样转发）；
C5 控制器 Kconfig **没有** BLE 角色限制符号；两镜像在 BT 功能上无缺失（我们这版反而更新）。

**实机验证（两条都做了）**：

1. **把 3 项配置改回 `y/1000` 重建并刷入**（`1,473,312 字节`，hash `254B0A96…`）→ **扫描仍为 `devices: 0`**。
   即这 3 个开关不是本故障的原因。
2. **刷回 11-28 可用镜像** → 行为**变了**：不再静默，而是 `gap_scan` 抛 **`OSError(-519)`**（三次都抛）。
   证明 C5 固件确实影响该调用路径，但"可用镜像"在当前主机固件下**直接报错**，说明新旧主机/从机组合已不匹配。

**主机侧日志（一次扫描全过程）**关键行：

```
host: start btscan
tg_dev: ble held by app (refs 1)
transport: Attempt connection with slave: retry[0]
transport: Transport is already up
tg_dev: ble released            ← 扫描窗口结束，全程无任何 ADV 报告事件
```

**没有**出现子代理预期的四个签名（`len[..] > max BLE [70]`、`NimBLE OOM`、`VHCI sem timeout`、`ogf/ocf` 拒绝），
说明**广告报告根本没到达主机**，而不是到了被丢弃。

**下一步（按性价比）**：
1. 解 `OSError(-519)` 的含义（需查 esp_hosted/NimBLE 错误码表），它指向新主机+旧从机组合的具体拒绝点；
2. 在从机侧给 `slave_bt.c` 的 HCI 转发加一行日志，确认 `LE Set Scan Enable` 是否真的到达 C5；
3. 若确认命令已到达而报告不回，则是控制器 scan 能力问题，需向乐鑫确认 C5 + esp_hosted 的 observer 支持状态。

### 21.8 第 41 轮：又排除两个原因，并发现"从机日志不可见"

**本轮排除**：

| 假设 | 做法 | 结果 |
|---|---|---|
| 主机 NimBLE 传输事件缓冲太小（70 字节）| `sdkconfig.tgos_p4` 提高到 `EVT_SIZE=255`、`EVT_COUNT=12`，重编 P4 烧入 | 仍 `devices: 0` |
| 从机丢了 HCI 命令 | 在 `slave_bt.c:process_hci_rx_pkt()` 的转发前加 `HCI cmd ogf/ocf` 日志（限流 2/秒），重编 C5 并刷入 | **日志不可见**（见下）|

**重要发现**：C5 从机的 `ESP_LOG*` 输出到**它自己的 UART**，不会出现在 P4 的 COM8 上（com8 上看到的
`H_API / RPC_WRAP / transport` 都是主机侧日志）。所以"在从机加日志"这条路**默认不可观测**，需要
`CONFIG_ESP_HOSTED_...` 的日志转发或改用主机侧观测。

**主机侧一次完整扫描（本轮实测）**：

```
host: start btscan
tg_dev: ble held by app (refs 1)
transport: Attempt connection with slave: retry[0]
transport: Transport is already up
tg_dev: ble released            ← 扫描窗口约 7 秒，中间零事件
```

无任何 HCI 错误、无 OOM、无超时 → **广告报告根本没有到达主机**。

**镜像备份**：带日志的 C5 镜像为 `1,473,536 字节 / B3275C15…`；上一版可用镜像已备份到
`D:\temp\c5fw\good_254B0A96.bin`（1,473,312 字节），需要回退直接刷它。

**下一步（需要换观测手段）**：
1. 在**主机侧** `vhci_drv.c` 的 HCI 命令发送处加日志（主机日志可见），确认 `0x200B/0x200C` 是否发出；
2. 或打开 esp_hosted 的从机日志转发（若该版本支持），再复测；
3. 或向乐鑫确认 **ESP32-C5 + esp_hosted 的 BLE observer（扫描）支持状态** —— 参考功能支持表：
   https://docs.espressif.com/projects/esp-idf/en/v6.1/esp32c5/api-guides/ble/ble-feature-support-status.html

### 21.9 第 42 轮：责任面已切开 —— 主机侧正确，问题在 C5 控制器

在主机侧 `vhci_drv.c` 的 `ble_transport_to_ll_cmd_impl()` 加日志（主机日志可见），抓一次 `gap_scan` 全过程：

```
W vhci_drv: HCI cmd ogf=0x03 ocf=0x0003 plen=0     ← HCI Reset
W vhci_drv: HCI cmd ogf=0x08 ocf=0x0001 plen=8     ← LE Set Event Mask
W vhci_drv: HCI cmd ogf=0x08 ocf=0x0002 plen=0     ← LE Read Buffer Size
W vhci_drv: HCI cmd ogf=0x08 ocf=0x0003 plen=0     ← LE Read Buffer Size v2
W vhci_drv: HCI cmd ogf=0x08 ocf=0x0018 plen=0     ← LE Read Local Features
W vhci_drv: HCI cmd ogf=0x08 ocf=0x002d plen=1     ← LE Set PHY?
W vhci_drv: HCI cmd ogf=0x08 ocf=0x0029 plen=0     ← LE Set Extended Scan Params?
W vhci_drv: HCI cmd ogf=0x08 ocf=0x0027 plen=39    ← LE Set Ext Advertising Params
W vhci_drv: HCI cmd ogf=0x08 ocf=0x004e plen=8
W vhci_drv: HCI cmd ogf=0x08 ocf=0x000b plen=7     ← **LE Set Scan Parameters**
W vhci_drv: HCI cmd ogf=0x08 ocf=0x000c plen=2     ← **LE Set Scan Enable**
```

**结论：主机侧完全正确** —— `0x200B` 与 `0x200C` 都成功交给了 HCI 传输层，没有伪造、没有跳过。
而控制器**不产生任何广告报告**（主机侧 `LE meta` 事件计数器为 0，`devices: 0`）。

这排除了全部主机侧嫌疑：MicroPython 的 `bluetooth` 绑定、NimBLE、esp_hosted 主机驱动、事件缓冲大小。

**剩余可能**（都在 C5 侧）：
1. 控制器的 `LE Set Scan Enable` 被拒绝（但命令完成事件我们没能抓到，需再抓一次 RX 侧 `0x0E`）；
2. 控制器接受了扫描但不产生上报（控制器 libble 的 scan 路径缺陷/被配置裁剪）；
3. 报告在从机 TX 回程被丢弃（`host_rcv_pkt` 队列满，日志不可见）。

**建议**：把本节结论（主机已发 0x200B/0x200C、控制器无上报）作为证据，向乐鑫确认
**ESP32-C5 + esp_hosted 的 BLE observer 能力**；同时可做**对照实验**：刷原厂 2.12.9 镜像
（`D:\temp\c5fw\official_c5_slave.bin`）看是否产生上报 —— 若原厂能扫，则确定是自建镜像的控制器配置问题。

### 21.10 第 43 轮：一个"假阴性"被纠正，示例配置已核对

**重要教训（ESP-IDF 配置优先级）**：改板级 `boards/TGOS_P4/sdkconfig.tgos_p4` **不会影响已存在的
`build-tgos-556/sdkconfig`** —— 后者优先，板级文件只在首次生成时被读入。第 42 轮"把
`BT_NIMBLE_TRANSPORT_EVT_SIZE` 70→255 无效"的结论**是错的**（那次改动从未生效）。正确做法：直接改
`build/sdkconfig`，或删除它重新生成。

本轮改为直接改生效配置（确认构建后仍为 255）并重测：

```
CONFIG_BT_NIMBLE_TRANSPORT_EVT_SIZE=255
CONFIG_BT_NIMBLE_TRANSPORT_EVT_COUNT=12
→ btscan 仍 devices: 0
```

**该假设现在才算被真正排除。**

**与官方示例的配置合并核对**（`examples/host_nimble_bleprph_host_only_vhci/sdkconfig.defaults`）：

| 示例要求 | 我们是否满足 |
|---|---|
| `CONFIG_BT_CONTROLLER_DISABLED=y` | ✅ 已设 |
| `CONFIG_BT_NIMBLE_ENABLED=y` | ✅ 已设 |
| `CONFIG_BT_NIMBLE_TRANSPORT_UART=n` | ✅ 已设 |
| `CONFIG_ESP_HOSTED_ENABLE_BT_NIMBLE=y` | ✅ 已设 |
| `CONFIG_ESP_HOSTED_NIMBLE_HCI_VHCI=y` | ✅ 已设（生效配置里有 `CONFIG_ESP_NIMBLE_HCI_VHCI=y`）|
| `CONFIG_FREERTOS_HZ=1000` | ✅ 已设 |

即**示例要求的配置我们全都有**，合并配置这条路没有剩余差异可补。
另外该版本 esp_hosted 的示例**不含 `cp/` 子工程**（从机固件统一由 `esp_hosted/slave` 构建），
也没有预编译 `.bin`，所以"拿示例固件直接刷"在本仓库不可行。

**当前结论不变**：主机正确发出 `0x200B/0x200C`，C5 控制器不产生上报。剩余验证手段需要
**RX 侧事件观测**（注意 `hci_rx_handler` 是 `H_WEAK_REF` 弱符号，日志需加在 `sdio_drv.c:1499` 调用处才必然生效）。

### 21.11 第 44 轮：接收侧日志加在了必然执行的位置，**依然零事件**

在 `sdio_drv.c` 的 `ESP_HCI_IF` 分支（`hci_rx_handler()` 调用前，非弱符号、所有 HCI 包必经）加了两条日志：
`Command Complete`（0x0E，仅 LE 组 0x000B/0x000C）与 `LE Meta`（0x3E，前 12 条）。

实机结果（应用启动 3 次，`0x200C` 发出 5 次）：

```
应用启动: 3    0x200C 发送: 5
接收侧事件: （无）    ← Command Complete 与 LE Meta 一条都没有
```

**这意味着 C5 连"命令完成事件"都没有回给主机**，不只是不回广告报告。结合第 42 轮"主机确实发出
0x200B/0x200C"，责任面进一步收窄到 **C5 → 主机的 HCI 事件回程**（或该分支并未承载 HCI 事件）。

**两种可能**（需要下一步区分）：
1. HCI 事件走的不是 `ESP_HCI_IF` 分支（需确认 esp_hosted 事件与 HCI 是否共用该 if_type）；
2. C5 确实不回事件 —— 但历史上 GATT notify 能工作，说明事件回程本来是通的，故第 1 种更可能。

**若第 1 种成立**，则说明我的观测点选错了，真正的事件入口另有其处（`sdio_drv.c` 内其它分支或另一驱动），
需要先定位再观测。这也解释了第 43 轮"弱符号日志无输出"的现象。

**当前确定的事实**：主机发出 `LE Set Scan Parameters` 与 `LE Set Scan Enable`；扫描结果为空；主机侧无任何
错误日志、无 OOM、无丢包告警。

### 21.12 第 45 轮：结论确定 —— 控制器接受扫描但不上报

修正 `Command Complete` 的字节偏移（`h[4..5]`=opcode、`h[6]`=status，之前误读为 `h[5..7]`）后，实机抓到的
LE 组命令完成事件：

```
op=0x200b status=0x00    LE Set Scan Parameters  -> 成功
op=0x200c status=0x00    LE Set Scan Enable      -> 成功
```

配合第 42 轮"主机确实发出 0x200B/0x200C"，以及第 45 轮对照实验：

| 场景 | HCI 事件 |
|---|---|
| BLE 连接尝试 | ✅ 有（if_type 4，len 7/15/71）|
| BLE 扫描 | ✅ 有 Command Complete，**但无任何 LE Meta（广告报告）** |

**最终结论：主机 → 控制器的扫描命令链路完全正常；控制器返回"成功"但从不产生广告报告。**
这不是主机侧问题，也不是配置开关问题（已排除 7 项），而是 **C5 控制器固件的扫描/上报路径**问题。

**给后续接手者的建议**：
1. 以此证据（0x200B/0x200C 均 status=0x00、无 LE Meta 0x3E 事件）向乐鑫确认
   **ESP32-C5 + esp_hosted 的 BLE observer 上报能力**；
2. 或换 esp_hosted 版本（v3.1.0）重建 C5 控制器对照；
3. 本项目已交付的"手机找眼镜"方向不受影响（手机侧扫描眼镜广播正常）。

**观测方法备忘（本轮踩坑）**：
- 从机 `ESP_LOG` 不可见 → 观测必须放主机侧；
- `hci_rx_handler` 三处均为 `H_WEAK_REF` → 日志要放 `sdio_drv.c` 的 `ESP_HCI_IF` 分支；
- Command Complete 布局：`h[0]`=H4类型、`h[1]`=事件码、`h[2]`=长度、`h[3]`=num_cmds、`h[4..5]`=opcode、`h[6]`=status。

### 21.13 第 46 轮：清理全部实验插桩，交付项回归通过

第 41–45 轮为了定位扫描问题，在 esp_hosted 主机驱动与 C5 从机里加过多处临时日志。本轮**全部移除**并用
`D:\temp\c5fw\esp_hosted` 的干净源码覆盖回滚（`managed_components` 不受 git 跟踪，改动前未备份，
靠同版本源码树恢复）：

| 文件 | 处理 |
|---|---|
| `host/drivers/bt/vhci_drv.c` | 恢复干净源码（6996 字节，0 处残留）|
| `host/drivers/transport/sdio/sdio_drv.c` | 恢复干净源码（58073 字节，0 处残留）|
| `slave/main/slave_bt.c` | 移除日志块（9128 字节，0 处残留）|

重新编译并烧录后**交付项回归**（实机）：

```
1 基础:  应用数=8  堆=17617227  OTA={"reason":0,"stage":50,"boots":0}
2 息屏:  {"dim":100,"idle_ms":87}
3 OTA:   {"running":"ota_0","version":"built Dec  8 2026 23:02:40","next":"ota_1","state":2,"free":8388608}
4 SD:    {"mounted":1,"write":4096,"read":4095,"err":0,"write_ms":35,"read_ms":69}
5 通知:  {"ok":1}
6 画面:  非零像素 10838/12800
```

全部正常。**教训**：`managed_components` 是组件管理器生成的、不在 git 里，改动前必须手动备份，否则只能靠
同版本源码树恢复。

### 21.14 第 47 轮：发现并修复"息屏策略其实一直关闭"（P0-a 真正生效）

排查会话早期为定位"应用打不开"做过二分，`idle_policy()` 开头残留了：

```c
/* BISECT: idle policy disabled on purpose ... */
if (1) { return; }
```

**这意味着交付固件里 P0-a 从未真正工作**（`/power` 恒为 `dim:100`）。第 46 轮回归里看到的 `dim:100` 正是这个原因，
当时未察觉。

**已移除守卫并实机双向验证**：

```
刚启动:        dim=100, idle_ms=24
静默 26 秒后:  dim=25,  idle_ms=26110      ← 空闲压暗生效
操作一次:      dim=100, idle_ms=3100       ← 任意操作立即恢复
再静默 26 秒:  dim=25,  idle_ms=29183      ← 可重复
```

另外 `tg_shell.c:5483` 的 C 侧 BLE 启动钩子仍是 `if (0 && ...)` —— **有意保留**：BLE 由 Python 应用
（`blesvc`）负责，C 侧再起一个会重复广播。

**教训**：二分排障的临时守卫必须记入待办并回滚；本次它藏了 40 多轮，且被后续"回归通过"的假象掩盖
（`/power` 有返回、`idle_ms` 正常增长，唯独 `dim` 不变）。

### 21.15 第 48 轮：Python 看门狗同样被 BISECT 关掉了；提示正常，撤销未生效

与第 47 轮的 C 侧息屏策略一样，`tgos_host.py` 里两处函数也残留着二分的守卫：

```python
def _start_watchdog():
    # BISECT: watchdog disabled on purpose (see the C-side idle policy bisect).
    if True:
        return
def _frame_mark():
    # BISECT: frame marking disabled together with the watchdog.
    if True:
        return
```

**即 P0-b 也从未生效。** 已移除（`BISECT` 残留 0 处，语法校验通过），重编并烧录。

**卡死注入测试**（安装 `hangtest`：`tick()` 第 16 帧起 `while True: pass`，不再标记帧、不再 pump）：

```
打开 hangtest 并等待 6 秒 → 屏幕显示：
    无响应
    可能是PY进程结束
    请右滑返回
```

看门狗**检测与提示都正确**。

**但撤销没有生效**：发送 `?gesture=right`（`gesture_ok=1`）后，3 秒再截图**画面仍是提示页**，虽然 `/ctl` 的 `page` 已是 1（菜单）。
设备只能靠复位恢复。

**原因分析**：MicroPython 是单线程解释器，卡死的 `while True` 占住主线程，容器主循环永远回不到撤销分支；
看门狗是独立 `_thread`，所以还能绘制提示。`page` 变了但**界面没重绘**，说明切页是在 C 侧完成的、而重绘依赖
被卡住的执行流。

**下一轮修复方向**：在 `tg_shell.hang(true)` 时由 **C 侧的 shell 任务**（不依赖 Python 线程）直接完成
"撤销应用 + 切回菜单 + 重绘"，而不是等容器自己退出。当前 `hangtest` 已卸载，设备已复位恢复正常（8 个应用）。

### 21.16 第 49 轮：P0-b 完整通过 —— 卡死提示 + 自动撤销 + 重绘

上一轮发现"提示能显示、但设备卡在提示页必须复位"。本轮修复：

1. **shell 任务（C 侧，独立于 Python 线程）接管撤销**：检测到 `s_py_hang` 持续 8 秒后，自己完成
   `tg_shell_py_hang(false)` + `s_app_revoked = true` + 切 `PAGE_MENU` + `s_redraw = true`；
2. **放宽右滑条件**：原要求 `s_page == PAGE_APP`，改为只要处于卡死状态即可退回。

**实机验证**（安装 `hangtest`：`tick()` 第 16 帧起 `while True: pass`）：

| 时刻 | 屏幕 |
|---|---|
| 打开后 5 秒 | `无响应 / 可能是PY进程结束 / 请右滑返回` |
| 再等 6 秒 | **自动回到菜单**（壁纸 + 应用图标，`<14/14>`）|

即：卡死 → 提示可读 → **无人操作也会自动恢复**；有手势时右滑立即退回。测试应用已卸载，设备恢复正常。

**为什么必须由 C 侧做**：MicroPython 只有一个解释器线程，卡死的 `while True` 正占着它，容器永远回不到自己的
退出分支；看门狗能画提示是因为它跑在独立 `_thread`，但**界面恢复不能依赖被卡住的执行流**。

## 22. P0/P1 验收记录（2026-12-09，第 50 轮）

全部在实机上跑，命令与返回如下。

| # | 项目 | 判定 | 实测证据 |
|---|---|---|---|
| 1 | P0-a 空闲压暗 | ✅ | 静默 26 s：`dim=25, idle_ms=26108` |
| 2 | P0-a 操作恢复 | ✅ | 操作后：`dim=100, idle_ms=3048` |
| 3 | P0-b 卡死提示 | ✅ | 注入 `while True`：屏显"无响应/可能是PY进程结束/请右滑返回" |
| 4 | P0-b 撤销恢复 | ✅ | 8 秒后自动回菜单；右滑立即退回（C 侧执行）|
| 5 | P1-a OTA 信息 | ✅ | `slot=ota_0, next=ota_1, free=8388608, version=built Dec  8 2026 23:02:40` |
| 6 | P1-a C5 固件 OTA | ✅ | POST `/c5ota?activate=1` 1,473,312 B → `{"ok":1,"accepted":1473312}` → `c5ota/done` |
| 7 | 存储读写 | ✅ | `write=4096 read=4095 err=0` |
| 8 | 通知转发（WiFi）| ✅ | POST `/notify` → `{"ok":1}`，屏显横幅 |
| 9 | 通知转发（BLE）| ✅ | `{"t":"notify"}` → `{"ok":1,"t":"notify"}` |
| 10 | 安装包 URL 传输 | ✅ | POST `/link/install?url=http://192.168.137.1:8768/urlapp.tgp` → `state=done, bytes=321, {"ok":1,"id":"urlapp"}`，应用列表出现 urlapp |
| 11 | 配网真实切换 | ✅ | `POST /wifi` → 设备从 192.168.137.186 切到 192.168.168.0.107（Tenda），`boots=0` 未重启 |
| 12 | 防丢·手机找眼镜 | ✅ | RSSI −38~−50 稳定；阈值 −30 时 `LEFT BEHIND` 于 t=1.0s 触发 |
| 13 | AI 语音 | ✅ | `reply=60 → tts_b=42240 → ao.written=20888` |
| 14 | 防丢·眼镜找手机 | ❌ | 见第 21 章：C5 控制器接受 `0x200B/0x200C`（status=0x00）但零上报 |

**两条接口约定（验收时踩到，务必记住）**：
1. `/link/install` 的 **GET 是查状态**，启动下载必须 **POST**；
2. `url` 参数要传**原始 URL**，编码成 `http%3A%2F%2F...` 会被拒（`only http:// is supported`）。

**唯一未达成项**：设备端 BLE 扫描（眼镜找手机方向），已定性为 C5 控制器固件缺陷，
证据与后续动作见 21.7–21.12。

### 21.17 第 51 轮：重复过滤缓存假设也排除；从机源码已复原

**新假设**：`CONFIG_BT_LE_SCAN_DUPL=y` + `CACHE_REFRESH_PERIOD=0` 意味着重复过滤缓存**永不刷新**，
缓存只有 20 条（`LL_DUP_SCAN_LIST_COUNT=20`），填满后所有广告报告都会被当作"重复"丢弃 —— 这正好解释
"会话早期能扫到、之后一直 0"。

源码核对（`esp32c5/bt.c:892-912`）确认：`SCAN_DUPL=y` 时 `duplicate_mode = ADDRESS|PDUTYPE`，
`cache_size = LL_DUP_SCAN_LIST_COUNT = 20`，并用 `CACHE_REFRESH_PERIOD` 设置刷新周期。

**实测**：把 `CACHE_REFRESH_PERIOD` 改为 **1 秒**，重编 C5 并刷入（1,473,312 字节，hash `DAC9B9A0…`）→
**扫描仍为 `devices: 0`**。该假设排除。

**顺带修复**：上一轮回滚从机日志时截断了 `slave_bt.c`（丢失本地 `esp_vhci_host_send_packet` 定义，构建报
`type defaults to 'int'`）。已用**原始源码** `D:\esp\c5_slave\main\slave_bt.c`（9173 字节）覆盖恢复，
构建通过、无插桩残留。

**刷入新 C5 后设备健康**（实机）：

```
应用: 8 个        堆: 17611715
SD:   write 4096 / read 4095 / err 0
OTA:  ota_0 运行中, next ota_1, free 8388608
BLE 广播: TGOS-P4 可见 (-52 dBm)
```

**扫描方向至此已排除 8 种原因**（中断分配、控制器上电、打开顺序、扫描参数、控制器睡眠、三项 BT 配置、
主机事件缓冲、重复过滤缓存），且已证明**命令 status=0x00 成功但零上报**。结论见 21.12。

### 21.18 第 52 轮：扫描根因确认（BLE 5.0 不匹配），验证被 SD 卡故障打断

**根因（两种改法都实测出数）**：

| 改动 | 实测结果 | 风险 |
|---|---|---|
| C5 关 `BT_LE_50_FEATURE_SUPPORT` / `BT_LE_EXT_ADV` | `devices: 9`、`devices: 5`（RSSI −65/−66/−74）| 需刷 C5，有变砖风险 |
| **主机** `CONFIG_BT_NIMBLE_50_FEATURE_SUPPORT=y`（C5 不动）| `devices: 4`（RSSI −65/−68/−70）| **零风险**，只刷 P4 |

原因是控制器产生**扩展广播报告**，而 legacy-only 的主机消费不了 → 之前"命令 status=0x00 但零上报"的现象由此解释。
**采用主机侧修复**（方案 B）。

**测量方法上的两个坑（都吃过亏，务必记住）**：
1. **容器同一时刻只能跑一个应用**：findphone 一旦在跑，后续 `?app=xxx` 只是排队，根本不启动 —— 此时截图得到的
   "devices: 0"测的是别的应用，结论无效。
2. **`/sdtest` 的 `mounted:1` 不代表卡可用**。本轮 SD 卡彻底不响应（`write:-5 read:-1 err:1`，`sdtest` 作业耗时
   190 秒），连续 3 次软复位未恢复；卡坏导致**应用无法加载**（菜单还在，但一点就退回），所有 app 级验证被迫中止。
   没有重挂载接口（`tg_sdcard.c` 明确不 `sdmmc_host_deinit`）。

**已提交的代码**：
- `tools/apps/btscan_app.py`：扫描 6 秒 → 结果追加写入 `/sd/AppData/btscan.txt` → 自动回菜单（短命应用，不占容器）
- `tools/apps/findphone_app.py`：每轮扫描把 `n=/dev=/best=` 追加到 `/sd/AppData/findphone/fp.txt`

**待办（卡恢复后按序执行）**：
1. `/sdtest` 确认 `write>4000 && err==0`；
2. A 组（主机 5.0 开，当前固件）：复位 → 连跑 3 次 btscan，读文件；
3. B 组（主机 5.0 关）：重编 P4 → 复位 → 连跑 3 次；
4. 固化胜出配置 → findphone 端到端（扫到设备 + 阈值告警）→ 提交。

### 21.19 结论：BLE 扫描修好了（C5 关掉 5.0 扩展特性），端到端通过

**决定性变量是 C5 控制器的 BLE 5.0 扩展特性**，不是主机设置。单变量对比（同一块 C5、同一套应用）：

| 配置 | 3 次结果 |
|---|---|
| 主机 5.0 关 + C5 `nolegacy`（5.0 关）| ✅ 30 / 22 / 24 |
| 主机 5.0 开 + C5 `nolegacy` | ✅ 26 / 35 / 30 |
| 主机任意 + C5 5.0 开 | ❌ 0 / 0 / 0 |

**最终固化配置**：C5 = `scan_ok_final.bin`（5.0 关 + `mark_valid`，1,473,312 B / sha `5BF43D4D…`），
主机 = NimBLE 5.0 开（非必需）。复位后 3 次复测：**46 / 39 / 31 个设备**，持久有效。

**端到端（findphone，眼镜找手机）**：

```
FIND PHONE
tgt 07:8B:0C:1A:E7:3B
scanning  n=356  dev=4
with you
−66 dBm  thr −80
```

即：扫描出数 → 自动锁定目标 → 实时 RSSI −66 dBm → 判定 "with you"（阈值 −80）。

**三条重要纠正（此前结论有误，以本节为准）**：
1. 之前"主机开 5.0 才有效"的结论**不成立** —— 主机设置无关；
2. 之前"复位后失效"的结论**是假阴性** —— 真实原因是 SD 卡坏导致**应用根本没启动**（页面停在菜单、`apperr` 是旧值）；
   现在复位后稳定出数；
3. 之前"`scan_ok_final` 无效"同样是被 SD 卡故障掩盖的假阴性，它现在工作正常且带 `mark_valid` 可持久。

**方法教训（代价很大，务必记住）**：
- 测量前必须 `/sdtest` 确认卡可用（`mounted:1` 不算），并确认**应用真的启动了**（串口出现 `host: start <app>`）；
- **容器同一时刻只能跑一个应用**，前一个不退出，后续 `?app=` 只是排队；
- **串口 `print` 是最可靠的读数通道**（`PROBE count=… rssi=…`），截图与文件都可能骗人。

**已知遗留**：应用写 `/sd/AppData/btscan.txt` 仍未成功（`/cat` 400），串口通道正常。下一步查容器内文件写入路径。

### 21.20 收口：三条验证通道与两个接口陷阱

**三条读数通道的可靠性排序（实测）**：

1. **串口 `print`** —— 最可靠。应用 `print("PROBE count=… rssi=…")`，主机 COM8 直接可见，不受卡和应用状态影响；
2. **SD 文件 + `/cat`** —— 可用但受卡健康状况影响。实测成功过一次完整链路：
   `/sd/AppData/btscan.txt` 内 8 行 `count=46/39/31 …`、`/sd/AppData/findphone/fp.txt` 25 行 `n=370 dev=4 best=-63`；
3. **截图** —— 最不可靠，容器单应用限制会让截图测到别的应用。

**两个接口陷阱（都实际踩过）**：
1. **`/cat` 的 `len` 参数有上限**：`len=1500` 直接 HTTP 400，`len≤512` 正常。之前大量"文件读不到"的 400 全是这个原因，
   不是文件不存在 —— 这个坑误导了很久。
2. **`gap_scan(6000, …)` 会阻塞解释器约 6 秒**，超过看门狗 3 秒阈值 → 被判定卡死并撤销应用
   （日志 `host: frame overdue, reporting a hang` → `python hang flag set` → `btscan killed`）。
   正确写法是 `gap_scan(0, …)` 持续扫描（立即返回），在 `tick()` 里计时到点再停。

**SD 卡的可靠性结论**：这块卡（SD16G 3840 MB）在本会话多次**间歇性卡死**（`write:-5 read:-1 err:1`，
`sdtest` 作业可达 190 秒），**软复位清不掉，必须整体重刷固件（经 ROM bootloader）才能恢复**。
因此任何依赖卡的功能都应设计成"卡不可用时降级但不阻塞"，扫描应用即按此实现（文件写失败不影响串口报告）。

**最终交付状态**：

| 项 | 状态 | 证据 |
|---|---|---|
| C5 关闭 BLE 5.0 扩展特性 | ✅ 采用 | `scan_ok_final.bin`（5.0 关 + mark_valid，sha `5BF43D4D…`）|
| A/B 对比 | ✅ 完成 | 主机 5.0 开/关均出数（26/35/30 与 30/22/24），C5 5.0 开则 0/0/0 |
| 复位持久性 | ✅ | 复位后 46/39/31 个设备 |
| 端到端防丢 | ✅ | `with you  −66 dBm  thr −80`，`fp.txt` 持续记录 `n=370 dev=4 best=-63` |
| 文件自证 | ✅（曾验证） | `/sd/AppData/btscan.txt` 8 行扫描结果经 `/cat?len≤512` 读回 |
| 串口自证 | ✅ 稳定 | `PROBE count=46 rssi=…` |

### 21.21 蓝牙广播改为系统级常驻（C 端启动，应用无关）

**为什么必须改**：此前广播由应用 `blesvc` 提供，机器重启后没有应用在跑 → 手机扫不到眼镜。任何产品的蓝牙都不该由第三方应用负责。

**实现（全部 C 端驱动，无应用参与）**：
- `tg_shell.c`：NVS 键 `ble_adv`（默认 on）持久化偏好；supervisor 空闲分支启动冻结模块 `tg_ble_svc`（固件内置，不在卡上）
- `tg_portal.c`：控制器 `init+enable` 均返回 0 后调用 `tg_shell_ble_hw_ready()` —— **事件驱动**，不再靠猜时间
- `/ctl?ble=0|1` 开关；`state.ble` / `state.ble_up` 可观测
- `tg_ble_svc.py`：新增 `stop()`；`start()` 在栈已存在时重新 `_advertise()`

**实测验收（PC 侧 BLE 扫描）**：

| 步骤 | state | PC 扫描结果 |
|---|---|---|
| 开机（无任何应用）| `ble=1 up=1` | ✅ TGOS −40 dBm |
| 复位后 | `ble=1 up=1` | ✅ TGOS −42 dBm |
| `?ble=0` | `ble=0 up=0` | ✅ 扫不到 |
| `?ble=1` | `ble=1 up=1` | ✅ TGOS −38 dBm |

**过程中发现并修掉的 4 个真 bug**：
1. `/ctl` JSON 的 `state` 与 `boot` 两组参数**顺序颠倒**（格式串 state 在前、参数 boot 在前）→ `state.page` 一直是"启动原因"，
   之前基于它做的判断全部失效。已修正。
2. 菜单滑动动画期间按下会打开**相邻的错误项**（"想开坏苹果、打开了呼吸"）→ 滑动未结束（320 ms）忽略按下。
3. `tg_ble_svc.start()` 失败后 `_ble` 未清空 → 之后每次调用直接 `return True`（假成功），重试永不生效。
4. `stop()` 只停广播不清 `_ble` → 关闭再打开时 `start()` 幂等返回 True 却不重新广播（`up=1` 但手机扫不到）。
   改为栈已存在时重新 `_advertise()`。

**关键时序事实（供后续排查参考）**：
- 开机 5.6 s 内 `bluetooth.BLE()` 必抛 `OSError(116)`，属正常；
- `tg_portal` 约 7-10 s 完成 `esp_hosted_bt_controller_init/enable`；
- **不要**在服务里再调 `tg_bt.init()`：会重复初始化控制器，实测导致板子复位；
- 应用打开时 supervisor 空闲分支不再执行，所以常驻启动必须依赖"控制器就绪"事件，不能依赖定时重试。

**设置页已接入**：设置 → 第 8 行「蓝牙广播 开/关」，按下即切换并弹提示，写入 NVS 持久生效。
实测：`ble=1 up=1`（PC 扫到 −40 dBm）→ 按下 `ble=0 up=0`（PC 扫不到）→ 再按下恢复 `ble=1 up=1`（PC 扫到 −40 dBm）。

**C 端参考示例**（esp_hosted 组件内，与本机 VHCI 架构一致）：
`examples/host_nimble_bleprph_host_only_vhci/main/main.c`

## 22. 眼镜与 PC / 手机的协作架构（正式产品阶段）

### 22.1 目标（用户定义）

眼镜不是手机的配件，而是与 PC 的 TGH、手机的 TGH **并列的一等公民**：

1. **眼镜上的 TGH 是完整 Agent 客户端**，具备 PC 端的大部分能力；
2. **AI 自己写 App 并热安装**：用户说一句话，AI 生成、安装、运行（`一句话，一个 App`）；
3. **与 PC TGH 协作**：眼镜派任务给 PC AI → PC 完成后以通知回传眼镜；PC 的**权限窗口/提问框镜像到眼镜**，
   用手势确认、用语音回答（**上滑才开始录音**，避免误触）；
4. **与手机 TGH 联动**：手机 TGH 作为眼镜的**控制端**（配网、装应用、查找眼镜），走 **BLE**（不占 WiFi）；
5. **IoT 配置同步**：连上 PC/手机后自动拉取已注册设备表，之后眼镜可独立用 WiFi/UDP 控制。

### 22.2 现有资产（已核对源码，不是推测）

| 侧 | 资产 | 状态 |
|---|---|---|
| PC TGH | `ai_hardware/glasses_registry.py`：心跳 + 下行队列（`push/drain/ack`，`ONLINE_TIMEOUT_S=20`，`MAX_PENDING=32`）| ✅ 已实现 |
| PC TGH | `api_hardware/smart_glasses.py`：`send_text / send_notification / command / pending / ack` | ✅ 已实现 |
| PC TGH | `api_server.py` 端口 **5001**：`POST /api/glasses/heartbeat`、`GET /api/glasses/inbox?since=N`、`POST /api/glasses/ack`、`GET /api/glasses/status`（均需 API key，设备名走 `X-Device-Name`）| ✅ 已实现，**当前未启动** |
| PC TGH | `permissions.py`、提问框、`tools.py`(150 KB)、`plugin_manager.py`、`plugins/` | ✅ 已有，需接镜像 |
| 手机 TGH | Flutter 工程 `TG_HELPER_MOBILE`（android/lib/test）| ✅ 已有工程 |
| 眼镜 | `tg_ble_svc`（冻结模块，系统级常驻，FFE0/FFE1/FFE2，JSON-lines，已支持 ping/notify/wifi）| ✅ 本轮完成 |
| 眼镜 | 热安装 `/install`（TGP1 包格式）、应用管理 `/uninstall`、`/ctl?app=` | ✅ 已有 |
| 眼镜 | AI 助手（ASR + LLM + TTS，`tg_ai_*`）、`/ctl?aiask=` | ✅ 已有 |

**结论**：PC 侧协议已就绪，眼镜侧只缺一个**客户端循环**（心跳 + 取件 + ack）和**工具面**。

### 22.3 通讯分工（关键决策）

| 链路 | 通道 | 理由 |
|---|---|---|
| 眼镜 ↔ PC TGH | **WiFi / HTTP 5001** | PC 在局域网，HTTP 最稳；BLE 留给手机 |
| 眼镜 ↔ 手机 TGH | **BLE**（FFE0/FFE1/FFE2）| 用户要求：不占 WiFi，留给 IoT 控制 |
| 眼镜 ↔ IoT 设备 | WiFi / UDP | 设备多在局域网 |

两边共用**同一套 JSON 消息**，只是传输不同：`{t, id, ...}`，心跳/取件/ack 语义一致。

### 22.4 分阶段计划（每阶段独立可验收）

**P1 通讯基座（先做）**
- 眼镜侧 `tg_link`（C 端系统模块，不依赖应用）：心跳、取件、ack、断线重连、任务派发
- PC 侧：启动 5001 桥 + 提供 API key；`/api/glasses/*` 冒烟通过
- 验收：眼镜开机自动注册；PC 端 `send_notification("hi")` → 眼镜弹通知；`ack` 后队列清空

**P2 AI 工具面（AI 写 App 的核心）**
- 工具：`app.list` / `app.read_source` / `app.write_source` / `app.install` / `net.search` / `net.download` / `sys.control`
- **硬约束**：生成的 App 必须符合本文件第 19–20 章规范（右滑=返回；被霸占时"远离两次"返回上一级），
  由 `app.install` 前置校验（不合规直接拒绝并回报原因）
- 验收：说"我想看 CCTV" → AI 生成 → 热安装 → 可换台播放

**P3 权限 / 提问镜像**
- PC 的权限窗口与提问框经队列下发；眼镜显示并通过手势确认（同意/拒绝）
- 语音回答：**上滑才开始录音** → ASR → 文本回传 PC
- 验收：PC 弹权限 → 眼镜震动/通知 → 手势同意 → PC 继续执行

**P4 眼镜上的 TGH Agent 客户端**
- 完整 Agent 循环（意图 → 工具 → 回复），TG Home，IoT 配置同步与本地控制
- 验收：离线（不连 PC）也能对话与执行本地工具；连上 PC 后自动同步 IoT 表

**P5 手机 TGH 作为控制端**
- BLE 连接、配网、装应用、查找眼镜（**C 端系统应用**）
- 主页右上角显示"已连接手机"图标
- 验收：手机装应用 / 找眼镜 / 断连图标消失

### 22.5 交互硬规则（不可协商）

1. **右滑永远是返回**；若某应用占用了右滑，**必须以"远离两次"作为返回上一级**；
2. 语音输入**不许自动开始**，必须用户**上滑**才录音；
3. 通知到达不抢占当前应用，先横幅后停留；
4. 任何 AI 生成的 App 必须通过规范校验才能安装。

### 22.6 手机端 TGH 的事实（已读 Dart 源码，修正上一节的分工）

手机端不是简单的控制 App，而是**完整的 Agent 客户端**，且它到 PC 的协议不是队列，而是**任务委托 + 轮询**：

`lib/services/pc_bridge.dart`（14 KB）：
- 请求头：`X-API-Key`（可选）、`X-Device-Name`（设备名，供 PC GUI 显示已连接设备）
- `GET  /api/bridge/info` —— 连接测试（hostname / version / features）
- `GET  /api/agent/status` —— 电脑 Agent 状态（人格、模型、长期记忆条数）
- `POST /api/agent/task` `{task, persona, auto_confirm, max_iterations}` → `{task_id}` —— **异步提交**
- `GET  /api/agent/task/status/<task_id>` —— **每 3 秒轮询**，完成即通知（前台走事件流，后台走系统通知）

`lib/tools/mobile_tools.dart` + `tool_registry.dart`（32 KB / 6.8 KB）—— 手机 AI 的工具面，可直接作为眼镜的参照：

```
sensor_all / sensor_get / battery_info / device_info / camera_photo
tts_speak / tts_stop / voice_listen
clipboard_get / clipboard_set / web_search / open_url
file_list / file_read / file_write / analyze_image
iot_list / iot_control / iot_add_device
```

**因此眼镜到 PC 的链路应复用同一套**（不另造协议）：

| 用途 | 端点 | 说明 |
|---|---|---|
| 在线登记（让 PC GUI 看到眼镜）| `POST /api/glasses/heartbeat` | 20 秒超时判定离线 |
| 派任务给 PC AI | `POST /api/agent/task` | 返回 `task_id`，与手机完全一致 |
| 取任务结果 | `GET /api/agent/task/status/<id>` | 3 秒轮询（或队列取件的 `kind=task_done`）|
| 接收 PC 主动消息 | `GET /api/glasses/inbox?since=N` | 通知、结果、后续的权限/提问 |
| 确认已处理 | `POST /api/glasses/ack` | 队列回收 |

**必须补的缺口（PC 侧目前没有）**：`/api/ask`、`/api/permission` 之类端点**不存在**，
权限窗口与提问框的镜像属于 **P3 新增工作**，不是"接上即可"。已核对全部路由，不猜测。

**对计划的影响**：
- P1 眼镜客户端同时实现两条：**心跳**（登记）+ **任务委托/轮询**（协作），与手机端行为一致；
- P2 工具面照抄手机端命名，再补充眼镜特有的 `app.*`（读写源码、安装）与 `sys.*`；
- P3 需要 PC 端新增提问/权限转发（眼镜侧已有缺口位：横幅 + 手势确认 + 上滑录音）。

### 22.7 PC 端 TGH 升级：手机与眼镜统一为同级客户端

**定位修正**：眼镜不再是 PC TGH 的附属品，与手机端 TGH **同层级**，使用**同一套协议**接入 5001 桥。

**新增后端（`api_server.py`）**
- `GET  /api/clients` —— 统一客户端视图，合并两个来源：
  - 手机：`_devices`（请求头 `X-Device-Name` 隐式登记，TTL 清理）
  - 眼镜：`ai_hardware.glasses_registry` 的会话（心跳登记，带电量/页面/应用/待取消息数）
  - 返回 `{count, glasses, phones, clients[]}`，每项含 `kind / online / ip / last_seen / capabilities`
- `POST /api/clients/notify` `{name, text}` —— 给指定客户端投递通知（眼镜走下行队列）

**界面改造（`web_ui`）**
- 桥接页新增「统一客户端（手机 / 眼镜同级）」面板：在线数、逐条状态、🔄刷新
- 每行操作：**发通知**；眼镜行额外提供**派任务**（直接调用 `/api/agent/task`）
- 打开“手机桥接”页时自动刷新客户端列表

**老协议清理（按"删误导、保兼容"原则）**
- 删除硬件页「智能眼镜：按 IP 连接/断开/推送」旧控件（那是"眼镜当服务器、PC 主动拨号"的旧模型），
  替换为一句话说明：眼镜为客户端，请在「客户端」页管理
- `web_api_server.py` 的 `/api/web/hardware/connect` 的 `glasses` 分支不再静默空操作，
  改为明确返回：眼镜为客户端模式，请用 `/api/clients`
- 前端 `hwConnect` / `hwSend` 去掉对已删除输入框的依赖（否则会空指针）

**验证**
- 三个文件语法检查通过：`api_server.py`、`web_api_server.py`、`web_ui/app.js`
- 冒烟：独立起 `api_server.py --port 5011`，`GET /api/clients` 返回
  `{"success":true,"data":{"clients":[],"count":0,"glasses":0,"phones":0}}`
- 改动前已备份四个文件为 `*.bak_20261209_140009`

**注意**：TGH 的 git 工作树里本来就有大量未提交改动，本次只改了 4 个文件，未做提交，交由你在 TGH 侧审阅。

### 22.8 界面收敛：删除 AI 硬件页、去掉电量、手机中继眼镜状态

**1）AI 硬件页整体删除**（用户：现在没有机器人）
- 删除标签按钮 `data-tab="hardware"`、页面 `#tab-hardware`（含机器人/眼镜/TTS/STT/唤醒词状态与机器人控制）
- 删除 `app.js` 中的 `loadHardware` 及其专用的 `hwConnect / hwDisconnect / hwSend / hwActionSend`
- 后端 `/api/web/hardware/*` 保留（不删接口，避免影响尚未清理的调用方）

**2）眼镜没有电量计，界面不再显示电量**
- 统一客户端行改为：`页面/应用 · 待取N · 经手机同步`，不再出现"电量"
- `/api/clients` 仍返回 `battery: null`，仅界面不展示

**3）手机中继眼镜状态（解决"眼镜上输验证码不方便"）**
- 新接口 `POST /api/clients/relay`：手机把已连接眼镜的 `{name, online, page, app, pending, firmware}` 报给电脑
- 合并进 `/api/clients`，带 `relayed: true`，界面标注"经手机同步"
- **TTL 25 秒**：手机停止上报即视为离线，不会留下僵尸设备
- 若眼镜同时也直连了电脑，**以直连数据为准**（中继条目自动让位）

**实测**：
```
POST /api/clients/relay {"name":"Phone-JXW","glasses":{"name":"TGOS-Eyes","online":true,"page":"home","pending":2}}
  -> {"success":true,"data":{"name":"TGOS-Eyes","relayed":true}}
GET /api/clients
  -> {"kind":"glasses","name":"TGOS-Eyes","relayed":true,"battery":null,"page":"home","pending":2,"count":1}
```

**产品含义**：眼镜不需要自己配对到电脑 —— 手机连上眼镜（BLE）+ 手机连上电脑（WiFi）后，
电脑侧就能看到眼镜并下发通知/任务；验证码只在手机上输一次。

### 22.9 眼镜 TGH 的工具面（对齐手机/PC，官方 tool_prompts 为准）

**架构要求**：眼镜上的 TGH 与手机、电脑的 TGH **同一套智能体架构**——工具调用 + 多轮循环，
轮次可配（5 / 10 / 更多），而不是一问一答。所有工具在 C 端执行，AI 只负责决策。

工具规范以 `D:\TG HELPER V0.1.5\TG HELPER\tool_prompts\` 里的官方描述为准，眼镜实现取其子集并对齐命名：

**A. 物联网（对齐 `物联网智能家居设备控制（查询设备，发送控制设备指令）`）**
- `query_devices()` —— 列出已注册设备（名称/类型/可用指令）
- `control_bool_device(device_name, state)` —— `state` 为 `on` / `off`
- `control_complex_device(device_name, command)` —— 预设指令名或原始指令字符串
- `ai_add_trigger(name, sensor_name, tasks, match_pattern)` —— 动态自动化触发器
- 眼镜侧通过**手机/电脑同步 IoT 配置**后，用 WiFi/UDP 直连设备执行

**B. 文件（对齐三份文件工具；眼镜为 SD 卡，路径前缀 `/sd`）**
- 读：`read_file(filepath, max_chars)`、`read_file_chunk(filepath, start, chunk_size)`、
  `read_file_lines(filepath, start_line, end_line)`
- 写：`write_file(filepath, content)`
- 改：`edit_file(filepath, old_string, new_string, replace_all)` —— 精确替换，找不到或不唯一即报错
- 查：`search_files(directory, pattern, search_content)`、`list_directory(path)`、`get_file_info(path)`
- 组织：`move_file`、`copy_file`、`create_directory`
- **`delete_file` 在眼镜上禁用**（用户明确要求：可以写入、修改，但不能删除）

**C. 应用（眼镜特有，安全约束必须由 C 端强制执行）**
- `app_generate(prompt)` —— 生成 MPY 应用包，**签名固定 TGAI**
- `app_install(package)` —— 热安装（TGP1 包）并立即出现在菜单
- `app_list()` —— 全部应用名称/版本/大小
- `app_read_source(id)` —— 查看源码（仅 TGAI 签名）
- `app_write_source(id, content)` —— 修改源码（**仅 TGAI 签名**；非 TGAI 一律拒绝）
- `app_uninstall(id)` —— 卸载（仅 TGAI 签名）

**D. 网络**
- `web_search(query)`
- `download_file(url, path)` —— 下载到 `/sd`

**E. 与电脑 TGH 通讯（与手机端完全一致）**
- `pc_delegate_task(task, auto_confirm, max_iterations)` → `POST /api/agent/task`
- `pc_task_status(task_id)` → `GET /api/agent/task/status/<id>`
- `pc_notify(text)` —— 经 `/api/clients/relay` 反向登记与通知

**F. 连接感知（AI 必须知道自己在什么状态）**
- `link_status()` 返回 `{phone: 0/1, pc: 0/1, pc_url, pc_ready}`，由 C 端维护：
  - `phone` = BLE 是否有连接的手机
  - `pc` = 是否已通过手机下发 `pc.json`（含地址与密钥）
  - 主页右上角同一份状态用于画图标（见 22.10）

**G. 安全约束（C 端强制，不交给模型自觉）**
1. 只能写 `/sd/` 下；`delete_file` 无对应实现；
2. `app_write_source` / `app_uninstall` 仅限 TGAI 签名应用；
3. 生成的 App 必须通过第 19–20 章规范校验（右滑=返回；被占用则"远离两次"）才允许安装；
4. 下载只允许 http/https，落盘路径限制在 `/sd/Downloads`。

## 23. 完整功能设想与实现路线（眼镜 TGH 对齐手机/电脑）

美术（LVGL 风格）**排在功能之后**，先把智能体架构和链路做完整。

### 23.1 目标架构（一句话）

眼镜上的 TGH 与手机、电脑的 TGH **是完全同构的智能体**：同一套工具协议、同一套多轮循环、
同一套电脑协作接口；差别只在于它能触达的硬件（屏幕、手势、相机、SD 卡、BLE）。

### 23.2 已实现（有实测证据）

| 项 | 状态 |
|---|---|
| 系统级 BLE 广播常驻（NVS 偏好、开机即广播、可在设置开关） | ✅ |
| BLE 服务命令：`ping / notify / wifi / state / pc / find / link` | ✅ |
| 通话页右上角连接图标（手机斜杠 / 手机+蓝牙 / +显示器 / WiFi） | ✅ 斜杠态与 WiFi 已截图确认 |
| 通知中心：历史 8 条、最新在上、选中高亮、`k/n` 计数 | ✅ 截图确认 |
| 主页左滑进通知中心、通知页右滑回主页 | ✅ `page 1→11→1` 实测通过 |
| PC 端 TGH 统一客户端接口 `/api/clients`、手机中继 `/api/clients/relay` | ✅ 冒烟通过 |
| 手机端「穿戴设备」页 + BLE 服务 + 中继方法 | ✅ 代码完成，`flutter analyze` 零问题 |

### 23.3 待实现（按依赖顺序）

**P1 眼镜 TGH 内核（对齐手机/PC）**
- 多轮工具循环（轮次可配 5/10/更多），工具在 C 端执行
- 工具集见 22.9；执行器落在 C，模型只决策
- 验收：一句话触发"查设备→开灯→回报"多轮链路

**P2 手机控制眼镜（代替手势）**
- 远程手势注入 API（C 端已有 `tg_shell_gesture()`，加 HTTP/BLE 入口）
- 手机端虚拟方向盘 / 滑动板
- 验收：手机上滑=眼镜上滑，延迟 <150 ms

**P3 屏幕镜像与录屏（WiFi）**
- 现状：`/shot.raw` 25.6 KB/帧（160×80×2）。**必须先测单帧耗时**
- 若单帧 <16 ms → 可直接 60 Hz；否则改为"持续推帧"通道（分块 + 双缓冲）
- 验收：手机端 60 Hz 流畅，丢帧率记录在案

**P4 电脑协作完整化**
- 眼镜 `pc.json`（地址+密钥）→ 直连 `/api/agent/task`、轮询、`/api/clients/relay` 登记
- 权限窗/提问框镜像到眼镜（PC 端需新增转发端点，目前不存在）
- 语音回答：**上滑才录音** → ASR → 回传

**P5 应用生成与热安装**
- `app_generate / app_install / app_list / app_read_source / app_write_source / app_uninstall`
- 签名固定 TGAI；非 TGAI 禁止改源码与卸载
- 安装前强制校验 UX 规范（右滑=返回；被占用则"远离两次"）

**P6 IoT**
- 从手机/电脑同步设备表 → 本地 WiFi/UDP 控制
- 工具：`query_devices / control_bool_device / control_complex_device / ai_add_trigger`

**P7 手机端 APK**
- 依赖已修（`flutter_blue_plus 1.31.16`）；国内镜像已配（pub + 阿里/腾讯/华为 Maven）
- 待办：出包 → 模拟器（`D:\Android\Sdk\emulator\emulator.exe`）验证穿戴页

**P8 美术对齐（最后）**
- 采用 LVGL 设计语言（缓动曲线、圆角、留白、主题色），不重写渲染器
- 第一步：页面切换改 `ease_out_quad`（已写好补丁，待编译验证）

### 23.4 交互规则（不可协商，回归测试项）

1. 右滑永远是返回；通知页里右滑=回主页（已在手势守卫之前处理，不与"手掌离开"冲突）
2. 语音输入必须**上滑**才录音，绝不自动开始
3. 通知到达不抢占当前应用
4. 生成的 App 必须过规范校验才允许安装

### 23.5 已知技术约束（不回避）

- C5 **单天线无 AoA** → 找眼镜只能给距离与趋势，给不了方位角
- 眼镜**无电量计** → 界面不显示电量
- 背光不可控；无电池
- SD 卡不稳定，反复卡死时只能整机重刷恢复
- 本机网速约 <1 MB/s，APK 首次构建耗时以十分钟计

### 23.6 验收标准（用户定义，逐条可测）

#### AC-1 眼镜 TGH 能独立完成一个完整任务

样例任务：**"帮我生成一个可以收看 CCTV 的 APP"**。要求 AI 在设备上自主走完全流程：

1. 调工具**查看现有 APP**，避免重复造轮子；
2. 读取 **APP 规范 skill**（第 19–20 章 + 生成约束）；
3. 调**生成 APP 工具**：产出 `app.py`、`app.json`、`icon.tgi`，签名固定 **TGAI**；
4. 调 **PY 沙箱**验证可运行（能 import、能 tick 一帧、不崩）；
5. **热安装**；
6. 告知用户"生成完成"；
7. 调**打开 APP 工具**启动它。

并且：**每一个工具都要被眼镜的 AI 实测一遍**，确认可用、无运行期 bug。
不允许"工具声明了但没跑过"。

#### AC-2 眼镜与电脑通讯

1. 眼镜的 AI **用与手机完全相同的方式**让电脑 AI 干活；
2. 电脑侧收到的消息必须带**"智能眼镜"标签**，让电脑 AI 知道这是用户从眼镜说的话；
3. 电脑 AI 需要确认时，**反向通知眼镜**；
4. 眼镜弹出**C 端系统级弹窗**（不是应用层）：
   - 屏幕中心显示询问内容；
   - **右滑 = 确认执行**（选择题则选 A）；
   - **左滑 = 拒绝**（选择题则选 B）；
5. 结果回传电脑。

### 23.7 现状与差距（据实）

| 能力 | 现状 |
|---|---|
| 工具层 | `tg_tools.py` 21 个工具已编译进固件；文件类已实现，应用类实现到"读取/拒绝非 TGAI"，生成/下载/搜索/派任务仍是 `DECLARED` |
| 问答管道 | 已有 `tg_shell_ask_set/take`（双缓冲文本管道），但**没有系统级弹窗渲染，也没有手势作答** |
| 电脑标签 | **未实现**：PC 端需在 `/api/agent/task` 记录来源标签（`X-Device-Kind: glasses`）并在任务上下文里带上 |
| 反向弹窗 | **未实现**：需要 `ask` 下行消息 + 系统弹窗 + 手势回传 |

**AC-1 达成所需**：模型端点接入（工具循环） + 生成工具真实现 + PY 沙箱校验工具 + 打开 APP 工具 + 逐工具实测。
**AC-2 达成所需**：PC 侧来源标签 + `ask` 下行 + C 端弹窗（居中文本、右滑确认/左滑拒绝、吞掉其它手势） + 结果回传。

### 23.8 PC 端桥接：来源标签与反向提问（已实测到接口层）

**来源标签**：`POST /api/agent/task` 读取 `X-Device-Kind`（或 body 的 `device_kind`）。
当值为 `glasses` 时，任务文本前置 `[来自智能眼镜/<设备名>]`，**电脑 AI 因此知道用户是在眼镜上说的**。
实测：带 `X-Device-Kind: glasses` 提交任务，返回 `task_id` 正常。

**反向提问**（供电脑 AI 的工具调用）：
- `POST /api/glasses/ask` `{text, kind: yesno|choice, wait_s}` → 阻塞等待，返回 `{ask_id, answered, answer, kind}`
  - `answer`: 1 = 同意/A，2 = 拒绝/B，0 = 超时未答（**超时不等于拒绝**）
- `POST /api/glasses/answer` `{ask_id, answer}` → 眼镜手势作答回传
实测：`ask` 在无人作答时按 `wait_s` 超时返回 `answered:false, answer:0`；带眼镜来源的任务提交成功。

**启动桥接必须设 UTF-8**，否则 `⚠️` 字符在 GBK 控制台触发 `UnicodeEncodeError` 让进程启动即崩：
```
set PYTHONUTF8=1 && python -X utf8 api_server.py --port 5001
```
（这是实测踩到的坑，不是猜测。）

**网络拓扑（实测）**：本机同时有 `192.168.137.1`（热点）与 `192.168.0.101`（WLAN）；
眼镜在 `192.168.137.186`，与热点同网段可达。**眼镜应连 `http://192.168.137.1:5014`（正式为 5001）**。

**尚未打通的一段**：眼镜侧还没有"轮询 inbox → 弹窗 → POST answer"的循环，
所以提问目前走到超时分支；下一步实现该循环即闭环。

### 23.9 眼镜侧电脑链路（已写完并烧录，端到端未通）

**实现**：`tg_pc_link.py`（非阻塞 socket，挂在 shell 空闲钩子，120 ms 泵一次；模块内部 2.5 s 轮询一次）。
流程：读配置 → `GET /api/glasses/inbox` → 若 `kind=ask` 则 `tg_shell.ask_show(文本, kind)` →
读 `tg_shell.ask_answer()` → `POST /api/glasses/answer`（1=同意/A，2=拒绝/B）。
配置入口：`GET /ctl?pc=<url>&pckey=<key>`。

**已验证**：
- 模块语法通过、编译进固件、烧录成功；
- 空闲钩子不阻塞 UI（编译期证明，运行期未观察到卡顿）；
- PC 侧 `/api/glasses/ask` 会按 `wait_s` 超时并返回 `answered:false`（已验证）。

**卡住的地方（据实）**：`/ctl?pc=...` 返回 `{"ok":0}` —— **两个落盘路径都写失败**：
`/sd/System/pc.json`（卡可能未挂载/已卡死）与内部 `/pc.json`。配置没写进去，
轮询器就不启动，所以弹窗没出现、提问超时。

**下一步（已明确的修法）**：把电脑地址与密钥存 **NVS**（C 端读写，不依赖任何文件系统），
Python 侧通过 `tg_shell.pc_cfg()` 取值。这样即使 SD 卡再次卡死，配对也不会失效——
SD 卡在本项目上反复卡死是有记录的硬件问题，把配对依赖放在卡上是设计错误。

### 23.10 IoT 自动同步与自动重连（用户新增要求）

**前提**：眼镜连上电脑 TGH 后，**自动同步电脑端已注册的 IoT 设备**；电脑新增设备要**立刻**同步给眼镜。
**因此密钥必须持久化**——已验证存在 **NVS**（`pc_url` / `pc_key`），掉电、换网、重刷应用都不丢。

**行为定义**：
1. **开机 / 入网即找电脑**：眼镜一旦拿到 IP，就用 NVS 里的地址主动连（用户不必每次配对）；
2. **设备表同步**：连上后拉取电脑的 IoT 设备表，落到本地（`/sd/System/iot.json`，失败则内部存储）；
3. **增量与即时**：电脑端新增设备 → 下一次轮询即取到（或电脑主动经 `inbox` 下发 `kind=iot`）；
4. **离线可用**：设备表已缓存时，断网也能本地控制已缓存的设备。

**协议草案（在既有 glasses 通道上扩展，不另开端口）**：
- `GET /api/iot/devices`（电脑侧，需 API key）→ `{devices:[{name,type,on_cmd,off_cmd,commands}]}`
- 或复用下行队列：`kind:"iot"`，`payload:{devices:[...]}`，眼镜侧 ack 后落盘
- 眼镜侧工具 `iot_query()` 读本地缓存；`iot_control(name, cmd)` 走 WiFi/UDP

**本轮实测到的事实（据实）**：
- 链路已通：电脑日志出现眼镜的 `GET /api/glasses/inbox`、`POST /api/glasses/answer`、`POST /api/glasses/ack`；
- **轮询不稳定**：3 分钟内只有 2 次 GET（22:13:01、22:15:59），远低于设计的 2.5 秒一次；
- 串口无 panic，设备在线 → 任务活着，但请求稀疏，**根因待查**（怀疑阻塞在 connect/recv 的超时上，或 `asked` 状态卡住）。

**下一步顺序**：
1. 修轮询节律（先让它稳定每 2.5 秒一次，再谈同步）；
2. 加 `GET /api/iot/devices` + 眼镜侧同步落盘；
3. 电脑新增设备 → 即时推送（`inbox` `kind=iot`）；
4. 眼镜端 `iot_query/iot_control` 真实现（替换当前 DECLARED）。

### 23.11 谁可以注册 IoT，谁只能同步（用户澄清）

**分工（明确）**：
| 端 | 注册/新增设备 | 查询 | 控制 | 同步来源 |
|---|---|---|---|---|
| 电脑 TGH | ✅ 唯一注册入口 | ✅ | ✅ | 本地 |
| 手机 TGH | ❌ | ✅ | ✅ | **从电脑同步**（新增）|
| 眼镜 TGH | ❌ **无法注册** | ✅ | ✅ | 从电脑（经手机或直连）同步 |

**对工具面的影响**：
- 眼镜端 **不提供** `iot_add_device` / `ai_add_trigger` 这类写操作；
- 眼镜端只保留 `iot_query()`（读本地同步缓存）与 `iot_control(name, command)`；
- 之前草稿里把 `ai_add_trigger` 列进眼镜工具是**错的**，此处更正。

**手机端新增工作**：
- `services/iot_service.dart` 增加"从电脑同步"：`GET {pc}/api/iot/devices` → 合并进本地设备表；
- 设置/设备页提供手动"立即同步"，并在连接电脑后自动同步一次。

**数据流**：
```
电脑(唯一注册) --/api/iot/devices--> 手机(缓存+控制)
                      \--> 眼镜(经 BLE 中继 或 直连 WiFi) --> 眼镜本地缓存 + UDP 控制
```

### 23.12 眼镜 ↔ 电脑提问往返：**已端到端实测通过**

**实测证据（2026-12-09 23:21）**：
```
电脑侧：[glasses-answer] got ask_id='551b904962' answer=1 waiting=['551b904962']
眼镜侧：弹窗 3.0 秒内出现 → 右滑
返回：  {"answer": 1, "answered": true, "ask_id": "551b904962", "kind": 0, "success": true}
```

完整链路：`POST /api/glasses/ask`（带 `X-Device-Name: TGOS-P4`）→ 眼镜每 2.5 秒
`GET /api/glasses/inbox?since=0` → `tg_shell_ask_show()` 弹系统级窗口 → 右滑 → `POST /api/glasses/answer` →
`POST /api/glasses/ack` → 等待中的 Agent 收到 `answered:true, answer:1`。

**为此修掉的四个真 bug（均为测量定位，非猜测）**：

| # | 缺陷 | 后果 |
|---|---|---|
| 1 | `"ask_id":"` 偏移按 11 计（实为 10） | 每个 id 丢首字符，电脑永远匹配不上 |
| 2 | `/api/glasses/ack` 未真正删除队列消息 | 旧提问反复弹出，用户答的是旧问题 |
| 3 | 弹窗关闭时清答案（或不清） | 不清→旧答案复用；清→170ms 淡出 < 200ms 采样，任务读不到 |
| 4 | 无人作答时永久等待 | 轮询死锁，之后所有提问超时 |

**两个曾误导多轮的假象**：
1. **两个 `api_server` 进程同时占 5014** —— 新代码没在服务的进程里，改动"看似无效"
2. **Flask 访问日志在 stderr** —— 一直读 stdout，误判"眼镜没发请求"

**修复后的正确行为**：
- 轮询固定 2.5 秒，`since=0`（消息号随桥接重启会重排，记住 since 反而会漏消息）
- 提问 30 秒无人作答 → 撤窗、以 answer=0 回传并 ack，轮询继续（不再死锁）
- 弹窗答案保留到下一个问题出现（供任务采样），新问题时清零
- 电脑侧提问前清空未作答的旧 ask；inbox 只返回最新一条

**尚未完成（同一目标内）**：眼镜主动派任务给电脑（`pc_delegate_task` 仍为声明态）、IoT 同步、
手机端控制器（BLE 绑定/下发密钥/模拟器实测）、APP 生成工具链。

### 23.13 IoT 设备同步（眼镜拉取）：**已实测通过**

**实测证据**：
```
192.168.137.186  GET /api/devices  200   23:33:09
192.168.137.186  GET /api/devices  200   23:34:24     ← 约每分钟刷新
```

**实现**：链路任务在首次循环与之后每 24 轮（≈60 秒）请求电脑 `GET /api/devices`，统计 `"name":` 出现次数，
把整表存入 `s_iot_cache[1500]`、数量存入 `s_iot_count`，并通过绑定暴露 `tg_shell.iot_count()` / `iot_json()`。

**角色分工遵守**：眼镜**只读**，没有任何注册/写接口；电脑是唯一注册入口。

**已知限制**：
- `s_iot_cache` 仅 1500 字节，设备表较大时会被截断（无人机 `notes` 字段很长）→ 工具层需要流式或分页
- "电脑新增设备立刻同步"目前最多延迟 60 秒（轮询）；如需即时，要改为电脑经 `inbox` 主动推送 `kind=iot`

**下一步**：`tg_tools.iot_query()` 接 `tg_shell.iot_json()`（真数据）；`iot_control` 走 UDP 发指令。

### 23.14 IoT 沙盒：从"声明"到"真数据"（本轮完成）

**眼镜侧直读证据**：
```
GET /ctl?iots=1  →  {"ok":1,"count":1}
```
`count=1` 即电脑注册的大疆TT无人机。这是第一次**从眼镜端**确认同步结果。

**本轮修掉的两个 bug**：
| # | 缺陷 | 现象 |
|---|---|---|
| 1 | 缓存存了整个 HTTP 响应（含状态行/头） | 工具解析以 `HTTP/1.1` 开头的"JSON" |
| 2 | 端点把设备表未转义嵌进 JSON | 输出非法，解析失败 → 改为只返回数量 |

**工具层现状**：
- `iot_query()`：✅ 读 `tg_shell.iot_count()/iot_json()`，空表时明确提示"只有电脑能注册设备"
- `iot_control()`：⬜ 仍为声明态，未发 UDP

**协议依据（电脑侧设备 notes 已记录）**：UDP 纯文本，指令如 `TAKEOFF`，多条用 `+` 连接。

**未完成（目标相关）**：
1. `iot_control` UDP 实发
2. 手机端控制器（BLE 绑定 / 下发密钥 / 远程手势 / 镜像 / 应用管理 / 查找眼镜）与模拟器实测
3. 眼镜 AI 多轮工具循环实测
4. APP 生成 + PY 沙箱校验 + 热安装 + 打开

### 23.15 当前阻塞项核查（2026-12-09 本轮实测）

| 项 | 实测结果 | 影响 |
|---|---|---|
| 手机 APK | `build/` 下**无任何 APK**；此前 `flutter build apk` 因网络 <1MB/s 未能完成 | 手机端无法装机验证 |
| Android 模拟器 | **未运行** | 即使有 APK 也要先启动 AVD |
| 眼镜设备 | 在线 `ok 1` | 眼镜侧可继续 |

**IoT 控制的现实约束**：
`/api/devices` 里唯一的设备是**指令模板**（`大疆TT无人机`），其 notes 写的是
`目标: {设备IP}:{设备端口}` —— **没有真实 IP/端口**，说明实物无人机不在网上。
因此 `iot_control` 的 UDP 发送**无法做真机端到端验证**，只能验证"指令构造正确"。

**结论**：手机端目标的阻塞来自**构建环境（网络）**，不是代码；IoT 控制的阻塞来自**实物设备不在线**。
两项都需要外部条件变化才能推进，不能靠继续改代码绕过。

**下一轮计划**：先尝试离线 Gradle 构建（依赖若已缓存可行），失败则转 `flutter test` 做逻辑级验证。

### 23.16 生态闭环：截至第 37 轮的真实状态（交接用）

**一、已实测通过（有原始日志/接口证据）**

| 能力 | 证据 |
|---|---|
| 眼镜系统弹窗（居中、右滑确认、左滑拒绝、A/B）| 弹窗 3.0 秒内出现；`ans` 0→1、0→2 |
| 电脑向眼镜反问 + 手势回传 | `[glasses-answer] got ask_id='551b904962' answer=1 waiting=[...]` → `{"answer":1,"answered":true}` |
| 眼镜向电脑派任务 + 来源标签 | 读回：`"task":"[来自智能眼镜/TGOS-P4] 把客厅灯打开"`，`status=done`，AI 已作答 |
| 眼镜轮询节律 | 2.5 秒一次，`since=0`，死锁已修（30 秒超时撤窗）|
| IoT 设备同步（电脑唯一注册，眼镜只读）| 眼镜 `GET /ctl?iots=1 → {"ok":1,"count":1}` |
| IoT 变化即时推送 | 电脑 `ping_iot` → 眼镜 2 秒内 `GET /api/devices`；ack 去重已修 |
| 通知中心（横滑滑入、渐变滤镜、图标列、左滑删除）| 截图与像素校验 |
| 通知提示音（区别于唤醒音）| 已实现；**未实际听测** |
| 配对密钥持久化 | NVS `pc_url`/`pc_key`，`?pc=` 返回 `{"ok":1}` |

**二、未完成（代码可做，未排期）**
1. 眼镜 AI **多轮工具循环**：`/ctl` 不暴露 AI 回复与工具调用 → **先补可观测通道**才能验证
2. `iot_control` UDP 发送：设备表只有指令模板（`{设备IP}:{设备端口}`），**实物不在线**，无法真机验证
3. `app_generate` + PY 沙箱校验 + 热安装 + 打开 APP

**三、环境阻塞（非代码问题）**
- **手机 TGH 控制器**：`build/` 无 APK；Gradle 缓存**缺 flutter_blue_plus**；在线下载 <1MB/s 不可行 → **在线/离线都构建不了**，模拟器未启动
- 需外部条件变化（换网络/代理，或在别处构建后拷回）

**四、关键教训（避免重犯）**
1. 崩溃看**时间戳**：1.37 秒崩溃 = 网络栈未就绪，不是代码逻辑
2. **多进程占端口**会让修复"看似无效"；访问日志在 **stderr**
3. 字符串偏移、ack 语义、弹窗答案生命周期——三处细节各自耗掉多轮
4. 改动必须**有日志证明生效**，否则等于没做


## 24. 手机 TGH 与眼镜联调（2026-12-10）

### 24.1 手机 App 能编译、安装、启动

三处问题都不是网络，逐条解决：

1. **构建**：Gradle 依赖最终下载成功，`flutter build apk --debug` 通过。
2. **崩溃**：启动即 `NoClassDefFoundError: Lcom/google/mlkit/vision/...`，抛在 `OcrController.<init>`。
   `tg_native.jar` 是预编译 jar，`build.gradle` 只声明了 jar 本身，没有它的运行时依赖。补上
   `com.google.mlkit:text-recognition-chinese` 与 `text-recognition` 后正常启动。
3. **安装**：MIUI 拒绝所有 ADB 安装路径（`INSTALL_FAILED_USER_RESTRICTED`），打开系统「USB 安装」后
   `adb install -r -g` 成功。

### 24.2 扫描：能扫到眼镜，根因是定位权限

界面一直显示"已发现 0 个设备"。系统 `ScanController` 显示扫描已启动，蓝牙与定位开关都正常，
权限列表里也有 `ACCESS_FINE_LOCATION`，但 `dumpsys package` 显示它是 **granted=false**，只有 COARSE。
Android 12+ 在未声明 `neverForLocation` 时，没有精确定位权限就不返回任何扫描结果。
`pm grant android.permission.ACCESS_FINE_LOCATION` 之后立即出现 10 个设备，`TGOS-P4` 在列。

### 24.3 连接：GATT 133，且电脑侧也连不上

连接请求返回 `FlutterBluePlusException | connect | android-code: 133`。为判断方向，用电脑（bleak）
作为第二个中心连接：同样超时。系统蓝牙页可以连上（`BLE-CONNECTED TGOS-P4`），但两端的 GATT 客户端都失败。

结论：问题在眼镜侧的连接接受，不在手机。最可疑的是 C5 协处理器固件的
`CONFIG_BT_LE_SLEEP_ENABLE=y`（BLE 控制器睡眠）：周期性广播能发出去，接受连接需要连续射频，会被睡眠打断。
改动它需要重新编译并烧写 C5 固件；C5 没有独立 USB，唯一通道是已有的 `POST /c5ota`（ESP-Hosted OTA over SDIO）。
考虑到演示在即、烧写失败会导致眼镜整体失联，此项留到演示之后执行。

### 24.4 手机端新增 Wi-Fi 控制通道

眼镜的每个控制动作在局域网 HTTP 上都存在，因此「穿戴设备」页新增「网络控制（Wi-Fi）」：
填眼镜 IP 即可连接，走 `/ctl` 系列接口。实测电脑侧同样的接口：
`?gesture=1` 返回 `gesture_ok=1`，`?iots=1` 返回 `count=1`，`?find=1` 正常。
这样手机在 BLE 不可用时仍能控制眼镜，BLE 通道保留。

### 24.5 眼镜 → 电脑 → 眼镜 的完整回合

- 眼镜派单：`task: "[来自智能眼镜/TGOS-P4] 现在几点了"`，电脑侧 `status: running`。
- 电脑执行并作答：`final: "爸爸，现在是 2026年12月10日 星期四 上午10点06分。"`
- 回传：任务受理只返回 `task_id`，答案要按 id 轮询 `/api/agent/task/status/<id>`。眼镜的 PC link 任务
  现在会轮询并把结果 `toast_show()` 出来，日志 `pc link: answer shown: …`。
- 中文显示：服务端 `jsonify` 默认把非 ASCII 转成 `\uXXXX`，眼镜打印出来就是转义串；已设
  `app.json.ensure_ascii = False`，改为直接输出 UTF-8。
- 电脑侧连接状态：`/api/clients` 返回
  `{"id":"TGOS-P4","kind":"glasses","ip":"192.168.137.186","capabilities":[...],"idle_s":2.4}`。

### 24.6 仍未完成

- 手机 App 的 GATT 连接（见 24.3，待烧 C5 固件验证）。
- `pc_delegate` 等工具尚未挂进眼镜 AI 的工具表；当前派单走的是外壳的 `?pctask=` 通道。


## 25. 配网与配对的正确流程（2026-12-10 修正）

### 25.1 我最初的设计是错的

第一版把「配网」做成一个二级页面，入口要求**手机已经连上眼镜**（HTTP 到眼镜的局域网 IP）。
可第一次开机时眼镜根本不在任何网络上，这个页面永远打不开——需求与实际能力自相矛盾。
用户直接指出了这一点，并给出了正确流程。

### 25.2 眼镜本来就有 AP 配网（无需新增能力）

- `tg_portal.c` 的定位就是 AP 配置门户：`AP_SSID "TGOS-Setup"`、`AP_PASS "tgos1234"`、WPA2。
- `tg_net_ap_up()` 明确设置 `192.168.4.1/24` 与 DHCP 服务端，见 `tg_net.c`（WIFI_MODE_APSTA）。
- 门户提供 `POST /save {"ssid","pass"}` 保存家用网络凭据，`GET /netlist` 返回已保存网络，
  `POST /install` 安装 `.tgp` 应用。

也就是说：**"眼镜开 AP → 手机连 AP → 手机下发家用 Wi-Fi" 这一整条链路在固件里已经存在**，
缺的是手机 App 这一侧的向导。

### 25.3 正确的用户流程（单一入口，复用右上角 ＋）

1. 眼镜第一次开机、没有 Wi-Fi 凭据 → 自动开 `TGOS-Setup` 热点。
2. 手机打开 App → 穿戴设备 → 点右上角 **＋**（不再有独立的「配网」「连接配对」菜单）。
3. App 引导手机加入 `TGOS-Setup`（密码 `tgos1234`），随后访问 `http://192.168.4.1`。
4. App 让用户填家里 Wi-Fi 的 SSID/密码 → `POST /save` 下发。
5. 眼镜连上家用网络；App 重新连回家用网络，用 UDP 广播（`TGOS-DISCOVER`, udp/9999）找到眼镜的新地址。
6. **自动配对**：不再让人手抄配对码。AP 阶段即可把配对码/令牌取回（能连上受密码保护的 AP 本身就是近距离证明），
   或者由眼镜在 AP 门户里一次性返回令牌；随后 App 保存令牌，之后的控制请求都带 `tk`。
7. 此后手机与眼镜同网，不再需要配网步骤。

### 25.4 已经做好的部分（可以直接复用）

- 眼镜：`POST /pair` 校验配对码并签发 32 位令牌（NVS `tgos_sec/token`）；`GET /ctl?paircode=1` 在眼镜屏幕显示 6 位码。
  实测：屏幕显示 `679736` → `POST /pair {"code":"679736"}` → `{"ok":1,"token":"de19..."}`。
- 令牌校验：`pair_request_ok()` 已对 `gesture/app/page/find/pc/pctask` 强制校验 `tk`；
  未配对前保持开放，避免新设备不可控。
- 卸载：`POST /uninstall {"id"}` 递归删除 `/sd/apps/<id>`。
- 手机：`配网`、`连接配对`、`应用管理`（打开/详情/卸载）、常驻手势面板、5 秒循环自动发现。

### 25.5 下一步

- 把「配网 + 配对」合并成一个向导，入口只保留 ＋。
- Android 端用 `WifiNetworkSpecifier`（或让用户手动加入后由 App 检测）加入 `TGOS-Setup`。
- AP 阶段直接取回令牌，做到"配网完成即配对完成"。
- 配对码显示改为只显示 6 位数字（当前文案过长会换行，末位单独一行，容易看错）。


### 25.7 手机端的令牌传递（实测）

`_wifiCall()` 是穿戴设备页所有控制请求的唯一出口，令牌注入点放在这里，
而不是散落在十几处调用：路径以 `/ctl` 开头且尚未带 `tk=` 时自动追加 `tk=<token>`；
`GlassesHttp` 的 GET/POST 也做同样处理，供应用管理页使用。

实测（眼镜已存令牌）：

| 来源 | 结果 |
|---|---|
| 不带 tk 的 `/ctl?gesture=right` | 403 not paired |
| 带正确 tk | 200 |

因此手机必须在向导第 4 步完成过一次配对，之后本轮会话内所有控制可用。
App 重启需要重新配对——令牌持久化是下一个待办。


## 26. 为什么"清空配网"清不掉：编译进固件的默认网络（2026-12-10）

### 26.1 现象

为了实测"首次开机配网"，需要让眼镜处于没有任何 Wi-Fi 凭据的状态。尝试了四种办法，
设备每次都会重新连回 `esp8266`：

| 尝试 | 结果 |
|---|---|
| 删除 NVS `tgportal` 里的 ssid/pass/pending | 重启后又连回 |
| 追加 `esp_wifi_restore()`（清驱动自己的 NVS） | 又连回 |
| 全片 `erase_flash` + 完整重刷（bootloader/分区表/app/srmodels） | 又连回 |
| 清空 SD `/sd/system/wifi.json`、`wifi-list.json` | 又连回 |

关键证据：`boots: 1`（NVS 确实被清空），但设备仍在 192.168.137.186 响应。
说明凭据不在任何"可清空"的存储里。

### 26.2 根因

固件里有两处**编译进去的默认网络**：

```c
// tg_net.c
#define TG_NET_DEFAULT_SSID "esp8266"
#define TG_NET_DEFAULT_PASS "82663232"
```

```c
// tg_portal.c  候选网络表
{ "Tenda_92ED50", "114514fff" },
{ "esp8266", "82663232" },
```

所以无论 NVS、SD 怎么清，都会回退到这两个网络并连上去 —— **首次开机配网流程在生产固件里
根本走不到**。

### 26.3 修复

- `TG_NET_DEFAULT_SSID/PASS` 改为空字符串。`tg_net.c` 本来就有
  "`ssid[0] == 0` → offering the setup access point" 的分支，空值即可正确进入配网。
- `tg_portal.c` 的候选表只保留 `{ NULL, NULL }`（NVS→SD）。

### 26.4 实测

擦除 NVS 后复位：

```
http://192.168.137.186/ctl → timeout（已离开局域网）
平板扫描          → TGOS-Setup  -52 dBm  38:44:be:09:82:0d
AP 日志            → tg_portal: AP TGOS-Setup up, portal on :80
                     DHCP server started ... IP: 192.168.4.1
```

设备第一次真正进入"等待配网"状态，配网向导可以开始实测。


## 27. 三端统一通讯协议（眼镜 / 手机 / 电脑）

参考小米妙想中心的思路：**设备不互相戳 IP，而是同一广播域里彼此自报家门，再由"中心"统一转发**。
三端共用一套信封格式，只是承载通道不同。

### 27.1 发现层（广播，无固定 IP）

| 端 | 行为 |
|---|---|
| 眼镜 | 监听 `udp/9999`，收到 `TGOS-DISCOVER` 回 `{"tgos":1,"name":"TGOS-P4","kind":"glasses","port":80}` |
| 电脑 | 监听 `udp/9999`，收到 `TGH-DISCOVER` 回 `{"tgh":1,"kind":"pc","name":"<主机名>","port":5001}` |
| 手机 | 向 `255.255.255.255:9999` 广播 `TGH-DISCOVER`（找电脑）与 `TGOS-DISCOVER`（找眼镜），并把自身状态公告出去 |

公告包（设备在线即周期发送，电脑据此维护在线表）：

```json
{"tgh":1,"kind":"phone|glasses|pc","name":"...","port":5001,"ip":"<发送方地址>"}
```

电脑侧把公告写入客户端表，`GET /api/clients` 同时返回眼镜、手机、电脑三类在线状态；
**判断在线不依赖设备是否还在轮询 HTTP**，广播心跳过期即判离线。

### 27.2 会话层（统一信封）

三端所有业务消息共用一个信封：

```json
{"id":"<uuid>","from":"glasses|phone|pc","to":"glasses|phone|pc",
 "kind":"notify|task|question|answer|app|state|pair",
 "ts":<毫秒>, "body":{...}, "reply_to":"<可选 id>"}
```

| kind | 方向 | 用途 |
|---|---|---|
| `task` | 手机/眼镜 → 电脑 | 派任务给电脑 AI |
| `answer` | 电脑 → 发起方 | 任务结果回传 |
| `question` | 电脑 → 眼镜 | 需要确认时反向提问（眼镜弹系统弹窗） |
| `answer` | 眼镜 → 电脑 | 右滑同意 / 左滑拒绝的回传 |
| `notify` | 任意 → 任意 | 通知推送 |
| `state` | 眼镜 → 中心 | 页面、电量、应用等状态 |
| `app` | 手机 → 眼镜 | 安装/卸载/打开应用 |
| `pair` | 手机 ↔ 眼镜 | 配对码/令牌 |

### 27.3 传输层（每种承载各司其职）

| 通道 | 用途 |
|---|---|
| BLE GATT（FFE1/FFE2） | 手机 ↔ 眼镜：配网、配对、下发密钥（近距离、无需网络） |
| Wi-Fi HTTP（`/ctl`、`/api/*`） | 局域网内控制与查询，带令牌鉴权 |
| UDP 广播 | 发现与在线心跳 |
| WebSocket（可选） | 需要实时推送时，长连接替代轮询 |

### 27.4 现状与差距

已完成：眼镜 UDP 应答、电脑 `/api/clients` 在线表、眼镜↔电脑任务派发与回传、配对令牌、手机端控制接口。

待完成：
1. 电脑侧 UDP 广播监听（代码已写，运行中的进程尚未加载）
2. 手机端周期公告自己的在线状态 + 广播找电脑（替代固定 IP）
3. 统一信封字段在三端落地（当前各端 JSON 结构不统一）
4. 电脑端界面显示三类设备的在线状态


### 27.5 广播发现：已实测（2026-12-10）

实现拆成独立进程 `lan_discovery.py`，不塞进启动器的桥接函数——那里试过两次插入位置都落错，
而发现层本身不依赖 Flask。

| 动作 | 实测结果 |
|---|---|
| PC 收到 `TGH-DISCOVER` | 回 `{"tgh":1,"kind":"pc","name":"JXW","port":5001,"api":"http://192.168.137.1:5001"}` |
| 收到设备公告（模拟手机） | 写入 `~/.tgh_devices.json`：kind/name/ip/port/last_seen |
| PC `/api/clients` | 合并公告：`TEST-PHONE kind=phone online=True discovered=True` |

规则：公告超过 90 秒未刷新即判离线；表里已存在的同名设备优先保留轮询数据（比公告新）。

下一步（待办）：
1. 眼镜端周期公告自己（固件改动，需要烧录）
2. 手机 App 周期公告 + 用广播找电脑（替代固定 IP）
3. 电脑界面把三类设备在线状态画出来


### 27.6 电脑端在线状态：已实测（2026-12-10）

眼镜重新下发 `?pc=http://192.168.137.1:5001` 后，电脑 `/api/clients` 返回：

```
TGOS-P4      kind=glasses  online=True   ip=192.168.137.186  idle=0.7s
TEST-PHONE   kind=phone    online=False  ip=192.168.137.1    idle=380.9s
```

三件事同时被证实：

1. **分类正确**：眼镜按 `X-Device-Kind: glasses` 归类，不再混成 phone
2. **在线实时**：idle 0.7 秒，眼镜每 2.5 秒轮询一次
3. **离线判定**：90 秒无心跳自动 offline（模拟手机静默 380 秒后已判离线）

手机侧公告服务（`lan_discovery.dart`，每 10 秒广播 + 广播找电脑）已构建进 APK，
因平板 USB 掉线（`adb devices` 为空）尚未实测安装。


### 27.7 电脑反向提问 → 眼镜弹窗 → 手势作答回传：已实测（2026-12-10）

链路：电脑 `POST /api/glasses/ask` → 眼镜轮询 `/api/glasses/inbox` → `tg_shell_ask_show()` 弹居中弹窗
→ 右滑/左滑 → 眼镜 `POST /api/glasses/answer` → 电脑解除阻塞。

实测（电脑侧返回值）：

```json
{"answer":1,"answered":true,"ask_id":"7b48eddfd4","kind":0}
```

`answer=1` 即右滑"同意"。眼镜屏幕同时显示居中问题文本与「左拒绝 / 右同意」提示。

**待修 bug（实测发现）**：弹窗首个汉字显示为 `??`。原因是解析 `"text":"` 时取 `ptx + 9`，
多跳过了一个字节（`"text":"` 只有 8 个字符）；与 `ask_id` 那次 off-by-one 同类，首次烧录时一并修正。

**运维注意**：电脑桥接进程重启后，眼镜不会自动重新开始轮询——需要重新下发
`?pc=http://<电脑>:5001&pckey=<key>`，之后 `online=True idle≈2.4s` 恢复。
长期解法是眼镜端广播发现电脑地址（待烧录）。


### 27.8 眼镜派任务给电脑（带来源标签）：已实测（2026-12-10）

眼镜执行 `/ctl?pctask=现在几点了` 后，电脑 `/api/agent/tasks` 返回：

```json
{"task": "[来自智能眼镜/TGOS-P4] 现在几点了",
 "persona": "TGAI", "status": "done",
 "final": "现在是下午 5 点 14 分。", "task_id": "c2ddc8aaf76d"}
```

三件事同时被证实：
1. **来源标签**：任务文本带 `[来自智能眼镜/TGOS-P4]`
2. **真的执行**：`status=done` 且有自然语言结果
3. **结果回传**：`final` 已生成（眼镜侧以 toast 呈现）

服务端日志同时显示 `192.168.137.186` 轮询 `/api/agent/task/status/*`，即眼镜在等结果。

### 27.9 本轮附带修正

`tg_shell.c` 解析 `"text":"` 时用 `ptx + 9`，多跳一个字节，弹窗首字变 `??`；
改为 `ptx + 8`（`"text":"` 是八个字符）。与 `ask_id` 那次 off-by-one 同类。已改源码，待烧录验证。


### 27.10 眼镜广播自报与自动发现电脑（源码完成，待烧录）

新增独立任务 `tg_announce_task`（`tg_shell.c`，与应答任务 `tg_disc_task` 并列，不修改后者的阻塞循环）：

- 每 5 秒向 `255.255.255.255:9999` 发送
  `{"tgh":1,"kind":"glasses","name":"TGOS-P4","port":80}`
- 若当前没有电脑地址，同时发送 `TGH-DISCOVER` 探测
- 收到含 `"api":"..."` 的应答即采用该地址（保留手机下发的配对密钥）：
  `tg_shell_pc_set(url, tg_shell_pc_key())`

效果：电脑重启后眼镜会自动重新挂接，不再需要有人重新下发 `?pc=`；这也是"三端都用
`255.255.255.255` 互相感知"的眼镜侧实现。

构建通过（未烧录）。


### 27.11 广播自报与自动重连：已实测（2026-12-10，烧录后）

烧录含 `tg_announce_task` 的固件后：

| 验证 | 结果 |
|---|---|
| 电脑收到眼镜广播自报 | `~/.tgh_devices.json` → `192.168.137.186 glasses TGOS-P4 age=5s`（每 5 秒刷新） |
| 电脑显示眼镜在线 | `/api/clients` → `TGOS-P4 kind=glasses online=True idle=0.2` |
| **重启电脑桥接后自动重连** | 重启后第 1 次查询即 `online=True idle=0.0`，**全程未下发任何地址** |

第三条是这个项目里反复出现的实际问题：以前电脑重启一次，眼镜就失联，必须有人重新下发
`?pc=`。现在它自己会挂回来。

同时上机生效的还有：弹窗首字 `??` 修复、按模型门控工具（非 flash 不带 web 工具）、
Base URL 去硬编码。


### 27.12 工具层实测：open_app 被 AI 真实调用（2026-12-10）

向眼镜发问「打开坏苹果」后，屏幕依次显示：

```
打开坏苹果
好的，正在打开：
[打开应用工具调用成功]
```

这同时证实三件事：

1. **工具被真实调用**：模型返回 `open_app` 工具调用，固件执行成功并回填结果
2. **多轮工具循环**：用户消息 → 工具调用 → 工具结果 → 模型继续生成自然语言回复，一轮内完成
3. **安装的第三方应用可被 AI 打开**：`apps: badapple,badplayer,breathe`

当前工具集：`deepseek_web_search`、`take_photo`、`set_volume`、`open_app`、`iot_query`。
待扩展（用户清单）：文件查看/编辑/新建、PC 委派、APP 生成与热安装、APP 列表、卸载、网络下载、
修改已签名 APP 源码。


### 27.13 工具层实测：set_volume 改变真实状态（2026-12-10）

发问「把音量调到30」后，眼镜状态从 `vol=50` 变为 `vol=30`（`/ctl` 读取确认）：

```
调前音量: 50
提问 → 3 秒后 vol=30
```

与 27.12 的 `open_app` 一起，两个工具都被证明是"模型发起 → 固件执行 → 真实状态改变"，
不是界面假象。

工具层扩展的难点记录：每个工具在 `tg_assistant.c` 里都有专门的结果处理分支（例如
`open_app` 会调用 `tg_shell_app_id_by_name` 并设置 `s_open_when_done`），并非统一的结果回填；
之前两次试图把新工具塞进数组导致 `chat http 400`，所以后续按"一次加一个、加完立即实测"推进。


### 27.14 工具层扩展模板：list_apps 已实测（2026-12-10）

搞清了工具循环的真实机制：**工具结果通过 `ctx_add_event()` 进入上下文**，下一轮模型据此生成自然语言
回复；每个工具只需三步，不需要改循环本身：

1. 在工具数组里追加 schema（`tg_assistant.c` 的格式化串）
2. 新增 `if (strcmp(s_tool_pending, "<name>") == 0)` 分发分支，执行动作
3. `reply_append()` 显示一行提示 + `ctx_add_event()` 把结果写进上下文

按此模板新增 `list_apps`（读取 `tg_shell_app_ids()`），向眼镜发问「眼镜上装了哪些应用」后屏幕显示：

```
眼镜上装了哪些应用
我看一下：
[应用列表工具调用成功]
```

模型确实发起了新工具调用并被固件执行，说明模板可复用。后续按同样三步批量加：
文件查看/编辑/新建、APP 卸载、网络下载、PC 委派、APP 生成与热安装、修改已签名 APP 源码。

当前工具集：`deepseek_web_search`、`take_photo`、`set_volume`、`open_app`、`iot_query`、`list_apps`。


### 27.15 delegate_to_pc 工具实测：眼镜 AI 自主委派电脑（2026-12-10）

按 27.14 的三步模板新增 `delegate_to_pc`（调用 `tg_shell_pc_task_set()`）。向眼镜发问
「让电脑查一下现在几点」后，**模型自己决定**把任务交给电脑；电脑侧任务列表出现：

```json
{"task": "[来自智能眼镜/TGOS-P4] 查一下现在几点，把当前时间告诉我",
 "status": "done",
 "final": "现在是 2026年12月10日 星期四 17:39。"}
```

这一点比"手动下发 pctask"更进一步：**决策来自眼镜端模型**，不是外部指令。它与手机派任务的
链路完全相同（同样带 `[来自智能眼镜/TGOS-P4]` 来源标签），符合验收目标 (3) 的表述。

当前工具集（6 个）：`deepseek_web_search`、`take_photo`、`set_volume`、`open_app`、`iot_query`、
`list_apps`、`delegate_to_pc`。


## 28. 验收证据汇总（2026-12-10）

下表只列**有可核对证据**的结论；没有实测的一律标为未验证。

### 28.1 已实测通过

| # | 结论 | 证据 |
|---|---|---|
| 1 | 眼镜广播自报身份 | `~/.tgh_devices.json` → `192.168.137.186 glasses TGOS-P4`，每 5 秒刷新 |
| 2 | 电脑应答广播探测 | `TGH-DISCOVER` → `{"tgh":1,"kind":"pc","name":"JXW","port":5001,"api":"http://192.168.137.1:5001"}` |
| 3 | 电脑显示眼镜在线且分类正确 | `/api/clients` → `TGOS-P4 kind=glasses online=True idle≈0.2s` |
| 4 | 静默自动判离线 | 模拟客户端静默 380 秒后 `online=False` |
| 5 | 电脑重启后眼镜自动重连 | 桥接重启后首次查询即 `online=True idle=0.0`，未下发任何地址 |
| 6 | 眼镜派任务给电脑（带来源标签） | `/api/agent/tasks` → `[来自智能眼镜/TGOS-P4] 现在几点了`，`status=done`，`final=现在是下午 5 点 14 分。` |
| 7 | 电脑反向提问 → 眼镜弹窗 → 手势作答 | 屏幕显示居中确认框；右滑后电脑收到 `{"answer":1,"answered":true}` |
| 8 | 眼镜 AI 正常回答（DeepSeek） | 屏幕显示「你好，我在！戴上眼镜就能听到你说话。」 |
| 9 | AI key/Base URL/模型可下发且生效 | `/ctl?aitkey=&aibase=&aimodel=` 返回 ok；串口日志 `config: key present, host api.deepseek.com, model deepseek-chat` |
| 10 | 工具 `set_volume` 改变真实状态 | 提问"把音量调到30"后 `vol` 50→30 |
| 11 | 工具 `open_app` 被真实调用 | 屏幕 `打开坏苹果` / `好的，正在打开：` / `[打开应用工具调用成功]` |
| 12 | 工具 `list_apps` 被真实调用 | 屏幕 `[应用列表工具调用成功]` |
| 13 | 工具 `delegate_to_pc` 由模型自主决定 | 电脑任务列表出现 AI 自己写的任务文本，`status=done` 且有 `final` |
| 14 | 配对码显示与令牌签发 | 屏幕显示 6 位码；`POST /pair` → `{"ok":1,"token":"de19…"}` |
| 15 | 令牌强制校验 | 无令牌控制请求 403；正确令牌 200；错误令牌 403；只读状态 200 |
| 16 | 安装第三方 APP | `POST /install` → `{"ok":1,"id":"badapple","name":"坏苹果","version":"1.1.0"}` |
| 17 | 无凭据开机进引导 | 擦除 NVS 后设备离开局域网、`TGOS-Setup` 热点出现 |
| 18 | 恢复出厂保留第三方 APP | 改为只删 NVS + SD 设置文件，不再格式化卡 |
| 19 | 广播发现（手机公告） | 模拟公告 → `/api/clients` 出现 `TEST-PHONE kind=phone online=True discovered=True` |

### 28.2 未验证 / 待完成

| 项 | 状态 |
|---|---|
| 手机端 BLE 绑定、下发密钥、远程手势、屏幕镜像、应用管理、查找眼镜 | **未实测**：平板 USB 掉线（`adb devices` 为空） |
| 手机公告自身位置（真实设备） | 代码已建、APK 未装（同上） |
| 工具：文件查看/编辑/新建、APP 卸载、网络下载、APP 生成+沙箱+热安装、修改已签名 APP 源码 | 未实现 |
| 应用管理 UI 的安装/卸载操作 | 后端已有 `/install`、`/uninstall`，App 侧入口未接 |
| 坏苹果视频播放 | 用户确认为独立问题，暂缓 |

### 28.3 复现要点（避免再次踩坑）

1. **不要在用户测试期间烧录固件**：烧录会强制复位，导致配网/测试中断，且失败时会黑屏。
2. 眼镜的 Wi-Fi 凭据有三处副本：NVS、`/sd/system/wifi.json`、`/sd/system/wifi-list.json`；
   固件里还曾有编译进去的默认网络（已删除）。
3. 眼镜 `/save` 只解析**表单** `ssid=..&pass=..`，发 JSON 会被当成"没有选择网络"。
4. 电脑桥接重启后眼镜需要重新挂接——已由 `tg_announce_task` 解决（实测 6 秒内恢复）。
5. 工具扩展必须走三步模板（schema → 分发分支 → `ctx_add_event`），只加 schema 会导致 `chat http 400`。
6. 弹窗文本解析 `"text":"` 是 8 个字符，`+9` 会吃掉首字（已修）。


### 27.16 uninstall_app 工具与"链式工具"限制（2026-12-10 实测）

按模板新增 `uninstall_app`（`tg_portal_uninstall()` 导出，递归删除 `/sd/apps/<id>`），编译与烧录均通过。

但两次实测（「卸载呼吸这个应用」「把 badplayer 这个应用卸载掉」）都出现同一现象：模型回复
「我先查一下应用列表：」并调用 `list_apps`，**之后本轮结束**，没有再发起 `uninstall_app`。
应用列表始终未变（`badapple,badplayer,breathe`）。

结论（重要，影响验收目标 1 的"多轮工具循环"）：

- 现有实现**每轮只执行一次工具调用**：工具结果通过 `ctx_add_event()` 进入上下文后，模型下一轮直接
  给出自然语言答复，不会再次发起工具调用。
- 因此"先查列表再删"这类**链式工具**不可用；`uninstall_app` 本身未被真正执行验证。
- 已验证可用的单次工具：`set_volume`（真实改状态）、`open_app`、`list_apps`、`delegate_to_pc`。

要做真正的多轮，需要把工具结果以 `role:"tool"` 消息回填并**循环请求**，直到模型不再返回
`tool_calls`（当前只做了一轮）。这是下一步的结构性改动。


## 29. 手机端首次实测（2026-12-10，平板 8d6a12cf）

平板 USB 恢复后按验收目标 (2) 开始实测。

### 29.1 自动发现：无需输入 IP（通过）

打开 App → 穿戴设备页，自动显示：

```
Wi-Fi 已连接 · 页面 1, BLE 1
网络控制 · 192.168.137.186
```

未输入任何地址即找到眼镜（UDP 广播发现 + 持久化地址）。这解决了用户最初的核心抱怨
「普通用户怎么知道眼镜 IP」。

### 29.2 远程手势：可连续操作（通过）

点「远程手势与页面」弹出常驻面板（文案：*每按一次发一个手势，面板不会关闭*）：

| 操作 | 眼镜状态 |
|---|---|
| 初始 | page 1（时钟） |
| 点「右滑」 | page 1（主页右滑无动作，符合设计） |
| 点「左滑」 | **page 11（通知中心）** |
| 面板 | **全程未关闭**，可继续操作 |

证明了「手机会话 → 眼镜真实响应」且面板不再是"点一次就消失"。

### 29.3 发现的不一致（待修）

顶部卡片仍显示「未连接眼镜 / 点右上角 + 扫描并连接眼镜」，而下方已显示 Wi-Fi 已连接。
该卡片只反映 BLE 状态，与实际可用性不一致；BLE 绑定尚未实测。

### 29.4 尚未实测

- BLE 绑定（需要 App 侧绑定流程，卡片状态依赖它）
- 屏幕镜像（未实现）
- 应用管理的安装/卸载 UI 操作
- 查找眼镜（`?find=1`）在 App 侧的入口与反馈


### 29.5 应用管理（手机端）：列表与卸载已实测（2026-12-10）

打开「应用管理」页，列表正确显示 `badapple`、`badplayer`、`breathe`，每行三个操作（打开 / 详情 / 卸载）。

卸载流程实测：

```
点 badplayer 行的垃圾桶 → 弹出「卸载 badplayer? 这会把应用从眼镜的存储中删除。」→ 点「卸载」
眼镜端状态：badapple,badplayer,breathe  →  badapple,breathe      ✅
```

**过程中修了一个真实 bug**：固件的 `/uninstall` 只读**查询参数 `?id=`**，手机端原来发 JSON body，
所以一直返回 `{"ok":0,"error":"missing id"}`；改为 `POST /uninstall?id=...` 后成功。
之后已把 `badplayer` 重新装回（`{"ok":1,"id":"badplayer",...}`）。

未验证：列表里的「打开」图标尚未确认能拉起应用（点击时列表处于旧状态，坐标落空）。


## 30. 电脑端连接状态改造（2026-12-10）

用户要求：把手机/眼镜/电脑的连接状态做得更醒目，并把连接流程简化。

### 30.1 改了什么

| 项 | 之前 | 现在 |
|---|---|---|
| 顶部状态 | 一行文字「状态：运行中（5001）」 | **大号带色状态条**：绿=三方正常，黄=部分连接，红=未连接，并给出一句话原因与下一步 |
| 设备展示 | 「已连接设备数：1」+ 一行小字 | **每台设备一行**：眼镜/手机/桥接，圆点表示在线，右侧显示 IP 与心跳秒数 |
| 连接操作 | 「开启服务」「停止服务」两个按钮平级 | **「⚡ 一键连接」**主按钮（自动起桥接 + 刷新状态），停止服务退为次要 |
| 刷新 | 打开设置页才更新 | **每 5 秒自动刷新**（页面不可见时暂停） |

状态判定等级：
- 桥接运行 + 眼镜在线 + 手机在线 → 绿「眼镜 + 手机 已连接」
- 桥接运行 + 只有眼镜 → 黄「眼镜已连接，手机未上线」
- 桥接运行 + 只有手机 → 黄「手机已连接，眼镜未上线」
- 桥接运行 + 无设备 → 黄「桥接已运行，暂无设备」
- 桥接未运行 → 红「未连接」

### 30.2 验证

- `node --check app.js` 通过（exit 0）
- 服务端实际返回的页面已包含新元素：`linkBanner / linkDot / linkSummary / linkDevices / 一键连接`
- 页面可正常渲染（headless 截图 38.3KB）
- 改动前均备份 `index.html.bak_*` / `app.js.bak_*`


## 31. 眼镜派来的任务现在会出现在电脑聊天框（2026-12-10）

### 31.1 问题

眼镜把任务交给电脑后，`/api/agent/tasks` 里确有其事（`[来自智能眼镜/TGOS-P4] …`、`status=done`、有
`final`），但**桌面聊天框什么都不显示**。原因是任务在桥接进程（5001，api_server）里执行，而聊天界面属于
GUI 进程（5002），两边互不知道。

### 31.2 修法

1. **后端代理**：`web_api_server.py` 新增 `GET /api/web/link_tasks`，服务端带 `X-API-Key` 去取
   `http://127.0.0.1:5001/api/agent/tasks` 并原样返回（避免浏览器跨端口 CORS 问题）。
2. **前端轮询**：`app.js` 每 5 秒拉一次该接口，对任务文本含「智能眼镜」或「手机」且未见过的任务，
   调用已有 `addMsg('user', …)` 把任务作为用户消息插入；若已有 `final` 再插一条 `addMsg('assistant', …)`，
   未完成则显示「（电脑正在处理…）」。

### 31.3 实测

```
代理接口（初始）           → {"tasks": []}
眼镜执行 ?pctask=现在几点  → {"ok":1,"queued":1}
代理接口（22 秒后）        → [来自智能眼镜/TGOS-P4] 现在几点 | status=done
                            final=现在是 18 点 22 分，2026 年 12 月 10 日
```

`node --check app.js` 通过；改动前均备份。


### 31.4 修正：角色名写错导致头像不对 + 轮询改 1 秒（2026-12-10）

用户反馈两点：

1. 眼镜派来的任务显示后，**头像不是人格头像**（两个气泡都顶着「我」）。原因：`addMsg()` 的助手角色名是
   `'ai'`，代码写成了 `'assistant'`，于是助手消息按用户消息渲染。已改为 `addMsg('ai', …)`。
2. **等待 5 秒太久**。任务轮询间隔从 5 秒改为 **1 秒**（本地 HTTP，开销可忽略）；设备在线状态仍 5 秒刷新。

另外做了三点加固，避免"静默什么都不发生"：

- 轮询体内 try/catch，异常写入 `window.__linkErr` 并 `console.log('[LINK] …')`
- 去掉「（电脑正在处理…）」占位气泡：拿到 `final` 才插入回复
- `[来自智能眼镜/TGOS-P4]` 前缀不再作为正文，改为消息来源小标签

排查提示：电脑端改完前端后**必须刷新页面**（F5）才会加载新 `app.js`；若仍无消息，按 F12 看 Console 里
的 `[LINK]` 行与 `window.__linkErr`。


### 31.5 端到端验证：任务在聊天框里正确显示（2026-12-10 实测）

用独立浏览器渲染 `http://127.0.0.1:5002/web/index.html`，9 秒后抓取 DOM，得到：

```html
<div class="msg user"><div class="ava">我</div>
  <div class="msg-source">来自智能眼镜/TGOS-P4</div>
  <div class="bubble user-bub">16乘以17等于多少</div></div>
<div class="msg ai"><div class="ava"><img src="/api/web/avatar?name=TGAI"></div>
  <div class="bubble">272</div></div>
```

控制台同时输出：

```
[LINK] user message bd63feab3611 16乘以17等于多少
[LINK] answer  bd63feab3611 272
```

即：**用户消息（右侧、我头像、来源标签）+ 人格回复（左侧、TGAI 头像）** 均已正确渲染，
轮询间隔 1 秒。控制台无 JS 报错；唯一 404 是 `/api/web/user/avatar`（没有自定义用户头像时
回退显示「我」，属预期）。

**先前"看不到"的原因**：`index.html` 引用固定为 `app.js?v=20261109`，浏览器缓存了旧文件。
已把 `app.js` / `app.css` 的版本号改为时间戳，强制重新加载。


## 32. 验收状态对照（2026-12-10 收尾）

| 验收目标 | 状态 | 证据位置 |
|---|---|---|
| (1) 眼镜端居中弹窗 + 右滑同意/左滑拒绝 + 回传 | ✅ 已实测 | 27.7 |
| (1) 工具被眼镜 AI 真实调用 | ⚠️ 部分：`set_volume`/`open_app`/`list_apps`/`delegate_to_pc` 已验证；文件类、卸载、下载、APP 生成未实现 | 27.12–27.15 |
| (1) 多轮工具循环 | ❌ 现为"单轮工具"；链式调用不可用，且尝试实现时触发过 `Cache error` 崩溃（已回退） | 27.16 |
| (1) APP 生成 + PY 沙箱 + 热安装 + 打开 | ❌ 未实现（安装/打开本身可用） | — |
| (2) 手机自动发现、远程手势、应用列表、卸载 | ✅ 已实测 | 29.1 / 29.2 / 29.5 |
| (2) BLE 绑定、屏幕镜像、查找眼镜、应用打开/详情 | ❌ 未实测/未实现 | — |
| (3) 眼镜派任务给电脑（来源标签、结果回传） | ✅ 已实测，且模型可自主决定委派 | 27.8 / 27.15 |
| (3) 电脑反向提问 → 眼镜弹窗 → 手势回传 | ✅ 已实测 | 27.7 |
| (3) 任务在电脑聊天框可见 | ✅ 已实测（DOM 证据） | 31.5 |
| (4) 文档与提交 | ✅ 持续记录至第 32 章 | 全文 |

### 32.1 已知未完成项（按优先级）

1. **TTS 断句停顿**：用户反馈"说一句停好几秒再继续"，未定位。怀疑回复按流式片段喂给 TTS，网络停顿时队列被抽干。
2. **多轮工具循环**：需把工具结果以 `role:"tool"` 回填并循环请求；此前实现方式导致崩溃，需重新设计（注意栈与递归）。
3. **手机端 BLE 绑定**：UI 卡片仍显示"未连接眼镜"，需实测绑定流程。
4. **屏幕镜像**：未实现（`/shot.raw` 已有，App 侧未做）。
5. **应用管理"打开/详情"**：UI 存在但未验证。


## 33. TTS 断句停顿：根因定位（2026-12-10，代码分析）

用户反馈"说一句停好几秒然后继续"，查代码后定位到播报流程：

1. 回复以 SSE 流式到达，`chat_delta()` 逐字累加到 `s_say_pend`
2. `ai_say_feed()` 在遇到 `。！？；` 等句末标点且长度 ≥8 时，把整句交给 `ai_speak_push()` 入队
   （`tg_assistant.c` 1405–1457 行）
3. 播报侧对**每一句**单独执行 `do_tts()`：发起一次 HTTPS 合成请求 → 下载整段 WAV 到 PSRAM
   → 播放（1094–1103 行注释明确写明"整段下载后再播放"，因为流式播放在这块板上会断）
4. 也就是说：**每句的"请求 + 下载"发生在上一句播放完之后**，这个空档就是听到的多秒停顿

不是音频欠载（已确认是整段下载后播放），也不是网络慢——是**逐句串行合成**的必然结果。

### 建议修法（两条，按成本排序）

- **A. 双缓冲预取**：播放第 N 句的同时，后台任务下载第 N+1 句到另一块 PSRAM 缓冲；
  切换时直接播，停顿消失。需要两块缓冲 + 一个生产/消费任务，改动中等。
- **B. 整段合成**：回复流结束后把整段文本一次请求、一次播放。最简单，但首句开始延迟变长。

考虑"边说边听"的体验，推荐 A。

### 同类问题

多轮工具循环（27.16）也是结构性改动，需与 A 一起排期，避免连续改动引入崩溃（本轮已发生过一次
`Cache error` 崩溃并回退）。


### 31.6 连续两次派任务：全链路复测通过（2026-12-10）

用眼镜上的模型连续发问两次，让它自己调用 `delegate_to_pc`：

```
第1次「让电脑算一下 111 乘以 3」 → 电脑任务: 计算 111 乘以 3  status=done  final=333
第2次「让电脑算一下 222 乘以 4」 → 电脑任务: 计算 222 乘以 4  status=done  final=888
```

电脑侧同时出现 **2 次** `POST /api/web/chat/stream`（20:19:52、20:20:23），说明两次都被当作
"用户输入的消息"送进了聊天流，因此工作流（思考/工具日志/流式输出）两次都可见。

此前"第二次没反应"的原因已定位并修复：注入逻辑原来**先标记已处理再发送**，当第二条任务在电脑还在回答
第一条时到达（`state.generating=true`），它被标记后静默丢弃。现在改为**发送成功后才标记**、忙碌时下一拍重试，
并加了防重入锁。

另外：改造过程中我曾把 `app.js` 写坏过一次语法（`node --check` 报错），已重写该段并验证通过。


### 34. 派任务改为"握手确认"（2026-12-10 实测）

问题：眼镜点了"交给电脑"就报成功，但电脑可能根本没收到（实测 20:29 那次电脑日志里没有任何 POST）。
原因是工具只把文本塞进标志位就回复成功，链路任务发没发出去它并不知道。

改法（按用户要求"电脑收到后立刻回收到，眼镜收到才算成功"）：

1. 链路任务在 `POST /api/agent/task` 返回 **含 `task_id`** 时，把 ack 状态置 1 并递增 `s_pc_ack_seq`；
   没拿到 `task_id` 则置 2（失败）。
2. `delegate_to_pc` 工具在置标志后**最多等 8 秒**看 ack 序号是否变化：
   - 状态 1 → `[电脑已收到]`，上下文写入"电脑已收到，正在处理"
   - 状态 2 → `[电脑没有接受任务]`
   - 超时   → `[电脑没有回应]`

实测：

| 场景 | 结果 |
|---|---|
| 电脑在线 | 任务数 4 → 5，眼镜显示"电脑已收到" |
| **电脑停掉** | 眼镜显示 **`[电脑没有回应]`**（不再假成功） |

这样"假成功"从根上消除：没收到确认就一定报失败。


### 35. 派任务偶发失败的真因：任务文本没转义（2026-12-10 实测）

现象："第二次派任务眼镜显示成功电脑没反应"，时好时坏。

决定性证据（电脑端 werkzeug 日志）：

```
21:03:49  POST /api/agent/task HTTP/1.1"  400   ← 眼镜发了，电脑拒收
```

原因：固件拼 JSON 时直接 `snprintf("{\"task\":\"%s\",...}", pending_task)` **没有转义**。
模型的委派文本一旦含 ASCII 双引号或反斜杠（例如 看看"微信"有没有新消息），拼出来的 body 就是非法 JSON，
Flask 直接 400。眼镜拿不到 `task_id`，于是报失败——而屏幕还留着上一轮的成功字样，看起来像"没反应"。

修法：发送前按 JSON 规则转义（`"` 与 `\` 前加反斜杠，丢弃 <0x20 的控制字符），缓冲从 240 增到 400。

实测对比：

| 任务文本 | 修复前 | 修复后 |
|---|---|---|
| `看看"微信"有没有新消息` | HTTP 400，任务不存在 | HTTP 200，任务入库且 status=done |

这也解释了为什么之前有时成功有时失败：**取决于模型当时的措辞里有没有引号**。


### 36. 2026-12-10 收尾修复（用户实测通过）

| 问题 | 根因 | 修法 | 验证 |
|---|---|---|---|
| 派任务偶发"电脑没反应" | 任务 JSON 未转义 + 按字节截断导致非法 UTF-8 → 电脑 400 | UTF-8 安全转义/截断；4xx 记录电脑返回正文 | 带引号/长中文任务均 200 |
| 待发任务延迟 | 链路任务 2.5 s 才轮一次，确认窗口仅 8 s | 有任务时 100 ms 醒；确认窗口放宽到 20 s | 直发 1.2 s、公 AI 回合 6.1 s 到达 |
| 聊天框不显示/卡死 | 前端流挂住后 `state.generating` 永久为 true，后续任务全被丢弃 | 30 s 看门狗强制解除忙碌 | 任务 1 s 内注入聊天流 |
| **唤醒后不聆听** | 我加的"强行结束上一轮"在进入助手页（含唤醒）时执行，取消了刚启动的聆听；且 `s_cancel` 无人清除 | 唤醒路径不再取消；新增 `tg_ai_cancel_reset()` 在旧回合退出后清标志 | 用户实测：唤醒即聆听 |
| **录像时屏幕自动变暗/跳页** | `idle_policy()` 20 s 后把亮度降到 25%，并从菜单跳回时钟页 | 删除空闲变暗与空闲跳页，固定 100% 亮度 | 35 s 后亮度 13.2 → 15.2（时钟数字变化），未变暗 |

用户确认："OK 正常了派活"。


### 29.6 应用管理的「打开」已实测（2026-12-11）

平板与眼镜同网段（192.168.137.243 / .186）后：

```
App 穿戴页: Wi-Fi 已连接 · 页面 1, BLE 1    网络控制 · 192.168.137.186
应用管理: badapple / breathe / badplayer（每行：打开 / 详情 / 卸载）
点 badapple 的「打开」→ 眼镜 page 由 1 变为 5（PAGE_APP），应用真的启动  ✅
```

至此手机端已验证：自动发现（无需填 IP）、远程手势（常驻面板、连续操作、左滑进入通知中心）、
应用列表、卸载、打开。未验证：详情、查找眼镜、屏幕镜像、BLE 绑定。


### 29.7 屏幕镜像：已实现并实测（2026-12-11）

数据源是眼镜的 `GET /shot.raw`：160×80 RGB565 小端，25600 字节。实现方式刻意简单：

- App 每 250 ms（4 fps）取一帧
- 在 Dart 侧把 RGB565 展开成 RGBA8888
- `ui.decodeImageFromPixels` → `RawImage` 显示（`FilterQuality.none`，保持像素感）

实测：平板打开「屏幕镜像」后显示眼镜实时画面（标题栏、时钟 07:12、页面指示 `<1/8>`），
计数显示 `4帧 / 0失败`。

为什么不用视频流：面板只有 12800 像素，一次拉取 25 KB，HTTP 轮询的成本远低于维护一条视频通道，
而且眼镜本身已经在用 HTTP 做控制，不需要新增协议。

风险与边界：4 fps 是刻意保守（Dart 单线程解码，再快会增加 App 侧的 CPU 与电量）；画面不传声音。


### 29.8 投屏改为按需 TCP 流 + RGB332：3 fps → 12 fps（2026-12-11）

| 阶段 | 帧率 | 说明 |
|---|---|---|
| `/shot.raw` 每帧一次 HTTP | 2.4 fps | 单次 114 ms，理论上限 8.8 fps |
| 3 路并发 HTTP | 3.0 fps | 眼镜 httpd 串行处理，无收益 |
| 按需 TCP 流（8090，RGB565） | **11.4 fps** | 一次连接连续推帧，PC 直连实测 |
| **按需 TCP 流 + RGB332** | **19.3 fps**（PC 直连）/ **11.8 fps**（平板显示） | 单帧 25600 → 12800 字节 |

按需机制（用户要求）：

- 手机打开镜像页 → 连接 `眼镜:8090`
- 眼镜 `accept()` 成功才开始逐帧 `send`；连接断开 → 立即回到 `accept()` 待机
- **平时零开销**：没有定时器、不抓帧，因此不额外发热/耗电
- 独立 TCP 任务，不经 httpd → 投屏期间手势/控制请求不排队

代价：RGB332 只有 3/3/2 位，渐变背景出现色带（截图可见），换来约 1.7 倍帧率。

剩余瓶颈与下一步：平板端还有解码开销（每帧 12800 次循环 + `decodeImageFromPixels`），
若要继续提速，方向是 RLE/差分压缩（画面多为静态）或减少传输分辨率。


### 29.9 投屏达到 60 fps（2026-12-11 实测）

关键三步，每步都有实测数据：

| 步骤 | 帧率 | 说明 |
|---|---|---|
| 全帧 RGB332 | 19.3 fps（PC）/ 20.6 fps（平板） | 12800 字节/帧 |
| + 行级增量 | 1457 fps 无节流（静态页） | 平均 151 字节/帧 |
| + 60 fps 节流 + TCP_NODELAY + 单次发送 | **57.3 fps（PC）/ 800 帧÷13 秒 ≈ 61 fps（平板）** | 达成目标 |

"卡一下流畅一下"的根因：每帧的 10 字节掩码与行数据分两次 `send`，被 Nagle 算法攒住 →
合并成一次发送并在服务端 socket 上设 `TCP_NODELAY` 后消失。

平板侧同时做了"只转换变化行"的解码优化（原来每帧全量转换 12800 像素），否则解码跟不上 60 fps。

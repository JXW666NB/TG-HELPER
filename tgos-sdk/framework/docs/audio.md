# 音频子系统

## 结构

```
应用（坏苹果播放器）      助手（TTS）      提示音
      │                      │              │
      │ out_open/write/drain │ play_rate    │ chime
      └──────────────┬───────┴──────────────┘
                     ▼
        tg_audio_out（唯一拥有输出通道的任务）
        · 每条流有自己的环形缓冲（PSRAM，8192 帧）
        · 挑优先级最高的有待播数据的流
        · 采样率变化时在自己的锁内一次性重配 codec
        · 音量与限幅只在这一处生效
                     ▼
              ES8311 codec + I2S TX
                     ▲
        audio hub（唯一读取 I2S RX 的任务）
        · 每 32 ms 读一个块，写进两个订阅者环形缓冲
        · 唤醒引擎和录音机从环里读，不碰驱动
                     ▲
              麦克风 / I2S RX
```

## 三条规则

1. **一条通道一个读者/写者**。两个任务同时读 I2S 会让这块板复位（实测）。
2. **谁想出声都找 `tg_audio_out`**，不直接写 codec。优先级：警告 30 > 语音 20 > 应用 10 > 提示音 5。
3. **状态要能看见**。`tg_devmgr` 记录设备持有者，`tg_ao` 打印流的开启/关闭与写入量。

## 走过的弯路（都留在代码注释里）

| 现象 | 真因 |
|---|---|
| 日志每 32 ms 刷 `i2s_channel_enable: already enabled` | `i2s_bringup()` 的 `return true;` 在 `audio_hub_start()` 之前，中枢从未启动，采集退回直读并反复 enable |
| 唤醒模型重建后采集彻底失效 | `tg_audio_release()` 把中枢 task 停掉了，而 `tg_sr_restart()` 每次都调它 |
| 开了音频就整机复位 | `play()` 每次调用开/关一条流（播放器每秒 48 次），环形缓冲反复分配释放 |
| 播放器画面 5 倍速 | 帧循环没有按墙钟对齐，音频写入是非阻塞排队，带不动画面 |

## 播放器写法（`tools/badplayer/app.py`）

```python
h = tg_audio.out_open(16000, 'badplayer')     # 整段播放只开一次
for i in range(frames):
    ...out_write(h, 一帧的 PCM)                # 队列上限 250 ms
    blit + flush
    sleep 到 t0 + (i+1)*83 ms                  # 画面由时钟驱动，不由队列驱动
tg_audio.out_drain(h); tg_audio.out_close(h)
```

实测：12 帧 928–997 ms（≈12.2 fps），连续播放 30 秒无复位，音画同步。

## 台灯 L2：在线音乐 + TTS 混音（`tg_l2_audio.c` / `tg_l2_music.c`，L2-0.4.0）

台灯没有用上面的 `tg_audio_out`（那是眼镜/P4 的 codec 架构），它只有一路 I2S TX（MAX98357A）：
`tg_l2_audio.c` 里有一个 `audio_mix` 任务，独占 I2S TX，把两路 32 kHz 单声道 PCM 相加：

- **voice**：TTS / boot tone / 提示音，入口仍是 `tg_audio_play_pcm()`（写 voice 环并阻塞到播完，兼容旧调用）；
- **music**：`tg_l2_music.c` 搜索 NetEase→CDN MP3→minimp3 解码→重采样 32k→`tg_audio_music_write()` 写 music 环；
- 有 voice 时音乐自动 duck（0.55→0.22，结束后保持 250 ms 回差），两路相加限幅；
- ASR 期间 `tg_l2_music_asr_begin/end()` 让 music 环暂停消费（不丢进度）；用户暂停同理；
- 音乐在独立任务里播放（后台播放）；主页显示音乐条，编码器按钮**快速双击**暂停/继续（L2 无触摸屏）。

参考实现：`ports/esp32/usermod/tg_board/tg_l2_music.c`、`tg_l2_audio.c`（L2 构建）、`minimp3.h`（CC0）。
注意：nano printf 不支持 `%lld`（会崩溃），日志/格式化统一用 `%lu/%ld`。

### 多源聚合搜索（L2-0.5.0）

`tg_l2_music.c` 现按 `song_t.source` 支持多个公开音源，一次搜歌 `gather()` 聚合后本地排序、逐条试播：

| source | 搜索 | 取流 | 说明 |
|---|---|---|---|
| `netease` | `music.163.com/api/search/get/web`（POST） | `outer/url` 302 → CDN | 原有；VIP 404 自动跳过 |
| `kuwo` | `search.kuwo.cn/r.s`（单引号 PHP 数组文本，chunked，轻量解析） | `antiserver.kuwo.cn/anti.s` → `http://kw-*.kuwo.cn` | 公开无登录；原唱资源较多 |
| `kugou` | `mobilecdn.kugou.com/api/v3/search/song`（chunked，大响应用轻量 JSON 字段扫描） | `m.kugou.com/app/i/getSongInfo.php` → `sharefs.kugou.com` | 仅免费歌可播；VIP 返回“需要付费” |

- 排名 `score_song()`：标题/歌手命中、源偏好；对 `伴奏/KTV/DJ/翻唱/网友改编/串烧/演唱会` 降权，过滤 <45s 片段；存在标题命中时丢弃“同歌手其他歌”。
- 官方接口现状：网易云开放平台在线播放接入需版权/商务授权；QQ 音乐开发者平台 TME Connect 面向合作方、无个人公开 OpenAPI（公开 vkey 需登录）；汽水音乐无公开开放 API（非官方接口需 Cookie/签名，PC `/luna/*` 已变动）。因此当前只用公开接口；官方凭据到位后可沿用 `song_t.source + resolve_open()` 扩展。

### 播放模式与会话队列（L2-0.6.0）

- 一次 `music_play` 的搜索结果成为播放队列；`music_task` 常驻播放会话，直到手动停止/全不可播/顺序播放播完。
- 模式：`single` 单曲循环（默认）、`list` 列表循环、`order` 顺序播放；`/music` 显示 `mode`；AI 用 `music_mode` 切换，`music_control(next/prev)` 切歌。
- 列表 = 本次搜索的候选（含不同版本/翻唱）；不是推荐歌单。
- TTS 合成任务栈：24 KB → 10 KB（实测仅用 ~3.4 KB；24 KB 时内部堆碎片会让任务创建失败导致 TTS 静音）；播放中多轮 AI 对话已验证 TTS 正常。
- 提醒：`aiask` 连续快速调用会重叠（无 busy 队列）；语音交互等 TTS 说完再发即可。

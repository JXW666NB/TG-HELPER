# 存储卡布局

卡上只有一个规范，类安卓，所有模块都按它读写；**根目录不写任何文件**。

```
/sd/
  Apps/<id>/            已安装应用：app.json、app.py、res/
  AppData/<id>/         应用私有数据（升级不覆盖）
  System/               配置、凭据、日志、固件镜像
    config.json         语言、音量等
    wifi.json           已保存的网络
    _junk/              历史遗留文件归档（可手工删除）
  Media/                用户媒体
    badapple.frames     坏苹果动画（u32 帧数, u32 宽, u32 高, u8 fps, 3 保留字节, 1bpp 帧）
    badapple.wav        坏苹果音轨（16 kHz 单声道 16 位）
    Photos/             相机照片
    Recordings/         录音机视频
  Incoming/             待安装的 .tgp 包
```

## 为什么根目录干净很重要

早期各功能各自往根目录写：录音机写 `clip.avi`、抓屏写 `shot.raw`、测试写 `*.ts`，
一周下来根目录就成垃圾场。现在：

- 所有路径集中在 `usermod/tg_paths.h`，改布局只改一处
- `tg_storage_migrate_layout()` 在每次挂载后运行：把旧目录改名到新布局，把根目录里
  来历不明的文件移入 `System/_junk`（**不删除**，用户的东西不能被"整理"掉）

## 安装

- 所有安装都先落卡：`POST /upload`（如 32 KB 分片）、`POST /fetch`（从电脑拉取）
  写入 `Incoming/`，再由 `POST /install?incoming=1` 或 `?file=` 安装
- 安装到 `Apps/.stage-<id>`，校验整包与每条 CRC，成功后原子换入 `Apps/<id>`
- 首次拿到 `AppData/<id>/`

## 已知硬件限制

该板在**持续写卡数 MB** 时电源塌陷（串口 `rst:0x1 POWERON`）。实测：4 KB 单次写入正常，
64 KB × 4 片即复位。因此大媒体（数 MB）用读卡器拷贝，网络只用于安装小型安装包。

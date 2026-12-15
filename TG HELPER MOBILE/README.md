# TG HELPER MOBILE

Android companion app for **TG HELPER** and **TG GLASS ULTRA** (Flutter).

## What it does

| Feature | Description |
|---|---|
| 屏幕镜像 | 眼镜屏幕实时镜像（整帧 UDP，实测约 60 fps），横屏全屏 + 触摸/手势控制，竖屏镜像 + 触摸板 |
| 远程手势 | 通过按钮发送 左滑 / 右滑 / 上滑 / 下滑 / 靠近(确认) / 主页 / 菜单 / 通知 |
| 眼镜相机 | 远程打开眼镜相机，实时预览（JPEG over UDP），拍照、录像 |
| 录音录像 | 录像时同步接收眼镜麦克风音频，手机端用 MediaCodec 编码 H.264 + AAC 为真 MP4，自动写入系统相册 |
| 自动发现 | UDP 广播发现眼镜，失败时自动全网段扫描，无需固定 IP |

## Build

```bash
flutter pub get
flutter build apk --debug        # 或 --release
```

Android 原生部分（`android/.../TgMainActivity.kt`）负责：
- `tg.mp4` 通道：把 MJPEG + PCM 转成 H.264+AAC 的 MP4
- 把成品登记到系统 MediaStore（相册可见）

## 协议

| 端口 | 方向 | 用途 |
|---|---|---|
| 80 | 手机→眼镜 | HTTP 控制 `/ctl?gesture=`, `/ctl?page=`, `/ctl?aiask=` |
| 8091 | 眼镜→手机 | 屏幕镜像，`[0x03][seq][chunk]` 1280 字节分片 |
| 8092 | 眼镜→手机 | 相机画面，`[0x04][seq][idx][last][JPEG]` |
| 8093 | 眼镜→手机 | 麦克风 PCM16 16 kHz，`[0x05][seq][640B]` |

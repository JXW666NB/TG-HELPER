# 构建与刷机（TGOS / ESP32-P4）

## 构建

```powershell
$env:IDF_PATH = "D:\esp\esp-idf-5.5.6"
$env:IDF_TOOLS_PATH = "D:\esp\espressif"
$env:IDF_PYTHON_ENV_PATH = "D:\esp\espressif\python_env\idf5.5_py3.12_env"
$env:ESP_IDF_VERSION = "5.5"
$env:IDF_VER = "v5.5.6"
$env:ESP_ROM_ELF_DIR = "D:\esp\espressif\tools\esp-rom-elfs\20260528\"
$env:MICROPY_MPYCROSS = "D:\esp\micropython\mpy-cross\build\mpy-cross.exe"
$env:PYTHONUTF8 = "1"; $env:PYTHONIOENCODING = "utf-8"

$pyidf = "D:\esp\espressif\python_env\idf5.5_py3.12_env\Scripts\python.exe"
& $pyidf "$env:IDF_PATH\tools\idf.py" -C "D:\esp\micropython\ports\esp32" `
    -B "D:\esp\micropython\build-tgos-556" `
    -D MICROPY_BOARD=TGOS_P4 -D MICROPY_BOARD_VARIANT=C5_WIFI `
    -D USER_C_MODULES="D:/esp/micropython/ports/esp32/usermod" build
```

## 刷机

```powershell
& $pyidf -m esptool --chip esp32p4 -p COM8 -b 460800 `
    --before default_reset --after hard_reset write_flash `
    --flash_mode dio --flash_size 32MB --flash_freq 80m `
    0x20000 "D:\esp\micropython\build-tgos-556\micropython.bin"
```

## 两条必须遵守的规矩

1. **不要把 esptool 的输出接进 `Select-Object -First N`。**
   管道满足 N 行后会关闭，esptool 收到写入错误就退出，镜像只写了一半。表现是设备黑屏，
   串口里能看到：

   ```
   E esp_image: invalid segment length 0xffffffff
   E boot: OTA app partition slot 0 is not bootable
   ```

   正确做法：`*>` 重定向到日志文件，等进程结束再读文件，并确认出现
   `Hash of data verified`。

2. **串口探针会复位设备。** 打开 `COM8` 时驱动会拉 DTR/RTS，板子于是重启一次。
   看到 `rst:0x1 (POWERON)` 先怀疑自己的探针，再怀疑固件。要读日志就一次读完，
   不要反复开合串口；只想看状态就走 `/ctl`（HTTP），别碰串口。

## 启动日志里该看到的顺序

```
tg_storage: app scan: N app(s) on the card
tg_shell:   apps published: M (menu total K)
tg_net / H_API: esp_wifi_remote_connect      ← 联网开始
... got ip ...                                ← 联网成功
```

如果日志停在 `app scan` 之后就没了，那是 WiFi 没连上，不是系统崩了。

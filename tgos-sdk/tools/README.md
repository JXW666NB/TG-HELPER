# tools/ — 拉取、覆盖、构建、刷机脚本

| 脚本 | 作用 |
|---|---|
| `setup.ps1` | 准备 MicroPython 源码树（克隆基线提交或复用已有树）、应用 `framework/` 覆盖层、初始化必要子模块 |
| `apply-overlay.ps1` | 只做覆盖：按 `framework/MANIFEST.txt` 复制/新增文件；已有不同文件备份为 `*.pre-tgos.bak` |
| `build.ps1` | 自动探测 ESP-IDF 环境并构建/烧录（`-Board`、`-Variant`、`-Flash -Port`、`-DryRun`、`-Clean`、`-Menuconfig`） |
| `verify-framework.ps1` | 校验 `framework/` 与 `CHECKSUMS.sha256` 一致 |
| `prebuilt/mpy-cross.exe` | 与基线 MicroPython 匹配的预编译 mpy-cross（Windows x64） |

示例见 `tgos-sdk/README.md` 与 `tgos-sdk/docs/BUILD.md`。

> 脚本都是幂等/非破坏的：覆盖前会备份已存在的原文件，不删除源码树中的其它文件；`-Clean` 只清理构建目录并做路径安全检查。

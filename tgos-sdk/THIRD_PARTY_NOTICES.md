# 第三方组件声明（THIRD_PARTY_NOTICES）

TGOS SDK 自研部分以 MIT 许可发布（见 `LICENSE`）。本包不包含 ESP-IDF 与 MicroPython 完整源码，二者由使用者按各自许可获取；`framework/` 覆盖层包含或修改的文件涉及的第三方组件如下（以各组件自带 LICENSE / 文件头为准）：

| 组件 | 来源 | 许可 |
|---|---|---|
| MicroPython | https://github.com/micropython/micropython（基线提交 `cbe3d6ae2c8c90a0860d271d1f2eb5a8caf2e958`） | MIT |
| ESP-IDF | https://github.com/espressif/esp-idf（v5.5.6） | Apache-2.0 |
| esp_codec_dev | Espressif（`ports/esp32/components/esp_codec_dev`，含 zl38063 等第三方文件） | Apache-2.0；zl38063 等保留其原始许可（见该目录 LICENSE/Readme） |
| esp-sr / esp-video / esp_muxer / cjson / esp_hosted 等 | Espressif Component Registry（`main/idf_component.yml` 声明，首次构建拉取） | 以各自组件 LICENSE 为准 |
| mpy-cross（预编译） | MicroPython 构建产物 | MIT |
| `tools/` 下演示应用/工具 | TGOS 自研或衍生自 MicroPython 工具 | MIT（衍生部分保留 MicroPython MIT） |

`framework/devices` 中出现的证书链（`tg_ai_ca.h`）为公开 CA 证书（api.deepseek.com 链），用于 TLS 校验。
如再分发本包，请保留本声明与 `framework/` 内各第三方 LICENSE 文件。

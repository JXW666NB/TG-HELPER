# TGOS_P4 MicroPython build script
# 用法: .\tgos_build.ps1 [-Flash]
param([switch]$Flash, [string]$Port = "COM8")

$idf = "D:\esp\esp-idf-5.5.6"
$env:IDF_PATH            = $idf
$env:IDF_TOOLS_PATH      = "D:\esp\espressif"
$env:IDF_PYTHON_ENV_PATH = "D:\esp\espressif\python_env\idf5.5_py3.12_env"
$env:ESP_IDF_VERSION     = "5.5"        # 必须是主.次，组件用它拼 Kconfig 文件名
$env:IDF_VER             = "v5.5.6"
$env:ESP_ROM_ELF_DIR     = "D:\esp\espressif\tools\esp-rom-elfs\20260528\"
$env:MICROPY_MPYCROSS    = "D:\esp\micropython\mpy-cross\build\mpy-cross.exe"
$env:IDF_CCACHE_ENABLE   = "1"
$env:CL                  = "/utf-8"     # MSVC 代码页，mpy-cross 需要

$env:PATH = (@(
  "D:\esp\espressif\tools\riscv32-esp-elf\esp-14.2.0_20260121\riscv32-esp-elf\bin",
  "D:\esp\espressif\tools\cmake\3.30.2\bin",
  "D:\esp\espressif\tools\ninja\1.12.1",
  "D:\esp\espressif\tools\idf-exe\1.0.3",
  "D:\esp\espressif\tools\ccache\4.12.1\ccache-4.12.1-windows-x86_64",
  "D:\esp\espressif\python_env\idf5.5_py3.12_env\Scripts",
  "$idf\tools"
) -join ";") + ";" + $env:PATH

$py     = "D:\esp\espressif\python_env\idf5.5_py3.12_env\Scripts\python.exe"
$port32 = "D:\esp\micropython\ports\esp32"
$build  = "D:\esp\micropython\build-tgos-556"

# 注意: -D 参数必须每次带，否则 idf.py 会用默认板重新配置
& $py "$idf\tools\idf.py" -C $port32 -B $build `
    -D MICROPY_BOARD=TGOS_P4 -D MICROPY_BOARD_VARIANT=C5_WIFI build
if ($LASTEXITCODE -ne 0) { Write-Error "build failed"; exit 1 }

if ($Flash) {
    & $py -m esptool --chip esp32p4 -p $Port -b 460800 `
        --before default_reset --after hard_reset write_flash `
        --flash_mode dio --flash_size 16MB --flash_freq 80m `
        0x2000 "$build\bootloader\bootloader.bin" `
        0x8000 "$build\partition_table\partition-table.bin" `
        0x10000 "$build\micropython.bin"
}

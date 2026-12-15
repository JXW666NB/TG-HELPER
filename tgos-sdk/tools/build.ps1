#requires -Version 5.1
<#
.SYNOPSIS
  构建 / 烧录 TGOS 固件（ESP32-P4 眼镜、ESP32-S3 台灯或自定义板）。
.DESCRIPTION
  自动探测 ESP-IDF 工具链/环境并调用 idf.py；每次都会带 -D MICROPY_BOARD / -D USER_C_MODULES。
  只做构建/刷机，不修改源码。首次构建会联网拉取 managed_components。
.EXAMPLE
  .\build.ps1 -Board TGOS_P4 -Variant C5_WIFI -MpyPath D:\esp\micropython -IdfPath D:\esp\esp-idf-5.5.6
  .\build.ps1 -Board TGOS_P4 -Variant C5_WIFI -MpyPath D:\esp\micropython -IdfPath D:\esp\esp-idf-5.5.6 -Flash -Port COM8
  .\build.ps1 -Board TGOS_S3_L2 -MpyPath D:\esp\micropython -IdfPath D:\esp\esp-idf-5.5.6
#>
param(
    [string]$Board = 'TGOS_P4',
    [string]$Variant = '',
    [string]$MpyPath = '',
    [string]$IdfPath = '',
    [string]$ToolsPath = '',
    [string]$BuildDir = '',
    [string]$MpyCross = '',
    [switch]$Flash,
    [string]$Port = 'COM8',
    [switch]$Clean,
    [switch]$Menuconfig,
    [switch]$DryRun,
    [int]$Jobs = 2
)
$ErrorActionPreference = 'Stop'
$sdkRoot = Split-Path -Parent $PSScriptRoot

# ---------- 路径解析 ----------
if (-not $ToolsPath) {
    if ($env:IDF_TOOLS_PATH) { $ToolsPath = $env:IDF_TOOLS_PATH } else { $ToolsPath = 'D:\esp\espressif' }
}
if (-not $IdfPath) {
    if ($env:IDF_PATH) { $IdfPath = $env:IDF_PATH } elseif (Test-Path -LiteralPath 'D:\esp\esp-idf-5.5.6') { $IdfPath = 'D:\esp\esp-idf-5.5.6' }
}
if (-not $MpyPath) {
    if ($env:TGOS_MPY_PATH) { $MpyPath = $env:TGOS_MPY_PATH }
    elseif (Test-Path -LiteralPath (Join-Path $sdkRoot '.work\micropython\ports\esp32\Makefile')) { $MpyPath = Join-Path $sdkRoot '.work\micropython' }
    elseif (Test-Path -LiteralPath 'D:\esp\micropython\ports\esp32\Makefile') { $MpyPath = 'D:\esp\micropython' }
}
if (-not $IdfPath -or -not (Test-Path -LiteralPath (Join-Path $IdfPath 'tools\idf.py'))) {
    throw "未找到 ESP-IDF（需要 tools\idf.py）：'$IdfPath'。请用 -IdfPath 指定 ESP-IDF v5.5.6。"
}
if (-not $MpyPath -or -not (Test-Path -LiteralPath (Join-Path $MpyPath 'ports\esp32\Makefile'))) {
    throw "未找到 MicroPython 源码树：'$MpyPath'。请先运行 setup.ps1 或用 -MpyPath 指定。"
}
$MpyPath = (Resolve-Path -LiteralPath $MpyPath).Path
$IdfPath = (Resolve-Path -LiteralPath $IdfPath).Path
$boardDir = Join-Path $MpyPath "ports\esp32\boards\$Board"
if (-not (Test-Path -LiteralPath $boardDir)) {
    $avail = (Get-ChildItem -LiteralPath (Join-Path $MpyPath 'ports\esp32\boards') -Directory | ForEach-Object { $_.Name }) -join ', '
    throw "板级目录不存在: $boardDir（可用板: $avail）"
}
if ($Board -eq 'TGOS_P4' -and -not $Variant) { $Variant = 'C5_WIFI' }
if ($Variant -eq 'none') { $Variant = '' }
if (-not $BuildDir) { $BuildDir = Join-Path $MpyPath "build-$Board" }
if ($Clean -and -not (Test-Path -LiteralPath $BuildDir)) { Write-Host "构建目录不存在（无需清理）: $BuildDir" }

# ---------- 工具链/环境探测 ----------
if (-not (Test-Path -LiteralPath $ToolsPath)) { throw "IDF 工具目录不存在: $ToolsPath（用 -ToolsPath 指定，通常为 IDF_TOOLS_PATH）" }
$toolsSub = Join-Path $ToolsPath 'tools'
$pathAdd = New-Object System.Collections.Generic.List[string]
function Add-FirstDir([string]$base, [string]$tail, [string[]]$prefer = @()) {
    # 先按实测通过的版本（Prefer）找，找不到再回落到已安装的最新版本。
    $cands = New-Object System.Collections.Generic.List[string]
    foreach ($name in $prefer) {
        $d = Join-Path $base $name
        if (Test-Path -LiteralPath $d) { $cands.Add($d) }
    }
    $rest = Get-ChildItem -Path $base -Directory -ErrorAction SilentlyContinue | Sort-Object Name -Descending | ForEach-Object { $_.FullName }
    foreach ($d in $rest) { if (-not $cands.Contains($d)) { $cands.Add($d) } }
    foreach ($d in $cands) {
        $p = if ($tail) { Join-Path $d $tail } else { $d }
        if (Test-Path -LiteralPath $p) { $script:pathAdd.Add($p); return $p }
    }
    return $null
}
# 实测通过（ESP-IDF v5.5.6 / Windows）：riscv32 & xtensa 14.2.0_20260121、cmake 3.30.2、esp-rom-elfs 20260528、python idf5.5_py3.12_env
$riscv = Add-FirstDir (Join-Path $toolsSub 'riscv32-esp-elf') 'riscv32-esp-elf\bin' @('esp-14.2.0_20260121')
$xtensa = Add-FirstDir (Join-Path $toolsSub 'xtensa-esp-elf') 'xtensa-esp-elf\bin' @('esp-14.2.0_20260121')
Add-FirstDir (Join-Path $toolsSub 'cmake') 'bin' @('3.30.2') | Out-Null
Add-FirstDir (Join-Path $toolsSub 'ninja') '' @('1.12.1') | Out-Null
Add-FirstDir (Join-Path $toolsSub 'idf-exe') '' @('1.0.3') | Out-Null
Add-FirstDir (Join-Path $toolsSub 'ccache') '' @('4.12.1') | Out-Null
$romDir = Add-FirstDir (Join-Path $toolsSub 'esp-rom-elfs') '' @('20260528')

$pyExe = ''
if ($env:IDF_PYTHON_ENV_PATH -and (Test-Path -LiteralPath (Join-Path $env:IDF_PYTHON_ENV_PATH 'Scripts\python.exe'))) {
    $pyEnv = $env:IDF_PYTHON_ENV_PATH
} else {
    $prefEnv = Join-Path $ToolsPath 'python_env\idf5.5_py3.12_env'
    if (Test-Path -LiteralPath $prefEnv) {
        $pyEnv = $prefEnv
    } else {
        $pe = Get-ChildItem -Path (Join-Path $ToolsPath 'python_env\idf5.5*') -Directory -ErrorAction SilentlyContinue | Sort-Object Name -Descending | Select-Object -First 1
        if ($pe) { $pyEnv = $pe.FullName } else { $pyEnv = '' }
    }
}
if ($pyEnv) {
    $pyExe = Join-Path $pyEnv 'Scripts\python.exe'
    if (-not (Test-Path -LiteralPath $pyExe)) {
        $pyExe = (Get-ChildItem -Path (Join-Path $ToolsPath 'python_env\*\Scripts\python.exe') -ErrorAction SilentlyContinue | Select-Object -First 1).FullName
    }
    if ($pyExe -and (Test-Path -LiteralPath (Split-Path -Parent $pyExe))) { $pathAdd.Add((Split-Path -Parent $pyExe)) }
}
if (-not $pyExe -or -not (Test-Path -LiteralPath $pyExe)) { throw "未找到 ESP-IDF Python 环境（IDF_TOOLS_PATH=$ToolsPath）。请先运行 ESP-IDF 的 install.ps1。" }
$pathAdd.Add((Join-Path $IdfPath 'tools'))
if (-not $romDir) { $romDir = Join-Path $ToolsPath 'tools\esp-rom-elfs\20260528' }

if (-not $MpyCross) {
    $pre = Join-Path $PSScriptRoot 'prebuilt\mpy-cross.exe'
    $built = Join-Path $MpyPath 'mpy-cross\build\mpy-cross.exe'
    if (Test-Path -LiteralPath $pre) { $MpyCross = $pre }
    elseif (Test-Path -LiteralPath $built) { $MpyCross = $built }
    else { throw '未找到 mpy-cross.exe：用 -MpyCross 指定，或在源码树中构建 mpy-cross。' }
}
if (-not (Test-Path -LiteralPath $MpyCross)) { throw "mpy-cross 不存在: $MpyCross" }

$env:IDF_PATH = $IdfPath
$env:IDF_TOOLS_PATH = $ToolsPath
if ($pyEnv) { $env:IDF_PYTHON_ENV_PATH = $pyEnv }
$env:ESP_IDF_VERSION = '5.5'
$env:IDF_VER = 'v5.5.6'
if ($romDir -and (Test-Path -LiteralPath $romDir)) {
    $env:ESP_ROM_ELF_DIR = (Resolve-Path -LiteralPath $romDir).Path.TrimEnd('\') + '\'
}
$env:MICROPY_MPYCROSS = $MpyCross
$env:CL = '/utf-8'
$env:PYTHONUTF8 = '1'
$env:IDF_COMPONENT_MANAGER = '1'
$env:IDF_CCACHE_ENABLE = '0'
$env:NINJAFLAGS = "-j $Jobs"
if (-not $env:TMP) { $env:TMP = Join-Path $sdkRoot '.tmp' }
if (-not $env:TEMP) { $env:TEMP = $env:TMP }
foreach ($d in @($env:TMP, $env:TEMP)) { if ($d -and -not (Test-Path -LiteralPath $d)) { New-Item -ItemType Directory -Force -Path $d | Out-Null } }
$env:PATH = (($pathAdd | Select-Object -Unique) -join ';') + ';' + $env:PATH

$usermod = ($MpyPath -replace '\\', '/') + '/ports/esp32/usermod'
$baseArgs = @('-C', (Join-Path $MpyPath 'ports\esp32'), '-B', $BuildDir, '-D', "MICROPY_BOARD=$Board")
if ($Variant) { $baseArgs += @('-D', "MICROPY_BOARD_VARIANT=$Variant") }
$baseArgs += @('-D', "USER_C_MODULES=$usermod")

if ($DryRun) {
    Write-Host '== DryRun =='
    Write-Host "IDF_PATH=$env:IDF_PATH"; Write-Host "IDF_TOOLS_PATH=$env:IDF_TOOLS_PATH"; Write-Host "IDF_PYTHON_ENV_PATH=$pyEnv"
    Write-Host "ESP_ROM_ELF_DIR=$env:ESP_ROM_ELF_DIR"; Write-Host "MICROPY_MPYCROSS=$env:MICROPY_MPYCROSS"
    Write-Host "PATH+="; $pathAdd | Select-Object -Unique | ForEach-Object { Write-Host "  $_" }
    Write-Host "CMD: `"$pyExe`" `"$(Join-Path $IdfPath 'tools\idf.py')`" $($baseArgs -join ' ') build"
    if ($Flash) { Write-Host "FLASH: ... -p $Port flash" }
    exit 0
}

if ($Clean) {
    $full = [System.IO.Path]::GetFullPath($BuildDir)
    if ($full.Length -lt 8 -or $full -eq $MpyPath -or (Split-Path -Parent $full) -eq $full) { throw "拒绝清理异常路径: $full" }
    Write-Host "清理构建目录: $full"
    Remove-Item -LiteralPath $full -Recurse -Force
}

$idfPy = Join-Path $IdfPath 'tools\idf.py'
$common = @("-C", (Join-Path $MpyPath 'ports\esp32'), '-B', $BuildDir)
$defs = @('-D', "MICROPY_BOARD=$Board")
if ($Variant) { $defs += @('-D', "MICROPY_BOARD_VARIANT=$Variant") }
$defs += @('-D', "USER_C_MODULES=$usermod")

function Invoke-Idf([string[]]$extra) {
    $all = $common + $defs + $extra
    Write-Host ">> `"$pyExe`" `"$idfPy`" $($all -join ' ')"
    # idf.py/CMake 会把提示写到 stderr；PowerShell 5.1 在 ErrorActionPreference=Stop 时会把 stderr 当终止错误。
    # 调用外部进程时临时放松，仅按退出码判断成败。
    $oldEap = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    & $pyExe $idfPy @all
    $code = $LASTEXITCODE
    $ErrorActionPreference = $oldEap
    if ($code -ne 0) { throw "idf.py 失败（退出码 $code）" }
}

if ($Menuconfig) { Invoke-Idf @('menuconfig') }
Invoke-Idf @('build')
Write-Host "构建成功: $BuildDir"
if ($Flash) {
    if (-not $Port) { throw '刷机需要 -Port COMx' }
    Invoke-Idf @('-p', $Port, 'flash')
    Write-Host "刷机完成: $Port"
}

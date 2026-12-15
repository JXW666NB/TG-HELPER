#requires -Version 5.1
<#
.SYNOPSIS
  准备 TGOS 开发源码树：MicroPython 基线 + framework 覆盖层 + 必要子模块。
.DESCRIPTION
  方式 A（-MpyPath）：复用已有 MicroPython 树，只应用覆盖层（不改 ESP-IDF）。
  方式 B（默认）：在 -WorkDir 下克隆 MicroPython 基线提交，应用覆盖层并初始化子模块。
  ESP-IDF 不自动下载（体积大/需装工具链）；请用 -IdfPath 指向本机 ESP-IDF v5.5.6。
.EXAMPLE
  .\setup.ps1 -MpyPath D:\esp\micropython -IdfPath D:\esp\esp-idf-5.5.6
  .\setup.ps1 -WorkDir D:\tgos-work -IdfPath D:\esp\esp-idf-5.5.6
#>
param(
    [string]$WorkDir = '',
    [string]$MpyPath = '',
    [string]$IdfPath = '',
    [string]$BaseCommit = 'cbe3d6ae2c8c90a0860d271d1f2eb5a8caf2e958',
    [switch]$Force,
    [switch]$SkipSubmodules
)
$ErrorActionPreference = 'Stop'
$sdkRoot = Split-Path -Parent $PSScriptRoot
$ver = (Get-Content -LiteralPath (Join-Path $sdkRoot 'VERSION') -Raw).Trim()
Write-Host "== TGOS SDK $ver =="
if (-not (Get-Command git -ErrorAction SilentlyContinue)) { throw '未找到 git，请先安装 Git 并加入 PATH' }

if (-not $IdfPath) {
    if ($env:IDF_PATH) { $IdfPath = $env:IDF_PATH }
    elseif (Test-Path -LiteralPath 'D:\esp\esp-idf-5.5.6') { $IdfPath = 'D:\esp\esp-idf-5.5.6' }
}
if ($IdfPath -and (Test-Path -LiteralPath $IdfPath)) {
    Write-Host "ESP-IDF: $IdfPath"
} else {
    Write-Warning '未找到 ESP-IDF（v5.5.6）。请安装后通过 -IdfPath 或 IDF_PATH 指定；本脚本只准备 MicroPython 源码。'
}

# ---------- 1) MicroPython 源码 ----------
if ($MpyPath) {
    if (-not (Test-Path -LiteralPath $MpyPath)) { throw "MpyPath 不存在: $MpyPath" }
    $mpy = (Resolve-Path -LiteralPath $MpyPath).Path
    Write-Host "复用已有 MicroPython 树: $mpy"
} else {
    if (-not $WorkDir) { $WorkDir = Join-Path $sdkRoot '.work' }
    New-Item -ItemType Directory -Force -Path $WorkDir | Out-Null
    $mpy = Join-Path $WorkDir 'micropython'
    if (Test-Path -LiteralPath (Join-Path $mpy 'ports\esp32\Makefile')) {
        Write-Host "复用已有 MicroPython 树: $mpy"
    } else {
        $url = 'https://github.com/micropython/micropython.git'
        Write-Host "克隆 MicroPython 基线 $BaseCommit ..."
        if (Test-Path -LiteralPath $mpy) { Remove-Item -LiteralPath $mpy -Recurse -Force }
        New-Item -ItemType Directory -Force -Path $mpy | Out-Null
        # 外部命令的 stderr 在 PowerShell 5.1 的 ErrorActionPreference=Stop 下会被当成终止错误，
        # 所以调用 git 时临时放松错误处理，只按退出码判断。
        $oldEap = $ErrorActionPreference
        $ErrorActionPreference = 'Continue'
        & git -C $mpy init 2>&1 | Out-Null
        & git -C $mpy remote add origin $url 2>&1 | Out-Null
        & git -C $mpy fetch --depth 1 origin $BaseCommit 2>&1 | Out-Null
        $fetchCode = $LASTEXITCODE
        if ($fetchCode -eq 0) {
            & git -C $mpy checkout -q FETCH_HEAD 2>&1 | Out-Null
            $coCode = $LASTEXITCODE
        } else {
            Write-Warning '按提交浅拉取失败，改为完整克隆（较慢）...'
            Remove-Item -LiteralPath $mpy -Recurse -Force
            & git clone $url $mpy 2>&1 | Out-Null
            $cloneCode = $LASTEXITCODE
            if ($cloneCode -ne 0) { $ErrorActionPreference = $oldEap; throw '克隆 MicroPython 失败，请检查网络或手动准备源码树后用 -MpyPath 指定' }
            & git -C $mpy checkout -q $BaseCommit 2>&1 | Out-Null
            $coCode = $LASTEXITCODE
        }
        $ErrorActionPreference = $oldEap
        if ($coCode -ne 0) { throw "切到基线提交 $BaseCommit 失败" }
    }
    $MpyPath = $mpy
}

# ---------- 2) 应用覆盖层 ----------
& (Join-Path $PSScriptRoot 'apply-overlay.ps1') -MpyPath $mpy -Force:$Force
if ($LASTEXITCODE -ne 0) { throw 'apply-overlay 失败' }

# ---------- 3) 子模块 ----------
if (-not $SkipSubmodules) {
    foreach ($sub in @('lib/berkeley-db-1.xx', 'lib/micropython-lib')) {
        # 注意：克隆后子模块目录可能已存在但为空；用 `git submodule status` 的前缀判断：
        # '-' = 未初始化，' '+' = 已初始化。不能只看目录是否存在。
        $oldEap2 = $ErrorActionPreference
        $ErrorActionPreference = 'Continue'
        $st = (& git -C $mpy submodule status -- $sub 2>&1 | Out-String).Trim()
        $ErrorActionPreference = $oldEap2
        $needInit = ($st.Length -eq 0 -or $st.StartsWith('-'))
        if ($needInit) {
            Write-Host "初始化子模块 $sub ..."
            $oldEap3 = $ErrorActionPreference
            $ErrorActionPreference = 'Continue'
            & git -C $mpy submodule update --init --depth 1 $sub 2>&1 | Out-Null
            $subCode = $LASTEXITCODE
            $ErrorActionPreference = $oldEap3
            if ($subCode -ne 0) { throw "子模块 $sub 初始化失败；可检查网络后重试，或手动 git submodule update --init --depth 1 $sub" }
        } else {
            Write-Host "子模块已就绪: $sub"
        }
    }
} else {
    Write-Warning '已跳过子模块初始化（-SkipSubmodules）；构建前需确保 lib/berkeley-db-1.xx 与 lib/micropython-lib 已存在。'
}

Write-Host ''
Write-Host '== 完成 =='
Write-Host "MicroPython: $mpy"
if ($IdfPath) { Write-Host "ESP-IDF:    $IdfPath" }
Write-Host ''
Write-Host '下一步（示例）：'
Write-Host "  .\tools\build.ps1 -Board TGOS_P4 -Variant C5_WIFI -MpyPath `"$mpy`" -IdfPath `"$IdfPath`""
Write-Host "  .\tools\build.ps1 -Board TGOS_S3_L2 -MpyPath `"$mpy`" -IdfPath `"$IdfPath`""

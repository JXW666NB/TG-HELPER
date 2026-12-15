#requires -Version 5.1
<#
.SYNOPSIS
  把 tgos-sdk/framework 覆盖层应用到一棵 MicroPython 源码树。
.DESCRIPTION
  按 framework/MANIFEST.txt 复制/新增文件；已存在且内容不同的文件先备份为 <file>.pre-tgos.bak。
  新文件直接写入；默认不删除任何文件。
.EXAMPLE
  .\apply-overlay.ps1 -MpyPath D:\esp\micropython
  .\apply-overlay.ps1 -MpyPath D:\esp\micropython -DryRun
#>
param(
    [Parameter(Mandatory = $true)][string]$MpyPath,
    [switch]$Force,
    [switch]$DryRun
)
$ErrorActionPreference = 'Stop'
$sdkRoot = Split-Path -Parent $PSScriptRoot
$fw = Join-Path $sdkRoot 'framework'
$manifest = Join-Path $fw 'MANIFEST.txt'
if (-not (Test-Path -LiteralPath $manifest)) { throw "找不到清单: $manifest" }
$mpy = (Resolve-Path -LiteralPath $MpyPath).Path
if (-not (Test-Path -LiteralPath (Join-Path $mpy 'ports\esp32\Makefile'))) {
    throw "目标不是 MicroPython 源码树（缺少 ports\esp32\Makefile）: $mpy"
}
$files = Get-Content -LiteralPath $manifest -Encoding UTF8 | Where-Object { $_ -and -not $_.StartsWith('#') }
$copied = 0; $same = 0; $backed = 0; $missing = 0
foreach ($rel in $files) {
    $relWin = $rel -replace '/', '\'
    $src = Join-Path $fw $relWin
    $dst = Join-Path $mpy $relWin
    if (-not (Test-Path -LiteralPath $src)) { Write-Warning "framework 中缺少: $rel"; $missing++; continue }
    $srcHash = (Get-FileHash -LiteralPath $src -Algorithm SHA256).Hash
    if (Test-Path -LiteralPath $dst) {
        $dstHash = (Get-FileHash -LiteralPath $dst -Algorithm SHA256).Hash
        if ($srcHash -eq $dstHash) { $same++; continue }
        if (-not $Force -and -not $DryRun) {
            $bak = "$dst.pre-tgos.bak"
            if (-not (Test-Path -LiteralPath $bak)) {
                Copy-Item -LiteralPath $dst -Destination $bak -Force
                $backed++
            }
        }
    }
    $dir = Split-Path -Parent $dst
    if (-not $DryRun) {
        if (-not (Test-Path -LiteralPath $dir)) { New-Item -ItemType Directory -Force -Path $dir | Out-Null }
        Copy-Item -LiteralPath $src -Destination $dst -Force
    }
    $copied++
}
if (-not $DryRun) {
    $ver = (Get-Content -LiteralPath (Join-Path $sdkRoot 'VERSION') -Raw).Trim()
    $marker = Join-Path $mpy '.tgos-sdk-overlay'
    $text = "TGOS SDK $ver`napplied: $(Get-Date -Format 'yyyy-MM-dd HH:mm:ss')`nfiles: $($files.Count)`nsource: $fw"
    Set-Content -LiteralPath $marker -Value $text -Encoding UTF8
}
Write-Host ("apply-overlay: copied={0} same={1} backup={2} missing={3} dryrun={4}" -f $copied, $same, $backed, $missing, [bool]$DryRun)
if ($missing -gt 0 -and -not $DryRun) { exit 1 }

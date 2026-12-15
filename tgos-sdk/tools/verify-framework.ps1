#requires -Version 5.1
<#
.SYNOPSIS
  校验 tgos-sdk/framework 文件与 CHECKSUMS.sha256 是否一致。
.DESCRIPTION
  文本文件按 LF 归一化后计算 SHA256（这样 Windows 上 Git 检出成 CRLF 也能通过校验，
  与 git archive 生成的发行包一致）；含 NUL 字节的二进制文件按原始字节计算。
#>
param()
$ErrorActionPreference = 'Stop'
$sdkRoot = Split-Path -Parent $PSScriptRoot
$fw = Join-Path $sdkRoot 'framework'
$sums = Join-Path $fw 'CHECKSUMS.sha256'
if (-not (Test-Path -LiteralPath $sums)) { throw "找不到 $sums" }
$sha = [System.Security.Cryptography.SHA256]::Create()
function Get-NormalizedHash([string]$path) {
    $bytes = [System.IO.File]::ReadAllBytes($path)
    $isBinary = $false
    $n = [Math]::Min($bytes.Length, 8192)
    for ($i = 0; $i -lt $n; $i++) { if ($bytes[$i] -eq 0) { $isBinary = $true; break } }
    if ($isBinary) {
        return ([BitConverter]::ToString($sha.ComputeHash($bytes))).Replace('-', '').ToLower()
    }
    $ms = New-Object System.IO.MemoryStream
    for ($i = 0; $i -lt $bytes.Length; $i++) {
        $b = $bytes[$i]
        if ($b -eq 13 -and ($i + 1) -lt $bytes.Length -and $bytes[$i + 1] -eq 10) { continue }
        $ms.WriteByte($b)
    }
    $h = ([BitConverter]::ToString($sha.ComputeHash($ms.ToArray()))).Replace('-', '').ToLower()
    $ms.Dispose()
    return $h
}
$bad = 0; $ok = 0; $miss = 0
foreach ($line in Get-Content -LiteralPath $sums -Encoding UTF8) {
    if (-not $line.Trim()) { continue }
    $m = [regex]::Match($line, '^([0-9a-fA-F]{64})\s+\*?(.+)$')
    if (-not $m.Success) { Write-Warning "无法解析: $line"; $bad++; continue }
    $hash = $m.Groups[1].Value.ToLower()
    $rel = $m.Groups[2].Value.Trim()
    $p = Join-Path $fw ($rel -replace '/', '\')
    if (-not (Test-Path -LiteralPath $p)) { Write-Warning "缺失: $rel"; $miss++; continue }
    $actual = Get-NormalizedHash $p
    if ($actual -ne $hash) { Write-Warning "不匹配: $rel"; $bad++ } else { $ok++ }
}
$sha.Dispose()
Write-Host ("verify-framework: ok={0} mismatch={1} missing={2}" -f $ok, $bad, $miss)
if ($bad -gt 0 -or $miss -gt 0) { exit 1 }

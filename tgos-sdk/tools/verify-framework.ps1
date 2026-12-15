#requires -Version 5.1
<#
.SYNOPSIS
  校验 tgos-sdk/framework 文件与 CHECKSUMS.sha256 是否一致。
#>
param()
$ErrorActionPreference = 'Stop'
$sdkRoot = Split-Path -Parent $PSScriptRoot
$fw = Join-Path $sdkRoot 'framework'
$sums = Join-Path $fw 'CHECKSUMS.sha256'
if (-not (Test-Path -LiteralPath $sums)) { throw "找不到 $sums" }
$bad = 0; $ok = 0; $miss = 0
foreach ($line in Get-Content -LiteralPath $sums -Encoding UTF8) {
    if (-not $line.Trim()) { continue }
    $m = [regex]::Match($line, '^([0-9a-fA-F]{64})\s+\*?(.+)$')
    if (-not $m.Success) { Write-Warning "无法解析: $line"; $bad++; continue }
    $hash = $m.Groups[1].Value.ToLower()
    $rel = $m.Groups[2].Value.Trim()
    $p = Join-Path $fw ($rel -replace '/', '\')
    if (-not (Test-Path -LiteralPath $p)) { Write-Warning "缺失: $rel"; $miss++; continue }
    $actual = (Get-FileHash -LiteralPath $p -Algorithm SHA256).Hash.ToLower()
    if ($actual -ne $hash) { Write-Warning "不匹配: $rel"; $bad++ } else { $ok++ }
}
Write-Host ("verify-framework: ok={0} mismatch={1} missing={2}" -f $ok, $bad, $miss)
if ($bad -gt 0 -or $miss -gt 0) { exit 1 }

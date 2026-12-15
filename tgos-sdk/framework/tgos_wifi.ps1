<#
.SYNOPSIS
    Change the TGOS glasses WiFi settings over the serial console.

.DESCRIPTION
    The WiFi credentials live on the TF card at /sd/system/wifi.json.
    This script edits that file through MicroPython's netcfg module, so no
    reflashing and no disassembly is needed.

.EXAMPLES
    .\tgos_wifi.ps1 -Show
    .\tgos_wifi.ps1 -Scan
    .\tgos_wifi.ps1 -SSID "MyHome" -Pass "12345678"
    .\tgos_wifi.ps1 -SSID "Office" -Pass "abcdefgh" -Priority 1
    .\tgos_wifi.ps1 -Test -SSID "MyHome" -Pass "12345678"
    .\tgos_wifi.ps1 -Remove "Office"
    .\tgos_wifi.ps1 -Connect
#>
[CmdletBinding(DefaultParameterSetName = 'Show')]
param(
    [Parameter(ParameterSetName = 'Set', Mandatory = $true)]
    [string]$SSID,

    [Parameter(ParameterSetName = 'Set')]
    [string]$Pass = '',

    [Parameter(ParameterSetName = 'Set')]
    [int]$Priority = 0,

    [Parameter(ParameterSetName = 'Show')]
    [switch]$Show,

    [Parameter(ParameterSetName = 'Scan')]
    [switch]$Scan,

    [Parameter(ParameterSetName = 'Test', Mandatory = $true)]
    [switch]$Test,

    [Parameter(ParameterSetName = 'Remove', Mandatory = $true)]
    [string]$Remove,

    [Parameter(ParameterSetName = 'Clear')]
    [switch]$Clear,

    [Parameter(ParameterSetName = 'Connect')]
    [switch]$Connect,

    # serial port of the device
    [string]$Port = 'COM8',

    # python interpreter that has mpremote installed
    [string]$Python = 'C:\Users\21233\AppData\Local\Programs\Python\Python312\python.exe'
)

$ErrorActionPreference = 'Stop'

function Invoke-Device([string]$code) {
    & $Python -m mpremote connect $Port exec $code 2>&1 |
        Where-Object { $_ -notmatch '^\s*$' }
}

# Test also needs SSID/Pass, so it shares the Set parameters
if ($PSCmdlet.ParameterSetName -eq 'Test') {
    if (-not $SSID) { throw 'Test needs -SSID and -Pass' }
}

switch ($PSCmdlet.ParameterSetName) {
    'Show' {
        Invoke-Device 'import netcfg; netcfg.show()'
    }
    'Scan' {
        Invoke-Device 'import netcfg; netcfg.scan_print()'
    }
    'Set' {
        $code = "import netcfg; netcfg.set('$SSID', '$Pass', $Priority); netcfg.show()"
        Invoke-Device $code
        Write-Host 'Saved to /sd/system/wifi.json. Reboot the device to apply:' -ForegroundColor Cyan
        Write-Host "  $Python -m mpremote connect $Port exec `"import machine; machine.reset()`""
    }
    'Test' {
        $code = "import netcfg; netcfg.test('$SSID', '$Pass')"
        Invoke-Device $code
    }
    'Remove' {
        Invoke-Device "import netcfg; netcfg.remove('$Remove'); netcfg.show()"
    }
    'Clear' {
        Invoke-Device 'import netcfg; netcfg.clear(); netcfg.show()'
    }
    'Connect' {
        Invoke-Device 'import netcfg; netcfg.connect()'
    }
}

# SPDX-License-Identifier: MIT
# Capture with DmcMode=1, DmcNsiMode=1 (or 2 for -Feedback) and NSI-enabled PEP0.
# Run analyze-pep-nsi.py on the resulting XML.
param([Parameter(Mandatory)][string]$Probe, [switch]$Feedback,
      [ValidateRange(1,100)][int]$AcCpuCap)
$ErrorActionPreference='Stop'
$settings = Get-ItemProperty 'HKLM:\SYSTEM\CurrentControlSet\Services\sunxi_pep\Parameters'
$mode = if ($Feedback) { 2 } else { 1 }
if ($settings.DmcMode -ne 1 -or $settings.DmcNsiMode -ne $mode) {
    throw "This test needs DmcMode=1 with DmcNsiMode=$mode."
}
$exe = (Resolve-Path -LiteralPath $Probe).Path
function Invoke-NsiPowerCfg {
    & powercfg.exe @args | Out-Null
    if ($LASTEXITCODE) { throw "powercfg failed $args" }
}
function Invoke-NsiCopies {
    & $exe --nsi
    if ($LASTEXITCODE) { throw "G2D failed with $LASTEXITCODE" }
}
function Invoke-NsiCapped {
    # The G2D staging copy also runs on the CPU. Hold CPU requests down
    # for attribution without directly programming any clocks.
    $active = (powercfg.exe /getactivescheme) -join ' '
    if ($LASTEXITCODE -or $active -notmatch '[0-9a-f]{8}-(?:[0-9a-f]{4}-){3}[0-9a-f]{12}') {
        throw 'Cannot identify original power scheme'
    }
    $original = $Matches[0]
    $copy = [guid]::NewGuid().ToString()
    "original=$original temporary=$copy ac_limit=$AcCpuCap"
    Invoke-NsiPowerCfg /duplicatescheme $original $copy
    try {
        foreach ($setting in 'PROCTHROTTLEMAX','PROCTHROTTLEMAX1') {
            Invoke-NsiPowerCfg /setacvalueindex $copy SUB_PROCESSOR $setting $AcCpuCap
        }
        Invoke-NsiPowerCfg /setactive $copy
        Start-Sleep -Seconds 2
        Invoke-NsiCopies
    } finally {
        Invoke-NsiPowerCfg /setactive $original
        Invoke-NsiPowerCfg /delete $copy
        "restored=$original"
    }
}
$name = "NsiCalibration$PID"
$etl = Join-Path $pwd "$name.etl"
$xmlPath = Join-Path $pwd "$name.xml"
if ((Test-Path $etl) -or (Test-Path $xmlPath)) { throw "Output already exists for $name" }
$providers = [IO.Path]::GetTempFileName()
try {
    @(
        '{683e834b-e81c-4186-9817-3345f4de2081} 0xffffffffffffffff 5'
        '{a58b67aa-7179-4b35-b438-7ccb47191838} 0xffffffffffffffff 5'
    ) | Set-Content -Encoding ASCII -LiteralPath $providers
    logman start $name -max 16 -o $etl -pf $providers -ets
} finally {
    Remove-Item -LiteralPath $providers
}
if ($LASTEXITCODE) { throw 'ETW start failed' }
try {
    if ($AcCpuCap) { Invoke-NsiCapped } else { Invoke-NsiCopies }
} finally {
    logman stop $name -ets
    "Trace $etl"
}
if ($LASTEXITCODE) { throw 'ETW stop failed' }
tracerpt $etl -of XML -lr -o $xmlPath -y | Out-Null
if ($LASTEXITCODE) { throw 'tracerpt failed' }
"Analyze $xmlPath"

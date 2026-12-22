# SPDX-License-Identifier: MIT
# Elevated Windows PowerShell, ARM64 g1-d3d-jobtime.exe built with /DJOBTIME_ETW.
param(
    [Parameter(Mandatory)][ValidatePattern('^[A-Za-z0-9_-]+$')][string]$Run,
    [ValidateSet('query','flush','vbdiscard','vbappend','vbwhole','vbpartial','vbmiddle','vboutside')][string]$Mode='query',
    [ValidateRange(1,500)][int]$Frames=128,
    [ValidateRange(1,2048)][int]$Size=64,
    [switch]$Profiler
)
$ErrorActionPreference='Stop'
Set-Location $PSScriptRoot
if ($env:COMPUTERNAME -ne 'CM-A7') { throw 'Expected CM-A7' }
if ([uint64](& .\g1-restart-bench.exe --commit) -lt 1GB) { throw 'Commit headroom below 1 GiB' }
# 16 MiB circular ETL, 8 MiB memory-mode WPR and space for the merged file.
# Decode the two ETLs on the host.
if ((Get-PSDrive C).Free -lt 160MB) { throw 'Free disk space below 160 MiB' }
$dwm=(Get-Process dwm).Id
$irq=$Run+'irq.etl'
$job=$Run+'.etl'
$config=$Run+'.providers.txt'
foreach ($file in $irq,$job,$config) {
    if (Test-Path -LiteralPath $file) { throw "Output exists $file" }
}
$mask=if ($Profiler) {'0x18403'} else {'0x18401'}
@(
    '{683e834b-e81c-4186-9817-3345f4de2081} 0xffffffffffffffff 5'
    "{802ec45a-1e99-4b83-9920-87c98277ba9d} $mask 5"
    '{ea574f3e-c575-4808-93e0-71bbaaf53d00} 0xffffffffffffffff 5'
) | Set-Content -Encoding Ascii -LiteralPath $config
wpr -start .\JobIrq.wprp!SunxiJob -instancename CMJob12
if ($LASTEXITCODE) { throw 'WPR start failed' }
try {
    logman start cmgpu12 -ets -pf $config -o "$PSScriptRoot\$job" -f bincirc -max 16 -bs 64 -nb 32 128 -ct perf
    if ($LASTEXITCODE) { throw 'ETW start failed' }
    try {
        & .\g1-d3d-jobtime.exe hw $Mode $Frames $Size $Size 2
        if ($LASTEXITCODE) { throw 'Benchmark failed' }
    } finally {
        logman stop cmgpu12 -ets
        if ($LASTEXITCODE) { throw 'ETW stop failed' }
    }
} finally {
    wpr -stop $irq -skipPdbGen -instancename CMJob12
    if ($LASTEXITCODE) { throw 'WPR stop failed' }
}
if ((Get-Process dwm).Id -ne $dwm) { throw 'Desktop changed during capture' }
Get-Item $job,$irq | Select-Object Name,Length

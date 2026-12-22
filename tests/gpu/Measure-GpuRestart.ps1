# SPDX-License-Identifier: MIT
# Run from an elevated PowerShell in the directory containing the ARM64
# benchmark and WDK poolmon.exe. Use the same interactive account.
param(
    [switch]$Flip,
    [ValidateRange(64,1048576)][int]$MinCommitMiB=1024,
    [ValidateRange(0,100)][int]$Restarts=0,
    [ValidateRange(1,10)][int]$Baselines=1,
    [ValidateRange(3,60)][int]$SettleSeconds=7,
    [ValidatePattern('^[a-zA-Z0-9_-]+$')][string]$Series='trial'
)
$ErrorActionPreference='Stop'
Set-Location $PSScriptRoot
$adapter='ACPI\RADXA801\0'
$exe=(Resolve-Path .\g1-restart-bench.exe).Path
$mon=(Resolve-Path .\poolmon.exe).Path
$dir=(New-Item -Type Directory -Path (Join-Path $PSScriptRoot $Series)).FullName
$task='SunxiGpuBench-'+[guid]::NewGuid().ToString('N')
$user=[Security.Principal.WindowsIdentity]::GetCurrent().Name
$scheduler=New-Object -ComObject Schedule.Service
$scheduler.Connect()
$folder=$scheduler.GetFolder('\')
$def=$scheduler.NewTask(0)
$def.Settings.ExecutionTimeLimit='PT2M'
$def.Settings.DisallowStartIfOnBatteries=$false
$def.Settings.StopIfGoingOnBatteries=$false
$def.Settings.AllowDemandStart=$true
$def.Principal.UserId=$user
$def.Principal.LogonType=3 # TASK_LOGON_INTERACTIVE_TOKEN
$action=$def.Actions.Create(0)
$action.Path=$exe
$action.WorkingDirectory=$dir
$action.Arguments='"$(Arg0)"'
if ($Flip) { $action.Arguments += ' flip' }
# Preserve the same desktop through each run. Available physical memory
# does not account for the remaining commit limit.
$desktopIds = ((Get-Process -Name dwm).Id | Sort-Object) -join ','
function Assert-DesktopHealth([string]$Phase) {
    $ids = ((Get-Process -Name dwm).Id | Sort-Object) -join ','
    $bytes = & $exe --commit
    if ($LASTEXITCODE -ne 0 -or $bytes -notmatch '^[0-9]+$') { throw 'Cannot query commit limit' }
    "$Phase $ids $bytes" | Add-Content (Join-Path $dir 'headroom.log')
    if ($ids -ne $desktopIds) { throw "DWM changed from $desktopIds to $ids at $Phase" }
    if ([uint64]$bytes -lt [uint64]$MinCommitMiB * 1MB) {
        throw "Insufficient commit headroom at $Phase ($bytes bytes left)"
    }
}
function Assert-GpuReady {
    $dev=Get-PnpDevice -PresentOnly -InstanceId $adapter
    if ($dev.Status -ne 'OK' -or $dev.Service -ne 'sunxi_gpu') {
        throw "Unexpected GPU $($dev.Status) $($dev.Service)"
    }
}
function Save-Pool([string]$File) {
    & $mon /n $File /b
    if ($LASTEXITCODE -ne 0 -or !(Test-Path $File)) { throw "PoolMon failed $LASTEXITCODE" }
}
Assert-GpuReady
$registration=$folder.RegisterTaskDefinition($task,$def,2,$user,$null,3)
try {
    for ($i=1-$Baselines; $i -le $Restarts; ++$i) {
        $tag=if ($i -lt 0) { 'pre'+(-$i) } else { '{0:D2}' -f $i }
        $prefix=Join-Path $dir $tag
        if ($i -gt 0) {
            Assert-DesktopHealth "$tag-before-restart"
            Assert-GpuReady
            & pnputil.exe /restart-device $adapter 2>&1 | Out-File "$prefix-pnp.txt" -Encoding utf8
            if ($LASTEXITCODE -ne 0) {throw "PnP failure at $tag ($LASTEXITCODE)"}
        }
        Start-Sleep -Seconds $SettleSeconds
        Assert-GpuReady
        Assert-DesktopHealth "$tag-before-workload"
        Save-Pool "$prefix-before.pool"
        $dwm=Get-Process -Name dwm
        $dwm | Select-Object Id,SessionId,Handles,WorkingSet64,PrivateMemorySize64,CPU | Export-Csv -NoTypeInformation "$prefix-dwm.csv"
        $dest="$prefix.txt"
        $started=Get-Date
        $run=$registration.Run($dest)
        $timeout=$started.AddSeconds(110)
        while ($run.State -in 2,4) {
            Start-Sleep -Milliseconds 400
            if ((Get-Date) -gt $timeout) { $run.Stop(); throw "Benchmark timeout $tag" }
            try { $run.Refresh() }
            catch [System.Runtime.InteropServices.COMException] {
                if ($_.Exception.HResult -ne [int]0x8004130B) { throw }
                break
            }
        }
        $result=Get-Content $dest
        Write-Output "$Series $tag $($started.ToString('o')) $($result -join ' | ')"
        if ($result[-1] -ne 'PASS') {throw "Failed benchmark $tag"}
        Start-Sleep -Seconds 2
        Save-Pool "$prefix-after.pool"
        Assert-DesktopHealth "$tag-after-workload"
    }
} finally {
    $folder.DeleteTask($task,0)
}

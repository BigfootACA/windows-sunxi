# SPDX-License-Identifier: MIT
# App-local A7Z test. Does not install, register or replace a driver.
[CmdletBinding()]
param([switch]$CheckOnly, [switch]$HD)
$ErrorActionPreference='Stop'
Set-Location -LiteralPath $PSScriptRoot
foreach ($line in Get-Content .\SHA256SUMS) {
    $hash,$file=$line -split '  ',2
    if (!$file -or (Get-FileHash -LiteralPath $file).Hash -ne $hash) {throw "Hash mismatch $file"}
}
if ($CheckOnly) { 'PASS binding bundle hashes'; return }
if ($env:COMPUTERNAME -ne 'A7Z') {throw 'A7Z only'}
$identity=[Security.Principal.WindowsIdentity]::GetCurrent()
$principal=[Security.Principal.WindowsPrincipal]::new($identity)
if (!$principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {throw 'ETW needs elevation'}
foreach ($hid in 'RADXA801','RADXA900','RADXA901') {
    $id="ACPI\$hid\0"
    if ((Get-PnpDevice -PresentOnly -InstanceId $id).Status -ne 'OK') {throw "Device not started $id"}
    $version=(Get-PnpDeviceProperty -InstanceId $id -KeyName DEVPKEY_Device_DriverVersion).Data
    Write-Host "$id $version"
}
$target='binding-'+(Get-Date -Format yyyyMMdd-HHmmss)+"-$PID"
New-Item -ItemType Directory -Path $target | Out-Null
$session="A7zBind$PID"
function Invoke-Transcode($arch,$mode,$size,$codec) {
    $dll=if ($arch -eq 'x86') {'sunxi_video_mft_x86.dll'} else {'sunxi_video_mft.dll'}
    $src=if ($codec -eq 'h264') {"$size.mjpeg"} else {"$size.m4v"}
    $out="$target\$size-$arch-$mode.$codec"
    $opts=@('--mft-dll',"$PWD\$dll",'--decode',$src,'--stage-times','--write-details','--pipeline','--async-write')
    if ($mode -eq 'hint') { $opts+='--bind-hint' }
    if ($codec -eq 'mjpeg') { $opts+=@('--ve2-mjpeg','80',$out) }
    else { $opts+=@("--ve2-$codec",$out) }
    & ".\g1-dxva-mf-$arch.exe" @opts | Out-File -Encoding ascii "$out.log"
    if ($LASTEXITCODE -or !(Select-String -Path "$out.log" -SimpleMatch 'direct transcode: 18 frames,' -Quiet)) {
        throw "transcode failed $out"
    }
    if ($mode -eq 'hint' -and !(Select-String -Path "$out.log" -SimpleMatch 'VE2 standard binding frames=18' -Quiet)) {
        throw "staging fallback $out"
    }
    $ref="$target\$size-arm64-explicit.$codec"
    if ((Get-FileHash $out).Hash -ne (Get-FileHash $ref).Hash) {throw "bitstream changed $out"}
    Write-Host "PASS $out"
}
try {
    foreach ($arch in 'aarch64','i686') {
        & ".\test-ve2-writer-$arch.exe" --check-bind | Out-File -Encoding ascii "$target\$arch.log"
        if ($LASTEXITCODE) {throw "allocator negotiation failed $arch"}
    }
    $sizes=@('small')
    if ($HD) { $sizes+='hd' }
    foreach ($size in $sizes) {
        foreach ($mode in 'explicit','hint') {
            logman.exe start $session -ets -o "$PWD\$target\$size-$mode.etl" -p '{683e834b-e81c-4186-9817-3345f4de2081}' 0xffffffffffffffff 5
            if ($LASTEXITCODE) {throw 'ETW start'}
            try {
                foreach ($arch in 'arm64','x86') {
                    foreach ($codec in 'h264','hevc','mjpeg') { Invoke-Transcode $arch $mode $size $codec }
                }
            } finally {
                logman.exe stop $session -ets
                if ($LASTEXITCODE) {throw 'ETW stop'}
            }
        }
    }
} finally {
    tar -czf "$target.tar.gz" -C $target .
    if ($LASTEXITCODE) {throw 'result archive'}
    Get-FileHash "$target.tar.gz" | Format-List Path,Hash
}
'PASS identical outputs. Check ETW, picture content and writes with verify-a7z-binding.py.'


# SPDX-License-Identifier: MIT
# Run from the unpacked A7Z VE 105 or 106 bundle in an elevated PowerShell.
[CmdletBinding()]
param([switch] $Install, [switch] $CheckOnly, [switch] $Long)
$ErrorActionPreference = 'Stop'
Set-Location -LiteralPath $PSScriptRoot
if ($Install -and $CheckOnly) { throw 'Choose either -Install or -CheckOnly' }
foreach ($line in Get-Content .\SHA256SUMS) {
    $expected,$name = $line -split '  ',2
    if (!$name -or (Get-FileHash -LiteralPath $name).Hash -ne $expected) { throw "Hash mismatch $name" }
}
$pkg = Join-Path $PWD 'sunxi_cedar_ve'
$inf = Get-Content "$pkg\sunxi_cedar_ve.inf" -Raw
if ($inf -notmatch '(?m)^DriverVer=12/21/2026,22\.0\.0\.(105|106)\s*$') { throw 'Unsupported VE INF' }
$revision=$Matches[1]
$version="22.0.0.$revision"
foreach ($dll in 'sunxi_ve_encoder.dll','sunxi_ve_encoder_x86.dll') {
    if ((Get-FileHash $dll).Hash -ne (Get-FileHash "$pkg\$dll").Hash) { throw "MFT mismatch $dll" }
}
if ($CheckOnly) { "PASS VE $revision package file hashes"; return }
if ($env:COMPUTERNAME -ne 'A7Z') { throw 'A7Z only' }
$identity = [Security.Principal.WindowsIdentity]::GetCurrent()
$principal = [Security.Principal.WindowsPrincipal]::new($identity)
if (!$principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) { throw 'Administrator required for test tracing' }
foreach ($name in 'sunxi_cedar_ve.sys','sunxi_cedar_ve.cat','sunxi_ve_encoder.dll','sunxi_ve_encoder_x86.dll') {
    $path = Join-Path $pkg $name
    if ((Get-AuthenticodeSignature -LiteralPath $path).Status -ne 'Valid') { throw "Signature $name" }
}
function Test-VideoDevices {
    $current = $true
    foreach ($hid in 'RADXA801','RADXA900','RADXA901') {
        $id = "ACPI\$hid\0"
        $dev = Get-PnpDevice -InstanceId $id -PresentOnly
        if ($dev.Status -ne 'OK') { throw "$id status $($dev.Status)" }
        $ver = (Get-PnpDeviceProperty -InstanceId $id -KeyName DEVPKEY_Device_DriverVersion).Data
        Write-Host "$id $ver"
        if ($hid -eq 'RADXA801') { continue }
        if ([version]$ver -gt [version]$version) { throw "A newer VE package is already installed" }
        if ($ver -ne $version) { $current=$false }
    }
    return $current
}
if (!(Test-VideoDevices)) {
    if (!$Install) { throw "VE $revision required. Use -Install to update only the signed VE package." }
    pnputil.exe /add-driver "$pkg\sunxi_cedar_ve.inf" /install
    if ($LASTEXITCODE -eq 3010) { throw 'Windows requires a restart. No restart requested by this script.' }
    if ($LASTEXITCODE -ne 0 -or !(Test-VideoDevices)) { throw 'Driver update incomplete' }
}
$svc = Get-CimInstance Win32_SystemDriver -Filter "Name='sunxi_cedar_ve'"
if ($svc.State -ne 'Running') { throw 'VE driver stopped' }
$sysPath = $svc.PathName -replace '^\\SystemRoot\\',"$env:SystemRoot\" -replace '^\\\?\?\\',''
if ((Get-FileHash -LiteralPath $sysPath).Hash -ne (Get-FileHash "$pkg\sunxi_cedar_ve.sys").Hash) { throw 'Service image mismatch' }
$target = "ve$revision-" + (Get-Date -Format 'yyyyMMdd-HHmmss') + "-$PID"
New-Item -ItemType Directory -Path $target | Out-Null
$session = "A7zVeQ$PID"
$provider = '{683e834b-e81c-4186-9817-3345f4de2081}'
function Invoke-Clip($arch,$codec,$mode) {
    $exe = ".\g1-dxva-mf-$arch.exe"
    $dll = if ($arch -eq 'x86') {'sunxi_video_mft_x86.dll'} else {'sunxi_video_mft.dll'}
    $length = if ($mode -in 'burst','paced','paced-base') { 'long' } else { 'direct' }
    $frames = if ($length -eq 'long') { 180 } else { 18 }
    $source = if ($codec -eq 'h264') {"$length.mjpeg"} else {"$length.m4v"}
    $out = "$target\$arch-$mode.$codec"
    $log = "$out.log"
    $opts = @('--mft-dll',"$PWD\$dll",'--pipeline','--stage-times','--write-details','--decode',$source,"--ve2-$codec",$out)
    if ($mode -in 'hold','burst') { $opts+='--test-queue-hold' }
    elseif ($mode -in 'queue','paced') { $opts+='--queue-output' }
    else { $opts+='--async-write' }
    if ($mode -in 'paced','paced-base') { $opts+=@('--ve2-fps','30','--pace-input','--flush-output') }
    & $exe @opts | Out-File -Encoding ascii $log
    $rc = $LASTEXITCODE
    Get-Content $log | Select-Object -Last 4
    if ($rc -or !(Select-String -Path $log "direct transcode: $frames frames," -SimpleMatch -Quiet)) { throw "encode $out rc=$rc" }
    if ($mode -notin 'base','paced-base' -and !(Select-String -Path $log "VE2 queue frames=$frames " -SimpleMatch -Quiet)) { throw "Missing queue stats $out" }
    if ($mode -in 'hold','burst') {
        $held = [Math]::Min(96,$frames)
        if (!(Select-String -Path $log "VE2 held packets=$held before first write" -SimpleMatch -Quiet)) {throw "Incomplete hold $out"}
    }
    if ($mode -in 'paced','paced-base') {
        if (!(Select-String -Path $log 'VE2 pacing fps=30/1 inputs=180 ' -SimpleMatch -Quiet)) {throw "Missing pacing $out"}
        $hash=(Get-FileHash "$target\arm64-paced-base.$codec").Hash
    } elseif ($length -eq 'long') {
        $hash=if ($codec -eq 'h264') {'f0927ac3a589bd8857489bc82395d721a07a43fbd70d480b90e6cb1da214dc46'} else {'00924ef287ad9795de71b89442445da5ecbc3a43a2758b18be3e899d831c5b39'}
    } else {
        $hash=if ($codec -eq 'h264') {'2039900423dc6debc92d0d43d0f430ef6770ac5c226596804efb28bd21def058'} else {'3430f2665be1e4195faf6836218308b5d0b78244aa7b14b18b08de49afe75ee3'}
    }
    if ((Get-FileHash $out).Hash -ne $hash) { throw "stream digest $out" }
}
function Invoke-JpegTest {
    $ref=$null
    foreach ($arch in 'arm64','x86') {
        $encoder=".\ve-mft-encode-$arch.exe"
        $dxva=".\g1-dxva-mf-$arch.exe"
        $dll=if ($arch -eq 'x86') {'sunxi_video_mft_x86.dll'} else {'sunxi_video_mft.dll'}
        $stream="$target\$arch-direct.mjpeg"
        logman.exe start $session -ets -o "$PWD\$target\$arch-direct.etl" -p $provider 0xffffffffffffffff 5
        if ($LASTEXITCODE) {throw 'MJPEG direct ETW start'}
        try {
            & $dxva --mft-dll "$PWD\$dll" --decode direct.m4v --ve2-mjpeg 80 $stream --ve2-quality-at 7 52 --pipeline --async-write --stage-times --write-details |
                Out-File -Encoding ascii "$stream.log"
            if ($LASTEXITCODE -or !(Select-String -Path "$stream.log" -SimpleMatch 'VE2 MJPEG quality=80 switch-index=7 next=52 frames=18' -Quiet)) {
                throw "direct JPEG $stream"
            }
        } finally {
            logman.exe stop $session -ets
            if ($LASTEXITCODE) {throw 'MJPEG direct ETW stop'}
        }
        if ((Get-FileHash $stream).Hash -ne (Get-FileHash "$target\arm64-direct.mjpeg").Hash) {throw "direct MJPEG digest $stream"}
        foreach ($codec in 'h264','hevc','mjpeg') {
            foreach ($probe in '--check-types','--check-events') {
                $opts=@($probe)
                if ($codec -ne 'h264') { $opts+="--$codec" }
                & $encoder @opts | Out-File -Encoding ascii -Append "$target\$arch-probe.log"
                if ($LASTEXITCODE) { throw "$arch $codec $probe" }
            }
        }
        foreach ($mode in 'texture-map','cpu','upload','hold') {
            $out="$target\$arch-$mode.mjpeg"
            $trace=($mode -eq 'texture-map')
            if ($trace) {
                logman.exe start $session -ets -o "$PWD\$target\$arch-jpeg.etl" -p $provider 0xffffffffffffffff 5
                if ($LASTEXITCODE) { throw 'JPEG ETW start' }
            }
            try {
                & $encoder --mjpeg --quality-at 5 52 320 240 test-320.nv12 $out $mode 80 |
                    Out-File -Encoding ascii "$out.log"
                if ($LASTEXITCODE -or !(Select-String -Path "$out.log" -SimpleMatch 'MJPEG quality=52 from frame 5' -Quiet)) {
                    throw "quality change failed $out"
                }
                $hash=(Get-FileHash $out).Hash
                if (!$ref) { $ref=$hash }
                if ($ref -ne $hash) { throw "different JPEG bytes $out" }
            } finally {
                if ($trace) {
                    logman.exe stop $session -ets
                    if ($LASTEXITCODE) {throw 'JPEG ETW stop'}
                }
            }
        }
        foreach ($codec in 'h264','hevc') {
            $opts=@('--force-idr','5')
            if ($codec -eq 'hevc') { $opts+='--hevc' }
            $out="$target\$arch-force.$codec"
            $videoProfile=if ($codec -eq 'hevc') {1} else {77}
            & $encoder @opts 320 240 test-320.nv12 $out dma $videoProfile 0 6 | Out-File -Encoding ascii "$out.log"
            if ($LASTEXITCODE -or !(Select-String -Path "$out.log" -SimpleMatch 'PASS force-IDR request and input acceptance events' -Quiet)) {
                throw "force-IDR event failed $out"
            }
        }
    }
}
try {
    if ($revision -eq '106') { Invoke-JpegTest }
    $modes=@('base','queue','hold')
    if ($Long) { $modes+='burst' }
    foreach ($mode in $modes) {
        logman.exe start $session -ets -o "$PWD\$target\$mode.etl" -p $provider 0xffffffffffffffff 5
        if ($LASTEXITCODE) { throw 'ETW start' }
        try {
            foreach ($arch in 'arm64','x86') {
                foreach ($codec in 'h264','hevc') { Invoke-Clip $arch $codec $mode }
            }
        } finally {
            logman.exe stop $session -ets
            if ($LASTEXITCODE) {throw 'ETW stop'}
        }
    }
    # Run cadence comparisons without tracing. Keep both final flushes.
    if ($Long) {
        foreach ($codec in 'h264','hevc') {
            Invoke-Clip 'arm64' $codec 'paced-base'
            Invoke-Clip 'arm64' $codec 'paced'
            Invoke-Clip 'x86' $codec 'paced'
            Invoke-Clip 'x86' $codec 'paced-base'
        }
    }
} finally {
    tar -czf "$target.tar.gz" -C $target .
    if ($LASTEXITCODE) {throw 'tar'}
    Get-FileHash "$target.tar.gz" | Format-List Hash,Path
}
"PASS $target (streams only, check ETW and per-frame deadlines separately)"

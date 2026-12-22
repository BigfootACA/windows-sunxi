# SPDX-License-Identifier: GPL-2.0-or-later
# Use an ARM64 cross developer shell on x64. Windows SDK 10.0.28000.0.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$Provider,
    [Parameter(Mandatory)][string]$MachineLearningSdk,
    [Parameter(Mandatory)][string]$Destination,
    [Parameter(Mandatory)][ValidatePattern('^[0-9a-fA-F]{40}$')][string]$Certificate,
    [ValidateSet('A53','A55')][string]$ClientProfile = 'A55',
    [string]$WindowsSdkVersion = '10.0.28000.0'
)
$ErrorActionPreference = 'Stop'
if ($env:VSCMD_ARG_TGT_ARCH -ne 'arm64') { throw 'Run VsDevCmd.bat -arch=arm64 -host_arch=x64 first.' }
$clientArch = if ($ClientProfile -eq 'A53') { '/arch:armv8.0' } else { '/arch:armv8.2' }
Write-Output "Windows ML client $ClientProfile $clientArch"
$root = Split-Path -Parent $PSScriptRoot
$sdk = Join-Path $env:WindowsSdkDir "bin\$WindowsSdkVersion\x64"
$ref = Join-Path $env:WindowsSdkDir "UnionMetadata\$WindowsSdkVersion\Windows.winmd"
$machine = (Resolve-Path -LiteralPath $MachineLearningSdk).Path
$ep = (Resolve-Path -LiteralPath $Provider).Path
$manifest = Join-Path $PSScriptRoot 'AppxManifest.xml'
[xml]$doc = Get-Content -Raw -LiteralPath $manifest
$identity = $doc.Package.Identity
$cert = Get-Item -LiteralPath "Cert:\LocalMachine\My\$Certificate"
if (!$cert.HasPrivateKey -or $cert.Subject -ne $identity.Publisher) { throw 'Package publisher mismatch.' }
& "$sdk\signtool.exe" verify /pa $ep
if ($LASTEXITCODE) { throw 'Provider signature verification failed.' }
$dest = (New-Item -ItemType Directory -Force -Path $Destination).FullName
$bundle = Join-Path $dest ($identity.Name + '_' + $identity.Version + '_arm64.msix')
$exe = Join-Path $dest 'test_winml-arm64.exe'
$temp = Join-Path $env:TEMP ('vip-winml-' + [guid]::NewGuid().ToString('N'))
$payload = (New-Item -ItemType Directory -Path "$temp\payload" -Force).FullName
try {
    Copy-Item -LiteralPath $ep -Destination "$payload\sunxi_npu_ep.dll"
    Copy-Item -LiteralPath $manifest,"$PSScriptRoot\Logo.png" -Destination $payload
    & "$sdk\MakeAppx.exe" pack /o /d $payload /p $bundle
    if ($LASTEXITCODE) { throw 'MakeAppx failed.' }
    & "$sdk\cppwinrt.exe" -input "$machine\metadata\Microsoft.Windows.AI.MachineLearning.winmd" -reference $ref -output "$temp\projection"
    if ($LASTEXITCODE) { throw 'C++/WinRT projection failed.' }
    & cl.exe /nologo /std:c++20 /W4 /WX /EHsc /O2 /MT $clientArch /DUNICODE /D_UNICODE /DNOMINMAX /DSUNXI_WINML_CATALOG /DSUNXI_WINML_WINRT "/I$machine\include" "/I$temp\projection" "$root\test_winml.cpp" "/Fo:$temp\client.obj" "/Fe:$exe" /link setupapi.lib advapi32.lib runtimeobject.lib windowsapp.lib
    if ($LASTEXITCODE) { throw 'Windows ML client build failed.' }
    & "$sdk\signtool.exe" sign /sm /s My /sha1 $Certificate /fd SHA256 $bundle $exe
    if ($LASTEXITCODE) { throw 'Package or client signing failed.' }
    & "$sdk\signtool.exe" verify /pa $bundle $exe
    if ($LASTEXITCODE) { throw 'Signature verification failed.' }
    Copy-Item -LiteralPath "$PSScriptRoot\Install-WinML.ps1","$PSScriptRoot\v83center.onnx","$PSScriptRoot\dynamic.onnx" -Destination $dest
} finally {
    Remove-Item -LiteralPath $temp -Recurse -Force
}

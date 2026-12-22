# SPDX-License-Identifier: GPL-2.0-or-later
[CmdletBinding()]
param([switch]$VerifyOnly)
$ErrorActionPreference = 'Stop'
$identity = 'ClassFun.VivanteVIP9000.WinML'
$family = $identity + '_54kkzrv480kbt'
$msix = @(Get-ChildItem -LiteralPath $PSScriptRoot -Filter "$($identity)_*_arm64.msix" -File)
if ($msix.Count -ne 1) { throw 'Expected one VIP9000 ARM64 MSIX next to this script.' }
$version = [version](($msix[0].BaseName -split '_')[1])
$test = Join-Path $PSScriptRoot 'test_winml-arm64.exe'
$model = Join-Path $PSScriptRoot 'v83center.onnx'
$dynamic = Join-Path $PSScriptRoot 'dynamic.onnx'
if (!(Test-Path -LiteralPath $test) -or !(Test-Path -LiteralPath $model) -or !(Test-Path -LiteralPath $dynamic)) {
    throw 'The Windows ML test client or sample model is missing.'
}
$driver = Get-PnpDevice -PresentOnly -InstanceId 'ACPI\RADXA920\0'
if ($driver.Status -ne 'OK') { throw 'Start the VIP9000 device before installing its Windows ML provider.' }
$runtime = @(Get-AppxPackage -Name Microsoft.WindowsAppRuntime.2 | Where-Object { $_.Architecture -eq 'Arm64' })
if (!$runtime.Count) { throw 'Microsoft Windows App Runtime 2 ARM64 is required. Tested with 2.7.2.' }
$signature = Get-AuthenticodeSignature -LiteralPath $msix[0].FullName
if ($signature.Status -ne 'Valid' -or $signature.SignerCertificate.Subject -ne
    'CN=ClassFun Windows Driver Sign Certificate, OU=ClassFun Certificate Service, O=ClassFun, S=Fujian, C=CN') {
    throw 'Expected a trusted ClassFun signature. No certificates have been installed.'
}
$current = Get-AppxPackage -Name $identity | Where-Object { $_.PackageFamilyName -eq $family }
if (!$VerifyOnly -and (!$current -or [version]$current.Version -lt $version)) {
    Add-AppxPackage -Path $msix[0].FullName
}
$installed = Get-AppxPackage -Name $identity | Where-Object { $_.PackageFamilyName -eq $family }
if (!$installed -or [version]$installed.Version -lt $version -or !$installed.IsFramework -or
    $installed.Architecture -ne 'Arm64' -or $installed.Status -ne 'Ok') {
    throw 'The expected VIP9000 ARM64 framework is not ready for this user.'
}
Write-Output ("Windows ML framework " + $installed.PackageFullName)
foreach ($mode in '--winrt','--catalog-only','--catalog-prefer') {
    & $test --auto $model $mode
    if ($LASTEXITCODE -ne 0) { throw "Windows ML probe $mode failed ($LASTEXITCODE)." }
    & $test --auto $dynamic $mode --dynamic
    if ($LASTEXITCODE -ne 0) { throw "Windows ML dynamic probe $mode failed ($LASTEXITCODE)." }
}
Write-Output 'PASS Windows ML catalog and WinRT NPU execution. This test package is not Microsoft certified.'

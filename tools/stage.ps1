# SPDX-License-Identifier: GPL-2.0-or-later
[CmdletBinding()]
param (
    [ValidatePattern('^[a-zA-Z0-9_][a-zA-Z0-9_-]*$')][string]$ProjectName = 'sunxi_kmdf_smoke',
    [ValidateSet('Debug', 'Release')][string]$Configuration = 'Debug',
    [string]$PackageDir,
    [string]$DestinationRoot,
    [string]$WdkVersion = '10.0.28000.0',
    [string]$WdkBin,
    [string]$CertificateThumbprint,
    [switch]$Unsigned
)

$ErrorActionPreference = 'Stop'
$repo = Split-Path -Parent $PSScriptRoot
if (!$PackageDir) {
    $PackageDir = Join-Path $repo "out\bin\ARM64\$Configuration\$ProjectName\$ProjectName"
}
if (!$DestinationRoot) {
    $DestinationRoot = Join-Path $repo "out\stage\ARM64\$Configuration\$ProjectName"
}

$source = (Resolve-Path -LiteralPath $PackageDir).Path
if (!(Get-ChildItem -LiteralPath $source -File -Filter '*.inf')) {
    throw "No WDK driver package found in '$source'. Build the driver before staging it."
}

$destination = Join-Path $DestinationRoot ([Guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $DestinationRoot -Force | Out-Null
Copy-Item -LiteralPath $source -Destination $destination -Recurse
if (!$Unsigned) {
    $signingOptions = @{
        PackageDir = $destination
        WdkVersion = $WdkVersion
        WdkBin = $WdkBin
        CertificateThumbprint = $CertificateThumbprint
    }
    & (Join-Path $PSScriptRoot 'test-sign.ps1') @signingOptions
}
Get-Item -LiteralPath $destination

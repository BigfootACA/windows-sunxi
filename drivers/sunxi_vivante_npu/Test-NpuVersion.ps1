# SPDX-License-Identifier: GPL-2.0-or-later
[CmdletBinding()]
param([Parameter(Mandatory)][string] $Package)
$ErrorActionPreference = 'Stop'
$inf = Join-Path $Package 'sunxi_vivante_npu.inf'
$ver = @(Select-String -LiteralPath $inf -Pattern '^\s*DriverVer\s*=\s*\d\d/\d\d/\d{4},\s*(\d+\.\d+\.\d+\.\d+)\s*$')
if ($ver.Count -ne 1) { throw "Missing or ambiguous DriverVer in $inf" }
$expected = $ver[0].Matches[0].Groups[1].Value
Write-Output "$inf $($ver[0].Line)"
foreach ($name in 'sunxi_vivante_npu.sys','sunxi_npu_umd12.dll','sunxi_npu_ep.dll') {
    $info = (Get-Item -LiteralPath (Join-Path $Package $name)).VersionInfo
    $fixed = $info.FileMajorPart,$info.FileMinorPart,$info.FileBuildPart,$info.FilePrivatePart -join '.'
    $product = $info.ProductMajorPart,$info.ProductMinorPart,$info.ProductBuildPart,$info.ProductPrivatePart -join '.'
    Write-Output "$name file=$fixed product=$product strings=$($info.FileVersion),$($info.ProductVersion)"
    if ($fixed -ne $expected -or $product -ne $expected -or
        $info.FileVersion -ne $expected -or $info.ProductVersion -ne $expected -or
        $info.OriginalFilename -ne $name) {
        throw "Resource mismatch in $name (DriverVer $expected)"
    }
}

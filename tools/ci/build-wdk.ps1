# SPDX-License-Identifier: GPL-2.0-or-later
# Build windows-sunxi.sln and standalone WDK ARM64/Win32 targets, then stage
# outputs and export the minimal WDK headers needed by Mesa cross-builds.
[CmdletBinding()]
param(
    [ValidateSet('Release', 'Debug')][string]$Configuration = 'Release',
    [string]$WdkVersion = ''
)

$ErrorActionPreference = 'Stop'
$repo = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path
Push-Location $repo

try {
    Write-Host '=== VS instances ==='
    $vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
    if (Test-Path $vswhere) {
        & $vswhere -all -products * -property installationPath | Out-Host
    }

    Write-Host '=== Windows Kits Include ==='
    $kitsInc = 'C:\Program Files (x86)\Windows Kits\10\Include'
    $versions = Get-ChildItem $kitsInc -Directory -Filter '10.*' |
        Where-Object { Test-Path (Join-Path $_.FullName 'km\ntddk.h') } |
        Sort-Object { [version]$_.Name } -Descending
    $versions | Select-Object Name | Out-Host
    if (-not $versions) {
        throw "No WDK km\ntddk.h found under $kitsInc"
    }
    if (-not $WdkVersion) {
        $WdkVersion = $versions[0].Name
    }
    Write-Host "Selected WDK version: $WdkVersion"

    Write-Host '=== ARM64 PlatformToolsets ==='
    Get-ChildItem 'C:\Program Files*\Microsoft Visual Studio\*\*\MSBuild\Microsoft\VC\*\Platforms\ARM64\PlatformToolsets' `
        -ErrorAction SilentlyContinue | Select-Object FullName | Out-Host

    $common = @(
        '/m', '/nr:false', '/v:minimal',
        "/p:WindowsTargetPlatformVersion=$WdkVersion",
        '/p:SignMode=Off', '/p:EnableInf2cat=false',
        '/p:ApiValidator_Enable=false', '/p:SpectreMitigation=false'
    )

    $failed = @()

    Write-Host "::group::build windows-sunxi.sln [$Configuration|ARM64]"
    & msbuild windows-sunxi.sln "/p:Configuration=$Configuration" /p:Platform=ARM64 @common
    if ($LASTEXITCODE -ne 0) {
        $failed += "windows-sunxi.sln ($Configuration|ARM64)"
    }
    Write-Host '::endgroup::'

    $standalone = @(
        @{ p='drivers/sunxi_dw_ufs/sunxi_dw_ufs.vcxproj';                       c=$Configuration; plat='ARM64' },
        @{ p='drivers/sunxi_iommu/sunxi_iommu.vcxproj';                          c=$Configuration; plat='ARM64' },
        @{ p='drivers/sunxi_watchdog/sunxi_watchdog.vcxproj';                    c=$Configuration; plat='ARM64' },
        @{ p='drivers/sunxi_optee/sunxi_optee.vcxproj';                        c=$Configuration; plat='ARM64' },
        @{ p='drivers/sunxi_musb/sunxi_musb.vcxproj';                               c=$Configuration; plat='ARM64' },
        @{ p='drivers/sunxi_gpu/umd/d3d12/sunxi_gpu_d3d12.vcxproj';             c=$Configuration; plat='ARM64' },
        @{ p='drivers/sunxi_gpu/umd/d3d12/sunxi_gpu_d3d12.vcxproj';             c=$Configuration; plat='Win32' },
        @{ p='umd/sunxi_video_mft/sunxi_ve_encoder.vcxproj';                    c=$Configuration; plat='ARM64' },
        @{ p='umd/sunxi_video_mft/sunxi_ve_encoder.vcxproj';                    c=$Configuration; plat='Win32' },
        @{ p='drivers/sunxi_gpu/tools/sunxi_gpu_probe/sunxi_gpu_probe.vcxproj'; c='Release';      plat='ARM64' }
    )

    foreach ($j in $standalone) {
        Write-Host "::group::build $($j.p) [$($j.c)|$($j.plat)]"
        & msbuild $j.p "/p:Configuration=$($j.c)" "/p:Platform=$($j.plat)" @common
        if ($LASTEXITCODE -ne 0) {
            $failed += "$($j.p) ($($j.c)|$($j.plat))"
        }
        Write-Host '::endgroup::'
    }

    if ($failed.Count -gt 0) {
        Write-Host "::error::Failed WDK builds: $($failed -join ', ')"
        exit 1
    }

    $stage = 'out\ci-wdk'
    New-Item -ItemType Directory -Force "$stage\arm64", "$stage\win32", "$stage\firmware", "$stage\inf" | Out-Null

    $arm64Dirs = @(
        "out\bin\ARM64\$Configuration",
        'out\bin\ARM64\Release',
        "out\A55\bin\ARM64\$Configuration",
        'out\A55\bin\ARM64\Release',
        "drivers\sunxi_gpu\umd\d3d12\out\ARM64\$Configuration"
    )
    foreach ($dir in $arm64Dirs) {
        if (Test-Path $dir) {
            Get-ChildItem $dir -Recurse -File -Include *.sys,*.dll,*.exe | ForEach-Object {
                Copy-Item $_.FullName "$stage\arm64\$($_.Name)" -Force
            }
            Get-ChildItem $dir -Recurse -File -Filter *.inf | ForEach-Object {
                Copy-Item $_.FullName "$stage\inf\$($_.Name)" -Force
            }
        }
    }

    $win32Dirs = @(
        "out\bin\Win32\$Configuration",
        "drivers\sunxi_gpu\umd\d3d12\out\Win32\$Configuration"
    )
    foreach ($dir in $win32Dirs) {
        if (Test-Path $dir) {
            Get-ChildItem $dir -Recurse -File -Include *.dll | ForEach-Object {
                Copy-Item $_.FullName "$stage\win32\$($_.Name)" -Force
            }
        }
    }

    Copy-Item 'drivers\sunxi_gpu\firmware\rogue_36.56.104.183_v1.fw' "$stage\firmware\" -Force
    Copy-Item 'drivers\sunxi_gpu\firmware\LICENSE.powervr' "$stage\firmware\" -Force
    Copy-Item 'drivers\aicsemi_aic8800\firmware\*.bin' "$stage\firmware\" -Force
    Copy-Item 'drivers\aicsemi_aic8800\firmware\LICENSE.aic' "$stage\firmware\" -Force

    $hdrOut = 'out\ci-wdk-headers'
    New-Item -ItemType Directory -Force $hdrOut | Out-Null
    $incRoot = Join-Path $kitsInc $WdkVersion
    $headers = @(
        'um\d3d10umddi.h', 'um\d3d12umddi.h', 'um\d3dumddi.h', 'um\dxgiddi.h', 'um\dxmini.h',
        'um\d3d11TokenizedProgramFormat.hpp',
        'shared\d3dkmddi.h', 'shared\d3dkmdt.h', 'shared\d3dkmthk.h', 'shared\d3dukmdt.h',
        'km\wmidata.h'
    )
    foreach ($h in $headers) {
        $src = Join-Path $incRoot $h
        if (-not (Test-Path $src)) {
            throw "Required WDK header missing: $src"
        }
        Copy-Item $src $hdrOut -Force
    }

    Write-Host '=== Staged WDK ARM64 binaries ==='
    Get-ChildItem "$stage\arm64" -File | Select-Object Name, Length | Out-Host
    Write-Host '=== Staged WDK Win32 binaries ==='
    Get-ChildItem "$stage\win32" -File | Select-Object Name, Length | Out-Host
} finally {
    Pop-Location
}

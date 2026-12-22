# SPDX-License-Identifier: GPL-2.0-or-later
[CmdletBinding()]
param (
    [ValidateSet('Debug', 'Release')][string]$Configuration = 'Debug',
    [string]$Project,
    [ValidatePattern('^10\.0\.\d+\.\d+$')][string]$WdkVersion = '10.0.28000.0',
    [switch]$CodeAnalysis,
    [switch]$Rebuild
)

$ErrorActionPreference = 'Stop'
$msbuildPath = $null
$msbuild = Get-Command MSBuild.exe -ErrorAction SilentlyContinue
if ($msbuild) {
    $msbuildPath = $msbuild.Source
} else {
    $vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
    if (Test-Path -LiteralPath $vswhere) {
        $msbuildPath = & $vswhere -latest -products '*' -requires Microsoft.Component.MSBuild -find 'MSBuild\Current\Bin\amd64\MSBuild.exe' |
            Select-Object -First 1
    }
}

if (!$msbuildPath) {
    throw 'MSBuild was not found. Open an EWDK BuildEnv shell or install Visual Studio with MSBuild and WDK integration.'
}

$repo = Split-Path -Parent $PSScriptRoot
$applyPatches = Join-Path $PSScriptRoot 'apply-patches.ps1'
if (Test-Path -LiteralPath $applyPatches) {
    & $applyPatches
}
if (!$Project) {
    $Project = Join-Path $repo 'windows-sunxi.sln'
}

$projectPath = (Resolve-Path -LiteralPath $Project).Path
$target = if ($Rebuild) { 'Rebuild' } else { 'Build' }
$arguments = @(
    $projectPath, '/m', '/nr:false', "/t:$target", '/p:Platform=ARM64',
    "/p:Configuration=$Configuration", "/p:WindowsTargetPlatformVersion=$WdkVersion",
    '/p:SignMode=Off', '/p:EnableInf2cat=false', '/v:minimal'
)
if ($CodeAnalysis) {
    $arguments += '/p:SunxiCodeAnalysis=true'
}

& $msbuildPath @arguments
if ($LASTEXITCODE -ne 0) {
    throw "ARM64 build failed (MSBuild exit code $LASTEXITCODE)."
}

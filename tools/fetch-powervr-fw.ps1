# SPDX-License-Identifier: GPL-2.0-or-later
# Fetch PowerVR Rogue BXM-4-64 MC1 firmware (BVNC 36.56.104.183) at build time
# from Imagination's upstream linux-firmware repository and verify its SHA-256.
param(
    [string]$OutDir = (Join-Path (Split-Path -Parent $PSScriptRoot) 'drivers\sunxi_gpu\firmware'),
    [string]$Url = $env:POWERVR_FW_URL
)

$ErrorActionPreference = 'Stop'
$fwName = 'rogue_36.56.104.183_v1.fw'
$expectedSha = '1DB1C399C17401D1F79D46C880DB81C724D748C784D4639433B076ABA2F9C0D2'
$dest = Join-Path $OutDir $fwName

if (-not (Test-Path $OutDir)) {
    New-Item -ItemType Directory -Force -Path $OutDir | Out-Null
}

if (Test-Path $dest) {
    $actual = (Get-FileHash -Algorithm SHA256 $dest).Hash.ToUpperInvariant()
    if ($actual -eq $expectedSha) {
        Write-Host "PowerVR firmware OK (cached): $dest"
        exit 0
    }
    Write-Warning "Existing $fwName has SHA256 $actual (expected $expectedSha); re-downloading."
}

$urls = @()
if ($Url) { $urls += $Url }
$urls += @(
    "https://gitlab.freedesktop.org/api/v4/projects/imagination%2Flinux-firmware/repository/files/powervr%2F$fwName/raw?ref=8a58f81883f7be458daa34e418cc4079f995b279",
    "https://gitlab.freedesktop.org/imagination/linux-firmware/-/raw/8a58f81883f7be458daa34e418cc4079f995b279/powervr/$fwName",
    "https://gitlab.freedesktop.org/imagination/linux-firmware/-/raw/powervr/powervr/$fwName"
)

[Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12
$tmp = "$dest.tmp"
$downloaded = $false
foreach ($u in $urls) {
    try {
        Write-Host "Fetching $fwName from $u ..."
        Invoke-WebRequest -Uri $u -OutFile $tmp -UseBasicParsing -TimeoutSec 30
        $actual = (Get-FileHash -Algorithm SHA256 $tmp).Hash.ToUpperInvariant()
        if ($actual -ne $expectedSha) {
            Remove-Item -Force $tmp -ErrorAction SilentlyContinue
            throw "SHA256 mismatch from ${u}: got $actual, expected $expectedSha"
        }
        Move-Item -Force $tmp $dest
        Write-Host "PowerVR firmware verified: $dest (SHA256 $actual)"
        $downloaded = $true
        break
    } catch {
        Remove-Item -Force $tmp -ErrorAction SilentlyContinue
        Write-Warning "Download failed from ${u}: $($_.Exception.Message)"
    }
}

if (-not $downloaded -and (Get-Command git -ErrorAction SilentlyContinue)) {
    $gitTmp = Join-Path ([IO.Path]::GetTempPath()) ("pvr-fw-" + [Guid]::NewGuid().ToString('N'))
    try {
        Write-Host "Fetching $fwName via git sparse-checkout from imagination/linux-firmware ..."
        & git clone --quiet --depth=1 --filter=blob:none --no-checkout --sparse -b powervr `
            https://gitlab.freedesktop.org/imagination/linux-firmware.git $gitTmp
        if ($LASTEXITCODE -eq 0) {
            & git -C $gitTmp sparse-checkout set --no-cone "/powervr/$fwName"
            & git -C $gitTmp checkout --quiet
            $src = Join-Path $gitTmp "powervr\$fwName"
            if (Test-Path $src) {
                $actual = (Get-FileHash -Algorithm SHA256 $src).Hash.ToUpperInvariant()
                if ($actual -ne $expectedSha) {
                    throw "SHA256 mismatch from git sparse-checkout: got $actual, expected $expectedSha"
                }
                Copy-Item -Force $src $dest
                Write-Host "PowerVR firmware verified via git: $dest (SHA256 $actual)"
                $downloaded = $true
            }
        }
    } catch {
        Write-Warning "Git sparse-checkout failed: $($_.Exception.Message)"
    } finally {
        Remove-Item -Recurse -Force $gitTmp -ErrorAction SilentlyContinue
    }
}

if (-not $downloaded) {
    throw "Unable to fetch $fwName. Provide it manually at $dest or set POWERVR_FW_URL."
}

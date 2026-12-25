# SPDX-License-Identifier: GPL-2.0-or-later
# Fetch all six AIC8800D80 USB firmware files at build time and verify their
# SHA-256 hashes. None of the binary firmware files are tracked in git.
# fw_adid_8800d80_u02.bin is fetched from upstream linux-firmware (LICENSE.aic)
# with radxa-pkg/aic8800 fallback; the five USB-specific firmware binaries are
# fetched from the pinned radxa-pkg/aic8800 commit.
param(
    [string]$OutDir = (Join-Path (Split-Path -Parent $PSScriptRoot) 'drivers\aicsemi_aic8800\firmware'),
    [string]$BaseUrl = $env:AIC8800_FW_BASE_URL
)

$ErrorActionPreference = 'Stop'
$linuxFwCommit = '8d279b943f1f55a9be0dfbe8df7329e4a233791f'
$radxaCommit = 'd0b8883ce132d1d80b81ba1677a62ddf1f1d2cd9'
$radxaBase = "https://raw.githubusercontent.com/radxa-pkg/aic8800/$radxaCommit/src/USB/driver_fw/fw/aic8800D80"

$files = @(
    @{
        Name = 'fw_adid_8800d80_u02.bin'
        Sha256 = 'A526CBD02FCDC495F049F3AD6B5933CB08CD984B16790C716A060D582FEE1A56'
        Urls = @(
            "https://gitlab.com/kernel-firmware/linux-firmware/-/raw/$linuxFwCommit/aic/aic8800d80/fw_adid_8800d80_u02.bin",
            "https://git.kernel.org/pub/scm/linux/kernel/git/firmware/linux-firmware.git/plain/aic/aic8800d80/fw_adid_8800d80_u02.bin?id=$linuxFwCommit",
            "$radxaBase/fw_adid_8800d80_u02.bin"
        )
    },
    @{
        Name = 'fmacfw_8800d80_u02.bin'
        Sha256 = '23F2BED2AC0E8F7BDA8F36DF7DEFD30D9B928C97867F6F0F01F28D89DD78D670'
        Urls = @("$radxaBase/fmacfw_8800d80_u02.bin")
    },
    @{
        Name = 'fmacfw_8800d80_h_u02.bin'
        Sha256 = 'C5C8C774DFAE93AED71F8DA7489E35159192135E4929591EA8A945B76DEBA6BD'
        Urls = @("$radxaBase/fmacfw_8800d80_h_u02.bin")
    },
    @{
        Name = 'fw_patch_8800d80_u02.bin'
        Sha256 = 'F0E2F5BBC17BC327CA7F1574FF55370DFD863D931514347BB4ABC18A74F6218F'
        Urls = @("$radxaBase/fw_patch_8800d80_u02.bin")
    },
    @{
        Name = 'fw_patch_8800d80_u02_ext0.bin'
        Sha256 = 'CA738F5EA5ACA6021C4F48B60FF35E835DFDAF072A8490E3BA8BA0A42440E3E5'
        Urls = @("$radxaBase/fw_patch_8800d80_u02_ext0.bin")
    },
    @{
        Name = 'fw_patch_table_8800d80_u02.bin'
        Sha256 = '9DECB77435B7E9713E33E32DA483D683B7329ED93B672B2D1B134031D7DA5F67'
        Urls = @("$radxaBase/fw_patch_table_8800d80_u02.bin")
    }
)

if (-not (Test-Path $OutDir)) {
    New-Item -ItemType Directory -Force -Path $OutDir | Out-Null
}

[Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12

foreach ($entry in $files) {
    $name = $entry.Name
    $expectedSha = $entry.Sha256
    $dest = Join-Path $OutDir $name

    if (Test-Path $dest) {
        $actual = (Get-FileHash -Algorithm SHA256 $dest).Hash
        if ($actual -eq $expectedSha) {
            Write-Host "AIC8800 firmware OK (cached): $name"
            continue
        }
        Write-Warning "Existing $name has SHA256 $actual (expected $expectedSha); re-downloading."
    }

    $urls = @()
    if ($BaseUrl) {
        $urls += "$($BaseUrl.TrimEnd('/'))/$name"
    }
    $urls += $entry.Urls

    $ok = $false
    $tmp = "$dest.tmp"
    foreach ($u in $urls) {
        try {
            Write-Host "Fetching $name from $u ..."
            Invoke-WebRequest -Uri $u -OutFile $tmp -UseBasicParsing -TimeoutSec 30
            $actual = (Get-FileHash -Algorithm SHA256 $tmp).Hash
            if ($actual -ne $expectedSha) { throw "SHA256 is $actual, expected $expectedSha" }
            Move-Item -Force $tmp $dest
            Write-Host "AIC8800 firmware verified: $name"
            $ok = $true
            break
        } catch {
            Remove-Item -Force $tmp -ErrorAction SilentlyContinue
            Write-Warning "Download failed from ${u}: $($_.Exception.Message)"
        }
    }
    if (-not $ok) {
        throw "Unable to fetch $name. Provide it manually at $dest or set AIC8800_FW_BASE_URL."
    }
}

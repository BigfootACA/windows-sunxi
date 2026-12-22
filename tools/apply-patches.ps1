# SPDX-License-Identifier: GPL-2.0-or-later
# Apply (or reverse with -Reverse) patches/<submodule-id>/*.patch to initialized submodules.
[CmdletBinding()]
param (
    [switch]$Reverse
)

$ErrorActionPreference = 'Stop'

$gitCmd = Get-Command git -ErrorAction SilentlyContinue
if (!$gitCmd) {
    throw 'git was not found in PATH.'
}

$root = Split-Path -Parent $PSScriptRoot
$gitmodules = Join-Path $root '.gitmodules'
if (!(Test-Path -LiteralPath $gitmodules)) {
    return
}

$lines = @(& git config --file $gitmodules --get-regexp '^submodule\..*\.path$')
if ($LASTEXITCODE -ne 0) {
    throw "Failed to read .gitmodules (git exit code $LASTEXITCODE)."
}

foreach ($line in $lines) {
    if ([string]::IsNullOrWhiteSpace($line)) {
        continue
    }
    $parts = $line -split '\s+', 2
    if ($parts.Count -lt 2) {
        continue
    }
    $submodule = $parts[1].Trim()
    $subPath = Join-Path $root $submodule
    if (!(Test-Path -LiteralPath (Join-Path $subPath '.git'))) {
        continue
    }

    $submodId = $submodule -replace '[/\\]', '-'
    $patchDir = Join-Path (Join-Path $root 'patches') $submodId
    if (!(Test-Path -LiteralPath $patchDir -PathType Container)) {
        continue
    }

    $patches = @(Get-ChildItem -LiteralPath $patchDir -File -Filter '*.patch' | Sort-Object Name)
    if ($patches.Count -eq 0) {
        continue
    }

    if ($Reverse) {
        [Array]::Reverse($patches)
        foreach ($patch in $patches) {
            $relPatch = "patches/$submodId/$($patch.Name)"
            & git -C $subPath apply --check $patch.FullName 2>$null
            if ($LASTEXITCODE -eq 0) {
                continue
            }
            & git -C $subPath apply --reverse --check $patch.FullName 2>$null
            if ($LASTEXITCODE -eq 0) {
                Write-Output "Revert $relPatch from $submodule"
                & git -C $subPath apply --reverse $patch.FullName
                if ($LASTEXITCODE -ne 0) {
                    throw "git apply --reverse failed for $relPatch (exit code $LASTEXITCODE)."
                }
            } else {
                throw "Failed to revert $relPatch from $submodule."
            }
        }
    } else {
        foreach ($patch in $patches) {
            $relPatch = "patches/$submodId/$($patch.Name)"
            & git -C $subPath apply --reverse --check $patch.FullName 2>$null
            if ($LASTEXITCODE -eq 0) {
                continue
            }
            Write-Output "Apply $relPatch to $submodule"
            & git -C $subPath apply $patch.FullName
            if ($LASTEXITCODE -ne 0) {
                throw "git apply failed for $relPatch (exit code $LASTEXITCODE)."
            }
        }
    }
}

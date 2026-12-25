# SPDX-License-Identifier: GPL-2.0-or-later
# Checks firmware files against usb-firmware.csv: all that the driver loads for
# a chip, or those of one AIC8800D80 firmware.
[CmdletBinding()]
param([Parameter(Mandatory)][string]$Directory,
      [Parameter(Mandatory)][ValidateSet('U02','H-U02','U02-IPC','H-U02-IPC','8800','DCDW','DLN','D80','D80N','D80X2')][string]$Profile)
$ErrorActionPreference = 'Stop'
$images = @{
    'U02'='fmacfw_8800d80_u02.bin'
    'H-U02'='fmacfw_8800d80_h_u02.bin'
    'U02-IPC'='fmacfw_8800d80_u02_ipc.bin'
    'H-U02-IPC'='fmacfw_8800d80_h_u02_ipc.bin'
}
$manifest = Import-Csv -LiteralPath (Join-Path $PSScriptRoot 'usb-firmware.csv')
$chip = if ($images.ContainsKey($Profile)) { 'D80' } else { $Profile }
foreach ($entry in $manifest) {
    if ($entry.Chip -ne $chip) { continue }
    if ($images.ContainsKey($Profile)) {
        if ($entry.File.StartsWith('fmacfw_') -and $entry.File -ne $images[$Profile]) { continue }
    } elseif (-not $entry.Abi) { continue }
    $path = Join-Path $Directory $entry.File
    $stream = [IO.File]::OpenRead($path)
    try {
        if ($stream.Length -ne [int]$entry.Bytes) { throw "Unexpected size: $path" }
        $hash = (Get-FileHash -InputStream $stream -Algorithm SHA256).Hash
        if ($hash -ne $entry.SHA256) { throw "Unexpected SHA-256: $path" }
        [pscustomobject]@{Name=$entry.File;Bytes=$stream.Length;SHA256=$hash}
    } finally { $stream.Dispose() }
}

# SPDX-License-Identifier: GPL-2.0-or-later
<#
.SYNOPSIS
Lists, authorizes or removes exact VPMN executables for the installed VIP9000 driver.
.DESCRIPTION
The list is stored in the device software key. Changes need administrator rights.
Supply a SHA-256 obtained from a trusted source for a reviewed V3 graph.
#>
[CmdletBinding(DefaultParameterSetName='List', SupportsShouldProcess)]
param(
    [Parameter(ParameterSetName='Add', Mandatory)]
    [string]$Model,
    [Parameter(ParameterSetName='Add', Mandatory)]
    [Parameter(ParameterSetName='Remove', Mandatory)]
    [ValidatePattern('^[0-9a-fA-F]{64}$')]
    [string]$Sha256,
    [Parameter(ParameterSetName='Remove', Mandatory)]
    [switch]$Remove,
    [string]$InstanceId = 'ACPI\RADXA920\0'
)
Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
$keyName = (Get-PnpDeviceProperty -InstanceId $InstanceId -KeyName DEVPKEY_Device_Driver).Data
$service = (Get-PnpDeviceProperty -InstanceId $InstanceId -KeyName DEVPKEY_Device_Service).Data
if ($service -ne 'sunxi_vivante_npu' -or $keyName -notmatch '^\{f01a9d53-3ff6-48d2-9f97-c8a7004be10c\}\\[0-9]{4}$') {
    throw 'Select a VIP9000 compute accelerator with the Sunxi driver installed.'
}
$registryPath = "SYSTEM\CurrentControlSet\Control\Class\$keyName"
$adding = $PSCmdlet.ParameterSetName -eq 'Add'
if ($adding) {
    $file = Get-Item -LiteralPath $Model
    if ($file.Length -lt 592 -or $file.Length -gt 6MB) { throw 'Unexpected NBG file size' }
    $raw = [IO.File]::ReadAllBytes($file.FullName)
    $sha = [Security.Cryptography.SHA256]::Create()
    try { $hash = [BitConverter]::ToString($sha.ComputeHash($raw)).Replace('-','') }
    finally { $sha.Dispose() }
    if ($hash -ne $Sha256) { throw 'The file does not match the approved digest' }
    if ([BitConverter]::ToUInt32($raw,0) -ne 0x4e4d5056 -or
        [BitConverter]::ToUInt32($raw,4) -notin @(0x1001e,0x10020) -or
        [BitConverter]::ToUInt32($raw,8) -ne 0x1000003b) {
        throw 'Expected a supported V3 graph for CID 0x1000003b'
    }
}
$change = $adding -or $Remove
$driver = [Microsoft.Win32.Registry]::LocalMachine.OpenSubKey($registryPath, $change)
if (-not $driver) { throw 'Could not open the driver key' }
try {
    [byte[]]$data = $driver.GetValue('NbgSha256', [byte[]]@())
    if ($data.Length % 32 -ne 0 -or $data.Length -gt 512) { throw 'Malformed graph digest list' }
    $keys = @(for ($i = 0; $i -lt $data.Length; $i += 32) {
        [BitConverter]::ToString($data, $i, 32).Replace('-','')
    })
    if ($adding -and $Sha256 -notin $keys) {
        if ($keys.Count -ge 16) { throw 'The list already contains 16 entries' }
        $keys += $Sha256.ToUpperInvariant()
    }
    if ($Remove) { $keys = @($keys | Where-Object { $_ -ne $Sha256 }) }
    if ($change -and $PSCmdlet.ShouldProcess($InstanceId, "Update approved NBG digests ($Sha256)")) {
        if ($keys.Count -eq 0) { $driver.DeleteValue('NbgSha256', $false) }
        else {
            $bytes = [byte[]]@(foreach ($key in $keys) {
                for ($j = 0; $j -lt 64; $j += 2) { [Convert]::ToByte($key.Substring($j,2),16) }
            })
            $driver.SetValue('NbgSha256', $bytes, [Microsoft.Win32.RegistryValueKind]::Binary)
        }
    }
    $keys
}
finally { $driver.Dispose() }

# SPDX-License-Identifier: GPL-2.0-or-later
[CmdletBinding()]
param(
    [Parameter(Mandatory)][ValidateNotNullOrEmpty()][string]$BluetoothInstanceId,
    [Parameter(Mandatory)][ValidateNotNullOrEmpty()][string]$WlanInstanceId,
    [Parameter(Mandatory)][ValidateNotNullOrEmpty()][string]$PowerProviderInstanceId,
    [Parameter(Mandatory)][ValidateNotNullOrEmpty()][string]$ExpectedUsbLocationPath
)

Set-StrictMode -Version Latest

function Get-ExactPresentDevice {
    param([Parameter(Mandatory)][string]$InstanceId)

    $matches = @(Get-PnpDevice -PresentOnly -InstanceId $InstanceId -ErrorAction Stop |
        Where-Object { $_.InstanceId -ieq $InstanceId })
    if ($matches.Count -ne 1) {
        throw "Expected one present devnode for '$InstanceId'."
    }

    $properties = @{}
    Get-PnpDeviceProperty -InstanceId $matches[0].InstanceId -ErrorAction Stop |
        ForEach-Object {
            if ($_.InstanceId -ieq $InstanceId) {
                $properties[$_.KeyName] = $_.Data
            }
        }
    [pscustomobject]@{
        InstanceId    = $matches[0].InstanceId
        Status        = $matches[0].Status
        HardwareIds   = @($properties['DEVPKEY_Device_HardwareIds'] | Where-Object { $_ })
        CompatibleIds = @($properties['DEVPKEY_Device_CompatibleIds'] | Where-Object { $_ })
        Service       = [string]$properties['DEVPKEY_Device_Service']
        Parent        = [string]$properties['DEVPKEY_Device_Parent']
        LocationPaths = @($properties['DEVPKEY_Device_LocationPaths'] | Where-Object { $_ })
    }
}

$bluetooth = Get-ExactPresentDevice -InstanceId $BluetoothInstanceId
$wlan = Get-ExactPresentDevice -InstanceId $WlanInstanceId
$provider = Get-ExactPresentDevice -InstanceId $PowerProviderInstanceId

$radioClass = 'USB\Class_E0&SubClass_01&Prot_01'
$operationalWlan = 'USB\VID_A69C&PID_8D81&MI_02'
$composite = $null
$sharedParent = $bluetooth.InstanceId -ine $wlan.InstanceId -and
    $bluetooth.Parent -and $bluetooth.Parent -ieq $wlan.Parent
if ($sharedParent) {
    $composite = Get-ExactPresentDevice -InstanceId $bluetooth.Parent
}

$checks = [ordered]@{
    BluetoothInbox = $bluetooth.InstanceId.StartsWith('USB\', [StringComparison]::OrdinalIgnoreCase) -and
        $bluetooth.CompatibleIds -icontains $radioClass -and $bluetooth.Service -ieq 'BTHUSB'
    WlanOperationalCandidate = $wlan.HardwareIds -icontains $operationalWlan
    SharedUsbCompositeParent = $null -ne $composite -and
        $composite.HardwareIds -icontains 'USB\VID_A69C&PID_8D81' -and
        $composite.CompatibleIds -icontains 'USB\COMPOSITE' -and $composite.Service -ieq 'usbccgp'
    ExpectedUsbLocation = $null -ne $composite -and
        $composite.LocationPaths -icontains $ExpectedUsbLocationPath
    Radxa410Service = $provider.HardwareIds -icontains 'ACPI\RADXA410' -and
        $provider.Service -ieq 'sunxi_wireless_power'
}

[pscustomobject]@{
    # This is a PnP observation. It cannot authorize kernel power operations.
    DeviceEvidenceComplete = $checks.Values -inotcontains $false
    ProviderUsbRelation = 'Unverified'
    RecoveryReady = $false
    Checks = [pscustomobject]$checks
    Bluetooth = $bluetooth
    Wlan = $wlan
    UsbComposite = $composite
    PowerProvider = $provider
}

# SPDX-License-Identifier: GPL-2.0-or-later
$ErrorActionPreference = 'Stop'

$bt = 'USB\VID_A69C&PID_8D81&MI_05\FIXTURE'
$wifi = 'USB\VID_A69C&PID_8D81&MI_02\FIXTURE'
$combo = 'USB\VID_A69C&PID_8D81\FIXTURE'
$provider = 'ACPI\RADXA410\FIXTURE'
$port = 'FIXTURE#USBROOT(0)#USB(1)'
# Synthetic inputs. MI_05 and the port path are not observations from A7Z.
$devices = @{
    $bt       = @{ CompatibleIds = 'USB\Class_E0&SubClass_01&Prot_01'; Service = 'BTHUSB'; Parent = $combo }
    $wifi     = @{ HardwareIds = 'USB\VID_A69C&PID_8D81&MI_02'; Parent = $combo }
    $combo    = @{ HardwareIds = 'USB\VID_A69C&PID_8D81'; CompatibleIds = 'USB\COMPOSITE';
                    Service = 'usbccgp'; LocationPaths = $port }
    $provider = @{ HardwareIds = 'ACPI\RADXA410'; Service = 'sunxi_wireless_power' }
}

function Get-PnpDevice {
    param([switch]$PresentOnly, [string]$InstanceId, [string]$ErrorAction)
    if (-not $PresentOnly -or $ErrorAction -ne 'Stop') { throw 'Expected present-only query' }
    # Put an unrelated result first. The script must select the exact instance.
    [pscustomobject]@{ InstanceId = 'ACPI\RADXA410\OTHER'; Status = 'OK' }
    if ($devices.ContainsKey($InstanceId)) {
        [pscustomobject]@{ InstanceId = $InstanceId; Status = 'OK' }
    }
}

function Get-PnpDeviceProperty {
    param([string]$InstanceId, [string]$ErrorAction)
    if ($ErrorAction -ne 'Stop') { throw 'Expected terminating device property errors' }
    foreach ($property in $devices[$InstanceId].GetEnumerator()) {
        [pscustomobject]@{ InstanceId = $InstanceId; KeyName = 'DEVPKEY_Device_' + $property.Key;
                            Data = $property.Value }
    }
}

function Invoke-TopologyFixture {
    $script = Join-Path (Split-Path $PSScriptRoot -Parent) 'Get-A7zBluetoothTopology.ps1'
    $parameters = @{
        BluetoothInstanceId = $bt
        WlanInstanceId = $wifi
        PowerProviderInstanceId = $provider
        ExpectedUsbLocationPath = $port
    }
    & $script @parameters
}

function Assert-Fixture($Condition, $Message) {
    if (-not $Condition) { throw $Message }
}

$result = Invoke-TopologyFixture
Assert-Fixture ($result.DeviceEvidenceComplete -and !$result.RecoveryReady -and
    $result.ProviderUsbRelation -eq 'Unverified') 'PnP evidence must never authorize recovery'

$devices[$bt].Parent = 'USB\VID_A69C&PID_8D81\OTHER'
$result = Invoke-TopologyFixture
Assert-Fixture (!$result.DeviceEvidenceComplete -and !$result.Checks.SharedUsbCompositeParent) 'Reject different parent'
$devices[$bt].Parent = $combo

$devices[$combo].LocationPaths = 'FIXTURE#USBROOT(0)#USB(2)'
$result = Invoke-TopologyFixture
Assert-Fixture (!$result.DeviceEvidenceComplete -and !$result.Checks.ExpectedUsbLocation) 'Reject different port'
$devices[$combo].LocationPaths = $port

$devices[$wifi].HardwareIds = 'USB\VID_A69C&PID_8D80&MI_02'
$result = Invoke-TopologyFixture
Assert-Fixture (!$result.Checks.WlanOperationalCandidate -and !$result.RecoveryReady) 'Reject bootstrap device'
$devices[$wifi].HardwareIds = 'USB\VID_A69C&PID_8D81&MI_02'

$devices[$bt].Service = 'WinUSB'
$result = Invoke-TopologyFixture
Assert-Fixture (!$result.Checks.BluetoothInbox) 'Reject non-inbox binding'
$devices[$bt].Service = 'BTHUSB'

$devices.Remove($provider)
$missingRejected = $false
try { Invoke-TopologyFixture | Out-Null } catch {
    $missingRejected = $_.Exception.Message -like 'Expected one present devnode*'
}
Assert-Fixture $missingRejected 'Reject absent exact provider despite unrelated RADXA410 present'

'PASS: topology identity, different parent and port, bootstrap, inbox binding and missing exact provider'

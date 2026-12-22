# SPDX-License-Identifier: GPL-2.0-or-later
# Offline model for a synthetic 24-bit chain. This script performs no device I/O.
Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

function Get-TimingTicks {
    param(
        [int] $MinNs, [int] $TargetNs, [int] $MaxNs,
        [int] $ClockMinHz, [int] $ClockNomHz, [int] $ClockMaxHz,
        [int] $FieldBits
    )

    if ($MinNs -le 0 -or $TargetNs -lt $MinNs -or $MaxNs -lt $TargetNs -or
        $ClockMinHz -le 0 -or $ClockNomHz -lt $ClockMinHz -or
        $ClockMaxHz -lt $ClockNomHz -or $FieldBits -lt 1 -or $FieldBits -gt 13) {
        throw 'Invalid timing window or clock limits'
    }

    $nsPerSecond = [decimal]1000000000
    $first = [Math]::Max(1, [int][Math]::Ceiling($MinNs * [decimal]$ClockMaxHz / $nsPerSecond))
    $last = [Math]::Min(1 -shl $FieldBits, [int][Math]::Floor($MaxNs * [decimal]$ClockMinHz / $nsPerSecond))
    if ($first -gt $last) { throw 'No tick count fits the pulse window' }

    $target = [int][Math]::Round($TargetNs * [decimal]$ClockNomHz / $nsPerSecond)
    return [Math]::Min($last, [Math]::Max($first, $target))
}

function Get-FrameBound {
    param([int] $LedCount, [int] $ZeroTicks, [int] $OneTicks, [int] $ResetTicks, [int] $ClockMinHz)

    if ($LedCount -lt 1 -or $LedCount -gt 1024) { throw 'Invalid LED count' }
    $maxDataTicks = $LedCount * 24 * [Math]::Max($ZeroTicks, $OneTicks)
    $ticks = $maxDataTicks + $ResetTicks
    [pscustomobject]@{
        CountField = $LedCount - 1
        LengthField = $LedCount
        StorageBytes = $LedCount * 4
        WorstCaseSeconds = $ticks / [decimal]$ClockMinHz
    }
}

function Assert-Equal($Actual, $Expected, [string]$Case) {
    if ($Actual -cne $Expected) { throw "$Case expected $Expected, got $Actual" }
}

function Assert-Rejected([scriptblock]$Operation, [string]$ExpectedMessage) {
    try { $null = & $Operation }
    catch {
        Assert-Equal $_.Exception.Message $ExpectedMessage 'Rejection reason'
        return
    }
    throw "Expected rejection: $ExpectedMessage"
}

$clock = @{ ClockMinHz = 23760000; ClockNomHz = 24000000; ClockMaxHz = 24240000 }
$t0h = Get-TimingTicks @clock -MinNs 300 -TargetNs 333 -MaxNs 380 -FieldBits 5
$t0l = Get-TimingTicks @clock -MinNs 850 -TargetNs 917 -MaxNs 980 -FieldBits 6
$t1h = Get-TimingTicks @clock -MinNs 650 -TargetNs 708 -MaxNs 760 -FieldBits 6
$t1l = Get-TimingTicks @clock -MinNs 490 -TargetNs 542 -MaxNs 590 -FieldBits 5
$reset = Get-TimingTicks @clock -MinNs 300000 -TargetNs 303000 -MaxNs 325000 -FieldBits 13
Assert-Equal "$t0h,$t0l,$t1h,$t1l,$reset" '8,22,17,13,7272' 'Pulse ticks'
Assert-Equal (($t1h-1) -shl 21 -bor (($t1l-1) -shl 16) -bor (($t0h-1) -shl 6) -bor ($t0l-1)) 0x020C01D5 'Pulse fields'
Assert-Equal ($reset - 1) 7271 'Reset field'
Assert-Rejected { Get-TimingTicks @clock -MinNs 330 -TargetNs 333 -MaxNs 335 -FieldBits 5 } 'No tick count fits the pulse window'
Assert-Rejected { Get-TimingTicks @clock -MinNs 1390 -TargetNs 1400 -MaxNs 1450 -FieldBits 5 } 'No tick count fits the pulse window'
Assert-Rejected { Get-TimingTicks @clock -MinNs 0 -TargetNs 1 -MaxNs 2 -FieldBits 5 } 'Invalid timing window or clock limits'

$frame = Get-FrameBound 1024 ($t0h+$t0l) ($t1h+$t1l) $reset $clock.ClockMinHz
Assert-Equal $frame.CountField 1023 'Maximum count field'
Assert-Equal $frame.LengthField 1024 'Maximum length field'
Assert-Equal $frame.StorageBytes 4096 'Dword storage per full frame'
Assert-Equal ([int][Math]::Floor(1 / $frame.WorstCaseSeconds)) 31 'Synthetic ideal whole-frame budget'
Assert-Equal (Get-FrameBound 1 30 30 $reset $clock.ClockMinHz).CountField 0 'Single pixel count field'
Assert-Equal (Get-FrameBound 32 30 31 $reset $clock.ClockMinHz).StorageBytes 128 '32-pixel FIFO capacity'
Assert-Equal (Get-FrameBound 33 30 31 $reset $clock.ClockMinHz).StorageBytes 132 '33 pixels need refill'
Assert-Rejected { Get-FrameBound 0 30 30 $reset $clock.ClockMinHz } 'Invalid LED count'
Assert-Rejected { Get-FrameBound 1025 30 30 $reset $clock.ClockMinHz } 'Invalid LED count'

# The output selector permutes the canonical colour once. These are wire bytes,
# not MMIO register byte order, and each wire byte is emitted MSB first.
$canonical = @{ R = '12'; G = '34'; B = '56' }
$expected = [ordered]@{ GRB = '341256'; GBR = '345612'; RGB = '123456'; RBG = '125634'; BGR = '563412'; BRG = '561234' }
foreach ($entry in $expected.GetEnumerator()) {
    $actual = -join ($entry.Key.ToCharArray() | ForEach-Object { $canonical[[string]$_] })
    Assert-Equal $actual $entry.Value $entry.Key
}

'LEDC host-only timing, frame bounds and six wire-order fixtures passed'

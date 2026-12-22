# SPDX-License-Identifier: GPL-2.0-or-later
# Host-only packed Bayer and frame ownership fixtures. No capture or MMIO.
Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

function Get-RawLayout([int]$Bits, [int]$Width, [int]$Height, [uint64]$Stride,
                       [uint64]$Offset, [int]$FooterBytes, [uint64]$Capacity) {
    if ($Bits -notin 10,12) { throw 'Unsupported packed format' }
    $pixelsPerGroup = if ($Bits -eq 10) { 4 } else { 2 }
    if ($Width -lt $pixelsPerGroup -or $Width -gt 8192 -or $Width % $pixelsPerGroup -or
        $Height -lt 1 -or $Height -gt 8192) { throw 'Invalid packed frame dimensions' }
    $rowBytes = ($Width / $pixelsPerGroup) * ($pixelsPerGroup + 1)
    if ($Offset % 4 -or $Stride -lt $rowBytes -or $Stride % 4) { throw 'Invalid DMA stride or offset' }
    if ($FooterBytes -lt 0 -or $FooterBytes -gt 64 -or $FooterBytes % 4) { throw 'Invalid synthetic footer size' }

    # The widened calculation covers all possible UInt64 inputs at this height.
    $footerStart = [decimal]$Offset + [decimal]$Stride * $Height
    $end = $footerStart + $FooterBytes
    if ($end -gt [uint64]::MaxValue) { throw 'DMA extent overflow' }
    if ($end -gt $Capacity) { throw 'Frame exceeds allocation' }
    [pscustomobject]@{ RowBytes = [int]$rowBytes; FooterStart = [uint64]$footerStart; End = [uint64]$end }
}

function Read-PackedBayerRow([byte[]]$Row, [int]$Bits) {
    if ($Bits -notin 10,12) { throw 'Unsupported packed format' }
    $pixelsPerGroup = if ($Bits -eq 10) { 4 } else { 2 }
    $groupBytes = $pixelsPerGroup + 1
    if (!$Row.Length -or $Row.Length % $groupBytes) { throw 'Incomplete Bayer group' }
    $lowBits = $Bits - 8
    $mask = (1 -shl $lowBits) - 1
    for ($offset = 0; $offset -lt $Row.Length; $offset += $groupBytes) {
        $packedLow = $Row[$offset + $pixelsPerGroup]
        for ($index = 0; $index -lt $pixelsPerGroup; $index++) {
            ([int]$Row[$offset + $index] -shl $lowBits) -bor (($packedLow -shr ($index * $lowBits)) -band $mask)
        }
    }
}

function Get-FrameTime([uint64]$Counter, [uint64]$Epoch, [int]$ClockHz, [uint64]$Previous) {
    if ($ClockHz -le 0 -or $Counter -lt $Epoch) { throw 'Invalid timebase' }
    $time = [Math]::Floor(([decimal]$Counter - $Epoch) * 10000000 / $ClockHz)
    if ($time -gt [uint64]::MaxValue -or $time -lt $Previous) { throw 'Invalid frame time' }
    return [uint64]$time
}

function Update-Frame($Frame, [uint64]$Generation, [string]$Event, [bool]$Quiesced) {
    # Sequential fixture for transitions that a future driver must serialize.
    if ($Frame.Generation -ne $Generation) { throw 'Stale frame generation' }
    if ($Frame.State -eq 'Queued' -and $Event -eq 'Submit') {
        $Frame.State = 'InFlight'
        $Frame.Refs++
    } elseif ($Frame.State -eq 'Queued' -and $Event -eq 'Cancel') {
        $Frame.State = 'Cancelled'
    } elseif ($Frame.State -eq 'InFlight' -and $Event -eq 'Cancel') {
        $Frame.State = 'CancelPending'
    } elseif ($Frame.State -in 'InFlight','CancelPending' -and $Event -eq 'Retire' -and $Quiesced) {
        $Frame.State = if ($Frame.State -eq 'InFlight') { 'Ready' } else { 'Cancelled' }
        $Frame.Refs--
    } elseif ($Frame.State -in 'Ready','Cancelled' -and $Event -eq 'Release' -and $Frame.Refs -eq 1) {
        $Frame.Refs--
        $Frame.State = 'Released'
    } else {
        throw 'Unsafe frame transition'
    }
}

function Assert-Rejected([scriptblock]$Case, [string]$Reason) {
    try { $null = & $Case }
    catch { if ($_.Exception.Message -eq $Reason) { return }; throw }
    throw "Expected rejection: $Reason"
}

$raw10 = Get-RawLayout 10 8 3 12 4 16 56
$raw12 = Get-RawLayout 12 8 3 12 0 0 36
if ($raw10.RowBytes -ne 10 -or $raw10.FooterStart -ne 40 -or $raw10.End -ne 56 -or
    $raw12.RowBytes -ne 12 -or $raw12.End -ne 36) { throw 'RAW layout fixture mismatch' }
if ((@(Read-PackedBayerRow @(0x00,0x01,0x7f,0xff,0xe4) 10) -join ',') -cne '0,5,510,1023') { throw 'RAW10 sample mismatch' }
if ((@(Read-PackedBayerRow @(0x00,0xff,0xf1) 12) -join ',') -cne '1,4095') { throw 'RAW12 sample mismatch' }
Assert-Rejected { Read-PackedBayerRow @(1,2,3,4) 10 } 'Incomplete Bayer group'
Assert-Rejected { Get-RawLayout 10 6 3 12 4 16 56 } 'Invalid packed frame dimensions'
Assert-Rejected { Get-RawLayout 10 8 3 8 4 16 56 } 'Invalid DMA stride or offset'
Assert-Rejected { Get-RawLayout 10 8 3 12 2 16 56 } 'Invalid DMA stride or offset'
Assert-Rejected { Get-RawLayout 10 8 3 12 4 16 55 } 'Frame exceeds allocation'
Assert-Rejected { Get-RawLayout 12 8 3 12 4 68 256 } 'Invalid synthetic footer size'
Assert-Rejected { Get-RawLayout 12 8 3 ([uint64]::MaxValue-3) 4 0 ([uint64]::MaxValue) } 'DMA extent overflow'

if ((Get-FrameTime 25000 1000 24000000 0) -ne 10000) { throw 'Timebase fixture mismatch' }
Assert-Rejected { Get-FrameTime 999 1000 24000000 0 } 'Invalid timebase'
Assert-Rejected { Get-FrameTime 24000 1000 24000000 10000 } 'Invalid frame time'

$frame = [pscustomobject]@{ Generation = 2; State = 'Queued'; Refs = 1 }
Update-Frame $frame 2 Submit $false
Update-Frame $frame 2 Cancel $false
if ($frame.State -ne 'CancelPending' -or $frame.Refs -ne 2) { throw 'DMA lost its buffer reference' }
Assert-Rejected { Update-Frame $frame 1 Retire $true } 'Stale frame generation'
Assert-Rejected { Update-Frame $frame 2 Retire $false } 'Unsafe frame transition'
Assert-Rejected { Update-Frame $frame 2 Release $false } 'Unsafe frame transition'
Update-Frame $frame 2 Retire $true
if ($frame.State -ne 'Cancelled' -or $frame.Refs -ne 1) { throw 'Cancelled frame escaped to client' }
Assert-Rejected { Update-Frame $frame 2 Retire $true } 'Unsafe frame transition'
Update-Frame $frame 2 Release $true
if ($frame.State -ne 'Released' -or $frame.Refs -ne 0) { throw 'Frame reference leak' }

$frame = [pscustomobject]@{ Generation = 3; State = 'Queued'; Refs = 1 }
Update-Frame $frame 3 Cancel $false
Update-Frame $frame 3 Release $true
if ($frame.State -ne 'Released' -or $frame.Refs -ne 0) { throw 'Queued frame reference leak' }

'Camera host-only RAW10/RAW12, DMA layout, timestamp and cancellation fixtures passed'

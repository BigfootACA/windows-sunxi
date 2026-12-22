# SPDX-License-Identifier: GPL-2.0-or-later
# Offline media fixtures. No decoding, firmware, device, MMIO or DMA access.
Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

function Measure-LengthPrefixedSample([byte[]]$Bytes, [int]$Budget) {
    if ($Budget -lt 5 -or $Bytes.Length -lt 5 -or $Bytes.Length -gt $Budget) { throw 'Invalid sample length' }
    $position = 0
    $units = 0
    while ($position -lt $Bytes.Length) {
        if ($position -gt ($Bytes.Length - 4)) { throw 'Incomplete length prefix' }
        $size = [uint64]0
        for ($index = 0; $index -lt 4; $index++) {
            $size = 256 * $size + $Bytes[$position + $index]
        }
        $position += 4
        if ($size -eq 0 -or $size -gt ($Bytes.Length - $position)) { throw 'Invalid unit span' }
        if (++$units -gt 128) { throw 'Too many units' }
        $position += [int]$size
    }
    return $units
}

function Get-Yuv420Layout([string]$Format, [int]$Width, [int]$Height,
                           [uint64[]]$Offsets, [uint64[]]$Strides, [uint64]$Capacity) {
    if ($Format -notin 'NV12','I420') { throw 'Unsupported format' }
    if ($Width -lt 2 -or $Width -gt 8192 -or $Height -lt 2 -or $Height -gt 8192 -or
        $Width % 2 -or $Height % 2) { throw 'Invalid 4:2:0 dimensions' }
    $planeCount = if ($Format -eq 'NV12') { 2 } else { 3 }
    if ($Offsets.Count -ne $planeCount -or $Strides.Count -ne $planeCount) { throw 'Wrong plane count' }
    if ($Format -eq 'NV12' -and $Strides[0] -ne $Strides[1]) { throw 'NV12 stride mismatch' }
    $previousEnd = [decimal]0
    for ($plane = 0; $plane -lt $planeCount; $plane++) {
        $rows = if ($plane -eq 0) { $Height } else { $Height / 2 }
        $rowBytes = if ($plane -eq 0 -or $Format -eq 'NV12') { $Width } else { $Width / 2 }
        if ($Strides[$plane] -lt $rowBytes -or $Strides[$plane] % 4 -or $Offsets[$plane] % 4) {
            throw 'Invalid plane alignment or stride'
        }

        # Maximum UInt64 inputs times <=8192 rows fit exactly in Decimal.
        $offset = [decimal]$Offsets[$plane]
        $end = $offset + [decimal]$Strides[$plane] * $rows
        if ($end -gt [uint64]::MaxValue) { throw 'Plane extent overflow' }
        if ($offset -lt $previousEnd) { throw 'Overlapping or unordered planes' }
        if ($end -gt $Capacity) { throw 'Plane exceeds allocation' }
        $previousEnd = $end
        [pscustomobject]@{ Offset = $Offsets[$plane]; End = [uint64]$end; Stride = $Strides[$plane]
            Rows = $rows; RowBytes = $rowBytes }
    }
}

function Copy-I420ToNv12([byte[]]$Source, [byte[]]$Dest, [int]$Width, [int]$Height,
                        [uint64[]]$SrcOffsets, [uint64[]]$SrcStrides,
                        [uint64[]]$DstOffsets, [uint64[]]$DstStrides) {
    if ([Object]::ReferenceEquals($Source, $Dest)) { throw 'In-place conversion unsupported' }
    $src = @(Get-Yuv420Layout I420 $Width $Height $SrcOffsets $SrcStrides $Source.Length)
    $dst = @(Get-Yuv420Layout NV12 $Width $Height $DstOffsets $DstStrides $Dest.Length)
    for ($row = 0; $row -lt $Height; $row++) {
        $from = [int]($src[0].Offset + $row * $src[0].Stride)
        $to = [int]($dst[0].Offset + $row * $dst[0].Stride)
        [Array]::Copy($Source, $from, $Dest, $to, $Width)
    }
    for ($row = 0; $row -lt $Height / 2; $row++) {
        $fromU = [int]($src[1].Offset + $row * $src[1].Stride)
        $fromV = [int]($src[2].Offset + $row * $src[2].Stride)
        $to = [int]($dst[1].Offset + $row * $dst[1].Stride)
        for ($column = 0; $column -lt $Width / 2; $column++) {
            $Dest[$to + 2 * $column] = $Source[$fromU + $column]
            $Dest[$to + 2 * $column + 1] = $Source[$fromV + $column]
        }
    }
}

function Get-NextBufferOwner([string]$Owner, [string]$Event, [bool]$Synced, [bool]$Quiesced) {
    # Abstract non-coherent lifetime model. Sync/idle are trusted backend facts.
    if ($Owner -eq 'CPU' -and $Event -eq 'Submit' -and $Synced) { return 'Device' }
    if ($Owner -eq 'Device' -and $Event -eq 'Timeout') { return 'Quarantine' }
    if ($Owner -in 'Device','Quarantine' -and $Event -eq 'Reclaim' -and $Synced -and $Quiesced) { return 'CPU' }
    throw 'Unsafe buffer ownership transition'
}

function Assert-Rejected([scriptblock]$Case, [string]$Reason) {
    try { $null = & $Case }
    catch { if ($_.Exception.Message -eq $Reason) { return }; throw }
    throw "Expected rejection: $Reason"
}

# Opaque payload bytes exercise a four-byte length table, not AVC syntax.
if ((Measure-LengthPrefixedSample @(0,0,0,2,0x11,0x22,0,0,0,1,0x33) 128) -ne 2) { throw 'Sample fixture mismatch' }
Assert-Rejected { Measure-LengthPrefixedSample @(0,0,0,2,0x11) 128 } 'Invalid unit span'
Assert-Rejected { Measure-LengthPrefixedSample @(0,0,0,0,0x11) 128 } 'Invalid unit span'
Assert-Rejected { Measure-LengthPrefixedSample @(0,0,0,1,0x11,0) 128 } 'Incomplete length prefix'
Assert-Rejected { Measure-LengthPrefixedSample (@(0,0,0,1,0x11) * 129) 1024 } 'Too many units'
Assert-Rejected { Measure-LengthPrefixedSample (@(0,0,0,1,0x11) * 2) 9 } 'Invalid sample length'

[byte[]]$i420 = @(1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,80,81,0,0,82,83,0,0,160,161,0,0,162,163,0,0)
[byte[]]$nv12 = @(0xee) * 48
Copy-I420ToNv12 $i420 $nv12 4 4 @(0,16,24) @(4,4,4) @(0,32) @(8,8)
[byte[]]$known = @(1,2,3,4,238,238,238,238,5,6,7,8,238,238,238,238,9,10,11,12,238,238,238,238,13,14,15,16,238,238,238,238,80,160,81,161,238,238,238,238,82,162,83,163,238,238,238,238)
if ([BitConverter]::ToString($nv12) -cne [BitConverter]::ToString($known)) { throw 'CPU frame mismatch' }

Assert-Rejected { Get-Yuv420Layout NV12 3 4 @(0,16) @(4,4) 24 } 'Invalid 4:2:0 dimensions'
Assert-Rejected { Get-Yuv420Layout NV12 4 4 @(0,16) @(4,8) 32 } 'NV12 stride mismatch'
Assert-Rejected { Get-Yuv420Layout NV12 4 4 @(0,12) @(4,4) 32 } 'Overlapping or unordered planes'
Assert-Rejected { Get-Yuv420Layout NV12 4 4 @(0,16) @(4,4) 23 } 'Plane exceeds allocation'
Assert-Rejected { Get-Yuv420Layout I420 4 4 @(0,16) @(4,4) 32 } 'Wrong plane count'
Assert-Rejected { Get-Yuv420Layout I420 4 4 @(0,16,24) @(4,2,4) 32 } 'Invalid plane alignment or stride'
Assert-Rejected { Get-Yuv420Layout NV12 4 4 @(0,16) @(([uint64]::MaxValue-3),([uint64]::MaxValue-3)) ([uint64]::MaxValue) } 'Plane extent overflow'
Assert-Rejected { Copy-I420ToNv12 $i420 $i420 4 4 @(0,16,24) @(4,4,4) @(0,16) @(4,4) } 'In-place conversion unsupported'

if ((Get-NextBufferOwner CPU Submit $true $false) -ne 'Device' -or
    (Get-NextBufferOwner Device Timeout $false $false) -ne 'Quarantine' -or
    (Get-NextBufferOwner Quarantine Reclaim $true $true) -ne 'CPU') { throw 'Buffer ownership fixture mismatch' }
Assert-Rejected { Get-NextBufferOwner CPU Submit $false $false } 'Unsafe buffer ownership transition'
Assert-Rejected { Get-NextBufferOwner Quarantine Reclaim $true $false } 'Unsafe buffer ownership transition'
Assert-Rejected { Get-NextBufferOwner Device Reclaim $false $true } 'Unsafe buffer ownership transition'
'Cedar host-only sample length, NV12/I420 frame and buffer ownership fixtures passed'

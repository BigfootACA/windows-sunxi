# SPDX-License-Identifier: GPL-2.0-or-later
# Offline surface and CPU byte-copy model. No device, IOCTL or DMA access.
Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

function Get-SurfaceLayout([string]$Format, [int]$Width, [int]$Height,
                           [uint64]$Pitch, [uint64]$Offset, [uint64]$BackingBytes) {
    $formats = @{ Bgra8 = 4; Rgb565 = 2 }
    if (!$formats.ContainsKey($Format)) { throw 'Unsupported packed format' }
    if ($Width -lt 1 -or $Width -gt 7680 -or $Height -lt 1 -or $Height -gt 7680) {
        throw 'Invalid surface dimensions'
    }
    $pixelBytes = $formats[$Format]
    if ($Pitch -lt $Width * $pixelBytes -or $Pitch % $pixelBytes -or $Offset % $pixelBytes) {
        throw 'Invalid pitch or offset alignment'
    }

    # Widen before calculating a half-open range. With height <= 7680
    # all possible input products and sums fit losslessly in Decimal.
    $span = [decimal]$Pitch * $Height
    $limit = [decimal]$Offset + $span
    if ($limit -gt [uint64]::MaxValue) { throw 'Surface range overflow' }
    if ($limit -gt $BackingBytes) { throw 'Surface exceeds backing allocation' }
    return [pscustomobject]@{ Format = $Format; PixelBytes = $pixelBytes; Width = $Width
        Height = $Height; Pitch = $Pitch; Offset = $Offset; Limit = [uint64]$limit }
}

function Get-RectRange($Surface, [int]$X, [int]$Y, [int]$Width, [int]$Height) {
    $layout = $Surface.Layout
    if ($X -lt 0 -or $Y -lt 0 -or $Width -le 0 -or $Height -le 0 -or
        $X -gt $layout.Width -or $Y -gt $layout.Height -or
        $Width -gt ($layout.Width - $X) -or $Height -gt ($layout.Height - $Y)) {
        throw 'Rectangle exceeds surface'
    }
    $start = [decimal]$layout.Offset + [decimal]$layout.Pitch * $Y + $X * $layout.PixelBytes
    $rowBytes = $Width * $layout.PixelBytes
    $end = $start + [decimal]$layout.Pitch * ($Height - 1) + $rowBytes
    return [pscustomobject]@{ Start = [uint64]$start; End = [uint64]$end; RowBytes = $rowBytes }
}

function Register-TestSurface([hashtable]$Table, [guid]$Owner, $Backing, $Layout,
                              [bool]$CanRead, [bool]$CanWrite) {
    # Trusted fixture registration. Owner comes from the opened file context;
    # Backing identifies a validated allocation, never request data.
    $handle = [guid]::NewGuid()
    if ($Layout.Limit -gt $Backing.Bytes.Length) { throw 'Layout was not validated for this backing' }
    $Table.Add($handle, [pscustomobject]@{ Owner = $Owner; Backing = $Backing; Layout = $Layout
        CanRead = $CanRead; CanWrite = $CanWrite })
    return $handle
}

function Resolve-TestSurface([hashtable]$Table, [guid]$Owner, [guid]$Handle, [bool]$Write) {
    if ($Handle -eq [guid]::Empty -or !$Table.ContainsKey($Handle)) { throw 'Surface handle denied' }
    $surface = $Table[$Handle]
    if ($surface.Owner -ne $Owner -or ($Write -and !$surface.CanWrite) -or (!$Write -and !$surface.CanRead)) {
        throw 'Surface handle denied'
    }
    return $surface
}

function Copy-Rectangle([hashtable]$Table, [guid]$Owner, [guid]$ReadHandle, [guid]$WriteHandle,
                        [int]$SrcX, [int]$SrcY, [int]$DstX, [int]$DstY, [int]$Width, [int]$Height) {
    $source = Resolve-TestSurface $Table $Owner $ReadHandle $false
    $dest = Resolve-TestSurface $Table $Owner $WriteHandle $true
    if ($source.Layout.Format -ne $dest.Layout.Format) { throw 'Format conversion is outside this model' }
    $read = Get-RectRange $source $SrcX $SrcY $Width $Height
    $write = Get-RectRange $dest $DstX $DstY $Width $Height

    # Comparing bounding intervals also rejects some disjoint rows when
    # strides leave holes. That false positive is deliberate.
    if ($source.Backing.Id -eq $dest.Backing.Id -and $read.Start -lt $write.End -and $write.Start -lt $read.End) {
        throw 'Aliasing copy denied'
    }
    for ($row = 0; $row -lt $Height; $row++) {
        $readAt = [int]($read.Start + $source.Layout.Pitch * $row)
        $writeAt = [int]($write.Start + $dest.Layout.Pitch * $row)
        [Array]::Copy($source.Backing.Bytes, $readAt, $dest.Backing.Bytes, $writeAt, $read.RowBytes)
    }
}

function Assert-Rejected([scriptblock]$Case, [string]$Reason) {
    try { $null = & $Case }
    catch { if ($_.Exception.Message -eq $Reason) { return }; throw }
    throw "Expected rejection: $Reason"
}

$surfaces = @{}
$client = [guid]::NewGuid()
$other = [guid]::NewGuid()
$layout = Get-SurfaceLayout Bgra8 3 2 16 4 40
$src = [pscustomobject]@{ Id = [guid]::NewGuid(); Bytes = [byte[]](0..39) }
$dst = [pscustomobject]@{ Id = [guid]::NewGuid(); Bytes = [byte[]](@(0xee) * 40) }
$read = Register-TestSurface $surfaces $client $src $layout $true $false
$write = Register-TestSurface $surfaces $client $dst $layout $false $true
$alias = Register-TestSurface $surfaces $client $src $layout $true $true
$foreign = Register-TestSurface $surfaces $other $dst $layout $false $true
$rgb565 = Register-TestSurface $surfaces $client $dst (Get-SurfaceLayout Rgb565 3 2 8 4 40) $false $true

Copy-Rectangle $surfaces $client $read $write 1 0 0 0 2 2
$expected = [byte[]](@(0xee) * 40)
[Array]::Copy([byte[]](8..15),0,$expected,4,8)
[Array]::Copy([byte[]](24..31),0,$expected,20,8)
if ([BitConverter]::ToString($dst.Bytes) -cne [BitConverter]::ToString($expected)) { throw 'CPU rectangle fixture mismatch' }

Assert-Rejected { Copy-Rectangle $surfaces $client $read $alias 0 0 1 0 2 2 } 'Aliasing copy denied'
Assert-Rejected { Copy-Rectangle $surfaces $client $read $foreign 0 0 0 0 1 1 } 'Surface handle denied'
Assert-Rejected { Copy-Rectangle $surfaces $client $read $read 0 0 0 0 1 1 } 'Surface handle denied'
Assert-Rejected { Copy-Rectangle $surfaces $client $write $write 0 0 0 0 1 1 } 'Surface handle denied'
Assert-Rejected { Copy-Rectangle $surfaces $client $read $rgb565 0 0 0 0 1 1 } 'Format conversion is outside this model'
Assert-Rejected { Copy-Rectangle $surfaces $client $read $write 1 0 0 0 3 2 } 'Rectangle exceeds surface'
Assert-Rejected { Copy-Rectangle $surfaces $client $read $write -1 0 0 0 1 1 } 'Rectangle exceeds surface'
Assert-Rejected { Copy-Rectangle $surfaces $client $read $write 0 0 0 0 0 1 } 'Rectangle exceeds surface'
$surfaces.Remove($read)
Assert-Rejected { Copy-Rectangle $surfaces $client $read $write 0 0 0 0 1 1 } 'Surface handle denied'
Assert-Rejected { Copy-Rectangle $surfaces $client ([guid]::Empty) $write 0 0 0 0 1 1 } 'Surface handle denied'

Assert-Rejected { Get-SurfaceLayout NV12 4 4 16 0 64 } 'Unsupported packed format'
Assert-Rejected { Get-SurfaceLayout Bgra8 7681 1 30724 0 30724 } 'Invalid surface dimensions'
Assert-Rejected { Get-SurfaceLayout Bgra8 3 2 8 0 40 } 'Invalid pitch or offset alignment'
Assert-Rejected { Get-SurfaceLayout Bgra8 3 2 16 2 40 } 'Invalid pitch or offset alignment'
Assert-Rejected { Get-SurfaceLayout Bgra8 3 2 16 4 35 } 'Surface exceeds backing allocation'
Assert-Rejected { Get-SurfaceLayout Bgra8 3 2 ([uint64]::MaxValue - 3) 4 ([uint64]::MaxValue) } 'Surface range overflow'

'G2D host-only layout, ownership, alias and CPU byte-copy fixtures passed'

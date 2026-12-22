# SPDX-License-Identifier: GPL-2.0-or-later
# Host-only tensor and request lifetime fixtures. No executable graph or I/O.
Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

function Get-TensorExtent([string]$Type, [int[]]$Shape, [uint64[]]$Strides,
                          [uint64]$Offset, [uint64]$Capacity) {
    $sizes = @{ Int8 = 1; UInt8 = 1; Int32 = 4 }
    if (!$sizes.ContainsKey($Type)) { throw 'Unsupported tensor type' }
    if ($Shape.Count -lt 1 -or $Shape.Count -gt 4 -or $Shape.Count -ne $Strides.Count) {
        throw 'Invalid tensor rank'
    }
    $elementSize = $sizes[$Type]
    if ($Offset % $elementSize) { throw 'Unaligned tensor base' }
    $extent = [decimal]$elementSize
    for ($axis = $Shape.Count - 1; $axis -ge 0; $axis--) {
        if ($Shape[$axis] -lt 1 -or $Shape[$axis] -gt 65535) { throw 'Invalid tensor dimension' }
        $stride = [decimal]$Strides[$axis]
        if ($stride -lt $extent -or $Strides[$axis] % $elementSize) { throw 'Aliased or unaligned tensor stride' }
        # With the dimension cap this widening covers every UInt64 input.
        # Check overflow before accepting another outer axis.
        $extent += ($Shape[$axis] - 1) * $stride
        if ($extent -gt [uint64]::MaxValue) { throw 'Tensor extent overflow' }
    }
    $end = [decimal]$Offset + $extent
    if ($end -gt [uint64]::MaxValue) { throw 'Tensor extent overflow' }
    if ($end -gt $Capacity) { throw 'Tensor exceeds registered allocation' }
    return [uint64]$end
}

function Invoke-Int8Dot([sbyte[]]$Left, [sbyte[]]$Right, [sbyte]$LeftZero, [sbyte]$RightZero) {
    if ($Left.Count -lt 1 -or $Left.Count -gt 256 -or $Left.Count -ne $Right.Count) {
        throw 'Invalid dot-product shape'
    }
    # A fixture cap of 256 bounds the maximum signed-32-bit accumulation.
    [int]$sum = 0
    for ($index = 0; $index -lt $Left.Count; $index++) {
        $sum += ([int]$Left[$index] - $LeftZero) * ([int]$Right[$index] - $RightZero)
    }
    return $sum
}

function Resolve-TestAllocation([hashtable]$Handles, [guid]$Owner, [guid]$Handle, [bool]$Write) {
    if ($Handle -eq [guid]::Empty -or !$Handles.ContainsKey($Handle)) { throw 'Allocation handle denied' }
    $allocation = $Handles[$Handle]
    if ($allocation.Owner -ne $Owner -or ($Write -and !$allocation.CanWrite)) { throw 'Allocation handle denied' }
    return $allocation
}

function Get-JobState($Job, [guid]$Owner, [uint64]$Generation, [string]$Event, [bool]$Quiesced) {
    if ($Job.Owner -ne $Owner) { throw 'Job owner mismatch' }
    if ($Job.Generation -ne $Generation) { throw 'Job generation mismatch' }
    switch ($Event) {
        'Cancel' {
            if ($Job.State -eq 'Queued') { return 'Cancelled' }
            if ($Job.State -eq 'Submitted') { return 'CancelPending' }
        }
        'Retire' {
            if ($Quiesced -and $Job.State -eq 'Submitted') { return 'Completed' }
            if ($Quiesced -and $Job.State -eq 'CancelPending') { return 'Cancelled' }
        }
    }
    throw 'Unsafe job transition'
}

function Assert-Rejected([scriptblock]$Case, [string]$Reason) {
    try { $null = & $Case }
    catch { if ($_.Exception.Message -eq $Reason) { return }; throw }
    throw "Expected rejection: $Reason"
}

if ((Get-TensorExtent Int8 @(1,3,4,5) @(128,32,8,1) 0 96) -ne 93 -or
    (Get-TensorExtent Int32 @(2,2) @(16,4) 4 28) -ne 28) { throw 'Tensor extent fixture mismatch' }
Assert-Rejected { Get-TensorExtent Float32 @(2) @(4) 0 8 } 'Unsupported tensor type'
Assert-Rejected { Get-TensorExtent Int8 @(0,4) @(4,1) 0 16 } 'Invalid tensor dimension'
Assert-Rejected { Get-TensorExtent Int8 @(2,4) @(4) 0 16 } 'Invalid tensor rank'
Assert-Rejected { Get-TensorExtent Int8 @(2,4) @(3,1) 0 16 } 'Aliased or unaligned tensor stride'
Assert-Rejected { Get-TensorExtent Int8 @(2,4) @(0,1) 0 16 } 'Aliased or unaligned tensor stride'
Assert-Rejected { Get-TensorExtent Int32 @(2) @(4) 2 16 } 'Unaligned tensor base'
Assert-Rejected { Get-TensorExtent Int8 @(3,4) @(8,1) 0 19 } 'Tensor exceeds registered allocation'
Assert-Rejected { Get-TensorExtent Int8 @(3) @([uint64]::MaxValue) 0 ([uint64]::MaxValue) } 'Tensor extent overflow'
Assert-Rejected { Get-TensorExtent Int8 @(2) @(1) ([uint64]::MaxValue) ([uint64]::MaxValue) } 'Tensor extent overflow'
if ((Invoke-Int8Dot @(3,-4,8) @(2,7,-2) 1 -1) -ne -41) { throw 'CPU dot-product fixture mismatch' }

$owner = [guid]::NewGuid()
$other = [guid]::NewGuid()
$handle = [guid]::NewGuid()
$handles = @{}
$handles.Add($handle, [pscustomobject]@{ Owner = $owner; CanWrite = $false; Capacity = 64 })
if ((Resolve-TestAllocation $handles $owner $handle $false).Capacity -ne 64) { throw 'Allocation resolution mismatch' }
Assert-Rejected { Resolve-TestAllocation $handles $other $handle $false } 'Allocation handle denied'
Assert-Rejected { Resolve-TestAllocation $handles $owner $handle $true } 'Allocation handle denied'
$handles.Remove($handle)
Assert-Rejected { Resolve-TestAllocation $handles $owner $handle $false } 'Allocation handle denied'
Assert-Rejected { Resolve-TestAllocation $handles $owner ([guid]::Empty) $false } 'Allocation handle denied'

$job = [pscustomobject]@{ Owner = $owner; Generation = 3; State = 'Queued' }
if ((Get-JobState $job $owner 3 Cancel $false) -ne 'Cancelled') { throw 'Queued cancellation mismatch' }
$job.State = 'Submitted'
Assert-Rejected { Get-JobState $job $other 3 Cancel $false } 'Job owner mismatch'
$job.State = Get-JobState $job $owner 3 Cancel $false
if ($job.State -ne 'CancelPending') { throw 'Submitted cancellation mismatch' }
Assert-Rejected { Get-JobState $job $owner 3 Retire $false } 'Unsafe job transition'
Assert-Rejected { Get-JobState $job $owner 2 Retire $true } 'Job generation mismatch'
$job.State = Get-JobState $job $owner 3 Retire $true
if ($job.State -ne 'Cancelled') { throw 'Cancelled retirement mismatch' }
Assert-Rejected { Get-JobState $job $owner 3 Retire $true } 'Unsafe job transition'

'NPU host-only tensor extent, CPU dot product, handle and cancellation fixtures passed'

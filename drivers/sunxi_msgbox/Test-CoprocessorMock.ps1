# SPDX-License-Identifier: GPL-2.0-or-later
# Logical host model. No wire format, hardware channel, mailbox or firmware calls.
Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

function New-MockRequest($Lease, [guid]$Owner, [string]$Endpoint, [uint64]$Generation,
                         [uint64]$Offset, [uint64]$Length, [uint64]$Now, [uint64]$Budget) {
    if ($Owner -ne $Lease.Owner -or $Endpoint -cne $Lease.Endpoint) { throw 'Endpoint lease denied' }
    if (!$Generation -or $Generation -le $Lease.LastGeneration -or $Lease.Active) { throw 'Generation unavailable' }
    if (!$Length -or $Offset -gt $Lease.Capacity -or $Length -gt ($Lease.Capacity - $Offset)) {
        throw 'Invalid relative message range'
    }
    if (!$Budget -or $Budget -gt 100 -or $Now -gt ([uint64]::MaxValue - $Budget)) { throw 'Invalid mock deadline' }

    $Lease.LastGeneration = $Generation
    $Lease.Active = $true
    [pscustomobject]@{
        Endpoint = $Endpoint; Generation = $Generation; Offset = $Offset; Length = $Length
        Deadline = [uint64]($Now + $Budget); State = 'Outstanding'; Retained = $true
    }
}

function Update-MockRequest($Lease, $Request, [uint64]$Generation, [uint64]$Now,
                            [string]$Event, [bool]$Drained) {
    if ($Request.Generation -ne $Generation -or $Request.Generation -ne $Lease.LastGeneration) {
        throw 'Stale reply'
    }
    if ($Request.State -eq 'Outstanding' -and $Now -ge $Request.Deadline) {
        $Request.State = 'Expired'
    }
    if ($Event -eq 'Reply' -and $Request.State -eq 'Outstanding' -and $Drained) {
        $Request.State = 'Completed'
    } elseif ($Event -eq 'Cancel' -and $Request.State -eq 'Outstanding') {
        $Request.State = 'Cancelled'
    } elseif ($Event -eq 'Retire' -and $Request.State -in 'Expired','Cancelled' -and $Drained) {
        $Request.State = 'Retired'
    } elseif ($Event -eq 'CheckDeadline' -and $Request.State -eq 'Expired') {
        return
    } else {
        throw 'Invalid mock transition'
    }
    if ($Request.State -in 'Completed','Retired') {
        $Request.Retained = $false
        $Lease.Active = $false
    }
}

function Assert-Rejected([scriptblock]$Case, [string]$Reason) {
    try { $null = & $Case }
    catch { if ($_.Exception.Message -eq $Reason) { return }; throw }
    throw "Expected rejection: $Reason"
}

$owner = [guid]::NewGuid()
$other = [guid]::NewGuid()
$lease = [pscustomobject]@{ Owner = $owner; Endpoint = 'fixture'; Capacity = [uint64]128
    LastGeneration = [uint64]0; Active = $false }
Assert-Rejected { New-MockRequest $lease $other fixture 1 0 16 5 10 } 'Endpoint lease denied'
Assert-Rejected { New-MockRequest $lease $owner unknown 1 0 16 5 10 } 'Endpoint lease denied'
Assert-Rejected { New-MockRequest $lease $owner fixture 1 ([uint64]::MaxValue) 16 5 10 } 'Invalid relative message range'
Assert-Rejected { New-MockRequest $lease $owner fixture 1 120 16 5 10 } 'Invalid relative message range'
Assert-Rejected { New-MockRequest $lease $owner fixture 1 0 0 5 10 } 'Invalid relative message range'
Assert-Rejected { New-MockRequest $lease $owner fixture 1 0 16 ([uint64]::MaxValue) 10 } 'Invalid mock deadline'

$first = New-MockRequest $lease $owner fixture 1 112 16 5 10
Assert-Rejected { New-MockRequest $lease $owner fixture 2 0 16 6 10 } 'Generation unavailable'
Update-MockRequest $lease $first 1 15 CheckDeadline $false
if ($first.State -ne 'Expired' -or !$first.Retained) { throw 'Expiration lost ownership' }
Assert-Rejected { Update-MockRequest $lease $first 1 16 Reply $true } 'Invalid mock transition'
Assert-Rejected { Update-MockRequest $lease $first 1 16 Retire $false } 'Invalid mock transition'
Update-MockRequest $lease $first 1 17 Retire $true
Assert-Rejected { New-MockRequest $lease $owner fixture 1 0 16 18 10 } 'Generation unavailable'

$second = New-MockRequest $lease $owner fixture 2 0 16 18 10
Assert-Rejected { Update-MockRequest $lease $second 1 20 Reply $true } 'Stale reply'
Assert-Rejected { Update-MockRequest $lease $first 1 20 Reply $true } 'Stale reply'
Update-MockRequest $lease $second 2 20 Cancel $false
if (!$second.Retained) { throw 'Cancellation lost ownership' }
Update-MockRequest $lease $second 2 21 Retire $true

$third = New-MockRequest $lease $owner fixture 3 0 16 22 10
Update-MockRequest $lease $third 3 24 Reply $true
if ($third.State -ne 'Completed' -or $third.Retained -or $lease.Active) { throw 'Reply did not settle lease' }
Assert-Rejected { Update-MockRequest $lease $third 3 24 Reply $true } 'Invalid mock transition'

'Coprocessor host-only lease, range, deadline, stale reply and cancellation fixtures passed'

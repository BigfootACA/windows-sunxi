/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "clock_gate.h"

static int ValidIo(const SUNXI_GATE_IO *io)
{
    return io && io->Context && io->Read && io->Write && io->GateBit &&
        !(io->GateBit & (io->GateBit - 1u)) && !(io->RequiredBits & io->GateBit);
}

static SUNXI_GATE_RESULT Change(const SUNXI_GATE_IO *io, int on)
{
    if (!ValidIo(io))
        return SunxiGateFault;

    /* This is a local CCU gate with no firmware command or delay sequence.
       Bound both attempts and every read/write to the allowlisted word. */
    for (unsigned attempt = 0; attempt < 2; ++attempt) {
        unsigned old = io->Read(io->Context);
        if (old == ~0u || (old & io->RequiredBits) != io->RequiredBits)
            return SunxiGateFault;

        unsigned wanted = on ? old | io->GateBit : old & ~io->GateBit;
        if (old == wanted)
            return SunxiGateComplete;

        io->Write(io->Context, wanted);
        unsigned current = io->Read(io->Context);
        if (current == wanted)
            return SunxiGateComplete;
        if (current == ~0u || ((current ^ old) & ~io->GateBit) != 0)
            return SunxiGateFault;
    }
    return SunxiGateRefused;
}

SUNXI_GATE_RESULT PepGateRestore(SUNXI_GATE_STATE *gate, const SUNXI_GATE_IO *io)
{
    if (!gate->OwnsOff)
        return SunxiGateUnchanged;

    SUNXI_GATE_RESULT result = Change(io, 1);
    if (result == SunxiGateComplete) {
        gate->OwnsOff = 0;
        return result;
    }
    gate->Blocked = 1;
    return SunxiGateRecover;
}

SUNXI_GATE_RESULT PepGateTransition(SUNXI_GATE_STATE *gate, const SUNXI_GATE_IO *io,
                                  unsigned fx, int driverNotified)
{
    if (fx == 0) {
        if (driverNotified)
            return gate->OwnsOff ? SunxiGateRefused : SunxiGateUnchanged;
        return PepGateRestore(gate, io);
    }
    if (fx != 1)
        return SunxiGateRefused;
    if (!driverNotified)
        return SunxiGateUnchanged;
    if (!gate->D0 || !gate->Started || !gate->Enrolled || gate->Blocked ||
        gate->Faulted || !io || !io->Context)
        return SunxiGateRefused;
    if (gate->OwnsOff)
        return SunxiGateUnchanged;

    /* Recheck the ON baseline. A previously clear bit is not ours to claim. */
    if (!ValidIo(io)) {
        gate->Blocked = 1;
        return SunxiGateFault;
    }
    unsigned baseline = io->Read(io->Context);
    if (baseline == ~0u || !(baseline & io->GateBit) ||
        (baseline & io->RequiredBits) != io->RequiredBits) {
        gate->Blocked = 1;
        return SunxiGateFault;
    }

    SUNXI_GATE_RESULT result = Change(io, 0);
    if (result == SunxiGateComplete) {
        gate->OwnsOff = 1;
        return result;
    }
    gate->Blocked = 1;
    if (result == SunxiGateFault)
        gate->OwnsOff = 1;
    return result;
}

SUNXI_GATE_RESULT PepGateDxOff(SUNXI_GATE_STATE *gate, const SUNXI_GATE_IO *io)
{
    if (!gate->Started || gate->Blocked || gate->Faulted || !io || !io->Context)
        return SunxiGateRefused;
    if (gate->OwnsOff)
        return SunxiGateUnchanged;
    if (!ValidIo(io)) {
        gate->Blocked = 1;
        return SunxiGateFault;
    }
    /* Same ON baseline as F1: a bit already clear is not ours to claim. */
    unsigned baseline = io->Read(io->Context);
    if (baseline == ~0u || !(baseline & io->GateBit) ||
        (baseline & io->RequiredBits) != io->RequiredBits) {
        gate->Blocked = 1;
        return SunxiGateFault;
    }
    SUNXI_GATE_RESULT result = Change(io, 0);
    if (result == SunxiGateComplete) {
        gate->OwnsOff = 1;
        return result;
    }
    gate->Blocked = 1;
    if (result == SunxiGateFault)
        gate->OwnsOff = 1;
    return result;
}

int PepGateQueueRestore(SUNXI_GATE_STATE *gate)
{
    if (gate->RestorePending || gate->Faulted)
        return 0;
    gate->RestorePending = 1;
    return 1;
}

int PepGateQueueFault(SUNXI_GATE_STATE *gate)
{
    gate->Blocked = 1;
    gate->Enrolled = 0;
    gate->Faulted = 1;
    if (gate->FaultPending || gate->FaultIssued)
        return 0;
    gate->FaultPending = 1;
    return 1;
}

SUNXI_GATE_WORK PepGateNextWork(SUNXI_GATE_STATE *gate, const SUNXI_GATE_IO *io)
{
    if (gate->RestorePending) {
        gate->RestorePending = 0;
        if (!gate->Faulted && PepGateRestore(gate, io) != SunxiGateRecover)
            return SunxiGateIdleComplete;
        PepGateQueueFault(gate);
    }
    if (gate->FaultPending) {
        gate->FaultPending = 0;
        gate->FaultIssued = 1;
        return SunxiGateClockFault;
    }
    return SunxiGateNoWork;
}

void PepGateRetire(SUNXI_GATE_STATE *gate)
{
    gate->D0 = 0;
    gate->Started = 0;
    gate->Enrolled = 0;
    gate->RestorePending = 0;
    gate->FaultPending = 0;
}

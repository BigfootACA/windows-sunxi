/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "handoff.h"
#include <limits.h>

static int ValidFlag(uint32_t x) { return x<=1; }
static int RangeEnd(uint64_t base,uint64_t length,uint64_t *end)
{
    if (!length || base>UINT64_MAX-length) return 0;
    *end=base+length;
    return 1;
}
SUNXI_OHCI_HANDOFF_RESULT SunxiOhciValidateHandoff(
    const SUNXI_OHCI_HANDOFF *h)
{
    uint64_t end,peerEnd;
    if (!h || !h->Base ||
        !ValidFlag(h->RegisterSpanVerified) ||
        !ValidFlag(h->LevelHighExclusiveIrq) ||
        !ValidFlag(h->HostRoleGranted) ||
        !ValidFlag(h->ControllerClockOwned) ||
        !ValidFlag(h->ControllerResetOwned) ||
        !ValidFlag(h->SharedPhyPreserved) ||
        !ValidFlag(h->PowerAndVbusOwned) ||
        !ValidFlag(h->CompanionPeerPreserved) ||
        !ValidFlag(h->DmaIdleAndQuiesced) ||
        !ValidFlag(h->UdcConflict) ||
        !ValidFlag(h->DebugRoleConflict))
        return SunxiOhciHandoffInvalid;
    if (!h->RegisterSpanVerified || !RangeEnd(h->Base,h->Length,&end))
        return SunxiOhciHandoffUnverifiedSpan;
    if (h->Gsiv<32 || h->Gsiv>1019 || !h->LevelHighExclusiveIrq)
        return SunxiOhciHandoffInterruptInvalid;
    if (h->PeerLength) {
        if (!RangeEnd(h->PeerBase,h->PeerLength,&peerEnd))
            return SunxiOhciHandoffInvalid;
        if (h->Base<peerEnd && h->PeerBase<end)
            return SunxiOhciHandoffOverlap;
    }
    if (h->UdcConflict || h->DebugRoleConflict || !h->HostRoleGranted)
        return SunxiOhciHandoffRoleConflict;
    if (!h->ControllerClockOwned || !h->ControllerResetOwned ||
        !h->SharedPhyPreserved || !h->PowerAndVbusOwned ||
        !h->CompanionPeerPreserved)
        return SunxiOhciHandoffOwnershipMissing;
    if (!h->DmaIdleAndQuiesced)
        return SunxiOhciHandoffDmaActive;
    return SunxiOhciHandoffOk;
}

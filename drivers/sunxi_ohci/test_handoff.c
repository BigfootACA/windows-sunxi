/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "handoff.h"
#include <assert.h>
#include <stdio.h>
#include <stdint.h>

static SUNXI_OHCI_HANDOFF Valid(void)
{
    SUNXI_OHCI_HANDOFF h={0};
    h.Base=0x10000000; h.Length=0x400; h.Gsiv=190; h.CompanionPair=0;
    h.RegisterSpanVerified=1; h.LevelHighExclusiveIrq=1; h.HostRoleGranted=1;
    h.ControllerClockOwned=1; h.ControllerResetOwned=1; h.SharedPhyPreserved=1;
    h.PowerAndVbusOwned=1; h.CompanionPeerPreserved=1; h.DmaIdleAndQuiesced=1;
    return h;
}
int main(void)
{
    SUNXI_OHCI_HANDOFF h=Valid();
    assert(SunxiOhciValidateHandoff(&h)==SunxiOhciHandoffOk);
    h.RegisterSpanVerified=0; assert(SunxiOhciValidateHandoff(&h)==SunxiOhciHandoffUnverifiedSpan);
    h=Valid(); h.Gsiv=31; assert(SunxiOhciValidateHandoff(&h)==SunxiOhciHandoffInterruptInvalid);
    h=Valid(); h.Base=UINT64_MAX-8; h.Length=16;
    assert(SunxiOhciValidateHandoff(&h)==SunxiOhciHandoffUnverifiedSpan);
    h=Valid(); h.PeerBase=h.Base+0x200; h.PeerLength=0x400;
    assert(SunxiOhciValidateHandoff(&h)==SunxiOhciHandoffOverlap);
    h=Valid(); h.SharedPhyPreserved=0;
    assert(SunxiOhciValidateHandoff(&h)==SunxiOhciHandoffOwnershipMissing);
    h=Valid(); h.CompanionPeerPreserved=0;
    assert(SunxiOhciValidateHandoff(&h)==SunxiOhciHandoffOwnershipMissing);
    h=Valid(); h.UdcConflict=1;
    assert(SunxiOhciValidateHandoff(&h)==SunxiOhciHandoffRoleConflict);
    h=Valid(); h.DebugRoleConflict=1;
    assert(SunxiOhciValidateHandoff(&h)==SunxiOhciHandoffRoleConflict);
    h=Valid(); h.HostRoleGranted=0;
    assert(SunxiOhciValidateHandoff(&h)==SunxiOhciHandoffRoleConflict);
    h=Valid(); h.DmaIdleAndQuiesced=0;
    assert(SunxiOhciValidateHandoff(&h)==SunxiOhciHandoffDmaActive);
    h=Valid(); h.ControllerClockOwned=0;
    assert(SunxiOhciValidateHandoff(&h)==SunxiOhciHandoffOwnershipMissing);
    puts("OHCI typed handoff span, IRQ, owner, role and DMA gate: PASS");
}

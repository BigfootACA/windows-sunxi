/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef SUNXI_OHCI_HANDOFF_H
#define SUNXI_OHCI_HANDOFF_H
#ifdef _KERNEL_MODE
#include <ntddk.h>
typedef UINT32 uint32_t;
typedef UINT64 uint64_t;
#ifndef UINT64_MAX
#define UINT64_MAX ((uint64_t)~0ULL)
#endif
#else
#include <stdint.h>
#endif

typedef enum {
    SunxiOhciHandoffOk = 0,
    SunxiOhciHandoffInvalid,
    SunxiOhciHandoffUnverifiedSpan,
    SunxiOhciHandoffInterruptInvalid,
    SunxiOhciHandoffOverlap,
    SunxiOhciHandoffOwnershipMissing,
    SunxiOhciHandoffRoleConflict,
    SunxiOhciHandoffDmaActive
} SUNXI_OHCI_HANDOFF_RESULT;

typedef struct {
    uint64_t Base;
    uint64_t Length;
    uint32_t Gsiv;
    uint32_t CompanionPair;
    uint32_t RegisterSpanVerified;
    uint32_t LevelHighExclusiveIrq;
    uint32_t HostRoleGranted;
    uint32_t ControllerClockOwned;
    uint32_t ControllerResetOwned;
    uint32_t SharedPhyPreserved;
    uint32_t PowerAndVbusOwned;
    uint32_t CompanionPeerPreserved;
    uint32_t DmaIdleAndQuiesced;
    uint32_t UdcConflict;
    uint32_t DebugRoleConflict;
    uint64_t PeerBase;
    uint64_t PeerLength;
} SUNXI_OHCI_HANDOFF;

SUNXI_OHCI_HANDOFF_RESULT SunxiOhciValidateHandoff(
    const SUNXI_OHCI_HANDOFF *handoff);

#endif

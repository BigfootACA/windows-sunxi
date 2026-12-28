/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "gmac_internal.h"

static void PublishBarrier(void *ignored)
{
    UNREFERENCED_PARAMETER(ignored);
    GmacDmaBarrier();
}

static void LockMedia(GMAC_ADAPTER *a)
{
    (void)KeWaitForSingleObject(&a->MediaGate, Executive, KernelMode, FALSE, NULL);
}

static void UnlockMedia(GMAC_ADAPTER *a)
{
    KeReleaseMutex(&a->MediaGate, FALSE);
}

#define GMAC_LINK_POLL_MS 1000u
#define GMAC_MDIO_FAILURE_LIMIT 3u

// PASSIVE_LEVEL, serialized with transport changes by MediaGate. Only the
// periodic timer runs at DISPATCH_LEVEL. The MDIO transactions run in LinkWork.
static void StartLinkPolling(GMAC_ADAPTER *a)
{
    LARGE_INTEGER due;
    BOOLEAN start = FALSE;
    due.QuadPart = -(LONGLONG)GMAC_LINK_POLL_MS * 10000LL;
    NdisAcquireSpinLock(&a->Lock);
    if (!a->LinkTimerActive) {
        a->LinkTimerActive = 1;
        start = TRUE;
    }
    NdisReleaseSpinLock(&a->Lock);
    if (start) (void)NdisSetTimerObject(a->LinkTimer, due, GMAC_LINK_POLL_MS, a);
}

static void StopLinkPolling(GMAC_ADAPTER *a)
{
    BOOLEAN active;
    NdisAcquireSpinLock(&a->Lock);
    active = a->LinkTimerActive != 0;
    a->LinkTimerActive = 0;
    NdisReleaseSpinLock(&a->Lock);
    if (active) (void)NdisCancelTimerObject(a->LinkTimer);
}

static BOOLEAN Quiesce(GMAC_ADAPTER *a)
{
    GMAC_NBL_CHAIN done = {0};
    BOOLEAN safe, wasLowPower, wasSafe;
    BOOLEAN usedFence = FALSE;
    LockMedia(a);
    StopLinkPolling(a);
    NdisAcquireSpinLock(&a->Lock);
    wasLowPower = a->LowPower;
    wasSafe = a->Drain.DmaSafe;
    GmacDrainBegin(&a->Drain);
    GmacCloseAdmission(&a->Rings);
    InterlockedExchange(&a->IrqRunning, 0);
    NdisReleaseSpinLock(&a->Lock);

    NdisMSynchronizeWithInterruptEx(a->Interrupt, 0, GmacMask, a);
    if (wasLowPower && !IsAccessible(a)) {
        safe = wasSafe;
    } else {
        safe = IsAccessible(a) &&
            (a->Platform.IsEqos ? GmacEqosStopDma(&a->Backend.Csr) : GmacStopDma(&a->Backend.Csr)) == GmacOk;
        if (!safe) {
            usedFence = TRUE;
            safe = a->Backend.Fence(a->Backend.Csr.Context);
        }
    }

    NdisAcquireSpinLock(&a->Lock);
    if (usedFence) a->Faulted = TRUE;
    a->Drain.DmaSafe = safe;
    GmacCancelTx(a, &done, NULL, TRUE);
    if (safe) {
        GMAC_U64 cookie;
        while (GmacAbortFenced(&a->Rings, &cookie) == GmacCancelled) {}
        GmacFinishTx(a, &done);
    } else if (a->TxList) {
        // The device knows only the independent DMA bounce buffer. No
        // hardware reference targets the upper layer's original NBL.
        GmacCompleteOne(&done, a->TxList, NDIS_STATUS_SEND_ABORTED);
        a->TxList = NULL;
        a->TxNext = NULL;
    }
    SignalTxIdle(a);
    NdisReleaseSpinLock(&a->Lock);
    UnlockMedia(a);
    GmacCompleteSends(a, &done, TRUE);
    return safe;
}

_Use_decl_annotations_
NDIS_STATUS GmacPause(NDIS_HANDLE context, PNDIS_MINIPORT_PAUSE_PARAMETERS parameters)
{
    GMAC_ADAPTER *a = context;
    NDIS_STATUS status;
    UNREFERENCED_PARAMETER(parameters);
    NdisAcquireSpinLock(&a->Lock);
    GmacOpenPause(&a->Drain);
    NdisReleaseSpinLock(&a->Lock);
    (void)Quiesce(a);
    NdisAcquireSpinLock(&a->Lock);
    status = GmacClosePauseCallback(&a->Drain, a->ResetQueued) ?
        NDIS_STATUS_SUCCESS : NDIS_STATUS_PENDING;
    NdisReleaseSpinLock(&a->Lock);
    return status;
}

static BOOLEAN RecordLink(GMAC_ADAPTER *a, const GMAC_LINK *link)
{
    if (a->LinkIndicating || GmacSameLink(&a->Link, link)) return FALSE;
    a->Link = *link;
    a->LinkIndicating = TRUE;
    ++a->Drain.Upcalls;
    SignalTxIdle(a);
    return TRUE;
}

static void ScheduleMediaDrain(GMAC_ADAPTER *a)
{
    PROCESSOR_NUMBER processor;
    GROUP_AFFINITY target = {0};
    (void)KeGetCurrentProcessorNumberEx(&processor);
    target.Group = processor.Group;
    target.Mask = (KAFFINITY)1 << processor.Number;
    (void)NdisMQueueDpcEx(a->Interrupt, 0, &target, NULL);
}

static void IndicateLink(GMAC_ADAPTER *a, const GMAC_LINK *link)
{
    NDIS_LINK_STATE state = {0};
    NDIS_STATUS_INDICATION indication = {0};
    BOOLEAN pauseComplete;
    state.Header.Type = NDIS_OBJECT_TYPE_DEFAULT;
    state.Header.Revision = NDIS_LINK_STATE_REVISION_1;
    state.Header.Size = NDIS_SIZEOF_LINK_STATE_REVISION_1;
    state.MediaConnectState = link->Mbps ? MediaConnectStateConnected : MediaConnectStateDisconnected;
    state.MediaDuplexState = !link->Mbps ? MediaDuplexStateUnknown :
        (link->FullDuplex ? MediaDuplexStateFull : MediaDuplexStateHalf);
    state.XmitLinkSpeed = state.RcvLinkSpeed = (ULONG64)link->Mbps * 1000000u;
    state.PauseFunctions = NdisPauseFunctionsUnsupported;
    if (link->Mbps)
        state.AutoNegotiationFlags = NDIS_LINK_STATE_XMIT_LINK_SPEED_AUTO_NEGOTIATED |
            NDIS_LINK_STATE_RCV_LINK_SPEED_AUTO_NEGOTIATED | NDIS_LINK_STATE_DUPLEX_AUTO_NEGOTIATED;
    indication.Header.Type = NDIS_OBJECT_TYPE_STATUS_INDICATION;
    indication.Header.Revision = NDIS_STATUS_INDICATION_REVISION_1;
    indication.Header.Size = NDIS_SIZEOF_STATUS_INDICATION_REVISION_1;
    indication.SourceHandle = a->Handle;
    indication.PortNumber = NDIS_DEFAULT_PORT_NUMBER;
    indication.StatusCode = NDIS_STATUS_LINK_STATE;
    indication.StatusBuffer = &state;
    indication.StatusBufferSize = sizeof(state);
    TraceLoggingWrite(SunxiTrace, "GmacLinkState",
        TraceLoggingUInt32(link->Mbps, "Mbps"), TraceLoggingUInt32(link->FullDuplex, "FullDuplex"));
    NdisMIndicateStatusEx(a->Handle, &indication);
    NdisAcquireSpinLock(&a->Lock);
    a->LinkIndicating = FALSE;
    --a->Drain.Upcalls;
    pauseComplete = UpdateDrain(a);
    NdisReleaseSpinLock(&a->Lock);
    if (pauseComplete) NdisMPauseComplete(a->Handle);
}

static GMAC_RESULT BindAdapterRingsLocked(GMAC_ADAPTER *a)
{
    const GMAC_DMA_ORDER order = { NULL, PublishBarrier, PublishBarrier };
    GMAC_DMA_LAYOUT tx, rx;
    tx.Descriptors = (ULONGLONG)a->Dma->Logical.QuadPart;
    tx.Buffers = tx.Descriptors + GMAC_TX_DATA_OFFSET;
    rx.Descriptors = tx.Descriptors + GMAC_RX_DESC_OFFSET;
    rx.Buffers = tx.Descriptors + GMAC_RX_DATA_OFFSET;
    return GmacBindRings(&a->Rings, (GMAC_DESCRIPTOR *)a->Dma->Common,
        (GMAC_DESCRIPTOR *)(a->Dma->Common + GMAC_RX_DESC_OFFSET),
        &tx, &rx, &order, &a->Backend.Csr);
}

static BOOLEAN CanUpdateLink(GMAC_ADAPTER *a, GMAC_U64 epoch)
{
    return a->Drain.Phase == GmacRunning && GmacRunAllowed(&a->Drain, epoch) &&
        !a->Faulted && !a->ResetQueued && !a->LinkIndicating && IsAccessible(a);
}

// Caller holds MediaGate and has blocked packet admission. No NBL is returned
// here. Completion and link indication can reenter the miniport.
static NTSTATUS ChangeEqosLink(GMAC_ADAPTER *a, GMAC_U64 epoch, const GMAC_LINK *link,
    GMAC_NBL_CHAIN *done)
{
    BOOLEAN stopped, live, start = FALSE;
    GMAC_U64 cookie;
    NTSTATUS status = STATUS_DEVICE_NOT_READY;
    NdisMSynchronizeWithInterruptEx(a->Interrupt, 0, GmacMask, a);
    if (!IsAccessible(a)) return status;

    // A live renegotiation keeps the same descriptor owners and ring indices.
    NdisAcquireSpinLock(&a->Lock);
    live = CanUpdateLink(a, epoch) && a->Link.Mbps && link->Mbps && a->Rings.Accepting;
    NdisReleaseSpinLock(&a->Lock);
    if (live) {
        status = a->Backend.ConfigureLink(a->Backend.Csr.Context, link);
        if (status == STATUS_SUCCESS) return status;
    }

    // Carrier loss can strand an owned TX descriptor. Stop DMA before
    // reclaiming it and rebuild both rings on the next connection.
    NdisAcquireSpinLock(&a->Lock);
    GmacCloseAdmission(&a->Rings);
    NdisReleaseSpinLock(&a->Lock);
    stopped = IsAccessible(a) && GmacEqosStopDma(&a->Backend.Csr) == GmacOk;
    NdisAcquireSpinLock(&a->Lock);
    GmacCancelTx(a, done, NULL, TRUE);
    a->Drain.DmaSafe = stopped;
    if (stopped) {
        while (GmacAbortFenced(&a->Rings, &cookie) == GmacCancelled) {}
        GmacFinishTx(a, done);
        if (CanUpdateLink(a, epoch)) {
            if (!link->Mbps) status = STATUS_SUCCESS;
            else if (BindAdapterRingsLocked(a) == GmacOk) {
                start = TRUE;
                a->Drain.DmaSafe = FALSE;
            }
        }
    } else {
        // The DMA engine only sees private bounce storage. Return the NBL,
        // but keep the descriptors unavailable until a later stop succeeds.
        if (a->TxList) {
            GmacCompleteOne(done, a->TxList, NDIS_STATUS_SEND_ABORTED);
            a->TxList = NULL;
            a->TxNext = NULL;
        }
        status = STATUS_IO_TIMEOUT;
    }
    NdisReleaseSpinLock(&a->Lock);
    if (start) {
        status = a->Backend.Start(a->Backend.Csr.Context, a->Rings.TxDescBase,
            a->Rings.RxDescBase, a->Platform.Mac, link);
        if (status == STATUS_SUCCESS) {
            NdisAcquireSpinLock(&a->Lock);
            if (IsAccessible(a)) GmacEqosProgramFilter(&a->Backend.Csr, a->Promiscuous);
            NdisReleaseSpinLock(&a->Lock);
        }
    }
    return status;
}

NTSTATUS GmacRefreshLink(NDIS_HANDLE context)
{
    GMAC_ADAPTER *a = context;
    GMAC_NBL_CHAIN done = {0};
    GMAC_LINK link = {0};
    GMAC_U32 selector;
    GMAC_RESULT sampled;
    NTSTATUS status = STATUS_DEVICE_NOT_READY;
    GMAC_U64 epoch;
    BOOLEAN notify = FALSE, eligible, resume = FALSE;
    if (KeGetCurrentIrql() != PASSIVE_LEVEL) return STATUS_INVALID_DEVICE_STATE;
    LockMedia(a);
    NdisAcquireSpinLock(&a->Lock);
    epoch = a->Drain.Epoch;
    eligible = CanUpdateLink(a, epoch);
    NdisReleaseSpinLock(&a->Lock);
    if (!eligible) goto Out;
    if (a->Platform.IsEqos) {
        sampled = GmacEqosReadLink(&a->Backend.Csr, a->Platform.CsrClockRange,
            a->Platform.PhyAddr, &link);
    } else {
        if (!GmacMdioClock(a->Platform.MdioParentHz, &selector)) goto Out;
        sampled = GmacReadLink(&a->Backend.Csr, selector, &link);
    }
    if (sampled != GmacOk && sampled != GmacEmpty) {
        if (!a->Platform.IsEqos) goto Out;
        if (a->LinkReadFailures < GMAC_MDIO_FAILURE_LIMIT) {
            ++a->LinkReadFailures;
            TraceLoggingWrite(SunxiTrace, "GmacMdioFailure", TraceLoggingUInt32(sampled, "Result"),
                TraceLoggingUInt32(a->LinkReadFailures, "Consecutive"));
        }
        if (a->LinkReadFailures < GMAC_MDIO_FAILURE_LIMIT) goto Out;
        link.Mbps = 0;
        link.FullDuplex = FALSE;
    } else a->LinkReadFailures = 0;
    NdisAcquireSpinLock(&a->Lock);
    eligible = CanUpdateLink(a, epoch);
    if (!eligible || (GmacSameLink(&a->Link, &link) &&
        (!a->Platform.IsEqos || link.Mbps || a->Drain.DmaSafe))) {
        if (eligible) status = STATUS_SUCCESS;
        NdisReleaseSpinLock(&a->Lock);
        goto Out;
    }
    a->LinkUpdating = TRUE;
    if (a->Platform.IsEqos) InterlockedExchange(&a->IrqRunning, 0);
    NdisReleaseSpinLock(&a->Lock);
    status = a->Platform.IsEqos ? ChangeEqosLink(a, epoch, &link, &done) :
        a->Backend.ConfigureLink(a->Backend.Csr.Context, &link);
    NdisAcquireSpinLock(&a->Lock);
    eligible = CanUpdateLink(a, epoch);
    if (a->Platform.IsEqos && (!eligible || status != STATUS_SUCCESS)) {
        GmacCloseAdmission(&a->Rings);
        link.Mbps = 0;
        link.FullDuplex = FALSE;
    }
    if (eligible && (a->Platform.IsEqos || status == STATUS_SUCCESS)) {
        if (a->Platform.IsEqos && link.Mbps) {
            GmacDmaBarrier();
            a->Backend.KickRx(a->Backend.Csr.Context,
                (a->Rings.RxHead + GMAC_RING_SLOTS - 1u) % GMAC_RING_SLOTS);
            a->Backend.KickTx(a->Backend.Csr.Context,
                (a->Rings.TxHead + a->Rings.TxUsed) % GMAC_RING_SLOTS);
            InterlockedExchange(&a->IrqRunning, 1);
            resume = TRUE;
        }
        notify = RecordLink(a, &link);
        if (!a->Platform.IsEqos && !link.Mbps) GmacCancelTx(a, &done, NULL, TRUE);
    } else if (NT_SUCCESS(status)) status = STATUS_DEVICE_NOT_READY;
    a->LinkUpdating = FALSE;
    NdisReleaseSpinLock(&a->Lock);
    if (resume) NdisMSynchronizeWithInterruptEx(a->Interrupt, 0, GmacUnmask, a);
    if (eligible && link.Mbps) ScheduleMediaDrain(a);
Out:
    UnlockMedia(a);
    GmacCompleteSends(a, &done, TRUE);
    if (notify) IndicateLink(a, &link);
    return status;
}

static NTSTATUS StartTransport(GMAC_ADAPTER *a, GMAC_U64 epoch)
{
    GMAC_LINK link;
    GMAC_U32 selector;
    GMAC_RESULT linkStatus;
    NTSTATUS status;
    BOOLEAN permitted, notify;
    GMAC_RESULT bound;
    LockMedia(a);
    NdisAcquireSpinLock(&a->Lock);
    permitted = GmacRunAllowed(&a->Drain, epoch) && !a->Faulted && IsAccessible(a);
    NdisReleaseSpinLock(&a->Lock);
    status = STATUS_DEVICE_NOT_READY;
    if (!permitted) goto Unlock;
    if (a->Platform.IsEqos) {
        linkStatus = GmacEqosReadLink(&a->Backend.Csr, a->Platform.CsrClockRange,
            a->Platform.PhyAddr, &link);
    } else {
        if (!GmacMdioClock(a->Platform.MdioParentHz, &selector)) goto Unlock;
        linkStatus = GmacReadLink(&a->Backend.Csr, selector, &link);
    }
    if (linkStatus != GmacOk && linkStatus != GmacEmpty) {
        if (!a->Platform.IsEqos || linkStatus == GmacInvalid) goto Unlock;
        // PHY may still be coming out of reset. Keep polling with carrier off.
        link.Mbps = 0;
        link.FullDuplex = FALSE;
    }
    a->LinkReadFailures = 0;
    NdisAcquireSpinLock(&a->Lock);
    permitted = GmacRunAllowed(&a->Drain, epoch) && IsAccessible(a);
    bound = permitted ? BindAdapterRingsLocked(a) : GmacBusy;
    if (!permitted) GmacCloseAdmission(&a->Rings);
    NdisReleaseSpinLock(&a->Lock);
    if (bound != GmacOk || !permitted) goto Unlock;

    status = a->Backend.Start(a->Backend.Csr.Context, a->Rings.TxDescBase,
        a->Rings.RxDescBase, a->Platform.Mac, &link);
    NdisAcquireSpinLock(&a->Lock);
    permitted = status == STATUS_SUCCESS && GmacRunAllowed(&a->Drain, epoch) && IsAccessible(a);
    if (!permitted) {
        NdisReleaseSpinLock(&a->Lock);
        UnlockMedia(a);
        (void)Quiesce(a);
        NdisAcquireSpinLock(&a->Lock);
        if (GmacDrainReady(&a->Drain)) GmacSetPausedWithoutRequest(&a->Drain);
        NdisReleaseSpinLock(&a->Lock);
        return NT_SUCCESS(status) ? STATUS_UNSUCCESSFUL : status;
    }
    notify = RecordLink(a, &link);
    a->Drain.DmaSafe = a->Platform.IsEqos && !link.Mbps;
    if (a->Drain.DmaSafe) GmacCloseAdmission(&a->Rings);
    else if (a->Platform.IsEqos) GmacEqosProgramFilter(&a->Backend.Csr, a->Promiscuous);
    a->Drain.Phase = GmacRunning;
    InterlockedExchange(&a->IrqRunning, a->Drain.DmaSafe ? 0 : 1);
    NdisReleaseSpinLock(&a->Lock);
    NdisMSynchronizeWithInterruptEx(a->Interrupt, 0, GmacUnmask, a);
    StartLinkPolling(a);
    UnlockMedia(a);
    if (notify) IndicateLink(a, &link);
    return STATUS_SUCCESS;
Unlock:
    UnlockMedia(a);
    return status;
}

_Use_decl_annotations_
NDIS_STATUS GmacRestart(NDIS_HANDLE context, PNDIS_MINIPORT_RESTART_PARAMETERS parameters)
{
    GMAC_ADAPTER *a = context;
    GMAC_U64 epoch;
    UNREFERENCED_PARAMETER(parameters);
    NdisAcquireSpinLock(&a->Lock);
    epoch = GmacRunIntent(&a->Drain, TRUE);
    NdisReleaseSpinLock(&a->Lock);
    return (NDIS_STATUS)StartTransport(a, epoch);
}

static NDIS_IO_WORKITEM_FUNCTION ResetWorker;
_Use_decl_annotations_
static VOID ResetWorker(PVOID context, NDIS_HANDLE item)
{
    GMAC_ADAPTER *a = context;
    NDIS_STATUS status = NDIS_STATUS_HARD_ERRORS;
    BOOLEAN safe, canRestart = FALSE, pauseComplete;
    UNREFERENCED_PARAMETER(item);
    if (!a) return;
    safe = Quiesce(a);
    KeWaitForSingleObject(&a->TxIdle, Executive, KernelMode, FALSE, NULL);
    if (safe) {
        // Outstanding indications own ordinary pool copies. They do not
        // prevent a local reset. All TX completion upcalls must finish first.
        GMAC_RESULT resetResult = GmacFailed;
        LockMedia(a);
        if (IsAccessible(a) && !a->Faulted) {
            if (a->Platform.IsEqos) {
                GMAC_LINK link = {0};
                GMAC_RESULT sampled = GmacEqosReadLink(&a->Backend.Csr,
                    a->Platform.CsrClockRange, a->Platform.PhyAddr, &link);
                // When unplugged on EQoS, there is no PHY RX clock for SWR;
                // DMA is already stopped and StartTransport will poll MDIO.
                if (sampled == GmacEmpty) resetResult = GmacOk;
                else resetResult = GmacEqosResetStopped(&a->Rings, &a->Backend.Csr);
            } else {
                resetResult = GmacResetStopped(&a->Rings, &a->Backend.Csr);
            }
        }
        if (resetResult == GmacOk) {
            status = NDIS_STATUS_SUCCESS;
            NdisAcquireSpinLock(&a->Lock);
            canRestart = GmacRunAllowed(&a->Drain, a->ResetEpoch);
            if (!canRestart && GmacDrainReady(&a->Drain))
                GmacSetPausedWithoutRequest(&a->Drain);
            NdisReleaseSpinLock(&a->Lock);
        }
        UnlockMedia(a);
        if (canRestart) status = (NDIS_STATUS)StartTransport(a, a->ResetEpoch);
    }
    if (status != NDIS_STATUS_SUCCESS) {
        GMAC_LINK down = {0};
        BOOLEAN notify;
        NdisAcquireSpinLock(&a->Lock);
        notify = RecordLink(a, &down);
        NdisReleaseSpinLock(&a->Lock);
        if (notify) IndicateLink(a, &down);
    }
    NdisMResetComplete(a->Handle, status, FALSE);
    NdisAcquireSpinLock(&a->Lock);
    a->ResetQueued = FALSE;
    if (a->Drain.Phase == GmacDraining && GmacDrainReady(&a->Drain))
        GmacSetPausedWithoutRequest(&a->Drain);
    pauseComplete = UpdateDrain(a);
    NdisReleaseSpinLock(&a->Lock);
    if (pauseComplete) NdisMPauseComplete(a->Handle);
}

_Use_decl_annotations_
NDIS_STATUS GmacReset(NDIS_HANDLE context, PBOOLEAN addressingReset)
{
    GMAC_ADAPTER *a = context;
    *addressingReset = FALSE;
    NdisAcquireSpinLock(&a->Lock);
    if (a->LowPower) {
        NdisReleaseSpinLock(&a->Lock);
        return NDIS_STATUS_NOT_RESETTABLE;
    }
    if (a->ResetQueued || a->Drain.Phase == GmacDraining || a->Drain.Pause != GmacPauseIdle) {
        NdisReleaseSpinLock(&a->Lock);
        return NDIS_STATUS_RESET_IN_PROGRESS;
    }
    a->ResetQueued = TRUE;
    a->ResetEpoch = a->Drain.Epoch;
    NdisReleaseSpinLock(&a->Lock);
    NdisQueueIoWorkItem(a->ResetWork, ResetWorker, a);
    return NDIS_STATUS_PENDING;
}

_Use_decl_annotations_
VOID GmacPnpEvent(NDIS_HANDLE context, PNET_DEVICE_PNP_EVENT event)
{
    GMAC_ADAPTER *a = context;
    if (event->DevicePnPEvent != NdisDevicePnPEventSurpriseRemoved) return;
    NdisAcquireSpinLock(&a->Lock);
    a->SurpriseRemoved = TRUE;
    (void)GmacRunIntent(&a->Drain, FALSE);
    GmacCloseAdmission(&a->Rings);
    InterlockedExchange(&a->Accessible, 0);
    InterlockedExchange(&a->IrqRunning, 0);
    NdisReleaseSpinLock(&a->Lock);
    LockMedia(a);
    StopLinkPolling(a);
    NdisMSynchronizeWithInterruptEx(a->Interrupt, 0, GmacMask, a);
    UnlockMedia(a);
}

_Use_decl_annotations_
VOID GmacShutdown(NDIS_HANDLE context, NDIS_SHUTDOWN_ACTION action)
{
    GMAC_ADAPTER *a = context;
    InterlockedExchange(&a->IrqRunning, 0);
    if (action == NdisShutdownPowerOff && KeGetCurrentIrql() == PASSIVE_LEVEL && IsAccessible(a)) {
        LockMedia(a);
        StopLinkPolling(a);
        NdisAcquireSpinLock(&a->Lock);
        (void)GmacRunIntent(&a->Drain, FALSE);
        GmacCloseAdmission(&a->Rings);
        InterlockedExchange(&a->IrqRunning, 0);
        NdisReleaseSpinLock(&a->Lock);
        NdisMSynchronizeWithInterruptEx(a->Interrupt, 0, GmacMask, a);
        if (IsAccessible(a)) {
            (void)(a->Platform.IsEqos ? GmacEqosStopDma(&a->Backend.Csr) : GmacStopDma(&a->Backend.Csr));
            InterlockedExchange(&a->Accessible, 0);
        }
        UnlockMedia(a);
    }
}

static NDIS_OID SupportedOids[] = {
    OID_GEN_CURRENT_PACKET_FILTER, OID_GEN_CURRENT_LOOKAHEAD, OID_GEN_INTERRUPT_MODERATION,
    OID_GEN_MAXIMUM_TOTAL_SIZE, OID_GEN_RECEIVE_BLOCK_SIZE, OID_GEN_RECEIVE_BUFFER_SPACE,
    OID_GEN_TRANSMIT_BLOCK_SIZE, OID_GEN_TRANSMIT_BUFFER_SPACE, OID_GEN_VENDOR_DESCRIPTION,
    OID_GEN_VENDOR_DRIVER_VERSION, OID_GEN_VENDOR_ID, OID_GEN_XMIT_OK, OID_GEN_RCV_OK,
    OID_GEN_STATISTICS, OID_802_3_PERMANENT_ADDRESS, OID_802_3_CURRENT_ADDRESS,
    OID_802_3_MULTICAST_LIST, OID_802_3_MAXIMUM_LIST_SIZE,
    OID_PNP_QUERY_POWER, OID_PNP_SET_POWER
};

static void FillStatistics(const GMAC_ADAPTER *a, NDIS_STATISTICS_INFO *stats)
{
    const GMAC_MEDIA_COUNTERS *rx = &a->RxCounters, *tx = &a->TxCounters;
    stats->Header.Type = NDIS_OBJECT_TYPE_DEFAULT;
    stats->Header.Revision = NDIS_STATISTICS_INFO_REVISION_1;
    stats->Header.Size = NDIS_SIZEOF_STATISTICS_INFO_REVISION_1;
    stats->SupportedStatistics = GMAC_STAT_FLAGS(GMAC_STATS_VALID);
    stats->ifInDiscards = rx->Discards;
    stats->ifInErrors = rx->Errors;
    stats->ifHCInOctets = GmacMediaSum(rx->Octets);
    stats->ifHCInUcastPkts = rx->Packets[GmacDirected];
    stats->ifHCInMulticastPkts = rx->Packets[GmacMulticast];
    stats->ifHCInBroadcastPkts = rx->Packets[GmacBroadcast];
    stats->ifHCOutOctets = GmacMediaSum(tx->Octets);
    stats->ifHCOutUcastPkts = tx->Packets[GmacDirected];
    stats->ifHCOutMulticastPkts = tx->Packets[GmacMulticast];
    stats->ifHCOutBroadcastPkts = tx->Packets[GmacBroadcast];
    stats->ifOutErrors = tx->Errors;
    stats->ifHCInUcastOctets = rx->Octets[GmacDirected];
    stats->ifHCInMulticastOctets = rx->Octets[GmacMulticast];
    stats->ifHCInBroadcastOctets = rx->Octets[GmacBroadcast];
    stats->ifHCOutUcastOctets = tx->Octets[GmacDirected];
    stats->ifHCOutMulticastOctets = tx->Octets[GmacMulticast];
    stats->ifHCOutBroadcastOctets = tx->Octets[GmacBroadcast];
}

static NDIS_STATUS QueryOid(GMAC_ADAPTER *a, PNDIS_OID_REQUEST request)
{
    static const CHAR vendor[] = "windows-sunxi";
    const NDIS_OID oid = request->DATA.QUERY_INFORMATION.Oid;
    const ULONG capacity = request->DATA.QUERY_INFORMATION.InformationBufferLength;
    ULONG length = 0, value = 0;
    ULONG64 counter = 0;
    NDIS_STATISTICS_INFO stats = {0};
    NDIS_INTERRUPT_MODERATION_PARAMETERS moderation = {0};
    const VOID *data = &value;
    request->DATA.QUERY_INFORMATION.BytesWritten = 0;
    request->DATA.QUERY_INFORMATION.BytesNeeded = 0;
    switch (oid) {
    case OID_GEN_CURRENT_PACKET_FILTER:
        value = a->Filter;
        length = sizeof(value);
        break;
    case OID_GEN_CURRENT_LOOKAHEAD:
        value = a->Lookahead;
        length = sizeof(value);
        break;
    case OID_802_3_PERMANENT_ADDRESS:
    case OID_802_3_CURRENT_ADDRESS:
        data = a->Platform.Mac;
        length = sizeof(a->Platform.Mac);
        break;
    case OID_802_3_MULTICAST_LIST:
        data = a->Multicast;
        length = a->MulticastCount * 6u;
        break;
    case OID_802_3_MAXIMUM_LIST_SIZE:
        value = GMAC_MULTICAST_MAX;
        length = sizeof(value);
        break;
    case OID_GEN_MAXIMUM_TOTAL_SIZE:
        value = GMAC_FRAME_NO_FCS_MAX;
        length = sizeof(value);
        break;
    case OID_GEN_RECEIVE_BLOCK_SIZE:
    case OID_GEN_TRANSMIT_BLOCK_SIZE:
        value = GMAC_BUFFER_STRIDE;
        length = sizeof(value);
        break;
    case OID_GEN_RECEIVE_BUFFER_SPACE:
    case OID_GEN_TRANSMIT_BUFFER_SPACE:
        value = GMAC_RING_SLOTS * GMAC_BUFFER_STRIDE;
        length = sizeof(value);
        break;
    case OID_GEN_VENDOR_DESCRIPTION:
        data = vendor;
        length = sizeof(vendor);
        break;
    case OID_GEN_VENDOR_DRIVER_VERSION:
        value = (GMAC_DRIVER_MAJOR << 16) | GMAC_DRIVER_MINOR;
        length = sizeof(value);
        break;
    case OID_GEN_VENDOR_ID:
        // The project has no registered OUI. Do not claim the MAC's OUI.
        value = 0x00ffffffu;
        length = sizeof(value);
        break;
    case OID_GEN_INTERRUPT_MODERATION:
        moderation.Header.Type = NDIS_OBJECT_TYPE_DEFAULT;
        moderation.Header.Revision = NDIS_INTERRUPT_MODERATION_PARAMETERS_REVISION_1;
        moderation.Header.Size = NDIS_SIZEOF_INTERRUPT_MODERATION_PARAMETERS_REVISION_1;
        moderation.InterruptModeration = NdisInterruptModerationNotSupported;
        data = &moderation;
        length = moderation.Header.Size;
        break;
    case OID_GEN_XMIT_OK:
    case OID_GEN_RCV_OK:
        counter = GmacMediaSum(oid == OID_GEN_XMIT_OK ? a->TxCounters.Packets : a->RxCounters.Packets);
        length = GmacCounterBytes(capacity);
        if (!length) {
            request->DATA.QUERY_INFORMATION.BytesNeeded = sizeof(counter);
            return NDIS_STATUS_INVALID_LENGTH;
        }
        value = (ULONG)counter;
        data = length == sizeof(value) ? (const VOID *)&value : &counter;
        break;
    case OID_GEN_STATISTICS:
        FillStatistics(a, &stats);
        data = &stats;
        length = stats.Header.Size;
        break;
    case OID_PNP_QUERY_POWER:
        // WDK requires OID_PNP_QUERY_POWER to succeed so power transitions are not vetoed.
        return NDIS_STATUS_SUCCESS;
    default:
        return NDIS_STATUS_NOT_SUPPORTED;
    }
    if (capacity < length) {
        request->DATA.QUERY_INFORMATION.BytesNeeded = length;
        return NDIS_STATUS_BUFFER_TOO_SHORT;
    }
    if (length) {
        if (!request->DATA.QUERY_INFORMATION.InformationBuffer)
            return NDIS_STATUS_INVALID_DATA;
        RtlCopyMemory(request->DATA.QUERY_INFORMATION.InformationBuffer, data, length);
    }
    request->DATA.QUERY_INFORMATION.BytesWritten = length;
    return NDIS_STATUS_SUCCESS;
}

static NDIS_STATUS SetOid(GMAC_ADAPTER *a, PNDIS_OID_REQUEST request)
{
    const NDIS_OID oid = request->DATA.SET_INFORMATION.Oid;
    const ULONG length = request->DATA.SET_INFORMATION.InformationBufferLength;
    const UCHAR *data = request->DATA.SET_INFORMATION.InformationBuffer;
    ULONG value;
    request->DATA.SET_INFORMATION.BytesRead = 0;
    request->DATA.SET_INFORMATION.BytesNeeded = 0;
    if (length && !data) return NDIS_STATUS_INVALID_DATA;
    switch (oid) {
    case OID_GEN_CURRENT_PACKET_FILTER:
    case OID_GEN_CURRENT_LOOKAHEAD:
        if (length != sizeof(value)) {
            request->DATA.SET_INFORMATION.BytesNeeded = sizeof(value);
            return NDIS_STATUS_INVALID_LENGTH;
        }
        RtlCopyMemory(&value, data, sizeof(value));
        if (oid == OID_GEN_CURRENT_PACKET_FILTER) {
            if (value & ~GMAC_FILTERS) return NDIS_STATUS_NOT_SUPPORTED;
            a->Filter = value;
            a->Promiscuous = (value & NDIS_PACKET_TYPE_PROMISCUOUS) != 0;
            if (a->Platform.IsEqos && IsAccessible(a) && a->Drain.Phase == GmacRunning &&
                a->Link.Mbps && !a->LinkUpdating)
                GmacEqosProgramFilter(&a->Backend.Csr, a->Promiscuous);
        } else {
            if (value > GMAC_MTU) return NDIS_STATUS_INVALID_DATA;
            a->Lookahead = value;
        }
        break;
    case OID_802_3_MULTICAST_LIST:
        if (length % 6u) return NDIS_STATUS_INVALID_LENGTH;
        if (length > sizeof(a->Multicast)) return NDIS_STATUS_MULTICAST_FULL;
        for (ULONG i = 0; i < length; i += 6u) {
            if (GmacAddressKind(data + i) != GmacMulticast) return NDIS_STATUS_INVALID_DATA;
        }
        if (length) RtlCopyMemory(a->Multicast, data, length);
        a->MulticastCount = length / 6u;
        break;
    case OID_GEN_INTERRUPT_MODERATION:
        if (length < NDIS_SIZEOF_INTERRUPT_MODERATION_PARAMETERS_REVISION_1) {
            request->DATA.SET_INFORMATION.BytesNeeded = NDIS_SIZEOF_INTERRUPT_MODERATION_PARAMETERS_REVISION_1;
            return NDIS_STATUS_INVALID_LENGTH;
        }
        return NDIS_STATUS_INVALID_DATA;
    default:
        return NDIS_STATUS_NOT_SUPPORTED;
    }
    request->DATA.SET_INFORMATION.BytesRead = length;
    return NDIS_STATUS_SUCCESS;
}

static NDIS_STATUS HandleSetPower(GMAC_ADAPTER *a, PNDIS_OID_REQUEST request)
{
    const ULONG length = request->DATA.SET_INFORMATION.InformationBufferLength;
    const UCHAR *data = request->DATA.SET_INFORMATION.InformationBuffer;
    NDIS_DEVICE_POWER_STATE state;
    BOOLEAN enteringLowPower, leavingLowPower, shouldStart = FALSE;
    GMAC_U64 epoch = 0;

    // WDK requires OID_PNP_SET_POWER to return NDIS_STATUS_SUCCESS; NDIS issues it at PASSIVE_LEVEL.
    request->DATA.SET_INFORMATION.BytesRead = 0;
    request->DATA.SET_INFORMATION.BytesNeeded = 0;
    if (length < sizeof(state) || !data) {
        TraceLoggingWrite(SunxiTrace, "GmacSetPowerInvalidBuffer",
            TraceLoggingUInt32(length, "Length"));
        return NDIS_STATUS_SUCCESS;
    }
    RtlCopyMemory(&state, data, sizeof(state));
    request->DATA.SET_INFORMATION.BytesRead = sizeof(state);
    if (state < NdisDeviceStateD0 || state > NdisDeviceStateD3) {
        TraceLoggingWrite(SunxiTrace, "GmacSetPowerInvalidState",
            TraceLoggingUInt32((ULONG)state, "PowerState"));
        return NDIS_STATUS_SUCCESS;
    }

    NdisAcquireSpinLock(&a->Lock);
    enteringLowPower = !a->LowPower && state != NdisDeviceStateD0;
    leavingLowPower = a->LowPower && state == NdisDeviceStateD0;
    NdisReleaseSpinLock(&a->Lock);

    if (enteringLowPower) {
        (void)Quiesce(a);
        while (InterlockedCompareExchange(&a->LinkWorkQueued, 0, 0) != 0) {
            LARGE_INTEGER delay;
            delay.QuadPart = -100000LL;
            KeDelayExecutionThread(KernelMode, FALSE, &delay);
        }
        KeWaitForSingleObject(&a->TxIdle, Executive, KernelMode, FALSE, NULL);
        NdisAcquireSpinLock(&a->Lock);
        a->LowPower = TRUE;
        InterlockedExchange(&a->Accessible, 0);
        if (!a->Drain.WantRunning && GmacDrainReady(&a->Drain))
            GmacSetPausedWithoutRequest(&a->Drain);
        NdisReleaseSpinLock(&a->Lock);
    } else if (leavingLowPower) {
        NdisAcquireSpinLock(&a->Lock);
        a->LowPower = FALSE;
        if (!a->SurpriseRemoved) InterlockedExchange(&a->Accessible, 1);
        shouldStart = !a->SurpriseRemoved && !a->Faulted && !a->ResetQueued &&
            a->Drain.WantRunning && a->Drain.Pause == GmacPauseIdle;
        if (shouldStart) epoch = GmacRunIntent(&a->Drain, TRUE);
        NdisReleaseSpinLock(&a->Lock);
        if (shouldStart) (void)StartTransport(a, epoch);
    }

    return NDIS_STATUS_SUCCESS;
}

_Use_decl_annotations_
NDIS_STATUS GmacOid(NDIS_HANDLE context, PNDIS_OID_REQUEST request)
{
    GMAC_ADAPTER *a = context;
    NDIS_STATUS status;
    if (request->RequestType == NdisRequestSetInformation &&
        request->DATA.SET_INFORMATION.Oid == OID_PNP_SET_POWER) {
        return HandleSetPower(a, request);
    }
    NdisAcquireSpinLock(&a->Lock);
    switch (request->RequestType) {
    case NdisRequestQueryInformation:
    case NdisRequestQueryStatistics:
        status = QueryOid(a, request);
        break;
    case NdisRequestSetInformation:
        status = SetOid(a, request);
        break;
    default:
        status = NDIS_STATUS_NOT_SUPPORTED;
        break;
    }
    NdisReleaseSpinLock(&a->Lock);
    return status;
}

_Use_decl_annotations_
VOID GmacCancelOid(NDIS_HANDLE context, PVOID request)
{
    UNREFERENCED_PARAMETER(context);
    UNREFERENCED_PARAMETER(request);
    // All OIDs above complete synchronously.
}

static NDIS_STATUS AllocateDma(GMAC_ADAPTER *a, PDEVICE_OBJECT pdo)
{
    DEVICE_DESCRIPTION desc = {0};
    GMAC_DMA_STORAGE *storage;
    PHYSICAL_ADDRESS maximum;
    ULONG mapRegisters;
    maximum.QuadPart = MAXULONG;
    desc.Version = DEVICE_DESCRIPTION_VERSION3;
    desc.Master = TRUE;
    desc.InterfaceType = PNPBus;
    desc.DmaAddressWidth = 32;
    desc.MaximumLength = GMAC_COMMON_LENGTH;
    storage = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*storage), GMAC_TAG);
    if (!storage) return NDIS_STATUS_RESOURCES;
    a->Dma = storage;
    storage->Pdo = pdo;
    ObReferenceObject(pdo);
    storage->Backend = a->Backend;
    storage->Adapter = IoGetDmaAdapter(pdo, &desc, &mapRegisters);
    if (!storage->Adapter) return NDIS_STATUS_RESOURCES;
    if (!storage->Adapter->DmaOperations->AllocateCommonBufferEx) return NDIS_STATUS_NOT_SUPPORTED;
    storage->Common = storage->Adapter->DmaOperations->AllocateCommonBufferEx(storage->Adapter,
        &maximum, GMAC_COMMON_LENGTH, &storage->Logical, FALSE, 0);
    if (!storage->Common) return NDIS_STATUS_RESOURCES;
    if (storage->Logical.QuadPart <= 0 ||
        (ULONGLONG)storage->Logical.QuadPart > (ULONGLONG)MAXULONG - (GMAC_COMMON_LENGTH - 1u) ||
        storage->Logical.LowPart % GMAC_DESC_BYTES || (ULONG_PTR)storage->Common % GMAC_DESC_BYTES)
        return NDIS_STATUS_INVALID_ADDRESS;
    return NDIS_STATUS_SUCCESS;
}

static NDIS_STATUS AllocateReceive(GMAC_ADAPTER *a)
{
    NET_BUFFER_LIST_POOL_PARAMETERS pool = {0};
    pool.Header.Type = NDIS_OBJECT_TYPE_DEFAULT;
    pool.Header.Revision = NET_BUFFER_LIST_POOL_PARAMETERS_REVISION_1;
    pool.Header.Size = NDIS_SIZEOF_NET_BUFFER_LIST_POOL_PARAMETERS_REVISION_1;
    pool.ProtocolId = NDIS_PROTOCOL_ID_DEFAULT;
    pool.PoolTag = GMAC_TAG;
    pool.fAllocateNetBuffer = TRUE;
    a->ReceivePool = NdisAllocateNetBufferListPool(a->Handle, &pool);
    if (!a->ReceivePool) return NDIS_STATUS_RESOURCES;
    for (ULONG i = 0; i < RTL_NUMBER_OF(a->Rx); ++i) {
        GMAC_RECEIVE *entry = &a->Rx[i];
        PMDL mdl = IoAllocateMdl(entry->Bytes, sizeof(entry->Bytes), FALSE, FALSE, NULL);
        PNET_BUFFER_LIST list;
        if (!mdl) return NDIS_STATUS_RESOURCES;
        MmBuildMdlForNonPagedPool(mdl);
        list = NdisAllocateNetBufferAndNetBufferList(a->ReceivePool, 0, 0,
            mdl, 0, sizeof(entry->Bytes));
        if (!list) {
            IoFreeMdl(mdl);
            return NDIS_STATUS_RESOURCES;
        }
        list->SourceHandle = a->Handle;
        entry->Mdl = mdl;
        entry->List = list;
        a->ReceiveSlots = i + 1;
    }
    return NDIS_STATUS_SUCCESS;
}

static NDIS_STATUS RegisterAttributes(GMAC_ADAPTER *a)
{
    NDIS_MINIPORT_ADAPTER_REGISTRATION_ATTRIBUTES reg = {0};
    NDIS_MINIPORT_ADAPTER_GENERAL_ATTRIBUTES general = {0};
    NDIS_PM_CAPABILITIES power = {0};
    NDIS_STATUS status;
    reg.Header.Type = NDIS_OBJECT_TYPE_MINIPORT_ADAPTER_REGISTRATION_ATTRIBUTES;
    reg.Header.Revision = NDIS_MINIPORT_ADAPTER_REGISTRATION_ATTRIBUTES_REVISION_2;
    reg.Header.Size = NDIS_SIZEOF_MINIPORT_ADAPTER_REGISTRATION_ATTRIBUTES_REVISION_2;
    reg.MiniportAdapterContext = a;
    reg.AttributeFlags = NDIS_MINIPORT_ATTRIBUTES_HARDWARE_DEVICE |
        NDIS_MINIPORT_ATTRIBUTES_BUS_MASTER;
    reg.InterfaceType = NdisInterfacePNPBus;
    status = NdisMSetMiniportAttributes(a->Handle, (PNDIS_MINIPORT_ADAPTER_ATTRIBUTES)&reg);
    if (status != NDIS_STATUS_SUCCESS) return status;
    general.Header.Type = NDIS_OBJECT_TYPE_MINIPORT_ADAPTER_GENERAL_ATTRIBUTES;
    general.Header.Revision = NDIS_MINIPORT_ADAPTER_GENERAL_ATTRIBUTES_REVISION_2;
    general.Header.Size = NDIS_SIZEOF_MINIPORT_ADAPTER_GENERAL_ATTRIBUTES_REVISION_2;
    general.MediaType = NdisMedium802_3;
    general.PhysicalMediumType = NdisPhysicalMedium802_3;
    general.MtuSize = GMAC_MTU;
    general.MaxXmitLinkSpeed = general.MaxRcvLinkSpeed = 1000000000u;
    general.MediaConnectState = MediaConnectStateDisconnected;
    general.MediaDuplexState = MediaDuplexStateUnknown;
    general.LookaheadSize = a->Lookahead;
    general.SupportedPacketFilters = GMAC_FILTERS;
    general.MaxMulticastListSize = GMAC_MULTICAST_MAX;
    general.MacAddressLength = sizeof(a->Platform.Mac);
    RtlCopyMemory(general.PermanentMacAddress, a->Platform.Mac, general.MacAddressLength);
    RtlCopyMemory(general.CurrentMacAddress, a->Platform.Mac, general.MacAddressLength);
    general.AccessType = NET_IF_ACCESS_BROADCAST;
    general.DirectionType = NET_IF_DIRECTION_SENDRECEIVE;
    general.ConnectionType = NET_IF_CONNECTION_DEDICATED;
    general.IfType = IF_TYPE_ETHERNET_CSMACD;
    general.IfConnectorPresent = TRUE;
    general.SupportedStatistics = GMAC_STAT_FLAGS(GMAC_STATS_SUPPORTED);
    general.SupportedOidList = SupportedOids;
    general.SupportedOidListLength = sizeof(SupportedOids);
    power.Header.Type = NDIS_OBJECT_TYPE_DEFAULT;
    power.Header.Revision = NDIS_PM_CAPABILITIES_REVISION_2;
    power.Header.Size = NDIS_SIZEOF_NDIS_PM_CAPABILITIES_REVISION_2;
    power.MinMagicPacketWakeUp = NdisDeviceStateUnspecified;
    power.MinPatternWakeUp = NdisDeviceStateUnspecified;
    power.MinLinkChangeWakeUp = NdisDeviceStateUnspecified;
    general.PowerManagementCapabilitiesEx = &power;
    return NdisMSetMiniportAttributes(a->Handle, (PNDIS_MINIPORT_ADAPTER_ATTRIBUTES)&general);
}

static NDIS_STATUS RegisterInterrupt(GMAC_ADAPTER *a)
{
    NDIS_MINIPORT_INTERRUPT_CHARACTERISTICS irq = {0};
    NDIS_STATUS status;
    irq.Header.Type = NDIS_OBJECT_TYPE_MINIPORT_INTERRUPT;
    irq.Header.Revision = NDIS_MINIPORT_INTERRUPT_REVISION_1;
    irq.Header.Size = NDIS_SIZEOF_MINIPORT_INTERRUPT_CHARACTERISTICS_REVISION_1;
    irq.InterruptHandler = GmacInterrupt;
    irq.InterruptDpcHandler = GmacDpc;
    irq.DisableInterruptHandler = GmacDisableInterrupt;
    irq.EnableInterruptHandler = GmacEnableInterrupt;
    status = NdisMRegisterInterruptEx(a->Handle, a, &irq, &a->Interrupt);
    if (status == NDIS_STATUS_SUCCESS && irq.InterruptType != NDIS_CONNECT_LINE_BASED)
        return NDIS_STATUS_NOT_SUPPORTED;
    return status;
}

static NDIS_IO_WORKITEM_FUNCTION LinkPollWorker;
_Use_decl_annotations_
static VOID LinkPollWorker(PVOID context, NDIS_HANDLE item)
{
    GMAC_ADAPTER *a = context;
    UNREFERENCED_PARAMETER(item);
    if (!a) return;
    if (InterlockedCompareExchange(&a->LinkTimerActive, 0, 0) && IsAccessible(a)) (void)GmacRefreshLink(a);
    // Must be the worker's very last access to `a` so ReleaseAdapter cannot free `a` under us.
    InterlockedExchange(&a->LinkWorkQueued, 0);
}

static NDIS_TIMER_FUNCTION LinkPollTimer;
_Use_decl_annotations_
static VOID LinkPollTimer(PVOID system1, PVOID context, PVOID system2, PVOID system3)
{
    GMAC_ADAPTER *a = context;
    BOOLEAN queue = FALSE;
    UNREFERENCED_PARAMETER(system1);
    UNREFERENCED_PARAMETER(system2);
    UNREFERENCED_PARAMETER(system3);
    if (!a) return;
    NdisAcquireSpinLock(&a->Lock);
    if (a->LinkTimerActive && IsAccessible(a) && a->LinkWork &&
        InterlockedCompareExchange(&a->LinkWorkQueued, 1, 0) == 0) {
        queue = TRUE;
    }
    NdisReleaseSpinLock(&a->Lock);
    if (queue) NdisQueueIoWorkItem(a->LinkWork, LinkPollWorker, a);
}

static void ReleaseAdapter(GMAC_ADAPTER *a, BOOLEAN freeDma)
{
    if (a->LinkTimer) {
        StopLinkPolling(a);
        KeFlushQueuedDpcs();
        while (InterlockedCompareExchange(&a->LinkWorkQueued, 0, 0) != 0) {
            LARGE_INTEGER delay;
            delay.QuadPart = -100000LL;
            KeDelayExecutionThread(KernelMode, FALSE, &delay);
        }
        NdisAcquireSpinLock(&a->Lock);
        NdisReleaseSpinLock(&a->Lock);
        NdisFreeTimerObject(a->LinkTimer);
    }
    if (a->LinkWork) NdisFreeIoWorkItem(a->LinkWork);
    if (a->Interrupt) {
        NdisMSynchronizeWithInterruptEx(a->Interrupt, 0, GmacMask, a);
        NdisMDeregisterInterruptEx(a->Interrupt);
    }
    if (a->ResetWork) NdisFreeIoWorkItem(a->ResetWork);
    for (ULONG i = 0; i < a->ReceiveSlots; ++i) {
        NdisFreeNetBufferList(a->Rx[i].List);
        IoFreeMdl(a->Rx[i].Mdl);
    }
    if (a->ReceivePool) NdisFreeNetBufferListPool(a->ReceivePool);
    if (freeDma) {
        GMAC_DMA_STORAGE *storage = a->Dma;
        if (storage) {
            if (storage->Common) storage->Adapter->DmaOperations->FreeCommonBuffer(storage->Adapter,
                GMAC_COMMON_LENGTH, storage->Logical, storage->Common, FALSE);
            if (storage->Adapter) storage->Adapter->DmaOperations->PutDmaAdapter(storage->Adapter);
            ObDereferenceObject(storage->Pdo);
            ExFreePool(storage);
        }
        a->Backend.Release(a->Backend.Csr.Context);
    } else {
        // Retain the isolated backing, HAL adapter, PDO and provider lease
        // for this boot. None of them holds an NDIS request or NBL. This is
        // a terminal hardware fault, not a safe DMA stop.
        TraceLoggingWrite(SunxiTrace, "GmacDmaQuarantined",
            TraceLoggingUInt32(GMAC_COMMON_LENGTH, "RetainedBytes"));
    }
    NdisFreeSpinLock(&a->Lock);
    ExFreePool(a);
}

_Use_decl_annotations_
VOID GmacHalt(NDIS_HANDLE context, NDIS_HALT_ACTION action)
{
    GMAC_ADAPTER *a = context;
    BOOLEAN drained, canRetry, freeDma;
    UNREFERENCED_PARAMETER(action);
    // Successful Pause precedes Halt. Preserve mappings on a contract
    // violation if DMA or the protocol still owns any buffers.
    NdisAcquireSpinLock(&a->Lock);
    drained = GmacDrainCanRelease(&a->Drain) && !a->ResetQueued;
    freeDma = GmacDrainCanFreeDma(&a->Drain);
    canRetry = !a->ResetQueued && a->Drain.Pause == GmacPauseIdle;
    NdisReleaseSpinLock(&a->Lock);
    if (!drained && canRetry && Quiesce(a)) {
        NdisAcquireSpinLock(&a->Lock);
        if (GmacDrainReady(&a->Drain)) GmacSetPausedWithoutRequest(&a->Drain);
        drained = GmacDrainCanRelease(&a->Drain);
        freeDma = GmacDrainCanFreeDma(&a->Drain);
        NdisReleaseSpinLock(&a->Lock);
    }
    if (drained) ReleaseAdapter(a, freeDma);
}

NDIS_STATUS GmacAttach(NDIS_HANDLE adapter, PDEVICE_OBJECT pdo,
    const GMAC_PLATFORM *platform, const GMAC_BACKEND *backend)
{
    GMAC_ADAPTER *a;
    NDIS_STATUS status;
    if (!backend->Csr.Read || !backend->Csr.Write || !backend->Csr.Step ||
        !backend->Start || !backend->ConfigureLink || !backend->InterruptMask || !backend->KickTx ||
        !backend->KickRx || !backend->Fence || !backend->Release) {
        if (backend->Release) backend->Release(backend->Csr.Context);
        return NDIS_STATUS_NOT_SUPPORTED;
    }
    a = ExAllocatePool2(POOL_FLAG_NON_PAGED | POOL_FLAG_UNINITIALIZED, sizeof(*a), GMAC_TAG);
    if (!a) {
        backend->Release(backend->Csr.Context);
        return NDIS_STATUS_RESOURCES;
    }
    RtlZeroMemory(a, sizeof(*a));
    a->Handle = adapter;

    a->Backend = *backend;
    a->Platform = *platform;
    a->Rings.Eqos = platform->IsEqos;
    a->Lookahead = GMAC_MTU;
    a->Drain.DmaSafe = TRUE;
    a->Accessible = TRUE;
    NdisAllocateSpinLock(&a->Lock);
    KeInitializeMutex(&a->MediaGate, 0);
    KeInitializeEvent(&a->TxIdle, NotificationEvent, TRUE);
    status = RegisterAttributes(a);
    if (status == NDIS_STATUS_SUCCESS) {
        a->ResetWork = NdisAllocateIoWorkItem(a->Handle);
        a->LinkWork = NdisAllocateIoWorkItem(a->Handle);
        if (!a->ResetWork || !a->LinkWork) status = NDIS_STATUS_RESOURCES;
    }
    // Link polling is the only event source for an unplugged PHY.
    if (status == NDIS_STATUS_SUCCESS) {
        NDIS_TIMER_CHARACTERISTICS timerChars = {0};
        timerChars.Header.Type = NDIS_OBJECT_TYPE_TIMER_CHARACTERISTICS;
        timerChars.Header.Revision = NDIS_TIMER_CHARACTERISTICS_REVISION_1;
        timerChars.Header.Size = NDIS_SIZEOF_TIMER_CHARACTERISTICS_REVISION_1;
        timerChars.AllocationTag = GMAC_TAG;
        timerChars.TimerFunction = LinkPollTimer;
        timerChars.FunctionContext = a;
        status = NdisAllocateTimerObject(a->Handle, &timerChars, &a->LinkTimer);
        if (status != NDIS_STATUS_SUCCESS) a->LinkTimer = NULL;
    }
    if (status == NDIS_STATUS_SUCCESS) status = AllocateDma(a, pdo);
    if (status == NDIS_STATUS_SUCCESS) status = AllocateReceive(a);
    if (status == NDIS_STATUS_SUCCESS) status = RegisterInterrupt(a);
    if (status != NDIS_STATUS_SUCCESS) ReleaseAdapter(a, TRUE);
    return status;
}

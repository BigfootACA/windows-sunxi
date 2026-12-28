/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "gmac_internal.h"

static void CopyToDma(PUCHAR dst, const UCHAR *src, ULONG len)
{
    ULONG i = 0;
    while (i + 8u <= len) {
        ULONGLONG word;
        RtlCopyMemory(&word, src + i, sizeof(word));
        WRITE_REGISTER_ULONG64((volatile ULONGLONG *)(dst + i), word);
        i += 8u;
    }
    while (i < len) {
        WRITE_REGISTER_UCHAR(dst + i, src[i]);
        ++i;
    }
}

static void CopyFromDma(UCHAR *dst, const UCHAR *src, ULONG len)
{
    ULONG i = 0;
    while (i + 8u <= len) {
        ULONGLONG word = READ_REGISTER_ULONG64((volatile ULONGLONG *)(src + i));
        RtlCopyMemory(dst + i, &word, sizeof(word));
        i += 8u;
    }
    while (i < len) {
        dst[i] = READ_REGISTER_UCHAR((volatile UCHAR *)(src + i));
        ++i;
    }
}

static void Append(GMAC_NBL_CHAIN *chain, PNET_BUFFER_LIST nbl)
{
    NET_BUFFER_LIST_NEXT_NBL(nbl) = NULL;
    if (chain->Tail) NET_BUFFER_LIST_NEXT_NBL(chain->Tail) = nbl;
    else chain->Head = nbl;
    chain->Tail = nbl;
    ++chain->Count;
}

static PNET_BUFFER_LIST Pop(GMAC_NBL_CHAIN *chain)
{
    PNET_BUFFER_LIST nbl = chain->Head;
    if (!nbl) return NULL;
    chain->Head = NET_BUFFER_LIST_NEXT_NBL(nbl);
    if (!chain->Head) chain->Tail = NULL;
    NET_BUFFER_LIST_NEXT_NBL(nbl) = NULL;
    --chain->Count;
    return nbl;
}

static BOOLEAN AtDispatch(void)
{
    return KeGetCurrentIrql() == DISPATCH_LEVEL;
}

static BOOLEAN IrqRunning(GMAC_ADAPTER *a)
{
    return InterlockedCompareExchange(&a->IrqRunning, 0, 0) != 0;
}

void GmacCompleteSends(GMAC_ADAPTER *a, GMAC_NBL_CHAIN *chain, BOOLEAN accepted)
{
    BOOLEAN pauseComplete;
    if (!chain->Head) return;
    NdisMSendNetBufferListsComplete(a->Handle, chain->Head,
        AtDispatch() ? NDIS_SEND_COMPLETE_FLAGS_DISPATCH_LEVEL : 0);
    if (!accepted) return;
    NdisAcquireSpinLock(&a->Lock);
    a->Drain.Sends -= chain->Count;
    pauseComplete = UpdateDrain(a);
    NdisReleaseSpinLock(&a->Lock);
    if (pauseComplete) NdisMPauseComplete(a->Handle);
}

void GmacCompleteOne(GMAC_NBL_CHAIN *done, PNET_BUFFER_LIST nbl, NDIS_STATUS status)
{
    NET_BUFFER_LIST_STATUS(nbl) = status;
    Append(done, nbl);
}

void GmacFinishTx(GMAC_ADAPTER *a, GMAC_NBL_CHAIN *done)
{
    if (a->TxList && !a->TxNext && !a->Rings.TxUsed) {
        GmacCompleteOne(done, a->TxList, a->TxResult);
        a->TxList = NULL;
    }
}

static void ReapTx(GMAC_ADAPTER *a, GMAC_NBL_CHAIN *done)
{
    while (a->Rings.TxUsed) {
        GMAC_U64 cookie;
        GMAC_RESULT wire;
        GMAC_RESULT result = GmacTxComplete(&a->Rings, &cookie, &wire);
        if (result == GmacBusy) break;
        if (wire == GmacOk && cookie && cookie <= GMAC_RING_SLOTS) {
            const GMAC_TX_FRAME *frame = &a->TxFrames[(ULONG)cookie - 1u];
            GmacCountFrame(&a->TxCounters, frame->Kind, frame->Size);
        } else if (wire == GmacFailed) ++a->TxCounters.Errors;
        if (result == GmacFailed) {
            if (a->TxResult == NDIS_STATUS_SUCCESS) a->TxResult = NDIS_STATUS_FAILURE;
        }
    }
    GmacFinishTx(a, done);
}

static void PumpTx(GMAC_ADAPTER *a, GMAC_NBL_CHAIN *done)
{
    ULONG work = 0;
    const ULONG maxUsed = a->Platform.IsEqos ? (GMAC_RING_SLOTS - 1u) : GMAC_RING_SLOTS;
    BOOLEAN queued = FALSE;
    for (; work < maxUsed && a->Rings.TxUsed < maxUsed; ++work) {
        PUCHAR dst;
        PVOID src;
        ULONG length, padded, slot;
        if (!a->TxList) {
            a->TxList = Pop(&a->Queue);
            if (!a->TxList) break;
            a->TxNext = NET_BUFFER_LIST_FIRST_NB(a->TxList);
            a->TxResult = a->TxNext ? NDIS_STATUS_SUCCESS : NDIS_STATUS_INVALID_DATA;
        }
        if (!a->TxNext) {
            GmacFinishTx(a, done);
            if (a->TxList) break;
            continue;
        }
        length = NET_BUFFER_DATA_LENGTH(a->TxNext);
        if (length < 14 || length > sizeof(a->TxCopy)) {
            a->TxResult = NDIS_STATUS_INVALID_LENGTH;
            a->TxNext = NULL;
            GmacFinishTx(a, done);
            continue;
        }
        src = NdisGetDataBuffer(a->TxNext, length, a->TxCopy, 1, 0);
        if (!src) {
            a->TxResult = NDIS_STATUS_RESOURCES;
            a->TxNext = NULL;
            GmacFinishTx(a, done);
            continue;
        }
        if (src != a->TxCopy) RtlCopyMemory(a->TxCopy, src, length);
        padded = max(length, GMAC_FRAME_NO_FCS_MIN);
        RtlZeroMemory(a->TxCopy + length, padded - length);
        slot = (a->Rings.TxHead + a->Rings.TxUsed) % GMAC_RING_SLOTS;
        a->TxFrames[slot].Kind = GmacAddressKind(a->TxCopy);
        a->TxFrames[slot].Size = padded;
        dst = a->Dma->Common + GMAC_TX_DATA_OFFSET + slot * GMAC_BUFFER_STRIDE;
        CopyToDma(dst, a->TxCopy, padded);
        if (GmacTxQueue(&a->Rings, padded, slot + 1u) != GmacOk) {
            a->TxResult = NDIS_STATUS_FAILURE;
            a->TxNext = NULL;
            GmacFinishTx(a, done);
            break;
        }
        queued = TRUE;
        a->TxNext = NET_BUFFER_NEXT_NB(a->TxNext);
    }
    if (queued) {
        GmacDmaBarrier();
        a->Backend.KickTx(a->Backend.Csr.Context,
            (a->Rings.TxHead + a->Rings.TxUsed) % GMAC_RING_SLOTS);
    }
}

void GmacCancelTx(GMAC_ADAPTER *a, GMAC_NBL_CHAIN *done, PVOID cancelId, BOOLEAN all)
{
    GMAC_NBL_CHAIN kept = {0};
    PNET_BUFFER_LIST nbl;
    while ((nbl = Pop(&a->Queue)) != NULL) {
        if (all || NDIS_GET_NET_BUFFER_LIST_CANCEL_ID(nbl) == cancelId)
            GmacCompleteOne(done, nbl, NDIS_STATUS_SEND_ABORTED);
        else Append(&kept, nbl);
    }
    a->Queue = kept;
    if (a->TxList && (all || NDIS_GET_NET_BUFFER_LIST_CANCEL_ID(a->TxList) == cancelId)) {
        a->TxNext = NULL;
        a->TxResult = NDIS_STATUS_SEND_ABORTED;
        for (ULONG i = 0; i < a->Rings.TxUsed; ++i) {
            ULONG slot = (a->Rings.TxHead + i) % GMAC_RING_SLOTS;
            (void)GmacTxCancel(&a->Rings, slot + 1u);
        }
        GmacFinishTx(a, done);
    }
}

static BOOLEAN ReceiveFilter(GMAC_ADAPTER *a, const UCHAR *bytes)
{
    GMAC_ADDRESS_KIND kind = GmacAddressKind(bytes);
    if (a->Filter & NDIS_PACKET_TYPE_PROMISCUOUS) return TRUE;
    if (kind == GmacBroadcast)
        return (a->Filter & NDIS_PACKET_TYPE_BROADCAST) != 0;
    if (kind == GmacDirected)
        return (a->Filter & NDIS_PACKET_TYPE_DIRECTED) &&
            RtlEqualMemory(bytes, a->Platform.Mac, sizeof(a->Platform.Mac));
    if (a->Filter & NDIS_PACKET_TYPE_ALL_MULTICAST) return TRUE;
    if (a->Filter & NDIS_PACKET_TYPE_MULTICAST) {
        for (ULONG i = 0; i < a->MulticastCount; ++i) {
            if (RtlEqualMemory(bytes, a->Multicast[i], sizeof(a->Multicast[i]))) return TRUE;
        }
    }
    return FALSE;
}

static void PumpRx(GMAC_ADAPTER *a, ULONG budget, GMAC_NBL_CHAIN *received)
{
    ULONG work = 0;
    for (; work < GMAC_RING_SLOTS && received->Count < budget; ++work) {
        GMAC_TICKET ticket;
        GMAC_U32 size;
        GMAC_RX_FAULT fault;
        GMAC_RECEIVE *entry = NULL;
        UCHAR destination[6];
        PUCHAR src;
        GMAC_BOOL admit;
        GMAC_RESULT status = GmacRxPeek(&a->Rings, &ticket, &size, &fault);
        if (status == GmacDropped) {
            if (fault == GmacRxErroredFrame) ++a->RxCounters.Errors;
            if (fault == GmacRxDiscardedFrame) ++a->RxCounters.Discards;
            continue;
        }
        if (status != GmacOk) break;
        src = a->Dma->Common + GMAC_RX_DATA_OFFSET + ticket.Slot * GMAC_BUFFER_STRIDE;
        CopyFromDma(destination, src, sizeof(destination));
        admit = ReceiveFilter(a, destination);
        if (admit) {
            for (ULONG i = 0; i < RTL_NUMBER_OF(a->Rx); ++i) {
                if (!a->Rx[i].Loaned) {
                    entry = &a->Rx[i];
                    break;
                }
            }
        }
        if (entry) CopyFromDma(entry->Bytes, src, size);
        (void)GmacRxReturn(&a->Rings, &ticket);
        if (!entry && admit) ++a->RxCounters.Discards;
        if (entry) {
            PNET_BUFFER_LIST nbl = entry->List;
            GmacCountFrame(&a->RxCounters, GmacAddressKind(destination), size);
            NET_BUFFER_DATA_LENGTH(NET_BUFFER_LIST_FIRST_NB(nbl)) = size;
            NET_BUFFER_LIST_STATUS(nbl) = NDIS_STATUS_SUCCESS;
            entry->Loaned = TRUE;
            ++a->Drain.Receives;
            Append(received, nbl);
        }
    }
    if (work) {
        GmacDmaBarrier();
        a->Backend.KickRx(a->Backend.Csr.Context,
            (a->Rings.RxHead + GMAC_RING_SLOTS - 1u) % GMAC_RING_SLOTS);
    }
}

_Use_decl_annotations_
VOID GmacDisableInterrupt(NDIS_HANDLE context)
{
    GMAC_ADAPTER *a = context;
    if (IsAccessible(a)) a->Backend.InterruptMask(a->Backend.Csr.Context, 0);
}

_Use_decl_annotations_
VOID GmacEnableInterrupt(NDIS_HANDLE context)
{
    GMAC_ADAPTER *a = context;
    if (IsAccessible(a) && IrqRunning(a) && !a->IrqHeld)
        a->Backend.InterruptMask(a->Backend.Csr.Context, GMAC_IRQS);
}

_Use_decl_annotations_
BOOLEAN GmacMask(NDIS_HANDLE context)
{
    GmacDisableInterrupt(context);
    return TRUE;
}

_Use_decl_annotations_
BOOLEAN GmacUnmask(NDIS_HANDLE context)
{
    GMAC_ADAPTER *a = context;
    a->IrqHeld = FALSE;
    GmacEnableInterrupt(context);
    return TRUE;
}

_Use_decl_annotations_
BOOLEAN GmacInterrupt(NDIS_HANDLE context, PBOOLEAN queueDefault, PULONG targetProcessors)
{
    GMAC_ADAPTER *a = context;
    *queueDefault = FALSE;
    *targetProcessors = 0;
    if (!IsAccessible(a) || !IrqRunning(a) || a->IrqHeld ||
        !(a->Platform.IsEqos ? GmacEqosInterruptAck(&a->Backend.Csr) :
            GmacInterruptAck(&a->Backend.Csr, GMAC_IRQS)))
        return FALSE;
    a->IrqHeld = TRUE;
    GmacDisableInterrupt(a);
    *queueDefault = TRUE;
    return TRUE;
}

_Use_decl_annotations_
VOID GmacDpc(NDIS_HANDLE context, PVOID dpcContext,
    PVOID throttleParameters, PVOID reserved)
{
    GMAC_ADAPTER *a = context;
    PNDIS_RECEIVE_THROTTLE_PARAMETERS throttle = throttleParameters;
    GMAC_NBL_CHAIN done = {0}, received = {0};
    BOOLEAN pauseComplete;
    BOOLEAN more = FALSE, unmask = FALSE;
    ULONG budget = throttle ? throttle->MaxNblsToIndicate : NDIS_INDICATE_ALL_NBLS;
    UNREFERENCED_PARAMETER(dpcContext);
    UNREFERENCED_PARAMETER(reserved);
    NdisAcquireSpinLock(&a->Lock);
    ++a->Drain.Upcalls;
    ++a->DpcActive;
    if (a->Drain.Phase == GmacRunning && IsAccessible(a) && !a->LinkUpdating && a->Rings.Accepting) {
        ReapTx(a, &done);
        if (a->Drain.WantRunning && a->Link.Mbps && !a->ResetQueued) {
            PumpTx(a, &done);
            PumpRx(a, budget, &received);
            more = budget != NDIS_INDICATE_ALL_NBLS && GmacRxReady(&a->Rings);
        }
    }
    if (throttle) throttle->MoreNblsPending = more;
    SignalTxIdle(a);
    NdisReleaseSpinLock(&a->Lock);
    GmacCompleteSends(a, &done, TRUE);
    if (received.Head) {
        BOOLEAN admit;
        NdisAcquireSpinLock(&a->Lock);
        admit = a->Drain.Phase == GmacRunning && a->Drain.WantRunning && a->Link.Mbps &&
            !a->LinkUpdating && !a->ResetQueued && IsAccessible(a);
        NdisReleaseSpinLock(&a->Lock);
        if (admit)
            NdisMIndicateReceiveNetBufferLists(a->Handle, received.Head,
                NDIS_DEFAULT_PORT_NUMBER, received.Count, NDIS_RECEIVE_FLAGS_DISPATCH_LEVEL);
        else GmacReturn(a, received.Head, NDIS_RETURN_FLAGS_DISPATCH_LEVEL);
    }
    NdisAcquireSpinLock(&a->Lock);
    if (a->DpcActive) --a->DpcActive;
    unmask = !more && a->DpcActive == 0;
    NdisReleaseSpinLock(&a->Lock);
    if (unmask) NdisMSynchronizeWithInterruptEx(a->Interrupt, 0, GmacUnmask, a);
    NdisAcquireSpinLock(&a->Lock);
    --a->Drain.Upcalls;
    pauseComplete = UpdateDrain(a);
    NdisReleaseSpinLock(&a->Lock);
    if (pauseComplete) NdisMPauseComplete(a->Handle);
}

_Use_decl_annotations_
VOID GmacSend(NDIS_HANDLE context, PNET_BUFFER_LIST lists, NDIS_PORT_NUMBER port, ULONG flags)
{
    GMAC_ADAPTER *a = context;
    GMAC_NBL_CHAIN rejected = {0}, done = {0};
    UNREFERENCED_PARAMETER(flags);
    NdisAcquireSpinLock(&a->Lock);
    while (lists) {
        PNET_BUFFER_LIST next = NET_BUFFER_LIST_NEXT_NBL(lists);
        if (a->Drain.Phase != GmacRunning || !a->Drain.WantRunning ||
            a->ResetQueued || !IsAccessible(a))
            GmacCompleteOne(&rejected, lists, NDIS_STATUS_PAUSED);
        else if (a->LinkUpdating)
            GmacCompleteOne(&rejected, lists, NDIS_STATUS_RESOURCES);
        else if (!a->Link.Mbps)
            GmacCompleteOne(&rejected, lists, NDIS_STATUS_MEDIA_DISCONNECTED);
        else if (port != NDIS_DEFAULT_PORT_NUMBER)
            GmacCompleteOne(&rejected, lists, NDIS_STATUS_INVALID_PORT);
        else if (a->Drain.Sends >= GMAC_RING_SLOTS)
            GmacCompleteOne(&rejected, lists, NDIS_STATUS_RESOURCES);
        else {
            Append(&a->Queue, lists);
            ++a->Drain.Sends;
        }
        lists = next;
    }
    if (a->Drain.Phase == GmacRunning && a->Drain.WantRunning && a->Link.Mbps &&
        !a->ResetQueued && !a->LinkUpdating && IsAccessible(a))
        PumpTx(a, &done);
    SignalTxIdle(a);
    NdisReleaseSpinLock(&a->Lock);
    GmacCompleteSends(a, &rejected, FALSE);
    GmacCompleteSends(a, &done, TRUE);
}

_Use_decl_annotations_
VOID GmacCancelSend(NDIS_HANDLE context, PVOID cancelId)
{
    GMAC_ADAPTER *a = context;
    GMAC_NBL_CHAIN done = {0};
    NdisAcquireSpinLock(&a->Lock);
    GmacCancelTx(a, &done, cancelId, FALSE);
    if (!a->TxList && a->Queue.Head && a->Drain.Phase == GmacRunning && a->Drain.WantRunning &&
        a->Link.Mbps && !a->ResetQueued && !a->LinkUpdating && IsAccessible(a))
        PumpTx(a, &done);
    NdisReleaseSpinLock(&a->Lock);
    GmacCompleteSends(a, &done, TRUE);
}

_Use_decl_annotations_
VOID GmacReturn(NDIS_HANDLE context, PNET_BUFFER_LIST lists, ULONG flags)
{
    GMAC_ADAPTER *a = context;
    BOOLEAN pauseComplete;
    UNREFERENCED_PARAMETER(flags);
    NdisAcquireSpinLock(&a->Lock);
    while (lists) {
        PNET_BUFFER_LIST next = NET_BUFFER_LIST_NEXT_NBL(lists);
        for (ULONG i = 0; i < RTL_NUMBER_OF(a->Rx); ++i) {
            if (a->Rx[i].List == lists && a->Rx[i].Loaned) {
                a->Rx[i].Loaned = FALSE;
                NET_BUFFER_LIST_NEXT_NBL(lists) = NULL;
                --a->Drain.Receives;
                break;
            }
        }
        lists = next;
    }
    pauseComplete = UpdateDrain(a);
    NdisReleaseSpinLock(&a->Lock);
    if (pauseComplete) NdisMPauseComplete(a->Handle);
}

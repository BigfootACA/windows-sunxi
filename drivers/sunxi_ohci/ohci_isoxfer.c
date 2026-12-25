/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * sunxi_ohci: isochronous transfers.
 *
 * ep->IsoFifo holds the requests taken from the WDF queue, in order. A request
 * gets a start frame, and its packets go onto the TD ring in ohci_iso.c as far
 * as there is room, so it may be longer than the ring. OhciDpc takes the
 * results and fills on. The caller holds c->Lock in every ...Locked function.
 */
#include "ohci_internal.h"

/* Frames between now and the first packet of a stream that is not running. */
#define ISO_START_FRAMES (OHCI_ISO_LEAD + 2u)

static EVT_WDF_REQUEST_CANCEL OhciIsoCancel;

ULONG OhciFrameLocked(OHCI_CONTROLLER *c)
{
    if (!c->Running) return c->FrameClock.Frame;
    return OhciFrameNow(&c->FrameClock, OhciMmioRead32(c, OHCI_REG_FMNUMBER), KeQueryInterruptTime());
}

/* After this the controller no longer uses an ED that was skipped or unlinked before. */
VOID OhciWaitFrameLocked(OHCI_CONTROLLER *c)
{
    if (!c->Running) return;
    const uint32_t start = OhciMmioRead32(c, OHCI_REG_FMNUMBER) & 0xFFFFu;
    for (ULONG i = 0; i < 400u; ++i) {
        KeStallExecutionProcessor(5);
        if ((OhciMmioRead32(c, OHCI_REG_FMNUMBER) & 0xFFFFu) != start) return;
    }
    OhciLog("SUNXI_OHCI: frame number stands still\n");
}

/* --- Buffers --- */

/* PASSIVE_LEVEL. A free block that is large enough, or a new one. */
OHCI_ISO_BUF *OhciGetIsoBuf(OHCI_CONTROLLER *c, ULONG dataBytes)
{
    const ULONG bytes = OHCI_ISO_DATA_OFF + dataBytes;
    KIRQL irql;
    KeAcquireSpinLock(&c->Lock, &irql);
    for (PLIST_ENTRY e = c->FreeIsoBufs.Flink; e != &c->FreeIsoBufs; e = e->Flink) {
        OHCI_ISO_BUF *b = CONTAINING_RECORD(e, OHCI_ISO_BUF, Link);
        if (b->Bytes >= bytes) {
            RemoveEntryList(e);
            KeReleaseSpinLock(&c->Lock, irql);
            return b;
        }
    }
    KeReleaseSpinLock(&c->Lock, irql);

    OHCI_ISO_BUF *b = (OHCI_ISO_BUF *)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*b), OHCI_POOL_TAG);
    if (!b) return NULL;
    NTSTATUS st = WdfCommonBufferCreate(c->DmaEnabler, bytes, WDF_NO_OBJECT_ATTRIBUTES, &b->Buf);
    if (!NT_SUCCESS(st)) {
        OhciLog("SUNXI_OHCI: WdfCommonBufferCreate(%lu) 0x%08x\n", bytes, st);
        ExFreePoolWithTag(b, OHCI_POOL_TAG);
        return NULL;
    }
    PHYSICAL_ADDRESS pa = WdfCommonBufferGetAlignedLogicalAddress(b->Buf);
    if ((pa.LowPart & 0xFFFu) || pa.HighPart) {
        OhciLog("SUNXI_OHCI: isochronous buffer at 0x%llx is not a page below 4 GiB\n", pa.QuadPart);
        WdfObjectDelete(b->Buf);
        ExFreePoolWithTag(b, OHCI_POOL_TAG);
        return NULL;
    }
    b->Va = (PUCHAR)WdfCommonBufferGetAlignedVirtualAddress(b->Buf);
    b->Pa = pa.LowPart;
    b->Bytes = bytes;
    return b;
}

/* No other request may be running. */
VOID OhciFreeIsoBufs(OHCI_CONTROLLER *c)
{
    while (!IsListEmpty(&c->FreeIsoBufs)) {
        OHCI_ISO_BUF *b = CONTAINING_RECORD(RemoveHeadList(&c->FreeIsoBufs), OHCI_ISO_BUF, Link);
        WdfObjectDelete(b->Buf);
        ExFreePoolWithTag(b, OHCI_POOL_TAG);
    }
}

/* --- Requests --- */

/* A packet ends where the next one begins. */
static ULONG IsoRoom(const OHCI_ISOREQ *r, ULONG packet)
{
    const struct _URB_ISOCH_TRANSFER *t = &r->Urb->UrbIsochronousTransfer;
    const ULONG end = packet + 1u < r->Packets ? t->IsoPacket[packet + 1u].Offset : r->Total;
    return end - t->IsoPacket[packet].Offset;
}

/* The packet has ended without data. */
static VOID IsoFailed(OHCI_ISOREQ *r, ULONG packet, USBD_STATUS status)
{
    r->Urb->UrbIsochronousTransfer.IsoPacket[packet].Status = status;
    r->Urb->UrbIsochronousTransfer.IsoPacket[packet].Length = 0u;
    ++r->Errors;
    ++r->Done;
}

static OHCI_ISOREQ *IsoFind(OHCI_EP_CTX *ep, ULONG id)
{
    for (ULONG i = 0; id && i < ep->IsoCount; ++i) {
        if (ep->IsoFifo[i].Id == id) return &ep->IsoFifo[i];
    }
    return NULL;
}

/* Take what the controller has finished, oldest first. */
static VOID IsoHarvestLocked(OHCI_CONTROLLER *c, OHCI_EP_CTX *ep)
{
    if (!ep->Linked || !c->Running) return;
    const ULONG now = OhciFrameLocked(c);
    const BOOLEAN isIn = (ep->EpAddr & 0x80u) != 0u;
    uint32_t td, cc, size;
    while (OhciIsoPeek(&ep->Iso, now, &td, &cc, &size)) {
        /* NULL: the request has been cancelled. */
        OHCI_ISOREQ *r = IsoFind(ep, ep->IsoOwner[td]);
        if (r) {
            const ULONG packet = ep->IsoPacket[td], room = IsoRoom(r, packet);
            USBD_ISO_PACKET_DESCRIPTOR *p = &r->Urb->UrbIsochronousTransfer.IsoPacket[packet];
            const ULONG bytes = isIn ? min(size, room) : room;
            PUCHAR user = isIn && bytes ? (PUCHAR)OhciResolveTransferVa(r->UserBuf, r->UserMdl) : NULL;
            if (cc == OHCI_TD_CC_NOTACCESSED_HI) {
                IsoFailed(r, packet, USBD_STATUS_ISO_NOT_ACCESSED_BY_HW);
            } else if (cc != OHCI_TD_CC_NOERROR) {
                IsoFailed(r, packet, OhciCcToUsbd(cc));
            } else if (isIn && bytes && !user) {
                IsoFailed(r, packet, USBD_STATUS_DATA_BUFFER_ERROR);
            } else {
                if (user) RtlCopyMemory(user + p->Offset, ep->IsoData + OhciIsoOffset(&ep->Iso, td), bytes);
                p->Status = USBD_STATUS_SUCCESS;
                p->Length = bytes;
                r->Bytes += bytes;
                ++r->Done;
            }
        }
        ep->IsoOwner[td] = 0u;
        OhciIsoPop(&ep->Iso);
    }
}

/*
 * Give the packets of r that have not ended an end. Those on the ring stay
 * there without an owner: their buffer is ours, so they do no harm.
 */
static VOID IsoStopLocked(OHCI_EP_CTX *ep, OHCI_ISOREQ *r)
{
    if (r->Done < r->Packets) r->Stopped = TRUE;
    for (ULONG i = 0; i < ep->Iso.Count; ++i) {
        const ULONG td = (ep->Iso.Head + i) % OHCI_ISO_TDS;
        if (ep->IsoOwner[td] != r->Id) continue;
        ep->IsoOwner[td] = 0u;
        IsoFailed(r, ep->IsoPacket[td], USBD_STATUS_ISO_NOT_ACCESSED_BY_HW);
    }
    for (; r->Filled < r->Packets; ++r->Filled) IsoFailed(r, r->Filled, USBD_STATUS_ISO_NOT_ACCESSED_BY_HW);
}

/* No request is left: take what may still be on the ring away from the controller. */
static VOID IsoFlushLocked(OHCI_CONTROLLER *c, OHCI_EP_CTX *ep)
{
    ep->IsoRunning = FALSE;
    if (!ep->Linked || !c->DmaVa || !ep->Iso.Count) return;
    ep->Iso.Ed->Control |= OHCI_ED_SKIP;
    OhciDmaBarrier();
    OhciWaitFrameLocked(c);
    OhciIsoReset(&ep->Iso);
    RtlZeroMemory(ep->IsoOwner, sizeof(ep->IsoOwner));
}

/* Queue packets as far as the ring has room. */
static VOID IsoFillLocked(OHCI_CONTROLLER *c, OHCI_EP_CTX *ep)
{
    const BOOLEAN isIn = (ep->EpAddr & 0x80u) != 0u;
    if (!ep->IsoCount) return;
    if (!ep->Linked) OhciLinkEdLocked(c, ep);
    if (!ep->Linked) return;
    for (ULONG q = 0; q < ep->IsoCount; ++q) {
        OHCI_ISOREQ *r = &ep->IsoFifo[q];
        struct _URB_ISOCH_TRANSFER *t = &r->Urb->UrbIsochronousTransfer;
        if (!r->Placed) {
            const ULONG now = OhciFrameLocked(c);
            ULONG start = t->StartFrame;
            if (t->TransferFlags & USBD_START_ISO_TRANSFER_ASAP) {
                /* Right behind the previous one, while that is still possible. */
                start = ep->IsoRunning && (LONG)(ep->IsoNext - now) >= (LONG)OHCI_ISO_LEAD ? ep->IsoNext :
                        now + ISO_START_FRAMES;
            } else if ((LONG)(start - now) > USBD_ISO_START_FRAME_RANGE ||
                       (LONG)(start - now) < -USBD_ISO_START_FRAME_RANGE) {
                r->BadStart = TRUE;
            }
            r->Start = (start + ep->IsoStep - 1u) / ep->IsoStep * ep->IsoStep;
            r->Placed = TRUE;
            if (r->BadStart) {
                IsoStopLocked(ep, r);
                ep->PumpPending = TRUE;
                WdfInterruptQueueDpcForIsr(c->Interrupt);
                continue;
            }
            t->StartFrame = r->Start;
            ep->IsoNext = r->Start + r->Packets * ep->IsoStep;
            ep->IsoRunning = TRUE;
        }
        PUCHAR user = NULL;
        while (r->Filled < r->Packets) {
            const ULONG frame = r->Start + r->Filled * ep->IsoStep;
            if ((LONG)(frame - OhciFrameLocked(c)) < (LONG)OHCI_ISO_LEAD) {
                IsoFailed(r, r->Filled++, USBD_STATUS_ISO_NOT_ACCESSED_LATE);
                if (r->Filled == r->Packets) {
                    /* Nothing may be left that interrupts. */
                    ep->PumpPending = TRUE;
                    WdfInterruptQueueDpcForIsr(c->Interrupt);
                }
                continue;
            }
            /* The DPC comes back: one TD in eight interrupts. */
            if (OhciIsoFull(&ep->Iso)) return;
            const ULONG td = OhciIsoNext(&ep->Iso), len = min(IsoRoom(r, r->Filled), ep->MaxPacket);
            if (!isIn && len) {
                PUCHAR dst = ep->IsoData + OhciIsoOffset(&ep->Iso, td);
                if (!user) user = (PUCHAR)OhciResolveTransferVa(r->UserBuf, r->UserMdl);
                if (user) RtlCopyMemory(dst, user + t->IsoPacket[r->Filled].Offset, len);
                else RtlZeroMemory(dst, len);
            }
            ep->IsoOwner[td] = r->Id;
            ep->IsoPacket[td] = r->Filled;
            /*
             * The last packet interrupts, so that the request ends in time. The
             * first one too: with a start far ahead the ring may hold only this
             * request, and only a few packets of it.
             */
            const BOOLEAN irq = !r->Filled || r->Filled + 1u == r->Packets || (td & 7u) == 7u || ep->IsoStep > 1u;
            OhciIsoPush(&ep->Iso, frame, len, irq);
            ++r->Filled;
            if (ep->Iso.Ed->Control & OHCI_ED_SKIP) {
                ep->Iso.Ed->Control &= ~OHCI_ED_SKIP;
                OhciDmaBarrier();
            }
        }
    }
}

/* STATUS_SUCCESS: r is filled in. */
static NTSTATUS IsoCheck(OHCI_CONTROLLER *c, OHCI_EP_CTX *ep, WDFREQUEST request, OHCI_ISOREQ *r)
{
    WDF_REQUEST_PARAMETERS params;
    WDF_REQUEST_PARAMETERS_INIT(&params);
    WdfRequestGetParameters(request, &params);
    PURB urb = (PURB)params.Parameters.Others.Arg1;
    if (params.Type != WdfRequestTypeDeviceControlInternal ||
        params.Parameters.DeviceIoControl.IoControlCode != IOCTL_INTERNAL_USB_SUBMIT_URB) return STATUS_NOT_SUPPORTED;
    if (!urb) return STATUS_INVALID_PARAMETER;
    if (urb->UrbHeader.Function != URB_FUNCTION_ISOCH_TRANSFER) return STATUS_NOT_SUPPORTED;
    if (!ep->IsoBuf || !c->DmaVa || !c->Running) return STATUS_DEVICE_NOT_READY;

    struct _URB_ISOCH_TRANSFER *t = &urb->UrbIsochronousTransfer;
    RtlZeroMemory(r, sizeof(*r));
    r->Request = request;
    r->Urb = urb;
    r->UserBuf = t->TransferBuffer;
    r->UserMdl = t->TransferBufferMDL;
    r->Total = t->TransferBufferLength;
    r->Packets = t->NumberOfPackets;
    if (!r->Packets || r->Packets > 1024u) return STATUS_INVALID_PARAMETER;
    for (ULONG i = 0; i < r->Packets; ++i) {
        const ULONG end = i + 1u < r->Packets ? t->IsoPacket[i + 1u].Offset : r->Total;
        if (t->IsoPacket[i].Offset > end || end > r->Total) return STATUS_INVALID_PARAMETER;
        if (!(ep->EpAddr & 0x80u) && end - t->IsoPacket[i].Offset > ep->MaxPacket) return STATUS_INVALID_PARAMETER;
    }
    for (ULONG i = 0; i < r->Packets; ++i) t->IsoPacket[i].Status = USBD_STATUS_ISO_NOT_ACCESSED_BY_HW;
    /* 0 is no request. */
    if (!++ep->IsoLastId) ++ep->IsoLastId;
    r->Id = ep->IsoLastId;
    return STATUS_SUCCESS;
}

/* Take requests in the order of the queue, start what can start. */
static VOID IsoPumpLocked(OHCI_CONTROLLER *c, OHCI_EP_CTX *ep, OHCI_DONE_ITEM *done, ULONG max, ULONG *count)
{
    ep->PumpPending = FALSE;
    while (ep->IsoCount < OHCI_ISO_FIFO) {
        if (*count == max) {
            ep->PumpPending = TRUE;
            break;
        }
        WDFREQUEST request = NULL;
        if (!NT_SUCCESS(WdfIoQueueRetrieveNextRequest(ep->Queue, &request))) break;
        NTSTATUS st = IsoCheck(c, ep, request, &ep->IsoFifo[ep->IsoCount]);
        OHCI_DONE_ITEM *it = &done[*count];
        if (!NT_SUCCESS(st)) {
            RtlZeroMemory(it, sizeof(*it));
            it->Request = request;
            it->Plain = TRUE;
            it->Status = st;
            ++*count;
            continue;
        }
        if (!NT_SUCCESS(WdfRequestMarkCancelableEx(request, OhciIsoCancel))) {
            RtlZeroMemory(it, sizeof(*it));
            it->Request = request;
            it->Status = STATUS_CANCELLED;
            it->UsbdStatus = USBD_STATUS_CANCELED;
            ++*count;
            continue;
        }
        /* A cancel from here on waits for the lock and then finds the entry. */
        ++ep->IsoCount;
    }
    if (ep->IsoBuf && c->DmaVa && c->Running) IsoFillLocked(c, ep);
}

static VOID IsoRemove(OHCI_EP_CTX *ep, ULONG i)
{
    --ep->IsoCount;
    RtlMoveMemory(&ep->IsoFifo[i], &ep->IsoFifo[i + 1u], (ep->IsoCount - i) * sizeof(ep->IsoFifo[0]));
    RtlZeroMemory(&ep->IsoFifo[ep->IsoCount], sizeof(ep->IsoFifo[0]));
}

/* The result of a request whose packets have all ended. */
static VOID IsoResult(const OHCI_ISOREQ *r, BOOLEAN cancelled, OHCI_DONE_ITEM *it)
{
    RtlZeroMemory(it, sizeof(*it));
    r->Urb->UrbIsochronousTransfer.ErrorCount = r->Errors;
    it->Request = r->Request;
    it->Transferred = r->Bytes;
    if (cancelled || (r->Stopped && !r->BadStart)) {
        it->Status = STATUS_CANCELLED;
        it->UsbdStatus = USBD_STATUS_CANCELED;
    } else if (r->BadStart) {
        it->Status = STATUS_INVALID_PARAMETER;
        it->UsbdStatus = USBD_STATUS_BAD_START_FRAME;
    } else if (r->Errors == r->Packets) {
        it->Status = STATUS_UNSUCCESSFUL;
        it->UsbdStatus = USBD_STATUS_ISOCH_REQUEST_FAILED;
    } else {
        it->Status = STATUS_SUCCESS;
        it->UsbdStatus = USBD_STATUS_SUCCESS;
    }
}

static BOOLEAN IsoEnded(const OHCI_ISOREQ *r) { return r->Placed && r->Done == r->Packets; }

/* Move the ended requests at the front to done. FALSE: no room for all. */
static BOOLEAN IsoTakeEndedLocked(OHCI_EP_CTX *ep, OHCI_DONE_ITEM *done, ULONG max, ULONG *count)
{
    while (ep->IsoCount && IsoEnded(&ep->IsoFifo[0])) {
        OHCI_ISOREQ *r = &ep->IsoFifo[0];
        if (*count == max) return FALSE;
        /* Under the lock, for the reason given in OhciDpc. */
        if (r->Cancelled) return TRUE;
        if (WdfRequestUnmarkCancelable(r->Request) == STATUS_CANCELLED) {
            r->Cancelled = TRUE;
            return TRUE;
        }
        IsoResult(r, FALSE, &done[(*count)++]);
        IsoRemove(ep, 0u);
    }
    return TRUE;
}

/* OhciDpc: every isochronous endpoint. FALSE: call again. */
BOOLEAN OhciIsoDpcLocked(OHCI_CONTROLLER *c, OHCI_DONE_ITEM *done, ULONG max, ULONG *count)
{
    for (PLIST_ENTRY e = c->IsoList.Flink; e != &c->IsoList; e = e->Flink) {
        OHCI_EP_CTX *ep = CONTAINING_RECORD(e, OHCI_EP_CTX, IsoLink);
        if (!ep->IsoCount && !ep->PumpPending) continue;
        IsoHarvestLocked(c, ep);
        if (!IsoTakeEndedLocked(ep, done, max, count)) return FALSE;
        IsoPumpLocked(c, ep, done, max, count);
        if (ep->PumpPending) WdfInterruptQueueDpcForIsr(c->Interrupt);
    }
    return TRUE;
}

/* The WDF queue of an isochronous endpoint is no longer empty. */
VOID OhciIsoReady(_In_ WDFQUEUE Queue, _In_ WDFCONTEXT Context)
{
    UNREFERENCED_PARAMETER(Queue);
    OHCI_EP_CTX *ep = (OHCI_EP_CTX *)Context;
    OHCI_CONTROLLER *c = ep->Ctrl;
    OHCI_DONE_ITEM done[4];
    ULONG count = 0u;
    KIRQL irql;
    KeAcquireSpinLock(&c->Lock, &irql);
    IsoPumpLocked(c, ep, done, ARRAYSIZE(done), &count);
    if (ep->PumpPending) WdfInterruptQueueDpcForIsr(c->Interrupt);
    KeReleaseSpinLock(&c->Lock, irql);
    OhciCompleteItems(done, count);
}

/* Go on after an abort. */
VOID OhciIsoRestart(OHCI_EP_CTX *ep)
{
    OHCI_CONTROLLER *c = ep->Ctrl;
    if (!ep->Isoch) return;
    KIRQL irql;
    KeAcquireSpinLock(&c->Lock, &irql);
    ep->PumpPending = TRUE;
    WdfInterruptQueueDpcForIsr(c->Interrupt);
    KeReleaseSpinLock(&c->Lock, irql);
}

static VOID OhciIsoCancel(_In_ WDFREQUEST Request)
{
    OHCI_EP_CTX *ep = OhciQueueCtx(WdfRequestGetIoQueue(Request))->Ep;
    OHCI_CONTROLLER *c = ep->Ctrl;
    OHCI_DONE_ITEM it;
    RtlZeroMemory(&it, sizeof(it));
    it.Request = Request;
    it.Status = STATUS_CANCELLED;
    it.UsbdStatus = USBD_STATUS_CANCELED;
    KIRQL irql;
    KeAcquireSpinLock(&c->Lock, &irql);
    for (ULONG i = 0; i < ep->IsoCount; ++i) {
        OHCI_ISOREQ *r = &ep->IsoFifo[i];
        if (r->Request != Request) continue;
        IsoHarvestLocked(c, ep);
        const BOOLEAN ended = IsoEnded(r);
        IsoStopLocked(ep, r);
        IsoResult(r, !ended, &it);
        IsoRemove(ep, i);
        /* The next stream starts from now on, not behind packets that have been given up. */
        if (!ep->IsoCount) IsoFlushLocked(c, ep);
        break;
    }
    /* A request behind this one may be waiting for a place, or for the front one to leave. */
    ep->PumpPending = TRUE;
    WdfInterruptQueueDpcForIsr(c->Interrupt);
    KeReleaseSpinLock(&c->Lock, irql);
    OhciCompleteItems(&it, 1u);
}

/* Every request ends here, or in OhciIsoCancel if that has it already. */
VOID OhciIsoCancelAll(OHCI_EP_CTX *ep)
{
    OHCI_CONTROLLER *c = ep->Ctrl;
    OHCI_DONE_ITEM done[OHCI_ISO_FIFO];
    ULONG count = 0u;
    KIRQL irql;
    KeAcquireSpinLock(&c->Lock, &irql);
    IsoHarvestLocked(c, ep);
    for (ULONG i = 0; i < ep->IsoCount;) {
        OHCI_ISOREQ *r = &ep->IsoFifo[i];
        const BOOLEAN ended = IsoEnded(r);
        if (!r->Cancelled && WdfRequestUnmarkCancelable(r->Request) == STATUS_CANCELLED) r->Cancelled = TRUE;
        /* Also what OhciIsoCancel completes: the buffer may go to another endpoint before it runs. */
        IsoStopLocked(ep, r);
        r->Placed = TRUE;
        if (r->Cancelled) {
            ++i;
            continue;
        }
        IsoResult(r, !ended, &done[count++]);
        IsoRemove(ep, i);
    }
    IsoFlushLocked(c, ep);
    KeReleaseSpinLock(&c->Lock, irql);
    OhciCompleteItems(done, count);
}

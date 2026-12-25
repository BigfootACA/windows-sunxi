/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * sunxi_ehci: isochronous transfers.
 *
 * ep->IsoFifo holds the requests taken from the WDF queue, in order. A request
 * gets a start frame and then fills frames of the ring in ehci_iso.c as they
 * come into reach, so it may be longer than the ring. EhciDpc takes the
 * results and fills on. The caller holds c->Lock in every ...Locked function.
 */
#include "ehci_internal.h"

/* Frames between now and the first packet of a stream that is not running. */
#define ISO_START_FRAMES (EHCI_ISO_LEAD + 2u)
/* The system timer may be 16 ms late; EHCI_ISO_AHEAD frames leave room for that. */
#define ISO_TIMER_MS     5

ULONG EhciFrameLocked(EHCI_CONTROLLER *c)
{
    if (!c->Running) return c->FrameClock.Frame;
    return EhciFrameNow(&c->FrameClock, OpRead(c, EHCI_OP_FRINDEX) >> 3, KeQueryInterruptTime());
}

static ULONG IsoFrameOf(const EHCI_EP_CTX *ep, const EHCI_ISOREQ *r, ULONG packet)
{
    return r->Start + packet / ep->Iso.PerFrame * ep->Iso.FrameStep;
}

static ULONG IsoCount(const EHCI_EP_CTX *ep, const EHCI_ISOREQ *r, ULONG packet)
{
    return min(ep->Iso.PerFrame, r->Packets - packet);
}

/* A packet ends where the next one begins. */
static ULONG IsoRoom(const EHCI_ISOREQ *r, ULONG packet)
{
    const struct _URB_ISOCH_TRANSFER *t = &r->Urb->UrbIsochronousTransfer;
    ULONG end = packet + 1u < r->Packets ? t->IsoPacket[packet + 1u].Offset : r->Total;
    return end - t->IsoPacket[packet].Offset;
}

static VOID IsoFailed(EHCI_ISOREQ *r, ULONG packet, USBD_STATUS status)
{
    r->Urb->UrbIsochronousTransfer.IsoPacket[packet].Status = status;
    r->Urb->UrbIsochronousTransfer.IsoPacket[packet].Length = 0u;
    ++r->Errors;
}

/* Take what the controller has finished, oldest first. */
VOID EhciIsoHarvestLocked(EHCI_CONTROLLER *c, EHCI_EP_CTX *ep)
{
    if (!ep->IsoCount || !c->Running) return;
    const ULONG now = EhciFrameLocked(c);
    const BOOLEAN isIn = (ep->EpAddr & 0x80u) != 0u;
    for (ULONG q = 0; q < ep->IsoCount; ++q) {
        EHCI_ISOREQ *r = &ep->IsoFifo[q];
        PUCHAR user = NULL;
        while (r->Done < r->Filled) {
            const ULONG frame = IsoFrameOf(ep, r, r->Done), count = IsoCount(ep, r, r->Done);
            EHCI_ISO_SLOT *slot = &ep->IsoSlot[EhciIsoSlot(frame)];
            /* A frame that came too late was never handed over, see IsoFillLocked. */
            if (slot->Used && slot->Frame == frame) {
                if (!EhciIsoEnded(&ep->Iso, frame, count, now)) return;
                EHCI_DMA_BARRIER();
                if (isIn && !user) user = (PUCHAR)EhciResolveVa(r->UserBuf, r->UserMdl);
                for (ULONG i = 0; i < count; ++i) {
                    const ULONG packet = r->Done + i;
                    const uint32_t x = EhciIsoResult(&ep->Iso, frame, i);
                    USBD_ISO_PACKET_DESCRIPTOR *p = &r->Urb->UrbIsochronousTransfer.IsoPacket[packet];
                    if (x & EHCI_ITD_ACTIVE) IsoFailed(r, packet, USBD_STATUS_ISO_NOT_ACCESSED_BY_HW);
                    else if (x & EHCI_ITD_BABBLE) IsoFailed(r, packet, USBD_STATUS_BABBLE_DETECTED);
                    else if (x & EHCI_ITD_DBE) IsoFailed(r, packet, USBD_STATUS_DATA_BUFFER_ERROR);
                    else if (x & EHCI_ITD_XACT) IsoFailed(r, packet, USBD_STATUS_XACT_ERROR);
                    else {
                        ULONG bytes = isIn ? min(EhciIsoLength(x), IsoRoom(r, packet)) : IsoRoom(r, packet);
                        if (isIn && bytes) {
                            if (!user) {
                                IsoFailed(r, packet, USBD_STATUS_DATA_BUFFER_ERROR);
                                continue;
                            }
                            RtlCopyMemory(user + p->Offset, ep->IsoData + EhciIsoOffset(&ep->Iso, frame, i), bytes);
                        }
                        p->Status = USBD_STATUS_SUCCESS;
                        p->Length = bytes;
                        r->Bytes += bytes;
                    }
                }
                EhciIsoClear(&ep->Iso, frame);
                slot->Used = FALSE;
            }
            r->Done += count;
        }
        if (r->Done < r->Packets) return;
    }
}

/* Give the packets of r that have not ended an end. */
static VOID IsoStopLocked(EHCI_EP_CTX *ep, EHCI_ISOREQ *r)
{
    if (r->Done < r->Packets) r->Stopped = TRUE;
    while (r->Done < r->Packets) {
        const ULONG count = IsoCount(ep, r, r->Done);
        if (r->Done < r->Filled) {
            const ULONG frame = IsoFrameOf(ep, r, r->Done);
            EHCI_ISO_SLOT *slot = &ep->IsoSlot[EhciIsoSlot(frame)];
            if (slot->Used && slot->Frame == frame) {
                /*
                 * The controller may be at it. That does no harm: the buffer is
                 * ours, and the iTD is not used again before the frame is over
                 * (EHCI_ISO_LEAD, EHCI_ISO_AHEAD).
                 */
                EhciIsoClear(&ep->Iso, frame);
                slot->Used = FALSE;
                for (ULONG i = 0; i < count; ++i) IsoFailed(r, r->Done + i, USBD_STATUS_ISO_NOT_ACCESSED_BY_HW);
            }
        } else {
            for (ULONG i = 0; i < count; ++i) IsoFailed(r, r->Done + i, USBD_STATUS_ISO_NOT_ACCESSED_BY_HW);
        }
        r->Done += count;
    }
    r->Filled = r->Packets;
}

/* Hand frames to the controller as far as the ring reaches. */
static VOID IsoFillLocked(EHCI_CONTROLLER *c, EHCI_EP_CTX *ep)
{
    const BOOLEAN isIn = (ep->EpAddr & 0x80u) != 0u;
    const EHCI_ISO *s = &ep->Iso;
    if (!ep->IsoCount) return;
    if (!ep->Linked) EhciLinkLocked(c, ep);
    if (!c->IsoIntr) {
        /* The rollover interrupt, once a second, finds a last packet the controller has missed. */
        c->IsoIntr = TRUE;
        OpWrite(c, EHCI_OP_USBINTR, EHCI_INTR_ENABLE | EHCI_STS_FLR);
    }
    for (ULONG q = 0; q < ep->IsoCount; ++q) {
        EHCI_ISOREQ *r = &ep->IsoFifo[q];
        struct _URB_ISOCH_TRANSFER *t = &r->Urb->UrbIsochronousTransfer;
        if (!r->Placed) {
            const ULONG now = EhciFrameLocked(c);
            ULONG start = t->StartFrame;
            if (t->TransferFlags & USBD_START_ISO_TRANSFER_ASAP) {
                /* Right behind the previous one, while that is still possible. */
                start = ep->IsoRunning && (LONG)(ep->IsoNext - now) >= (LONG)EHCI_ISO_LEAD ? ep->IsoNext :
                        now + ISO_START_FRAMES;
            } else if ((LONG)(start - now) > USBD_ISO_START_FRAME_RANGE ||
                       (LONG)(start - now) < -USBD_ISO_START_FRAME_RANGE) {
                r->BadStart = TRUE;
            }
            r->Start = (start + s->FrameStep - 1u) / s->FrameStep * s->FrameStep;
            r->Placed = TRUE;
            if (r->BadStart) {
                IsoStopLocked(ep, r);
                ep->PumpPending = TRUE;
                WdfInterruptQueueDpcForIsr(c->Interrupt);
                continue;
            }
            t->StartFrame = r->Start;
            ep->IsoNext = r->Start + (r->Packets + s->PerFrame - 1u) / s->PerFrame * s->FrameStep;
            ep->IsoRunning = TRUE;
        }
        PUCHAR user = NULL;
        while (r->Filled < r->Packets) {
            const ULONG frame = IsoFrameOf(ep, r, r->Filled), count = IsoCount(ep, r, r->Filled);
            const LONG ahead = (LONG)(frame - EhciFrameLocked(c));
            EHCI_ISO_SLOT *slot = &ep->IsoSlot[EhciIsoSlot(frame)];
            if (ahead > (LONG)EHCI_ISO_AHEAD) {
                /* A start far ahead: nothing of this request interrupts before it is time. */
                if (!r->Filled) (void)WdfTimerStart(c->IsoTimer, WDF_REL_TIMEOUT_IN_MS(ISO_TIMER_MS));
                return;
            }
            if (ahead < (LONG)EHCI_ISO_LEAD) {
                for (ULONG i = 0; i < count; ++i) IsoFailed(r, r->Filled + i, USBD_STATUS_ISO_NOT_ACCESSED_LATE);
                r->Filled += count;
                if (r->Filled == r->Packets) {
                    /* Nothing may be left that interrupts. */
                    ep->PumpPending = TRUE;
                    WdfInterruptQueueDpcForIsr(c->Interrupt);
                }
                continue;
            }
            if (slot->Used) return;     /* not harvested yet; the DPC comes back */
            if (!isIn && !user) user = (PUCHAR)EhciResolveVa(r->UserBuf, r->UserMdl);
            uint32_t len[8];
            for (ULONG i = 0; i < count; ++i) {
                len[i] = min(IsoRoom(r, r->Filled + i), s->PacketBytes);
                if (isIn || !len[i]) continue;
                PUCHAR dst = ep->IsoData + EhciIsoOffset(s, frame, i);
                if (user) RtlCopyMemory(dst, user + t->IsoPacket[r->Filled + i].Offset, len[i]);
                else RtlZeroMemory(dst, len[i]);
            }
            slot->Frame = frame;
            slot->Used = TRUE;
            /*
             * The first frame of a request always interrupts: when the ring
             * reaches only a few frames of it, none of them may be a multiple
             * of eight, and nobody would come to fill in the others.
             */
            const BOOLEAN first = r->Filled == 0u;
            r->Filled += count;
            EhciIsoFill(&ep->Iso, frame, len, count,
                        first || r->Filled == r->Packets || s->FrameStep > 1u || (frame & 7u) == 7u);
        }
    }
}

/* STATUS_SUCCESS: r is filled in. */
static NTSTATUS IsoCheck(EHCI_CONTROLLER *c, const EHCI_EP_CTX *ep, WDFREQUEST request, EHCI_ISOREQ *r)
{
    WDF_REQUEST_PARAMETERS params;
    WDF_REQUEST_PARAMETERS_INIT(&params);
    WdfRequestGetParameters(request, &params);
    PURB urb = (PURB)params.Parameters.Others.Arg1;
    if (params.Type != WdfRequestTypeDeviceControlInternal ||
        params.Parameters.DeviceIoControl.IoControlCode != IOCTL_INTERNAL_USB_SUBMIT_URB) return STATUS_NOT_SUPPORTED;
    if (!urb) return STATUS_INVALID_PARAMETER;
    if (urb->UrbHeader.Function != URB_FUNCTION_ISOCH_TRANSFER) return STATUS_NOT_SUPPORTED;
    if (!ep->Buf || !c->Running) return STATUS_DEVICE_NOT_READY;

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
        ULONG end = i + 1u < r->Packets ? t->IsoPacket[i + 1u].Offset : r->Total;
        if (t->IsoPacket[i].Offset > end || end > r->Total) return STATUS_INVALID_PARAMETER;
        if (!(ep->EpAddr & 0x80u) && end - t->IsoPacket[i].Offset > ep->Iso.PacketBytes) return STATUS_INVALID_PARAMETER;
    }
    for (ULONG i = 0; i < r->Packets; ++i) t->IsoPacket[i].Status = USBD_STATUS_ISO_NOT_ACCESSED_BY_HW;
    return STATUS_SUCCESS;
}

/* As EhciPumpLocked does for bulk: take requests in the order of the queue, start what can start. */
VOID EhciIsoPumpLocked(EHCI_CONTROLLER *c, EHCI_EP_CTX *ep, EHCI_DONE_ITEM *done, ULONG max, ULONG *count)
{
    ep->PumpPending = FALSE;
    while (ep->IsoCount < EHCI_FIFO) {
        if (*count == max) {
            ep->PumpPending = TRUE;
            break;
        }
        WDFREQUEST request = NULL;
        if (!NT_SUCCESS(WdfIoQueueRetrieveNextRequest(ep->Queue, &request))) break;
        EHCI_ISOREQ *r = &ep->IsoFifo[ep->IsoCount];
        NTSTATUS st = IsoCheck(c, ep, request, r);
        EHCI_DONE_ITEM *it = &done[*count];
        if (!NT_SUCCESS(st)) {
            RtlZeroMemory(it, sizeof(*it));
            it->Request = request;
            it->Plain = TRUE;
            it->Status = st;
            ++*count;
            continue;
        }
        if (!NT_SUCCESS(WdfRequestMarkCancelableEx(request, EhciXferCancel))) {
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
    if (ep->Buf && c->Running) IsoFillLocked(c, ep);
}

static VOID IsoRemove(EHCI_EP_CTX *ep, ULONG i)
{
    --ep->IsoCount;
    RtlMoveMemory(&ep->IsoFifo[i], &ep->IsoFifo[i + 1u], (ep->IsoCount - i) * sizeof(ep->IsoFifo[0]));
    RtlZeroMemory(&ep->IsoFifo[ep->IsoCount], sizeof(ep->IsoFifo[0]));
}

/* The result of a request whose packets have all ended. */
static VOID IsoResult(const EHCI_ISOREQ *r, BOOLEAN cancelled, EHCI_DONE_ITEM *it)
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

/* Move the ended requests at the front to done. FALSE: no room for all. */
BOOLEAN EhciIsoTakeEndedLocked(EHCI_EP_CTX *ep, EHCI_DONE_ITEM *done, ULONG max, ULONG *count)
{
    while (ep->IsoCount && ep->IsoFifo[0].Placed && ep->IsoFifo[0].Done == ep->IsoFifo[0].Packets) {
        EHCI_ISOREQ *r = &ep->IsoFifo[0];
        if (*count == max) return FALSE;
        /* Under the lock, for the reasons given in EhciTakeEndedLocked. */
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

/* EhciXferCancel: take the request out. FALSE: not here. */
BOOLEAN EhciIsoCancelLocked(EHCI_CONTROLLER *c, EHCI_EP_CTX *ep, WDFREQUEST request, EHCI_DONE_ITEM *it)
{
    for (ULONG i = 0; i < ep->IsoCount; ++i) {
        EHCI_ISOREQ *r = &ep->IsoFifo[i];
        if (r->Request != request) continue;
        EhciIsoHarvestLocked(c, ep);
        BOOLEAN ended = r->Placed && r->Done == r->Packets;
        IsoStopLocked(ep, r);
        IsoResult(r, !ended, it);
        IsoRemove(ep, i);
        /*
         * Nothing is left that a later request could follow: the next stream
         * starts from now on, not behind frames that have been given up.
         */
        if (!ep->IsoCount) ep->IsoRunning = FALSE;
        return TRUE;
    }
    return FALSE;
}

/* Every request ends here, or in EhciXferCancel if that has it already. done has EHCI_FIFO places. */
ULONG EhciIsoCancelAllLocked(EHCI_CONTROLLER *c, EHCI_EP_CTX *ep, EHCI_DONE_ITEM *done)
{
    ULONG count = 0u;
    EhciIsoHarvestLocked(c, ep);
    for (ULONG i = 0; i < ep->IsoCount;) {
        EHCI_ISOREQ *r = &ep->IsoFifo[i];
        BOOLEAN ended = r->Placed && r->Done == r->Packets;
        if (!r->Cancelled && WdfRequestUnmarkCancelable(r->Request) == STATUS_CANCELLED) r->Cancelled = TRUE;
        /* Also what EhciXferCancel completes: the buffer may go to another endpoint before it runs. */
        IsoStopLocked(ep, r);
        if (r->Cancelled) {
            ++i;
            continue;
        }
        IsoResult(r, !ended, &done[count++]);
        IsoRemove(ep, i);
    }
    ep->IsoRunning = FALSE;
    return count;
}

/*
 * Bytes the linked isochronous endpoints may move in each micro-frame, and what
 * the periodic endpoints behind hub (may be NULL) take of its full-speed bus.
 */
static VOID IsoLoadLocked(EHCI_CONTROLLER *c, const EHCI_USBDEV_CTX *hub, uint32_t load[8], uint32_t hubLoad[8])
{
    RtlZeroMemory(load, 8u * sizeof(load[0]));
    RtlZeroMemory(hubLoad, 8u * sizeof(hubLoad[0]));
    for (PLIST_ENTRY e = c->IsoList.Flink; e != &c->IsoList; e = e->Flink) {
        const EHCI_EP_CTX *ep = CONTAINING_RECORD(e, EHCI_EP_CTX, SchedLink);
        const EHCI_ISO *s = &ep->Iso;
        if (s->Split) {
            uint32_t other[8] = { 0 };
            EhciSplitAddLoad(s, ep->UsbDev->TtHub == hub ? hubLoad : other, load);
            continue;
        }
        for (ULONG u = s->Phase; u < 8u; u += s->UframeStep) load[u] += s->PacketBytes;
    }
    /* Interrupt endpoints start in micro-frame 0, see EhciQhEpCaps. */
    for (PLIST_ENTRY e = c->PeriodicList.Flink; hub && e != &c->PeriodicList; e = e->Flink) {
        const EHCI_EP_CTX *ep = CONTAINING_RECORD(e, EHCI_EP_CTX, SchedLink);
        if (!ep->UsbDev || ep->UsbDev->TtHub != hub) continue;
        hubLoad[0] += ep->UsbDev->Speed == EHCI_QH_EPS_LOW ? 8u * ep->MaxPacket : ep->MaxPacket;
    }
}

/* Before linking: the address may be new, and the micro-frames depend on the other endpoints. */
VOID EhciIsoPrepareLocked(EHCI_CONTROLLER *c, EHCI_EP_CTX *ep)
{
    EHCI_ISO_DESC d = ep->IsoDesc;
    uint32_t load[8], hubLoad[8], most = 0u;
    const EHCI_USBDEV_CTX *hub = d.Split && ep->UsbDev ? ep->UsbDev->TtHub : NULL;
    IsoLoadLocked(c, hub, load, hubLoad);
    d.Address = ep->UsbDev ? ep->UsbDev->Address : 0u;
    if (hub) {
        d.HubAddress = hub->Address;
        d.HubPort = ep->UsbDev->TtPort;
        d.Phase = EhciSplitPickPhase(hubLoad, &d, &most);
        if (most > EHCI_SPLIT_BYTES) {
            EhciLog("SUNXI_EHCI: ep 0x%02x: %lu bytes in one micro-frame of the hub, too many\n", ep->EpAddr, (ULONG)most);
        }
    } else {
        d.Phase = EhciIsoPickPhase(load, &d, &most);
        /* 80 % of a micro-frame of 7500 bytes (USB 2.0 section 5.6.4). */
        if (most > 6000u) EhciLog("SUNXI_EHCI: ep 0x%02x: %lu bytes in one micro-frame, too many\n", ep->EpAddr, (ULONG)most);
    }
    RtlZeroMemory(ep->IsoSlot, sizeof(ep->IsoSlot));
    EhciIsoSetup(&ep->Iso, (EHCI_ITD *)(ep->Buf->Va + EHCI_EP_BOUNCE_OFF), ep->Buf->Pa + EHCI_EP_BOUNCE_OFF,
                 ep->Buf->Pa + EHCI_EP_ISO_DATA_OFF, &d);
    EHCI_DMA_BARRIER();
}

/* The DPC fills on, see IsoFillLocked. */
VOID EhciIsoTimer(_In_ WDFTIMER Timer)
{
    WdfInterruptQueueDpcForIsr(EhciCtrl(WdfTimerGetParentObject(Timer))->Interrupt);
}

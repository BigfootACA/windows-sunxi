/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * sunxi_ehci: Schedule management, transfer execution, interrupt ISR/DPC,
 * and endpoint I/O queue handling.
 */
#include "ehci_internal.h"

static USBD_STATUS EhciTokenToUsbd(uint32_t st)
{
    if (st & EHCI_TD_BABBLE) return USBD_STATUS_BABBLE_DETECTED;
    if (st & EHCI_TD_DBE)    return USBD_STATUS_DATA_BUFFER_ERROR;
    if (st & EHCI_TD_XACT)   return USBD_STATUS_XACT_ERROR;
    if (st & EHCI_TD_MMF)    return USBD_STATUS_XACT_ERROR;
    return USBD_STATUS_STALL_PID;   /* halted with no error bit: the device stalled */
}

/* --- USB addresses (caller holds c->Lock) --- */
UCHAR EhciAllocUsbAddrLocked(EHCI_CONTROLLER *c)
{
    for (UCHAR a = 1u; a < 64u; ++a) {
        if ((c->AddrBitmapLo & (1ULL << a)) == 0ULL) { c->AddrBitmapLo |= (1ULL << a); return a; }
    }
    for (UCHAR a = 64u; a < 128u; ++a) {
        if ((c->AddrBitmapHi & (1ULL << (a - 64u))) == 0ULL) { c->AddrBitmapHi |= (1ULL << (a - 64u)); return a; }
    }
    return 0u;
}

VOID EhciFreeUsbAddrLocked(EHCI_CONTROLLER *c, UCHAR addr)
{
    if (addr >= 1u && addr < 64u) c->AddrBitmapLo &= ~(1ULL << addr);
    else if (addr >= 64u && addr < 128u) c->AddrBitmapHi &= ~(1ULL << (addr - 64u));
}

/* --- Schedules (caller holds c->Lock) --- */

/*
 * Rewrite the async ring head -> QH... -> head from AsyncList, tail first,
 * so the controller always follows a closed ring. A QH just removed keeps
 * its Horizontal pointer into the ring until the doorbell has been answered.
 */
VOID EhciRebuildAsyncLocked(EHCI_CONTROLLER *c)
{
    ULONG next = c->AsyncHeadPa | EHCI_LINK_QH;
    for (PLIST_ENTRY e = c->AsyncList.Blink; e != &c->AsyncList; e = e->Blink) {
        EHCI_EP_CTX *ep = CONTAINING_RECORD(e, EHCI_EP_CTX, SchedLink);
        ep->Qh->Horizontal = next;
        EHCI_DMA_BARRIER();
        next = ep->QhPa | EHCI_LINK_QH;
    }
    c->AsyncHead->Horizontal = next;
    EHCI_DMA_BARRIER();
}

/*
 * Every frame points at its iTD of each isochronous endpoint and then at the
 * interrupt QH chain (EhciQhEpCaps picks the micro-frames).
 */
VOID EhciRebuildPeriodicLocked(EHCI_CONTROLLER *c)
{
    ULONG chain = EHCI_LINK_T;
    for (PLIST_ENTRY e = c->PeriodicList.Blink; e != &c->PeriodicList; e = e->Blink) {
        EHCI_EP_CTX *ep = CONTAINING_RECORD(e, EHCI_EP_CTX, SchedLink);
        ep->Qh->Horizontal = chain;
        EHCI_DMA_BARRIER();
        chain = ep->QhPa | EHCI_LINK_QH;
    }
    for (ULONG slot = 0; slot < EHCI_ISO_FRAMES; ++slot) {
        ULONG next = chain;
        for (PLIST_ENTRY e = c->IsoList.Blink; e != &c->IsoList; e = e->Blink) {
            EHCI_ISO *s = &CONTAINING_RECORD(e, EHCI_EP_CTX, SchedLink)->Iso;
            s->Itd[slot].Next = next;
            EHCI_DMA_BARRIER();
            next = EhciIsoLink(s, slot);
        }
        for (ULONG i = slot; i < EHCI_FRAME_LIST_ENTRIES; i += EHCI_ISO_FRAMES) c->FrameList[i] = next;
    }
    EHCI_DMA_BARRIER();
}

/* After an unlink: the controller no longer holds the QH (EHCI 4.8.2 / 4.10.6). */
static VOID EhciWaitUnlinkedLocked(EHCI_CONTROLLER *c, BOOLEAN periodic)
{
    if (!c->Running) return;
    uint32_t sts = OpRead(c, EHCI_OP_USBSTS);
    if (sts & EHCI_STS_HCHALTED) return;
    if (periodic) {
        if (!(sts & EHCI_STS_PSS)) return;
        uint32_t start = OpRead(c, EHCI_OP_FRINDEX);
        for (ULONG i = 0; i < 1000u; ++i) {
            if (((OpRead(c, EHCI_OP_FRINDEX) - start) & 0x3FFFu) >= 16u) return;   /* 2 frames */
            KeStallExecutionProcessor(5);
        }
        EhciLog("SUNXI_EHCI: periodic unlink wait timed out\n");
        return;
    }
    if (!(sts & EHCI_STS_ASS)) return;
    OpWrite(c, EHCI_OP_USBCMD, OpRead(c, EHCI_OP_USBCMD) | EHCI_CMD_IAAD);
    for (ULONG i = 0; i < 1000u; ++i) {
        if (OpRead(c, EHCI_OP_USBSTS) & EHCI_STS_IAA) {
            OpWrite(c, EHCI_OP_USBSTS, EHCI_STS_IAA);
            return;
        }
        KeStallExecutionProcessor(5);
    }
    EhciLog("SUNXI_EHCI: async advance doorbell timed out\n");
}

VOID EhciUpdateQhLocked(EHCI_EP_CTX *ep)
{
    EHCI_USBDEV_CTX *d = ep->UsbDev;
    EHCI_EP_DESC desc;
    RtlZeroMemory(&desc, sizeof(desc));
    desc.Address = d ? d->Address : 0u;
    desc.Endpoint = ep->EpAddr & 0x0Fu;
    desc.Speed = d ? d->Speed : EHCI_QH_EPS_HIGH;
    desc.Control = ep->TransferType == USB_ENDPOINT_TYPE_CONTROL;
    desc.Periodic = ep->TransferType == USB_ENDPOINT_TYPE_INTERRUPT;
    desc.MaxPacket = ep->MaxPacket ? ep->MaxPacket : 8u;
    desc.Mult = ep->Mult;
    desc.Interval = ep->Interval;
    if (d && d->Speed != EHCI_QH_EPS_HIGH && d->TtHub) {
        desc.HubAddr = d->TtHub->Address;
        desc.HubPort = d->TtPort;
    }
    ep->Qh->EpChar = EhciQhEpChar(&desc);
    ep->Qh->EpCaps = EhciQhEpCaps(&desc);
    EHCI_DMA_BARRIER();
}

/* Idle overlay: nothing to run, keep data toggle and ping state. */
VOID EhciIdleOverlayLocked(EHCI_EP_CTX *ep, BOOLEAN resetToggle)
{
    EHCI_QH *qh = ep->Qh;
    qh->Next = EHCI_LINK_T;
    qh->AltNext = EHCI_LINK_T;
    qh->Token = resetToggle ? 0u : (qh->Token & (EHCI_TD_DT | 1u));
    ep->Ring.On = false;
    EHCI_DMA_BARRIER();
}

VOID EhciLinkLocked(EHCI_CONTROLLER *c, EHCI_EP_CTX *ep)
{
    if (ep->Linked || !ep->Qh || (ep->TransferType == USB_ENDPOINT_TYPE_ISOCHRONOUS && !ep->Isoch)) return;
    if (ep->Isoch) {
        EhciIsoPrepareLocked(c, ep);
        InsertTailList(&c->IsoList, &ep->SchedLink);
        EhciRebuildPeriodicLocked(c);
        ep->Linked = TRUE;
        return;
    }
    EhciUpdateQhLocked(ep);
    EhciIdleOverlayLocked(ep, FALSE);
    if (ep->TransferType == USB_ENDPOINT_TYPE_INTERRUPT) {
        InsertTailList(&c->PeriodicList, &ep->SchedLink);
        EhciRebuildPeriodicLocked(c);
    } else {
        InsertHeadList(&c->AsyncList, &ep->SchedLink);
        EhciRebuildAsyncLocked(c);
    }
    ep->Linked = TRUE;
}

VOID EhciUnlinkLocked(EHCI_CONTROLLER *c, EHCI_EP_CTX *ep)
{
    if (!ep->Linked) return;
    BOOLEAN periodic = ep->TransferType == USB_ENDPOINT_TYPE_INTERRUPT || ep->Isoch;
    RemoveEntryList(&ep->SchedLink);
    if (periodic) EhciRebuildPeriodicLocked(c); else EhciRebuildAsyncLocked(c);
    EhciWaitUnlinkedLocked(c, periodic);
    ep->Linked = FALSE;
    if (c->IsoIntr && IsListEmpty(&c->IsoList)) {
        c->IsoIntr = FALSE;
        if (c->Running) OpWrite(c, EHCI_OP_USBINTR, EHCI_INTR_ENABLE);
    }
}

/*
 * Take a running transfer off the hardware: unlink, wait, idle, relink.
 * Returns the data bytes of the current chunk that were already transferred.
 */
static ULONG EhciQuiesceLocked(EHCI_CONTROLLER *c, EHCI_EP_CTX *ep)
{
    BOOLEAN linked = ep->Linked;
    const EHCI_XFER *x = &ep->Xfer;
    ULONG bytes = 0u;
    EhciUnlinkLocked(c, ep);
    for (ULONG i = x->DataFirst; x->Active && i <= x->DataLast && i < x->TdCount; ++i) {
        /* The qTD in progress is not written back yet: its count is in the overlay. */
        BOOLEAN active = (ep->Td[i]->Token & EHCI_TD_ACTIVE) != 0u;
        if (active && (!(ep->Qh->Token & EHCI_TD_ACTIVE) || ep->Qh->Current != ep->TdPa[i])) break;
        ULONG left = ((active ? ep->Qh->Token : ep->Td[i]->Token) >> EHCI_TD_BYTES_SHIFT) & EHCI_TD_BYTES_MASK;
        if (left <= x->Lens[i]) bytes += x->Lens[i] - left;
        if (active || left) break;
    }
    for (ULONG i = 0; i < EHCI_TDS; ++i) ep->Td[i]->Token &= ~EHCI_TD_ACTIVE;
    EhciIdleOverlayLocked(ep, FALSE);
    if (linked) EhciLinkLocked(c, ep);
    return bytes;
}

/* Stop ep->Xfer for a cancel, hand over the data that has arrived, return the byte count. */
static ULONG EhciStopXferLocked(EHCI_CONTROLLER *c, EHCI_EP_CTX *ep)
{
    EHCI_XFER *x = &ep->Xfer;
    ULONG bytes = min(EhciQuiesceLocked(c, ep), x->Chunk);
    if (x->IsIn && bytes) {
        PUCHAR dst = (PUCHAR)EhciResolveVa(x->UserBuf, x->UserMdl);
        if (dst) RtlCopyMemory(dst + x->Offset, ep->Buf->Va + EHCI_EP_BOUNCE_OFF, bytes);
        else bytes = 0u;
    }
    return x->Offset + bytes;
}

static VOID EhciSetUrbCancelled(PURB urb, BOOLEAN control, ULONG bytes)
{
    if (!urb) return;
    urb->UrbHeader.Status = USBD_STATUS_CANCELED;
    if (control) urb->UrbControlTransferEx.TransferBufferLength = bytes;
    else urb->UrbBulkOrInterruptTransfer.TransferBufferLength = bytes;
}

/* --- Transfers (caller holds c->Lock) --- */

/* Queue the next chunk of ep->Xfer: copy OUT data, build qTDs, point the overlay at them. */
static NTSTATUS EhciStartChunkLocked(EHCI_CONTROLLER *c, EHCI_EP_CTX *ep)
{
    /*
     * The overlay must be inactive (idle or halted) before the qTDs are
     * rewritten: while it is Active the controller keeps executing it and
     * never reads Next. Seen on the AIC8800 re-enumeration (old data qTD
     * Active, the new setup qTD never run): log it and take the old transfer
     * off the hardware first.
     */
    if (ep->Qh->Token & EHCI_TD_ACTIVE) {
        EhciLog("SUNXI_EHCI: ep 0x%02x addr %u: overlay still active at submit (token 0x%08x, current 0x%08x)\n",
                ep->EpAddr, ep->UsbDev ? ep->UsbDev->Address : 0u, ep->Qh->Token, ep->Qh->Current);
        EhciQuiesceLocked(c, ep);
    }

    /*
     * Stop the queue before the qTDs are rewritten. A halted overlay still
     * holds the next pointer of the qTD that failed: a setup that halted with
     * XactErr points at the data qTD, and once that was Active again the
     * controller skipped the new setup (AIC8800 re-enumeration hang).
     *
     * The status is cleared before the first qTD is hung in, never after: the
     * controller may start it at once, and a late clear wiped the overlay of
     * the running qTD. The first qTD of a bulk IN then stayed Active for ever
     * while the second one took the data (AIC8800 receive stall under load,
     * QH token 0x0f3c8d00).
     */
    EhciParkQh(ep->Qh);
    ep->Ring.On = false;

    EHCI_XFER *x = &ep->Xfer;
    ULONG bounceBytes = ep->Buf->BounceBytes;
    ULONG bouncePa = ep->Buf->Pa + EHCI_EP_BOUNCE_OFF;
    PUCHAR bounceVa = ep->Buf->Va + EHCI_EP_BOUNCE_OFF;
    /* A reused or a ring buffer may be larger than the qTDs of one chunk cover. */
    ULONG chunk = min(x->Total - x->Offset, min(bounceBytes, (ULONG)(x->IsControl ? EHCI_BOUNCE_CONTROL : EHCI_BOUNCE_BULK)));

    if (!x->IsIn && chunk) {
        PUCHAR src = (PUCHAR)EhciResolveVa(x->UserBuf, x->UserMdl);
        if (!src) return STATUS_INSUFFICIENT_RESOURCES;
        RtlCopyMemory(bounceVa, src + x->Offset, chunk);
    }
    x->Chunk = chunk;

    if (x->IsControl) {
        ULONG n = 0;
        RtlCopyMemory(ep->Buf->Va + EHCI_EP_SETUP_OFF, x->Setup, 8);
        ULONG statusIdx = chunk ? 2u : 1u;
        EhciInitQtd(ep->Td[0], EHCI_TD_PID_SETUP, false, false, ep->Buf->Pa + EHCI_EP_SETUP_OFF, 8u,
                    ep->TdPa[1], EHCI_LINK_T);
        x->Lens[n++] = 8u;
        if (chunk) {
            EhciInitQtd(ep->Td[1], x->IsIn ? EHCI_TD_PID_IN : EHCI_TD_PID_OUT, true, false, bouncePa, chunk,
                        ep->TdPa[2], ep->TdPa[2]);
            x->Lens[n++] = chunk;
        }
        BOOLEAN statusIn = !(chunk && x->IsIn);
        EhciInitQtd(ep->Td[statusIdx], statusIn ? EHCI_TD_PID_IN : EHCI_TD_PID_OUT, true, true, 0u, 0u,
                    EHCI_LINK_T, EHCI_LINK_T);
        x->Lens[n++] = 0u;
        x->TdCount = n;
        x->DataFirst = chunk ? 1u : n;
        x->DataLast = chunk ? 1u : 0u;
    } else {
        ULONG n = chunk ? (chunk + EHCI_TD_MAX_BYTES - 1u) / EHCI_TD_MAX_BYTES : 1u;
        EHCI_QTD *stop = ep->Td[EHCI_STOP_TD];
        stop->Next = EHCI_LINK_T;
        stop->AltNext = EHCI_LINK_T;
        stop->Token = 0u;
        for (ULONG i = 0; i < n; ++i) {
            ULONG len = min(chunk - i * EHCI_TD_MAX_BYTES, EHCI_TD_MAX_BYTES);
            if (!chunk) len = 0u;
            BOOLEAN last = i + 1u == n;
            EhciInitQtd(ep->Td[i], x->IsIn ? EHCI_TD_PID_IN : EHCI_TD_PID_OUT, false, last,
                        bouncePa + i * EHCI_TD_MAX_BYTES, len,
                        last ? EHCI_LINK_T : ep->TdPa[i + 1u], ep->TdPa[EHCI_STOP_TD]);
            x->Lens[i] = len;
        }
        x->TdCount = n;
        x->DataFirst = 0u;
        x->DataLast = n - 1u;
    }

    /* The qTDs are ready. From this write on the overlay belongs to the controller. */
    EhciArmQh(ep->Qh, ep->TdPa[0]);
    return STATUS_SUCCESS;
}

NTSTATUS EhciSubmitLocked(
    EHCI_CONTROLLER *c, EHCI_EP_CTX *ep, WDFREQUEST Request, BOOLEAN isControl, const UCHAR *setup,
    BOOLEAN isIn, PVOID userBuf, PMDL userMdl, ULONG total, BOOLEAN isSetAddr, UCHAR pendingAddr)
{
    if (!ep->Buf || !c->Running) return STATUS_DEVICE_NOT_READY;
    if (ep->Xfer.Active) return STATUS_DEVICE_BUSY;
    if (isControl && total > EHCI_BOUNCE_CONTROL) return STATUS_INVALID_BUFFER_SIZE;
    if (!ep->Linked) EhciLinkLocked(c, ep);

    EHCI_XFER *x = &ep->Xfer;
    RtlZeroMemory(x, sizeof(*x));
    x->IsControl = isControl;
    x->IsIn = isIn;
    x->IsSetAddress = isSetAddr;
    x->PendingAddr = pendingAddr;
    x->Request = Request;
    x->UserBuf = userBuf;
    x->UserMdl = userMdl;
    x->Total = total;
    if (setup) RtlCopyMemory(x->Setup, setup, 8);

    if (isSetAddr) {
        /* SET_ADDRESS goes to address 0. */
        UCHAR keep = ep->UsbDev->Address;
        ep->UsbDev->Address = 0u;
        EhciUpdateQhLocked(ep);
        ep->UsbDev->Address = keep;
    }
    NTSTATUS st = EhciStartChunkLocked(c, ep);
    if (!NT_SUCCESS(st)) {
        RtlZeroMemory(x, sizeof(*x));
        return st;
    }
    x->Active = TRUE;
    return STATUS_PENDING;
}

/* Caller holds c->Lock and just started ep's transfer. FALSE: already cancelled, undone. */
static BOOLEAN EhciMarkCancelableLocked(EHCI_CONTROLLER *c, EHCI_EP_CTX *ep, WDFREQUEST Request)
{
    if (NT_SUCCESS(WdfRequestMarkCancelableEx(Request, EhciXferCancel))) {
        ep->Xfer.Cancelable = TRUE;
        return TRUE;
    }
    EhciQuiesceLocked(c, ep);
    RtlZeroMemory(&ep->Xfer, sizeof(ep->Xfer));
    return FALSE;
}

/* --- Interrupt --- */
BOOLEAN EhciIsr(_In_ WDFINTERRUPT Interrupt, _In_ ULONG MessageID)
{
    UNREFERENCED_PARAMETER(MessageID);
    EHCI_CONTROLLER *c = EhciCtrl(WdfInterruptGetDevice(Interrupt));
    if (!c || !c->Regs) return FALSE;
    uint32_t sts = OpRead(c, EHCI_OP_USBSTS) & OpRead(c, EHCI_OP_USBINTR) & EHCI_STS_ACK_MASK;
    if (!sts) return FALSE;
    OpWrite(c, EHCI_OP_USBSTS, sts);
    if (sts & EHCI_STS_HSE) EhciLog("SUNXI_EHCI: host system error, USBSTS 0x%08x\n", sts);
    WdfInterruptQueueDpcForIsr(Interrupt);
    return TRUE;
}

/* No lock held. */
static VOID EhciCompleteItems(const EHCI_DONE_ITEM *done, ULONG count)
{
    for (ULONG i = 0; i < count; ++i) {
        const EHCI_DONE_ITEM *it = &done[i];
        if (!it->Plain) {
            WDF_REQUEST_PARAMETERS params;
            WDF_REQUEST_PARAMETERS_INIT(&params);
            WdfRequestGetParameters(it->Request, &params);
            if (it->IsSetAddress) {
                PUSBDEVICE_ADDRESS a = (PUSBDEVICE_ADDRESS)params.Parameters.Others.Arg1;
                if (a && NT_SUCCESS(it->Status)) a->Address = it->AssignedAddr;
            } else {
                PURB urb = (PURB)params.Parameters.Others.Arg1;
                if (urb) {
                    urb->UrbHeader.Status = it->UsbdStatus;
                    /* The isochronous URB has the length in the same place. */
                    if (it->IsControl) urb->UrbControlTransferEx.TransferBufferLength = it->Transferred;
                    else urb->UrbBulkOrInterruptTransfer.TransferBufferLength = it->Transferred;
                }
            }
        }
        WdfRequestComplete(it->Request, it->Status);
    }
}

/*
 * --- Queued bulk endpoints (caller holds c->Lock) ---
 *
 * ep->Fifo holds the requests taken from the WDF queue, in order. Those that
 * fit one buffer slot go to the controller together, on ep->Ring. A longer one
 * waits until it is the oldest and then runs alone, in chunks, as ep->Xfer.
 */

static VOID EhciFifoRemove(EHCI_EP_CTX *ep, ULONG i)
{
    --ep->FifoCount;
    RtlMoveMemory(&ep->Fifo[i], &ep->Fifo[i + 1u], (ep->FifoCount - i) * sizeof(ep->Fifo[0]));
    RtlZeroMemory(&ep->Fifo[ep->FifoCount], sizeof(ep->Fifo[0]));
}

static EHCI_BULK *EhciOldestOnRing(EHCI_EP_CTX *ep)
{
    for (ULONG i = 0; i < ep->FifoCount; ++i) {
        if (ep->Fifo[i].State == EhciBulkOnRing) return &ep->Fifo[i];
    }
    return NULL;
}

static VOID EhciRingToWaiting(EHCI_EP_CTX *ep)
{
    for (ULONG i = 0; i < ep->FifoCount; ++i) {
        if (ep->Fifo[i].State == EhciBulkOnRing) ep->Fifo[i].State = EhciBulkWaiting;
    }
}

static PUCHAR EhciSlotVa(EHCI_EP_CTX *ep, ULONG slot)
{
    return ep->Buf->Va + EHCI_EP_BOUNCE_OFF + slot * ep->SlotBytes;
}

/* bytes of b have moved through its slot. */
static VOID EhciBulkMoved(EHCI_EP_CTX *ep, EHCI_BULK *b, ULONG slot, ULONG bytes)
{
    bytes = min(bytes, b->Total - b->Offset);
    if ((ep->EpAddr & 0x80u) && bytes) {
        PUCHAR dst = (PUCHAR)EhciResolveVa(b->UserBuf, b->UserMdl);
        if (!dst) return;
        RtlCopyMemory(dst + b->Offset, EhciSlotVa(ep, slot), bytes);
    }
    b->Offset += bytes;
}

/* Take what the controller has finished off the ring. */
static VOID EhciHarvestLocked(EHCI_EP_CTX *ep)
{
    EHCI_RING_DONE d;
    while (EhciRingPop(&ep->Ring, &d)) {
        EHCI_BULK *b = EhciOldestOnRing(ep);
        if (!b) break;
        EhciBulkMoved(ep, b, d.Slot, d.Bytes);
        b->State = EhciBulkEnded;
        b->TokenStatus = d.TokenStatus;
        ep->PumpPending = TRUE;
        if (d.TokenStatus) {
            /* The queue head has halted, the younger transfers have not run. */
            EhciRingToWaiting(ep);
            EhciLog("SUNXI_EHCI: ep 0x%02x addr %u status 0x%02x after %lu bytes\n", ep->EpAddr,
                    ep->UsbDev ? ep->UsbDev->Address : 0u, d.TokenStatus, b->Offset);
        }
    }
}

/* Empty the ring; the transfers that have not ended wait again, with what they have moved. */
static VOID EhciStopRingLocked(EHCI_CONTROLLER *c, EHCI_EP_CTX *ep)
{
    if (!ep->Ring.Count) return;
    BOOLEAN linked = ep->Linked;
    EhciUnlinkLocked(c, ep);
    EHCI_DMA_BARRIER();
    EhciHarvestLocked(ep);
    ULONG slot = ep->Ring.Head;
    ULONG bytes = EhciRingStop(&ep->Ring);
    EHCI_BULK *b = EhciOldestOnRing(ep);
    if (b && bytes) EhciBulkMoved(ep, b, slot, bytes);
    EhciRingToWaiting(ep);
    EhciIdleOverlayLocked(ep, FALSE);
    if (linked) EhciLinkLocked(c, ep);
}

/* The transfer cannot run; the DPC completes it in its turn. */
static VOID EhciBulkFail(EHCI_CONTROLLER *c, EHCI_EP_CTX *ep, EHCI_BULK *b)
{
    b->State = EhciBulkEnded;
    b->TokenStatus = EHCI_TD_HALTED | EHCI_TD_DBE;
    ep->PumpPending = TRUE;
    WdfInterruptQueueDpcForIsr(c->Interrupt);
}

static VOID EhciStartBulkLocked(EHCI_CONTROLLER *c, EHCI_EP_CTX *ep)
{
    BOOLEAN isIn = (ep->EpAddr & 0x80u) != 0u;
    if (ep->Xfer.Active) return;
    for (ULONG i = 0; i < ep->FifoCount; ++i) {
        EHCI_BULK *b = &ep->Fifo[i];
        if (b->State != EhciBulkWaiting || b->Cancelled) continue;
        ULONG left = b->Total - b->Offset;
        if (left > ep->SlotBytes) {
            if (i) return;
            NTSTATUS st = EhciSubmitLocked(c, ep, b->Request, FALSE, NULL, isIn, b->UserBuf, b->UserMdl,
                                           b->Total, FALSE, 0u);
            if (st != STATUS_PENDING) {
                EhciBulkFail(c, ep, b);
                return;
            }
            ep->Xfer.Cancelable = TRUE;
            EhciFifoRemove(ep, 0u);
            return;
        }
        if (EhciRingFull(&ep->Ring)) return;
        if (!ep->Linked) EhciLinkLocked(c, ep);
        if (!ep->Ring.On && (ep->Qh->Token & EHCI_TD_ACTIVE)) {
            EhciLog("SUNXI_EHCI: ep 0x%02x: overlay still active at ring start (token 0x%08x, current 0x%08x)\n",
                    ep->EpAddr, ep->Qh->Token, ep->Qh->Current);
            EhciQuiesceLocked(c, ep);
        }
        if (!isIn && left) {
            PUCHAR src = (PUCHAR)EhciResolveVa(b->UserBuf, b->UserMdl);
            if (!src) {
                EhciBulkFail(c, ep, b);
                continue;
            }
            RtlCopyMemory(EhciSlotVa(ep, EhciRingSlot(&ep->Ring)), src + b->Offset, left);
        }
        EhciRingPush(&ep->Ring, left);
        b->State = EhciBulkOnRing;
    }
}

/*
 * Take requests from the WDF queue and start what can start. Taking and
 * queueing under one lock keeps the order of the queue. Requests that end here
 * go to done; without room there, ep->PumpPending stays set.
 */
static VOID EhciPumpLocked(EHCI_CONTROLLER *c, EHCI_EP_CTX *ep, EHCI_DONE_ITEM *done, ULONG max, ULONG *count)
{
    ep->PumpPending = FALSE;
    while (ep->FifoCount < EHCI_FIFO) {
        if (*count == max) {
            ep->PumpPending = TRUE;
            break;
        }
        WDFREQUEST request = NULL;
        if (!NT_SUCCESS(WdfIoQueueRetrieveNextRequest(ep->Queue, &request))) break;

        WDF_REQUEST_PARAMETERS params;
        WDF_REQUEST_PARAMETERS_INIT(&params);
        WdfRequestGetParameters(request, &params);
        PURB urb = (PURB)params.Parameters.Others.Arg1;
        NTSTATUS st = STATUS_SUCCESS;
        if (params.Type != WdfRequestTypeDeviceControlInternal ||
            params.Parameters.DeviceIoControl.IoControlCode != IOCTL_INTERNAL_USB_SUBMIT_URB) st = STATUS_NOT_SUPPORTED;
        else if (!urb) st = STATUS_INVALID_PARAMETER;
        else if (urb->UrbHeader.Function != URB_FUNCTION_BULK_OR_INTERRUPT_TRANSFER) st = STATUS_NOT_SUPPORTED;
        else if (!ep->Buf || !c->Running) st = STATUS_DEVICE_NOT_READY;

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
        EHCI_BULK *b = &ep->Fifo[ep->FifoCount++];
        RtlZeroMemory(b, sizeof(*b));
        b->Request = request;
        b->UserBuf = urb->UrbBulkOrInterruptTransfer.TransferBuffer;
        b->UserMdl = urb->UrbBulkOrInterruptTransfer.TransferBufferMDL;
        b->Total = urb->UrbBulkOrInterruptTransfer.TransferBufferLength;
        b->State = EhciBulkWaiting;
    }
    if (ep->Buf && c->Running) EhciStartBulkLocked(c, ep);
}

/* The result of an entry that leaves the FIFO: its own when it has ended, else cancelled. */
static VOID EhciBulkResult(const EHCI_BULK *b, EHCI_DONE_ITEM *it)
{
    RtlZeroMemory(it, sizeof(*it));
    it->Request = b->Request;
    it->Transferred = b->Offset;
    if (b->State != EhciBulkEnded) {
        it->Status = STATUS_CANCELLED;
        it->UsbdStatus = USBD_STATUS_CANCELED;
    } else if (b->TokenStatus) {
        it->Status = STATUS_UNSUCCESSFUL;
        it->UsbdStatus = EhciTokenToUsbd(b->TokenStatus);
    } else {
        it->Status = STATUS_SUCCESS;
        it->UsbdStatus = USBD_STATUS_SUCCESS;
    }
}

/* Move the ended transfers at the front of the FIFO to done. FALSE: no room for all. */
static BOOLEAN EhciTakeEndedLocked(EHCI_EP_CTX *ep, EHCI_DONE_ITEM *done, ULONG max, ULONG *count)
{
    while (ep->FifoCount && ep->Fifo[0].State == EhciBulkEnded) {
        EHCI_BULK *b = &ep->Fifo[0];
        if (*count == max) return FALSE;
        /*
         * Under the lock, see EhciDpcPass. If the cancel routine has the
         * request, it completes it, with the result found here, and queues the
         * DPC for the ones behind it.
         */
        if (b->Cancelled) return TRUE;
        if (WdfRequestUnmarkCancelable(b->Request) == STATUS_CANCELLED) {
            b->Cancelled = TRUE;
            return TRUE;
        }
        EhciBulkResult(b, &done[(*count)++]);
        EhciFifoRemove(ep, 0u);
    }
    return TRUE;
}

/* The WDF queue of a bulk or isochronous endpoint is no longer empty. */
VOID EhciBulkReady(_In_ WDFQUEUE Queue, _In_ WDFCONTEXT Context)
{
    UNREFERENCED_PARAMETER(Queue);
    EHCI_EP_CTX *ep = (EHCI_EP_CTX *)Context;
    EHCI_CONTROLLER *c = ep->Ctrl;
    EHCI_DONE_ITEM done[4];
    ULONG count = 0u;
    KIRQL irql;
    KeAcquireSpinLock(&c->Lock, &irql);
    if (ep->Isoch) EhciIsoPumpLocked(c, ep, done, ARRAYSIZE(done), &count);
    else EhciPumpLocked(c, ep, done, ARRAYSIZE(done), &count);
    if (ep->PumpPending) WdfInterruptQueueDpcForIsr(c->Interrupt);
    KeReleaseSpinLock(&c->Lock, irql);
    EhciCompleteItems(done, count);
}

/* Go on with a queued endpoint after an abort or a reset; resetToggle: restart at DATA0. */
VOID EhciBulkRestart(EHCI_EP_CTX *ep, BOOLEAN resetToggle)
{
    EHCI_CONTROLLER *c = ep->Ctrl;
    if (!ep->Queued && !ep->Isoch) return;
    KIRQL irql;
    KeAcquireSpinLock(&c->Lock, &irql);
    if (ep->Queued) EhciStopRingLocked(c, ep);
    if (resetToggle && ep->Qh && !ep->Xfer.Active) EhciIdleOverlayLocked(ep, TRUE);
    ep->PumpPending = TRUE;
    WdfInterruptQueueDpcForIsr(c->Interrupt);
    KeReleaseSpinLock(&c->Lock, irql);
}

/* Collect everything that has ended and start what waits. TRUE: call again. */
static BOOLEAN EhciDpcPass(EHCI_CONTROLLER *c)
{
    EHCI_DONE_ITEM done[EHCI_MAX_DONE];
    ULONG doneCount = 0u;
    BOOLEAN more = FALSE;

    KIRQL irql;
    KeAcquireSpinLock(&c->Lock, &irql);
    for (PLIST_ENTRY e = c->Endpoints.Flink; e != &c->Endpoints; e = e->Flink) {
        EHCI_EP_CTX *ep = CONTAINING_RECORD(e, EHCI_EP_CTX, Link);
        EHCI_XFER *x = &ep->Xfer;
        if (ep->Isoch) {
            if (!ep->IsoCount) continue;
            /* There is room on the ring now, and maybe for another request. */
            ep->PumpPending = TRUE;
            EhciIsoHarvestLocked(c, ep);
            if (!EhciIsoTakeEndedLocked(ep, done, EHCI_MAX_DONE, &doneCount)) { more = TRUE; break; }
            continue;
        }
        if (ep->Queued) {
            EhciHarvestLocked(ep);
            if (!EhciTakeEndedLocked(ep, done, EHCI_MAX_DONE, &doneCount)) { more = TRUE; break; }
        }
        if (!x->Active || !x->Request) continue;
        if (doneCount == EHCI_MAX_DONE) { more = TRUE; break; }

        const EHCI_QTD *tds[EHCI_XFER_TDS];
        for (ULONG i = 0; i < x->TdCount; ++i) tds[i] = ep->Td[i];
        EHCI_SCAN r;
        EhciScan(tds, x->Lens, x->TdCount, x->DataFirst, x->DataLast, x->IsControl != FALSE, &r);
        if (!r.Done) continue;

        if (x->IsIn && r.DataBytes) {
            PUCHAR dst = (PUCHAR)EhciResolveVa(x->UserBuf, x->UserMdl);
            if (dst) RtlCopyMemory(dst + x->Offset, ep->Buf->Va + EHCI_EP_BOUNCE_OFF, min(r.DataBytes, x->Chunk));
        }
        x->Offset += min(r.DataBytes, x->Chunk);

        if (!r.Error && !r.Short && !x->IsControl && x->Offset < x->Total) {
            if (NT_SUCCESS(EhciStartChunkLocked(c, ep))) continue;
            r.Error = TRUE;
            r.TokenStatus = EHCI_TD_DBE;
        }

        if (r.Error) {
            EhciLog("SUNXI_EHCI: ep 0x%02x addr %u status 0x%02x after %lu bytes\n", ep->EpAddr,
                    ep->UsbDev ? ep->UsbDev->Address : 0u, r.TokenStatus, x->Offset);
        }
        if (x->IsSetAddress) {
            if (!r.Error) ep->UsbDev->Address = x->PendingAddr;
            else if (ep->UsbDev->Address != x->PendingAddr) EhciFreeUsbAddrLocked(c, x->PendingAddr);
            EhciUpdateQhLocked(ep);
        }
        ep->PumpPending = ep->Queued;

        /*
         * Take the request back while the lock is held. EhciXferCancel needs
         * the lock before it completes a request, so the request is alive
         * here. After the lock is dropped a cancel can complete it first, and
         * a late unmark works on a dead request (bugcheck 0xD1).
         */
        if (x->Cancelable && WdfRequestUnmarkCancelable(x->Request) == STATUS_CANCELLED) {
            RtlZeroMemory(x, sizeof(*x));
            continue;
        }

        EHCI_DONE_ITEM *it = &done[doneCount++];
        RtlZeroMemory(it, sizeof(*it));
        it->Request = x->Request;
        it->IsControl = x->IsControl;
        it->IsSetAddress = x->IsSetAddress;
        it->AssignedAddr = x->PendingAddr;
        it->Status = r.Error ? STATUS_UNSUCCESSFUL : STATUS_SUCCESS;
        it->UsbdStatus = r.Error ? EhciTokenToUsbd(r.TokenStatus) : USBD_STATUS_SUCCESS;
        it->Transferred = x->Offset;
        RtlZeroMemory(x, sizeof(*x));
    }
    for (PLIST_ENTRY e = c->Endpoints.Flink; e != &c->Endpoints; e = e->Flink) {
        EHCI_EP_CTX *ep = CONTAINING_RECORD(e, EHCI_EP_CTX, Link);
        if (!ep->PumpPending) continue;
        if (ep->Isoch) EhciIsoPumpLocked(c, ep, done, EHCI_MAX_DONE, &doneCount);
        else EhciPumpLocked(c, ep, done, EHCI_MAX_DONE, &doneCount);
        if (ep->PumpPending) more = TRUE;
    }
    KeReleaseSpinLock(&c->Lock, irql);

    EhciCompleteItems(done, doneCount);
    return more;
}

VOID EhciDpc(_In_ WDFINTERRUPT Interrupt, _In_ WDFOBJECT AssociatedObject)
{
    EHCI_CONTROLLER *c = EhciCtrl(AssociatedObject);
    if (!c || !c->Regs || !c->PoolVa) return;
    EHCI_DMA_BARRIER();

    /* One at a time: two processors in here would complete an endpoint's transfers out of order. */
    KIRQL irql;
    KeAcquireSpinLock(&c->Lock, &irql);
    BOOLEAN busy = c->DpcActive;
    if (busy) c->DpcAgain = TRUE;
    else c->DpcActive = TRUE;
    KeReleaseSpinLock(&c->Lock, irql);
    if (busy) return;

    BOOLEAN more = EhciDpcPass(c);
    EhciRhNotify(c);

    KeAcquireSpinLock(&c->Lock, &irql);
    if (c->DpcAgain) more = TRUE;
    c->DpcAgain = FALSE;
    c->DpcActive = FALSE;
    KeReleaseSpinLock(&c->Lock, irql);
    if (more) WdfInterruptQueueDpcForIsr(Interrupt);
}

/* --- Endpoint I/O --- */
VOID EhciEndpointIo(
    _In_ WDFQUEUE Queue, _In_ WDFREQUEST Request, _In_ size_t OutputBufferLength,
    _In_ size_t InputBufferLength, _In_ ULONG IoControlCode)
{
    UNREFERENCED_PARAMETER(OutputBufferLength);
    UNREFERENCED_PARAMETER(InputBufferLength);
    if (IoControlCode != IOCTL_INTERNAL_USB_SUBMIT_URB) {
        WdfRequestComplete(Request, STATUS_NOT_SUPPORTED);
        return;
    }
    EHCI_EP_CTX *ep = EhciQueueCtx(Queue)->Ep;
    EHCI_CONTROLLER *c = ep ? ep->Ctrl : NULL;
    PURB urb = EhciRequestUrb(Request);
    if (!c || !urb) {
        WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return;
    }

    BOOLEAN control, isIn;
    const UCHAR *setup = NULL;
    PVOID buf;
    PMDL mdl;
    ULONG len;
    if (urb->UrbHeader.Function == URB_FUNCTION_CONTROL_TRANSFER_EX ||
        urb->UrbHeader.Function == URB_FUNCTION_CONTROL_TRANSFER) {
        control = TRUE;
        setup = urb->UrbControlTransferEx.SetupPacket;
        isIn = (setup[0] & 0x80u) != 0u;
        buf = urb->UrbControlTransferEx.TransferBuffer;
        mdl = urb->UrbControlTransferEx.TransferBufferMDL;
        len = urb->UrbControlTransferEx.TransferBufferLength;
    } else if (urb->UrbHeader.Function == URB_FUNCTION_BULK_OR_INTERRUPT_TRANSFER) {
        control = FALSE;
        isIn = (ep->EpAddr & 0x80u) != 0u;
        buf = urb->UrbBulkOrInterruptTransfer.TransferBuffer;
        mdl = urb->UrbBulkOrInterruptTransfer.TransferBufferMDL;
        len = urb->UrbBulkOrInterruptTransfer.TransferBufferLength;
    } else {
        WdfRequestComplete(Request, STATUS_NOT_SUPPORTED);
        return;
    }

    KIRQL irql;
    KeAcquireSpinLock(&c->Lock, &irql);
    NTSTATUS st = EhciSubmitLocked(c, ep, Request, control, setup, isIn, buf, mdl, len, FALSE, 0u);
    if (st == STATUS_PENDING && !EhciMarkCancelableLocked(c, ep, Request)) {
        EhciSetUrbCancelled(urb, control, 0u);
        st = STATUS_CANCELLED;
    }
    KeReleaseSpinLock(&c->Lock, irql);
    if (st != STATUS_PENDING) WdfRequestComplete(Request, st);
}

/*
 * The owner cancels a transfer (usbhub3 timeout, pipe abort): take it off the
 * hardware and complete it. If the DPC took it first, its
 * WdfRequestUnmarkCancelable, under the lock, returned STATUS_CANCELLED and left it to us.
 */
VOID EhciXferCancel(_In_ WDFREQUEST Request)
{
    EHCI_EP_CTX *ep = EhciQueueCtx(WdfRequestGetIoQueue(Request))->Ep;
    EHCI_CONTROLLER *c = ep ? ep->Ctrl : NULL;
    EHCI_DONE_ITEM it;
    RtlZeroMemory(&it, sizeof(it));
    it.Request = Request;
    it.IsControl = ep && ep->TransferType == USB_ENDPOINT_TYPE_CONTROL;
    it.Status = STATUS_CANCELLED;
    it.UsbdStatus = USBD_STATUS_CANCELED;
    if (c) {
        KIRQL irql;
        KeAcquireSpinLock(&c->Lock, &irql);
        if (ep->Isoch) {
            (void)EhciIsoCancelLocked(c, ep, Request, &it);
        } else if (ep->Xfer.Active && ep->Xfer.Request == Request) {
            uint32_t token = ep->Qh->Token;
            uint32_t current = ep->Qh->Current;
            it.Transferred = EhciStopXferLocked(c, ep);
            EhciLog("SUNXI_EHCI: cancel ep 0x%02x after %lu bytes, QH token 0x%08x, current 0x%08x, first 0x%08x\n",
                    ep->EpAddr, it.Transferred, token, current, ep->TdPa[0]);
            if (ep->Xfer.IsSetAddress && ep->UsbDev->Address != ep->Xfer.PendingAddr) {
                EhciFreeUsbAddrLocked(c, ep->Xfer.PendingAddr);
            }
            RtlZeroMemory(&ep->Xfer, sizeof(ep->Xfer));
        } else {
            for (ULONG i = 0; i < ep->FifoCount; ++i) {
                if (ep->Fifo[i].Request != Request) continue;
                /* Off the ring; it may turn out to have ended. */
                if (ep->Fifo[i].State == EhciBulkOnRing) EhciStopRingLocked(c, ep);
                EhciBulkResult(&ep->Fifo[i], &it);
                EhciFifoRemove(ep, i);
                break;
            }
        }
        if (ep->Queued || ep->Isoch) {
            /* The DPC completes what has ended behind it and starts the rest again. */
            ep->PumpPending = TRUE;
            WdfInterruptQueueDpcForIsr(c->Interrupt);
        }
        KeReleaseSpinLock(&c->Lock, irql);
    }
    EhciCompleteItems(&it, 1u);
}

/* Every transfer the endpoint owns ends here, or in EhciXferCancel if that has it already. */
VOID EhciCancelActive(EHCI_EP_CTX *ep)
{
    EHCI_CONTROLLER *c = ep ? ep->Ctrl : NULL;
    if (!c) return;
    EHCI_DONE_ITEM done[EHCI_FIFO + 1u];
    ULONG count = 0u;
    KIRQL irql;
    KeAcquireSpinLock(&c->Lock, &irql);
    if (ep->Isoch) {
        count = EhciIsoCancelAllLocked(c, ep, done);
        KeReleaseSpinLock(&c->Lock, irql);
        EhciCompleteItems(done, count);
        return;
    }
    if (ep->Xfer.Active && ep->Xfer.Request) {
        EHCI_DONE_ITEM *it = &done[0];
        RtlZeroMemory(it, sizeof(*it));
        it->Transferred = EhciStopXferLocked(c, ep);
        it->IsControl = ep->Xfer.IsControl;
        it->Request = ep->Xfer.Request;
        it->Plain = ep->Xfer.IsSetAddress;
        it->Status = STATUS_CANCELLED;
        it->UsbdStatus = USBD_STATUS_CANCELED;
        if (it->Plain && ep->UsbDev->Address != ep->Xfer.PendingAddr) EhciFreeUsbAddrLocked(c, ep->Xfer.PendingAddr);
        /* Under the lock, see EhciDpcPass. */
        if (!ep->Xfer.Cancelable || WdfRequestUnmarkCancelable(it->Request) != STATUS_CANCELLED) count = 1u;
        RtlZeroMemory(&ep->Xfer, sizeof(ep->Xfer));
    }
    EhciStopRingLocked(c, ep);
    for (ULONG i = 0; i < ep->FifoCount;) {
        EHCI_BULK *b = &ep->Fifo[i];
        if (!b->Cancelled && WdfRequestUnmarkCancelable(b->Request) == STATUS_CANCELLED) b->Cancelled = TRUE;
        if (b->Cancelled) {
            ++i;
            continue;
        }
        EhciBulkResult(b, &done[count++]);
        EhciFifoRemove(ep, i);
    }
    KeReleaseSpinLock(&c->Lock, irql);
    EhciCompleteItems(done, count);
}

/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * sunxi_ehci: Schedule management, transfer execution, interrupt ISR/DPC,
 * and endpoint I/O queue handling.
 */
#include "ehci_internal.h"

static EVT_WDF_REQUEST_CANCEL EhciXferCancel;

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

/* Every frame points at the interrupt QH chain (EhciQhEpCaps picks the micro-frames). */
VOID EhciRebuildPeriodicLocked(EHCI_CONTROLLER *c)
{
    ULONG next = EHCI_LINK_T;
    for (PLIST_ENTRY e = c->PeriodicList.Blink; e != &c->PeriodicList; e = e->Blink) {
        EHCI_EP_CTX *ep = CONTAINING_RECORD(e, EHCI_EP_CTX, SchedLink);
        ep->Qh->Horizontal = next;
        EHCI_DMA_BARRIER();
        next = ep->QhPa | EHCI_LINK_QH;
    }
    for (ULONG i = 0; i < EHCI_FRAME_LIST_ENTRIES; ++i) c->FrameList[i] = next;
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
    EHCI_DMA_BARRIER();
}

VOID EhciLinkLocked(EHCI_CONTROLLER *c, EHCI_EP_CTX *ep)
{
    if (ep->Linked || !ep->Qh || ep->TransferType == USB_ENDPOINT_TYPE_ISOCHRONOUS) return;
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
    BOOLEAN periodic = ep->TransferType == USB_ENDPOINT_TYPE_INTERRUPT;
    RemoveEntryList(&ep->SchedLink);
    if (periodic) EhciRebuildPeriodicLocked(c); else EhciRebuildAsyncLocked(c);
    EhciWaitUnlinkedLocked(c, periodic);
    ep->Linked = FALSE;
}

/* Take a running transfer off the hardware: unlink, wait, idle, relink. */
static VOID EhciQuiesceLocked(EHCI_CONTROLLER *c, EHCI_EP_CTX *ep)
{
    BOOLEAN linked = ep->Linked;
    EhciUnlinkLocked(c, ep);
    for (ULONG i = 0; i < EHCI_TDS; ++i) ep->Td[i]->Token &= ~EHCI_TD_ACTIVE;
    EhciIdleOverlayLocked(ep, FALSE);
    if (linked) EhciLinkLocked(c, ep);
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
    EHCI_XFER *x = &ep->Xfer;
    ULONG bounceBytes = ep->Buf->BounceBytes;
    ULONG bouncePa = ep->Buf->Pa + EHCI_EP_BOUNCE_OFF;
    PUCHAR bounceVa = ep->Buf->Va + EHCI_EP_BOUNCE_OFF;
    ULONG chunk = min(x->Total - x->Offset, bounceBytes);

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
    EHCI_DMA_BARRIER();

    /*
     * Overlay is inactive (idle or halted). Point it at the first qTD before
     * clearing the status: once Halted is cleared the controller advances
     * through the overlay's Next, and a halted overlay still holds the stale
     * Next of the qTD that failed. A setup that halted with XactErr leaves
     * Next = the data qTD, which by now is Active again: clearing first let
     * the controller skip the new setup and send IN to address 0, NAKed
     * forever (AIC8800 re-enumeration hang).
     */
    EHCI_QH *qh = ep->Qh;
    qh->Next = ep->TdPa[0];
    qh->AltNext = EHCI_LINK_T;
    EHCI_DMA_BARRIER();
    qh->Token = qh->Token & (EHCI_TD_DT | 1u);
    EHCI_DMA_BARRIER();
    return STATUS_SUCCESS;
}

NTSTATUS EhciSubmitLocked(
    EHCI_CONTROLLER *c, EHCI_EP_CTX *ep, WDFREQUEST Request, BOOLEAN isControl, const UCHAR *setup,
    BOOLEAN isIn, PVOID userBuf, PMDL userMdl, ULONG total, BOOLEAN isSetAddr, UCHAR pendingAddr)
{
    if (!ep->Buf || !c->Running) return STATUS_DEVICE_NOT_READY;
    if (ep->Xfer.Active) return STATUS_DEVICE_BUSY;
    if (isControl && total > ep->Buf->BounceBytes) return STATUS_INVALID_BUFFER_SIZE;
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

typedef struct _EHCI_DONE_ITEM {
    WDFREQUEST Request;
    BOOLEAN Cancelable;
    BOOLEAN IsControl;
    BOOLEAN IsSetAddress;
    UCHAR AssignedAddr;
    NTSTATUS Status;
    USBD_STATUS UsbdStatus;
    ULONG Transferred;
} EHCI_DONE_ITEM;

VOID EhciDpc(_In_ WDFINTERRUPT Interrupt, _In_ WDFOBJECT AssociatedObject)
{
    EHCI_CONTROLLER *c = EhciCtrl(AssociatedObject);
    if (!c || !c->Regs || !c->PoolVa) return;
    EHCI_DMA_BARRIER();

    EHCI_DONE_ITEM done[EHCI_MAX_DONE];
    ULONG doneCount = 0u;
    BOOLEAN more = FALSE;

    KIRQL irql;
    KeAcquireSpinLock(&c->Lock, &irql);
    for (PLIST_ENTRY e = c->Endpoints.Flink; e != &c->Endpoints; e = e->Flink) {
        EHCI_EP_CTX *ep = CONTAINING_RECORD(e, EHCI_EP_CTX, Link);
        EHCI_XFER *x = &ep->Xfer;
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

        EHCI_DONE_ITEM *it = &done[doneCount++];
        it->Request = x->Request;
        it->Cancelable = x->Cancelable;
        it->IsControl = x->IsControl;
        it->IsSetAddress = x->IsSetAddress;
        it->AssignedAddr = x->PendingAddr;
        it->Status = r.Error ? STATUS_UNSUCCESSFUL : STATUS_SUCCESS;
        it->UsbdStatus = r.Error ? EhciTokenToUsbd(r.TokenStatus) : USBD_STATUS_SUCCESS;
        it->Transferred = x->Offset;
        RtlZeroMemory(x, sizeof(*x));
    }
    KeReleaseSpinLock(&c->Lock, irql);

    for (ULONG i = 0; i < doneCount; ++i) {
        EHCI_DONE_ITEM *it = &done[i];
        if (it->Cancelable && WdfRequestUnmarkCancelable(it->Request) == STATUS_CANCELLED) continue;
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
                if (it->IsControl) urb->UrbControlTransferEx.TransferBufferLength = it->Transferred;
                else urb->UrbBulkOrInterruptTransfer.TransferBufferLength = it->Transferred;
            }
        }
        WdfRequestComplete(it->Request, it->Status);
    }

    EhciRhNotify(c);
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
        urb->UrbHeader.Status = USBD_STATUS_CANCELED;
        st = STATUS_CANCELLED;
    }
    KeReleaseSpinLock(&c->Lock, irql);
    if (st != STATUS_PENDING) WdfRequestComplete(Request, st);
}

/*
 * The owner cancels a transfer (usbhub3 timeout, pipe abort): take it off the
 * hardware and complete it. If the DPC took it first, its
 * WdfRequestUnmarkCancelable returned STATUS_CANCELLED and left it to us.
 */
static VOID EhciXferCancel(_In_ WDFREQUEST Request)
{
    EHCI_EP_CTX *ep = EhciQueueCtx(WdfRequestGetIoQueue(Request))->Ep;
    EHCI_CONTROLLER *c = ep ? ep->Ctrl : NULL;
    if (c) {
        KIRQL irql;
        KeAcquireSpinLock(&c->Lock, &irql);
        if (ep->Xfer.Active && ep->Xfer.Request == Request) {
            EhciLog("SUNXI_EHCI: cancel ep 0x%02x after %lu bytes, QH token 0x%08x\n", ep->EpAddr,
                    ep->Xfer.Offset, ep->Qh->Token);
            EhciQuiesceLocked(c, ep);
            if (ep->Xfer.IsSetAddress && ep->UsbDev->Address != ep->Xfer.PendingAddr) {
                EhciFreeUsbAddrLocked(c, ep->Xfer.PendingAddr);
            }
            RtlZeroMemory(&ep->Xfer, sizeof(ep->Xfer));
        }
        KeReleaseSpinLock(&c->Lock, irql);
    }
    PURB urb = EhciRequestUrb(Request);
    if (urb) urb->UrbHeader.Status = USBD_STATUS_CANCELED;
    WdfRequestComplete(Request, STATUS_CANCELLED);
}

VOID EhciCancelActive(EHCI_EP_CTX *ep)
{
    EHCI_CONTROLLER *c = ep ? ep->Ctrl : NULL;
    if (!c) return;
    WDFREQUEST req = NULL;
    BOOLEAN cancelable = FALSE, isSetAddr = FALSE;
    KIRQL irql;
    KeAcquireSpinLock(&c->Lock, &irql);
    if (ep->Xfer.Active && ep->Xfer.Request) {
        EhciQuiesceLocked(c, ep);
        req = ep->Xfer.Request;
        cancelable = ep->Xfer.Cancelable;
        isSetAddr = ep->Xfer.IsSetAddress;
        if (isSetAddr && ep->UsbDev->Address != ep->Xfer.PendingAddr) EhciFreeUsbAddrLocked(c, ep->Xfer.PendingAddr);
        RtlZeroMemory(&ep->Xfer, sizeof(ep->Xfer));
    }
    KeReleaseSpinLock(&c->Lock, irql);
    if (req && cancelable && WdfRequestUnmarkCancelable(req) == STATUS_CANCELLED) req = NULL;
    if (req) {
        if (!isSetAddr) {
            PURB urb = EhciRequestUrb(req);
            if (urb) urb->UrbHeader.Status = USBD_STATUS_CANCELED;
        }
        WdfRequestComplete(req, STATUS_CANCELLED);
    }
}

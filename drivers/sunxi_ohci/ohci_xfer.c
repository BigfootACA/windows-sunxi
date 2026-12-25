/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * sunxi_ohci: Schedule management, transfer execution, interrupt ISR/DPC,
 * and endpoint I/O queue handling.
 */
#include "ohci_internal.h"

static BOOLEAN OhciMarkSlotCancelableLocked(OHCI_CONTROLLER *c, ULONG s, WDFREQUEST Request);

USBD_STATUS OhciCcToUsbd(uint32_t cc)
{
    switch (cc) {
    case OHCI_TD_CC_NOERROR:             return USBD_STATUS_SUCCESS;
    case OHCI_TD_CC_CRC:                 return USBD_STATUS_CRC;
    case OHCI_TD_CC_BITSTUFFING:         return USBD_STATUS_BTSTUFF;
    case OHCI_TD_CC_DATATOGGLEMISMATCH:  return USBD_STATUS_DATA_TOGGLE_MISMATCH;
    case OHCI_TD_CC_STALL:               return USBD_STATUS_STALL_PID;
    case OHCI_TD_CC_DEVICENOTRESPONDING: return USBD_STATUS_DEV_NOT_RESPONDING;
    case OHCI_TD_CC_PIDCHECKFAILURE:     return USBD_STATUS_PID_CHECK_FAILURE;
    case OHCI_TD_CC_UNEXPECTEDPID:       return USBD_STATUS_UNEXPECTED_PID;
    case OHCI_TD_CC_DATAOVERRUN:         return USBD_STATUS_DATA_OVERRUN;
    case OHCI_TD_CC_DATAUNDERRUN:        return USBD_STATUS_DATA_UNDERRUN;
    case OHCI_TD_CC_BUFFEROVERRUN:       return USBD_STATUS_BUFFER_OVERRUN;
    case OHCI_TD_CC_BUFFERUNDERRUN:      return USBD_STATUS_BUFFER_UNDERRUN;
    default:                             return USBD_STATUS_XACT_ERROR;
    }
}

/* Allocates USB device address 1..127 (caller holds c->Lock) */
UCHAR OhciAllocUsbAddrLocked(OHCI_CONTROLLER *c)
{
    for (UCHAR a = 1u; a < 64u; ++a) {
        if ((c->AddrBitmapLo & (1ULL << a)) == 0ULL) {
            c->AddrBitmapLo |= (1ULL << a);
            return a;
        }
    }
    for (UCHAR a = 64u; a < 128u; ++a) {
        if ((c->AddrBitmapHi & (1ULL << (a - 64u))) == 0ULL) {
            c->AddrBitmapHi |= (1ULL << (a - 64u));
            return a;
        }
    }
    return 0u;
}

VOID OhciFreeUsbAddrLocked(OHCI_CONTROLLER *c, UCHAR addr)
{
    if (addr >= 1u && addr < 64u) {
        c->AddrBitmapLo &= ~(1ULL << addr);
    } else if (addr >= 64u && addr < 128u) {
        c->AddrBitmapHi &= ~(1ULL << (addr - 64u));
    }
}

/* Link endpoint's ED onto Control / Bulk / Periodic list (caller holds c->Lock) */
VOID OhciLinkEdLocked(OHCI_CONTROLLER *c, OHCI_EP_CTX *ep)
{
    if (!c->DmaVa || ep->Linked || ep->EdSlot >= OHCI_MAX_EDS ||
        (ep->TransferType == USB_ENDPOINT_TYPE_ISOCHRONOUS && !ep->Isoch)) return;
    OHCI_ED *ed = &c->DmaVa->Eds[ep->EdSlot];
    OHCI_TD *dummy = &c->DmaVa->Tds[ep->EdSlot * OHCI_TDS_PER_EP + 3u];
    RtlZeroMemory(dummy, sizeof(*dummy));
    ULONG dummyPa = DmaPhysOf(c, dummy);
    ULONG edPa = DmaPhysOf(c, ed);

    ed->Control = OhciMakeEdControl(
        ep->UsbDev ? ep->UsbDev->Address : 0u,
        ep->EpAddr & 0x0Fu,
        ep->MaxPacket ? ep->MaxPacket : 8u,
        ep->UsbDev ? ep->UsbDev->LowSpeed : FALSE,
        TRUE); /* start skipped until transfer submitted */
    ed->HeadP = dummyPa;
    ed->TailP = dummyPa;

    if (ep->TransferType == USB_ENDPOINT_TYPE_CONTROL) {
        ed->NextED = OhciMmioRead32(c, OHCI_REG_CONTROLHEADED);
        KeMemoryBarrier();
        OhciMmioWrite32(c, OHCI_REG_CONTROLHEADED, edPa);
    } else if (ep->TransferType == USB_ENDPOINT_TYPE_BULK) {
        ed->NextED = OhciMmioRead32(c, OHCI_REG_BULKHEADED);
        KeMemoryBarrier();
        OhciMmioWrite32(c, OHCI_REG_BULKHEADED, edPa);
    } else if (ep->TransferType == USB_ENDPOINT_TYPE_INTERRUPT) {
        ep->PeriodicNode = OhciSelectPeriodicNode(ep->IntervalMs, ep->EdSlot);
        OHCI_ED *head = &c->DmaVa->IntTree[ep->PeriodicNode];
        ed->NextED = head->NextED;
        KeMemoryBarrier();
        head->NextED = edPa;
    } else if (ep->Isoch) {
        ed->Control = OhciMakeIsoEdControl(
            ep->UsbDev ? ep->UsbDev->Address : 0u, ep->EpAddr & 0x0Fu, ep->MaxPacket,
            (ep->EpAddr & 0x80u) != 0u, true);
        OhciIsoSetup(&ep->Iso, ed, (OHCI_ISO_TD *)ep->IsoBuf->Va, ep->IsoBuf->Pa,
                     ep->IsoBuf->Pa + OHCI_ISO_DATA_OFF, OhciIsoSlotBytes(ep->MaxPacket));
        RtlZeroMemory(ep->IsoOwner, sizeof(ep->IsoOwner));
        /*
         * The controller visits the 1 ms node in every frame; the frame numbers
         * of the TDs do the rest. All isochronous EDs must come after the
         * interrupt EDs, which are put in at the front.
         */
        const ULONG edsPa = DmaPhysOf(c, c->DmaVa->Eds);
        ep->PeriodicNode = OHCI_INT_TREE_NODES - 1u;
        OHCI_ED *last = &c->DmaVa->IntTree[ep->PeriodicNode];
        for (ULONG i = 0u; i < OHCI_MAX_EDS && last->NextED; ++i) {
            const ULONG n = (last->NextED - edsPa) / (ULONG)sizeof(OHCI_ED);
            if (n >= OHCI_MAX_EDS) break;
            last = &c->DmaVa->Eds[n];
        }
        ed->NextED = 0u;
        OhciDmaBarrier();
        last->NextED = edPa;
        InsertTailList(&c->IsoList, &ep->IsoLink);
    }
    ep->Linked = TRUE;
}

/* Unlink endpoint's ED from its list (caller holds c->Lock) */
VOID OhciUnlinkEdLocked(OHCI_CONTROLLER *c, OHCI_EP_CTX *ep)
{
    if (!c->DmaVa || !ep->Linked || ep->EdSlot >= OHCI_MAX_EDS) return;
    OHCI_ED *target = &c->DmaVa->Eds[ep->EdSlot];
    ULONG targetPa = DmaPhysOf(c, target);
    target->Control |= OHCI_ED_SKIP;
    KeMemoryBarrier();

    if (ep->TransferType == USB_ENDPOINT_TYPE_CONTROL || ep->TransferType == USB_ENDPOINT_TYPE_BULK) {
        uint32_t headReg = (ep->TransferType == USB_ENDPOINT_TYPE_CONTROL)
            ? OHCI_REG_CONTROLHEADED : OHCI_REG_BULKHEADED;
        uint32_t curPa = OhciMmioRead32(c, headReg);
        if (curPa == targetPa) {
            OhciMmioWrite32(c, headReg, target->NextED);
        } else {
            for (ULONG i = 0; i < OHCI_MAX_EDS; ++i) {
                if (c->DmaVa->Eds[i].NextED == targetPa) {
                    c->DmaVa->Eds[i].NextED = target->NextED;
                    break;
                }
            }
        }
    } else if ((ep->TransferType == USB_ENDPOINT_TYPE_INTERRUPT || ep->Isoch) &&
               ep->PeriodicNode < OHCI_INT_TREE_NODES) {
        OHCI_ED *head = &c->DmaVa->IntTree[ep->PeriodicNode];
        if (head->NextED == targetPa) {
            head->NextED = target->NextED;
        } else {
            for (ULONG i = 0; i < OHCI_MAX_EDS; ++i) {
                if (c->DmaVa->Eds[i].NextED == targetPa) {
                    c->DmaVa->Eds[i].NextED = target->NextED;
                    break;
                }
            }
        }
    }

    if (ep->Isoch) {
        RemoveEntryList(&ep->IsoLink);
        OhciDmaBarrier();
        /* The TDs and the data go back with the endpoint, and it may be linked again. */
        OhciWaitFrameLocked(c);
        ep->Iso.Count = 0u;
        ep->IsoRunning = FALSE;
    }

    target->NextED = 0u;
    ep->Linked = FALSE;
}

/* --- Interrupt ISR + DPC --- */
BOOLEAN OhciIsr(_In_ WDFINTERRUPT Interrupt, _In_ ULONG MessageID)
{
    UNREFERENCED_PARAMETER(MessageID);
    OHCI_CONTROLLER *c = OhciCtrl(WdfInterruptGetDevice(Interrupt));
    if (!c || !c->Regs) return FALSE;

    uint32_t intr = OhciMmioRead32(c, OHCI_REG_INTRSTATUS);
    uint32_t en = OhciMmioRead32(c, OHCI_REG_INTRENABLE);
    uint32_t active = intr & en & 0x7FFFFFFFu;
    if (active == 0u) return FALSE;

    if (active & OHCI_INTR_RHSC) {
        OhciMmioWrite32(c, OHCI_REG_INTRDISABLE, OHCI_INTR_RHSC);
    }
    OhciMmioWrite32(c, OHCI_REG_INTRSTATUS, active);
    WdfInterruptQueueDpcForIsr(Interrupt);
    return TRUE;
}

/* No lock held. */
VOID OhciCompleteItems(const OHCI_DONE_ITEM *done, ULONG count)
{
    for (ULONG i = 0u; i < count; ++i) {
        const OHCI_DONE_ITEM *it = &done[i];
        if (!it->Plain) {
            WDF_REQUEST_PARAMETERS params;
            WDF_REQUEST_PARAMETERS_INIT(&params);
            WdfRequestGetParameters(it->Request, &params);
            if (it->IsSetAddress) {
                PUSBDEVICE_ADDRESS addrReq = (PUSBDEVICE_ADDRESS)params.Parameters.Others.Arg1;
                if (addrReq && NT_SUCCESS(it->Status)) addrReq->Address = it->AssignedAddr;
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

VOID OhciDpc(_In_ WDFINTERRUPT Interrupt, _In_ WDFOBJECT AssociatedObject)
{
    UNREFERENCED_PARAMETER(Interrupt);
    OHCI_CONTROLLER *c = OhciCtrl(AssociatedObject);
    if (!c || !c->Regs || !c->DmaVa) return;

    /* 1. Root Hub port changes */
    WDFREQUEST rhReq = NULL;
    ULONG changedMask = 0u;
    for (ULONG p = 0; p < c->NumPorts && p < OHCI_MAX_PORTS; ++p) {
        uint32_t ps = OhciMmioRead32(c, OHCI_REG_RHPORTSTATUS(p));
        if (ps & (OHCI_RH_PS_CSC | OHCI_RH_PS_PESC | OHCI_RH_PS_PSSC | OHCI_RH_PS_OCIC | OHCI_RH_PS_PRSC)) {
            changedMask |= (1u << (p + 1u));
            OhciLog("SUNXI_OHCI: port %lu status 0x%08x\n", p + 1u, ps);
        }
    }

    OHCI_DONE_ITEM doneList[OHCI_MAX_EDS];
    ULONG doneCount = 0u;

    KIRQL oldIrql;
    KeAcquireSpinLock(&c->Lock, &oldIrql);

    /*
     * Requests are taken back (unmarked) while the lock is held. The cancel
     * routines need the lock before they complete a request, so it is alive
     * here. After the lock is dropped a cancel can complete it first, and a
     * late unmark works on a dead request (bugcheck 0xD1).
     */
    if (changedMask != 0u && c->PendingRhIrp) {
        rhReq = c->PendingRhIrp;
        c->PendingRhIrp = NULL;
        /* STATUS_CANCELLED: OhciRhCancel owns it. */
        if (WdfRequestUnmarkCancelable(rhReq) == STATUS_CANCELLED) rhReq = NULL;
    }

    /* 2. Drain DoneHead and inspect every active endpoint transfer slot */
    uint32_t doneHead = c->DmaVa->Hcca.DoneHead & ~1u;
    if (doneHead != 0u) {
        c->DmaVa->Hcca.DoneHead = 0u;
    }

    for (ULONG s = 0u; s < OHCI_MAX_EDS; ++s) {
        OHCI_XFER_SLOT *slot = &c->Slots[s];
        if (!slot->Active || !slot->Request) continue;

        OHCI_ED *ed = &c->DmaVa->Eds[s];
        OHCI_TD *lastTd = &c->DmaVa->Tds[slot->LastTdIdx];
        uint32_t lastCc = (lastTd->Control >> OHCI_TD_CC_SHIFT) & 0xFu;
        BOOLEAN halted = (ed->HeadP & OHCI_ED_HEAD_HALTED) != 0u;
        BOOLEAN queueEmpty = ((ed->HeadP & OHCI_ED_HEAD_ADDR_MASK) == (ed->TailP & OHCI_ED_HEAD_ADDR_MASK));

        if (lastCc >= OHCI_TD_CC_NOTACCESSED_LO && !halted && !queueEmpty) {
            continue; /* transfer still in flight */
        }

        /* Find first error CC across TD chain if halted early */
        uint32_t finalCc = lastCc;
        for (ULONG t = slot->FirstTdIdx; t <= slot->LastTdIdx; ++t) {
            uint32_t tc = (c->DmaVa->Tds[t].Control >> OHCI_TD_CC_SHIFT) & 0xFu;
            if (tc != OHCI_TD_CC_NOERROR && tc < OHCI_TD_CC_NOTACCESSED_LO) {
                finalCc = tc;
                break;
            }
        }
        if (finalCc >= OHCI_TD_CC_NOTACCESSED_LO) {
            finalCc = OHCI_TD_CC_NOERROR;
        }

        /* Compute transferred bytes on data TD */
        ULONG xferBytes = 0u;
        if (slot->DataLen > 0u) {
            OHCI_TD *dataTd = &c->DmaVa->Tds[slot->DataTdIdx];
            uint32_t dataCc = (dataTd->Control >> OHCI_TD_CC_SHIFT) & 0xFu;
            if (dataCc < OHCI_TD_CC_NOTACCESSED_LO) {
                xferBytes = OhciTdTransferredBytes(dataTd, slot->DataBufPhys, slot->DataLen);
            }
            if ((finalCc == OHCI_TD_CC_NOERROR || finalCc == OHCI_TD_CC_DATAUNDERRUN) &&
                slot->IsIn && xferBytes > 0u) {
                PVOID dstVa = OhciResolveTransferVa(slot->UserBuf, slot->UserMdl);
                if (dstVa) {
                    RtlCopyMemory(dstVa, c->DmaVa->Bounce[s], min(xferBytes, OHCI_SLOT_BOUNCE_BYTES));
                }
            }
        }

        /* Pause ED and park HeadP at TailP (preserving toggle carry for Bulk/Interrupt) */
        ed->Control |= OHCI_ED_SKIP;
        uint32_t carry = slot->IsControl ? 0u : (ed->HeadP & OHCI_ED_HEAD_CARRY);
        ed->HeadP = (ed->TailP & OHCI_ED_HEAD_ADDR_MASK) | carry;

        /* Update device address if SET_ADDRESS succeeded */
        BOOLEAN ok = (finalCc == OHCI_TD_CC_NOERROR || finalCc == OHCI_TD_CC_DATAUNDERRUN);
        if (slot->IsSetAddress && slot->AddrDev) {
            if (ok) {
                slot->AddrDev->Address = slot->PendingAddr;
            } else {
                OhciFreeUsbAddrLocked(c, slot->PendingAddr);
            }
        }

        /* Being cancelled: OhciXferCancel completes it. */
        if (slot->Cancelable && WdfRequestUnmarkCancelable(slot->Request) == STATUS_CANCELLED) {
            RtlZeroMemory(slot, sizeof(*slot));
            continue;
        }

        OHCI_DONE_ITEM *item = &doneList[doneCount++];
        item->Request = slot->Request;
        item->Status = ok ? STATUS_SUCCESS : STATUS_UNSUCCESSFUL;
        item->UsbdStatus = ok ? USBD_STATUS_SUCCESS : OhciCcToUsbd(finalCc);
        item->Transferred = xferBytes;
        item->IsControl = slot->IsControl;
        item->Plain = FALSE;
        item->IsSetAddress = slot->IsSetAddress;
        item->AssignedAddr = slot->PendingAddr;
        OhciLog("SUNXI_OHCI: done slot %lu cc 0x%x bytes %lu%s\n", s, finalCc, xferBytes,
                slot->IsSetAddress ? " (SET_ADDRESS)" : "");

        RtlZeroMemory(slot, sizeof(*slot));
    }

    if (c->Running && !OhciIsoDpcLocked(c, doneList, ARRAYSIZE(doneList), &doneCount)) {
        WdfInterruptQueueDpcForIsr(c->Interrupt);
    }
    KeReleaseSpinLock(&c->Lock, oldIrql);

    /* 3. Complete requests outside spinlock */
    if (rhReq) {
        WDF_REQUEST_PARAMETERS params;
        WDF_REQUEST_PARAMETERS_INIT(&params);
        WdfRequestGetParameters(rhReq, &params);
        PURB urb = (PURB)params.Parameters.Others.Arg1;
        if (urb) {
            PVOID va = OhciResolveTransferVa(
                urb->UrbBulkOrInterruptTransfer.TransferBuffer,
                urb->UrbBulkOrInterruptTransfer.TransferBufferMDL);
            if (va && urb->UrbBulkOrInterruptTransfer.TransferBufferLength >= 1) {
                *(PUCHAR)va = (UCHAR)(changedMask & 0xFFu);
                urb->UrbBulkOrInterruptTransfer.TransferBufferLength = 1;
                urb->UrbHeader.Status = USBD_STATUS_SUCCESS;
            }
        }
        WdfRequestComplete(rhReq, STATUS_SUCCESS);
    }

    OhciCompleteItems(doneList, doneCount);

    if (c->Running) {
        OhciMmioWrite32(c, OHCI_REG_INTRENABLE, OHCI_INTR_RHSC);
    }
}

/* --- Control Transfer Submission Helper (caller holds c->Lock) --- */
NTSTATUS OhciSubmitControlLocked(
    OHCI_CONTROLLER *c,
    OHCI_EP_CTX *ep,
    WDFREQUEST Request,
    const UCHAR setupPacket[8],
    PVOID userBuf,
    PMDL userMdl,
    ULONG dataLen,
    BOOLEAN isSetAddr,
    UCHAR pendingAddr)
{
    ULONG s = ep->EdSlot;
    if (s >= OHCI_MAX_EDS || !c->DmaVa) return STATUS_INVALID_DEVICE_STATE;
    if (c->Slots[s].Active) return STATUS_DEVICE_BUSY;
    if (dataLen > OHCI_SLOT_BOUNCE_BYTES) return STATUS_INVALID_BUFFER_SIZE;

    if (!ep->Linked) {
        OhciLinkEdLocked(c, ep);
    }

    BOOLEAN isIn = (setupPacket[0] & 0x80u) != 0u;
    if (!isIn && dataLen > 0u) {
        PVOID srcVa = OhciResolveTransferVa(userBuf, userMdl);
        if (!srcVa) return STATUS_INVALID_PARAMETER;
        RtlCopyMemory(c->DmaVa->Bounce[s], srcVa, dataLen);
    }

    RtlCopyMemory(c->DmaVa->SetupBuf[s], setupPacket, 8);
    ULONG baseTd = s * OHCI_TDS_PER_EP;
    OHCI_TD *tdSetup = &c->DmaVa->Tds[baseTd + 0u];
    OHCI_TD *tdData  = &c->DmaVa->Tds[baseTd + 1u];
    OHCI_TD *tdStat  = &c->DmaVa->Tds[baseTd + 2u];
    OHCI_TD *tdDummy = &c->DmaVa->Tds[baseTd + 3u];
    RtlZeroMemory(tdDummy, sizeof(*tdDummy));

    ULONG setupPa  = DmaPhysOf(c, tdSetup);
    ULONG dataPa   = DmaPhysOf(c, tdData);
    ULONG statPa   = DmaPhysOf(c, tdStat);
    ULONG dummyPa  = DmaPhysOf(c, tdDummy);
    ULONG bouncePa = DmaPhysOf(c, c->DmaVa->Bounce[s]);

    OhciInitTd(tdSetup, OHCI_TD_DP_SETUP, OHCI_TD_T_DATA0, FALSE, FALSE,
               DmaPhysOf(c, c->DmaVa->SetupBuf[s]), 8u,
               (dataLen > 0u) ? dataPa : statPa);
    if (dataLen > 0u) {
        OhciInitTd(tdData, isIn ? OHCI_TD_DP_IN : OHCI_TD_DP_OUT, OHCI_TD_T_DATA1,
                   TRUE, FALSE, bouncePa, dataLen, statPa);
    }
    OhciInitTd(tdStat, isIn ? OHCI_TD_DP_OUT : OHCI_TD_DP_IN, OHCI_TD_T_DATA1,
               FALSE, TRUE, 0u, 0u, dummyPa);

    OHCI_ED *ed = &c->DmaVa->Eds[s];
    UCHAR devAddr = isSetAddr ? 0u : (ep->UsbDev ? ep->UsbDev->Address : 0u);
    ed->Control = OhciMakeEdControl(
        devAddr,
        ep->EpAddr & 0x0Fu,
        ep->MaxPacket ? ep->MaxPacket : 8u,
        ep->UsbDev ? ep->UsbDev->LowSpeed : FALSE,
        FALSE);
    ed->HeadP = setupPa;
    ed->TailP = dummyPa;
    KeMemoryBarrier();

    OHCI_XFER_SLOT *slot = &c->Slots[s];
    slot->Active = TRUE;
    slot->IsControl = TRUE;
    slot->IsIn = isIn;
    slot->IsSetAddress = isSetAddr;
    slot->PendingAddr = pendingAddr;
    slot->Request = Request;
    slot->Ep = ep;
    slot->AddrDev = ep->UsbDev;
    slot->FirstTdIdx = baseTd;
    slot->DataTdIdx = baseTd + 1u;
    slot->LastTdIdx = baseTd + 2u;
    slot->DataLen = dataLen;
    slot->DataBufPhys = bouncePa;
    slot->UserBuf = userBuf;
    slot->UserMdl = userMdl;

    OhciLog("SUNXI_OHCI: control slot %lu addr %u mps %u setup %02x %02x %02x%02x %02x%02x len %lu\n",
            s, devAddr, ep->MaxPacket ? ep->MaxPacket : 8u, setupPacket[0], setupPacket[1],
            setupPacket[3], setupPacket[2], setupPacket[5], setupPacket[4], dataLen);
    OhciMmioWrite32(c, OHCI_REG_CMDSTATUS, OHCI_CMD_CLF);
    return STATUS_PENDING;
}

/* --- Endpoint I/O Queue (Control / Bulk / Interrupt transfers) --- */
VOID OhciEndpointIo(
    _In_ WDFQUEUE Queue,
    _In_ WDFREQUEST Request,
    _In_ size_t OutputBufferLength,
    _In_ size_t InputBufferLength,
    _In_ ULONG IoControlCode)
{
    UNREFERENCED_PARAMETER(OutputBufferLength);
    UNREFERENCED_PARAMETER(InputBufferLength);
    if (IoControlCode != IOCTL_INTERNAL_USB_SUBMIT_URB) {
        WdfRequestComplete(Request, STATUS_NOT_SUPPORTED);
        return;
    }

    OHCI_EP_CTX *ep = OhciQueueCtx(Queue)->Ep;
    OHCI_CONTROLLER *c = ep ? ep->Ctrl : NULL;
    if (!c || !c->Running || !c->DmaVa || ep->EdSlot >= OHCI_MAX_EDS) {
        WdfRequestComplete(Request, STATUS_DEVICE_NOT_READY);
        return;
    }

    WDF_REQUEST_PARAMETERS p;
    WDF_REQUEST_PARAMETERS_INIT(&p);
    WdfRequestGetParameters(Request, &p);
    PURB urb = (PURB)p.Parameters.Others.Arg1;
    if (!urb) {
        WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return;
    }

    if (urb->UrbHeader.Function == URB_FUNCTION_CONTROL_TRANSFER_EX ||
        urb->UrbHeader.Function == URB_FUNCTION_CONTROL_TRANSFER) {
        KIRQL oldIrql;
        KeAcquireSpinLock(&c->Lock, &oldIrql);
        NTSTATUS st = OhciSubmitControlLocked(
            c, ep, Request,
            urb->UrbControlTransferEx.SetupPacket,
            urb->UrbControlTransferEx.TransferBuffer,
            urb->UrbControlTransferEx.TransferBufferMDL,
            urb->UrbControlTransferEx.TransferBufferLength,
            FALSE, 0u);
        if (st == STATUS_PENDING && !OhciMarkSlotCancelableLocked(c, ep->EdSlot, Request)) {
            st = STATUS_CANCELLED;
        }
        KeReleaseSpinLock(&c->Lock, oldIrql);
        if (st != STATUS_PENDING) {
            WdfRequestComplete(Request, st);
        }
        return;
    }

    if (urb->UrbHeader.Function == URB_FUNCTION_BULK_OR_INTERRUPT_TRANSFER) {
        ULONG dataLen = urb->UrbBulkOrInterruptTransfer.TransferBufferLength;
        if (dataLen > OHCI_SLOT_BOUNCE_BYTES) {
            WdfRequestComplete(Request, STATUS_INVALID_BUFFER_SIZE);
            return;
        }
        BOOLEAN isIn = ((ep->EpAddr & 0x80u) != 0u) ||
            ((urb->UrbBulkOrInterruptTransfer.TransferFlags & USBD_TRANSFER_DIRECTION_IN) != 0u);
        BOOLEAN shortOk = (urb->UrbBulkOrInterruptTransfer.TransferFlags & USBD_SHORT_TRANSFER_OK) != 0u;
        PVOID userBuf = urb->UrbBulkOrInterruptTransfer.TransferBuffer;
        PMDL userMdl = urb->UrbBulkOrInterruptTransfer.TransferBufferMDL;

        KIRQL oldIrql;
        KeAcquireSpinLock(&c->Lock, &oldIrql);
        ULONG s = ep->EdSlot;
        if (c->Slots[s].Active) {
            KeReleaseSpinLock(&c->Lock, oldIrql);
            WdfRequestComplete(Request, STATUS_DEVICE_BUSY);
            return;
        }
        if (!ep->Linked) {
            OhciLinkEdLocked(c, ep);
        }

        if (!isIn && dataLen > 0u) {
            PVOID srcVa = OhciResolveTransferVa(userBuf, userMdl);
            if (!srcVa) {
                KeReleaseSpinLock(&c->Lock, oldIrql);
                WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
                return;
            }
            RtlCopyMemory(c->DmaVa->Bounce[s], srcVa, dataLen);
        }

        ULONG baseTd = s * OHCI_TDS_PER_EP;
        OHCI_TD *tdData  = &c->DmaVa->Tds[baseTd + 0u];
        OHCI_TD *tdDummy = &c->DmaVa->Tds[baseTd + 3u];
        RtlZeroMemory(tdDummy, sizeof(*tdDummy));

        ULONG dataPa   = DmaPhysOf(c, tdData);
        ULONG dummyPa  = DmaPhysOf(c, tdDummy);
        ULONG bouncePa = DmaPhysOf(c, c->DmaVa->Bounce[s]);

        OhciInitTd(tdData,
                   isIn ? OHCI_TD_DP_IN : OHCI_TD_DP_OUT,
                   OHCI_TD_T_FROM_ED, /* preserve hardware toggle carry in ED.HeadP */
                   shortOk,
                   TRUE,
                   bouncePa,
                   dataLen,
                   dummyPa);

        OHCI_ED *ed = &c->DmaVa->Eds[s];
        uint32_t carry = ed->HeadP & OHCI_ED_HEAD_CARRY;
        ed->Control = OhciMakeEdControl(
            ep->UsbDev ? ep->UsbDev->Address : 0u,
            ep->EpAddr & 0x0Fu,
            ep->MaxPacket ? ep->MaxPacket : 8u,
            ep->UsbDev ? ep->UsbDev->LowSpeed : FALSE,
            FALSE);
        ed->HeadP = dataPa | carry;
        ed->TailP = dummyPa;
        KeMemoryBarrier();

        OHCI_XFER_SLOT *slot = &c->Slots[s];
        slot->Active = TRUE;
        slot->IsControl = FALSE;
        slot->IsIn = isIn;
        slot->IsSetAddress = FALSE;
        slot->Request = Request;
        slot->Ep = ep;
        slot->FirstTdIdx = baseTd;
        slot->DataTdIdx = baseTd;
        slot->LastTdIdx = baseTd;
        slot->DataLen = dataLen;
        slot->DataBufPhys = bouncePa;
        slot->UserBuf = userBuf;
        slot->UserMdl = userMdl;

        if (!OhciMarkSlotCancelableLocked(c, s, Request)) {
            KeReleaseSpinLock(&c->Lock, oldIrql);
            urb->UrbHeader.Status = USBD_STATUS_CANCELED;
            WdfRequestComplete(Request, STATUS_CANCELLED);
            return;
        }
        if (ep->TransferType == USB_ENDPOINT_TYPE_BULK) {
            OhciMmioWrite32(c, OHCI_REG_CMDSTATUS, OHCI_CMD_BLF);
        }
        /* Interrupt endpoints run automatically via HCCA periodic schedule (OHCI_CTRL_PLE) */
        KeReleaseSpinLock(&c->Lock, oldIrql);
        return;
    }

    WdfRequestComplete(Request, STATUS_NOT_SUPPORTED);
}

/*
 * A transfer from an endpoint queue that its owner cancels (usbhub3 times
 * out a control transfer after ~5 s, a function driver aborts a pipe):
 * stop the ED, drop the slot and complete the request. If the DPC already
 * took the slot, its WdfRequestUnmarkCancelable returned STATUS_CANCELLED
 * and it left the completion to this routine.
 */
static EVT_WDF_REQUEST_CANCEL OhciXferCancel;
static VOID OhciXferCancel(_In_ WDFREQUEST Request)
{
    OHCI_EP_CTX *ep = OhciQueueCtx(WdfRequestGetIoQueue(Request))->Ep;
    OHCI_CONTROLLER *c = ep ? ep->Ctrl : NULL;
    if (c) {
        KIRQL oldIrql;
        KeAcquireSpinLock(&c->Lock, &oldIrql);
        for (ULONG s = 0u; s < OHCI_MAX_EDS; ++s) {
            OHCI_XFER_SLOT *slot = &c->Slots[s];
            if (!slot->Active || slot->Request != Request) continue;
            if (c->DmaVa) {
                OHCI_ED *ed = &c->DmaVa->Eds[s];
                OhciLog("SUNXI_OHCI: cancel slot %lu: TD cc %x/%x/%x, ED head 0x%08x tail 0x%08x\n", s,
                        c->DmaVa->Tds[slot->FirstTdIdx].Control >> 28,
                        c->DmaVa->Tds[slot->DataTdIdx].Control >> 28,
                        c->DmaVa->Tds[slot->LastTdIdx].Control >> 28, ed->HeadP, ed->TailP);
                ed->Control |= OHCI_ED_SKIP;
                uint32_t carry = slot->IsControl ? 0u : (ed->HeadP & OHCI_ED_HEAD_CARRY);
                ed->HeadP = (ed->TailP & OHCI_ED_HEAD_ADDR_MASK) | carry;
            }
            RtlZeroMemory(slot, sizeof(*slot));
            break;
        }
        KeReleaseSpinLock(&c->Lock, oldIrql);
    }
    WDF_REQUEST_PARAMETERS p;
    WDF_REQUEST_PARAMETERS_INIT(&p);
    WdfRequestGetParameters(Request, &p);
    PURB urb = (PURB)p.Parameters.Others.Arg1;
    if (urb) urb->UrbHeader.Status = USBD_STATUS_CANCELED;
    WdfRequestComplete(Request, STATUS_CANCELLED);
}

/*
 * Caller holds c->Lock and has just filled slot s for Request: make the
 * request cancelable. FALSE: it was already cancelled; the slot is undone
 * and the caller completes the request with STATUS_CANCELLED.
 */
static BOOLEAN OhciMarkSlotCancelableLocked(OHCI_CONTROLLER *c, ULONG s, WDFREQUEST Request)
{
    OHCI_XFER_SLOT *slot = &c->Slots[s];
    if (NT_SUCCESS(WdfRequestMarkCancelableEx(Request, OhciXferCancel))) {
        slot->Cancelable = TRUE;
        return TRUE;
    }
    OHCI_ED *ed = &c->DmaVa->Eds[s];
    ed->Control |= OHCI_ED_SKIP;
    uint32_t carry = slot->IsControl ? 0u : (ed->HeadP & OHCI_ED_HEAD_CARRY);
    ed->HeadP = (ed->TailP & OHCI_ED_HEAD_ADDR_MASK) | carry;
    RtlZeroMemory(slot, sizeof(*slot));
    return FALSE;
}

/* Cancel any active request on an endpoint and mark its ED skipped */
VOID OhciCancelEndpointActive(OHCI_EP_CTX *ep)
{
    if (!ep || !ep->Ctrl || ep->EdSlot >= OHCI_MAX_EDS) return;
    OHCI_CONTROLLER *c = ep->Ctrl;
    if (ep->Isoch) {
        OhciIsoCancelAll(ep);
        return;
    }
    WDFREQUEST cancelReq = NULL;
    BOOLEAN isSetAddr = FALSE;

    KIRQL oldIrql;
    KeAcquireSpinLock(&c->Lock, &oldIrql);
    if (c->DmaVa) {
        OHCI_ED *ed = &c->DmaVa->Eds[ep->EdSlot];
        ed->Control |= OHCI_ED_SKIP;
        ed->HeadP = (ed->TailP & OHCI_ED_HEAD_ADDR_MASK) | (ed->HeadP & OHCI_ED_HEAD_CARRY);
    }
    OHCI_XFER_SLOT *slot = &c->Slots[ep->EdSlot];
    if (slot->Active && slot->Request) {
        cancelReq = slot->Request;
        isSetAddr = slot->IsSetAddress;
        if (isSetAddr && slot->PendingAddr) {
            OhciFreeUsbAddrLocked(c, slot->PendingAddr);
        }
        /* Already being cancelled: OhciXferCancel completes it. */
        if (slot->Cancelable && WdfRequestUnmarkCancelable(cancelReq) == STATUS_CANCELLED) {
            cancelReq = NULL;
        }
        RtlZeroMemory(slot, sizeof(*slot));
    }
    KeReleaseSpinLock(&c->Lock, oldIrql);

    if (cancelReq) {
        if (!isSetAddr) {
            WDF_REQUEST_PARAMETERS p;
            WDF_REQUEST_PARAMETERS_INIT(&p);
            WdfRequestGetParameters(cancelReq, &p);
            PURB urb = (PURB)p.Parameters.Others.Arg1;
            if (urb) urb->UrbHeader.Status = USBD_STATUS_CANCELED;
        }
        WdfRequestComplete(cancelReq, STATUS_CANCELLED);
    }
}

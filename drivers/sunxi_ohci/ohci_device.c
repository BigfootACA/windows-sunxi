/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * sunxi_ohci: UCX USB device and endpoint callbacks.
 */
#include "ohci_internal.h"

/* --- UCX USB Device & Endpoint Callbacks --- */
static EVT_UCX_USBDEVICE_ENDPOINTS_CONFIGURE OhciDevEndpointsConfigure;
static EVT_UCX_USBDEVICE_ENABLE OhciDevEnable;
static EVT_UCX_USBDEVICE_DISABLE OhciDevDisable;
static EVT_UCX_USBDEVICE_RESET OhciDevReset;
static EVT_UCX_USBDEVICE_ADDRESS OhciDevAddress;
static EVT_UCX_USBDEVICE_UPDATE OhciDevUpdate;
static EVT_UCX_USBDEVICE_HUB_INFO OhciDevHubInfo;
static EVT_UCX_USBDEVICE_DEFAULT_ENDPOINT_ADD OhciDefaultEndpointAdd;
static EVT_UCX_USBDEVICE_ENDPOINT_ADD OhciEndpointAdd;
static EVT_UCX_ENDPOINT_PURGE OhciEpPurge;
static EVT_UCX_ENDPOINT_START OhciEpStart;
static EVT_UCX_ENDPOINT_ABORT OhciEpAbort;
static EVT_UCX_ENDPOINT_RESET OhciEpReset;
static EVT_UCX_ENDPOINT_OK_TO_CANCEL_TRANSFERS OhciEpOkToCancel;
static EVT_UCX_DEFAULT_ENDPOINT_UPDATE OhciDefaultEpUpdate;
static EVT_WDF_OBJECT_CONTEXT_CLEANUP OhciEpCleanup;

static VOID OhciDevEndpointsConfigure(_In_ UCXCONTROLLER C, _In_ WDFREQUEST Req)
{
    OHCI_CONTROLLER *c = OhciCtrlRef(C)->Ctrl;
    WDF_REQUEST_PARAMETERS p;
    WDF_REQUEST_PARAMETERS_INIT(&p);
    WdfRequestGetParameters(Req, &p);
    PENDPOINTS_CONFIGURE cfg = (PENDPOINTS_CONFIGURE)p.Parameters.Others.Arg1;
    if (cfg) {
        for (ULONG i = 0; i < cfg->EndpointsToDisableCount; ++i) {
            OHCI_EP_CTX *ep = OhciEp(cfg->EndpointsToDisable[i]);
            OhciCancelEndpointActive(ep);
            KIRQL oldIrql;
            KeAcquireSpinLock(&c->Lock, &oldIrql);
            OhciUnlinkEdLocked(c, ep);
            ep->Enabled = FALSE;
            KeReleaseSpinLock(&c->Lock, oldIrql);
        }
        for (ULONG i = 0; i < cfg->EndpointsToEnableCount; ++i) {
            OHCI_EP_CTX *ep = OhciEp(cfg->EndpointsToEnable[i]);
            KIRQL oldIrql;
            KeAcquireSpinLock(&c->Lock, &oldIrql);
            OhciLinkEdLocked(c, ep);
            ep->Enabled = TRUE;
            KeReleaseSpinLock(&c->Lock, oldIrql);
        }
    }
    WdfRequestComplete(Req, STATUS_SUCCESS);
}

static VOID OhciDevEnable(_In_ UCXCONTROLLER C, _In_ WDFREQUEST Req)
{
    UNREFERENCED_PARAMETER(C);
    WdfRequestComplete(Req, STATUS_SUCCESS);
}

static VOID OhciDevDisable(_In_ UCXCONTROLLER C, _In_ WDFREQUEST Req)
{
    OHCI_CONTROLLER *c = OhciCtrlRef(C)->Ctrl;
    WDF_REQUEST_PARAMETERS p;
    WDF_REQUEST_PARAMETERS_INIT(&p);
    WdfRequestGetParameters(Req, &p);
    PUSBDEVICE_DISABLE dis = (PUSBDEVICE_DISABLE)p.Parameters.Others.Arg1;
    if (dis && dis->UsbDevice) {
        OHCI_USBDEV_CTX *dctx = OhciUsbDev(dis->UsbDevice);
        KIRQL oldIrql;
        KeAcquireSpinLock(&c->Lock, &oldIrql);
        if (dctx->Address != 0u) {
            OhciFreeUsbAddrLocked(c, dctx->Address);
            dctx->Address = 0u;
        }
        KeReleaseSpinLock(&c->Lock, oldIrql);
    }
    WdfRequestComplete(Req, STATUS_SUCCESS);
}

static VOID OhciDevReset(_In_ UCXCONTROLLER C, _In_ WDFREQUEST Req)
{
    OHCI_CONTROLLER *c = OhciCtrlRef(C)->Ctrl;
    WDF_REQUEST_PARAMETERS p;
    WDF_REQUEST_PARAMETERS_INIT(&p);
    WdfRequestGetParameters(Req, &p);
    PUSBDEVICE_RESET rst = (PUSBDEVICE_RESET)p.Parameters.Others.Arg1;
    if (rst && rst->UsbDevice) {
        OHCI_USBDEV_CTX *dctx = OhciUsbDev(rst->UsbDevice);
        KIRQL oldIrql;
        KeAcquireSpinLock(&c->Lock, &oldIrql);
        if (dctx->Address != 0u) {
            OhciFreeUsbAddrLocked(c, dctx->Address);
            dctx->Address = 0u;
        }
        KeReleaseSpinLock(&c->Lock, oldIrql);
    }
    WdfRequestComplete(Req, STATUS_SUCCESS);
}

static VOID OhciDevAddress(_In_ UCXCONTROLLER C, _In_ WDFREQUEST Req)
{
    OHCI_CONTROLLER *c = OhciCtrlRef(C)->Ctrl;
    WDF_REQUEST_PARAMETERS p;
    WDF_REQUEST_PARAMETERS_INIT(&p);
    WdfRequestGetParameters(Req, &p);
    PUSBDEVICE_ADDRESS addrReq = (PUSBDEVICE_ADDRESS)p.Parameters.Others.Arg1;
    if (!addrReq || !addrReq->UsbDevice || !c->Running || !c->DmaVa) {
        WdfRequestComplete(Req, STATUS_INVALID_DEVICE_STATE);
        return;
    }

    OHCI_USBDEV_CTX *dctx = OhciUsbDev(addrReq->UsbDevice);
    if (!dctx->DefaultEp) {
        WdfRequestComplete(Req, STATUS_INVALID_DEVICE_STATE);
        return;
    }

    KIRQL oldIrql;
    KeAcquireSpinLock(&c->Lock, &oldIrql);
    UCHAR newAddr = dctx->Address ? dctx->Address : OhciAllocUsbAddrLocked(c);
    if (newAddr == 0u) {
        KeReleaseSpinLock(&c->Lock, oldIrql);
        WdfRequestComplete(Req, STATUS_INSUFFICIENT_RESOURCES);
        return;
    }

    /* Issue USB SET_ADDRESS(newAddr) on EP0 at address 0 */
    UCHAR setup[8] = { 0x00u, 0x05u, newAddr, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u };
    NTSTATUS st = OhciSubmitControlLocked(c, dctx->DefaultEp, Req, setup, NULL, NULL, 0u, TRUE, newAddr);
    if (st != STATUS_PENDING && dctx->Address == 0u) {
        OhciFreeUsbAddrLocked(c, newAddr);
    }
    KeReleaseSpinLock(&c->Lock, oldIrql);

    if (st != STATUS_PENDING) {
        WdfRequestComplete(Req, st);
    }
}

static VOID OhciDevUpdate(_In_ UCXCONTROLLER C, _In_ WDFREQUEST Req)
{
    UNREFERENCED_PARAMETER(C);
    WdfRequestComplete(Req, STATUS_SUCCESS);
}

static VOID OhciDevHubInfo(_In_ UCXCONTROLLER C, _In_ WDFREQUEST Req)
{
    UNREFERENCED_PARAMETER(C);
    WdfRequestComplete(Req, STATUS_SUCCESS);
}

static VOID OhciEpPurgeDone(_In_ WDFQUEUE Queue, _In_ WDFCONTEXT Context)
{
    UNREFERENCED_PARAMETER(Queue);
    UcxEndpointPurgeComplete((UCXENDPOINT)Context);
}

/*
 * UCX may call EvtEndpointPurge at DISPATCH_LEVEL: UsbHub3 sends its next
 * request from the completion routine of one we complete in OhciDpc. So the
 * purge must not wait (WdfIoQueuePurgeSynchronously there is bugcheck 0xB8);
 * report completion from the queue's purge callback.
 */
static VOID OhciEpPurge(_In_ UCXCONTROLLER C, _In_ UCXENDPOINT Ep)
{
    UNREFERENCED_PARAMETER(C);
    OHCI_EP_CTX *ep = OhciEp(Ep);
    OhciCancelEndpointActive(ep);
    if (ep->Queue) {
        WdfIoQueuePurge(ep->Queue, OhciEpPurgeDone, (WDFCONTEXT)Ep);
    } else {
        UcxEndpointPurgeComplete(Ep);
    }
}

static VOID OhciEpStart(_In_ UCXCONTROLLER C, _In_ UCXENDPOINT Ep)
{
    UNREFERENCED_PARAMETER(C);
    OHCI_EP_CTX *ep = OhciEp(Ep);
    if (ep->Queue) {
        WdfIoQueueStart(ep->Queue);
    }
}

static VOID OhciEpAbort(_In_ UCXCONTROLLER C, _In_ UCXENDPOINT Ep)
{
    UNREFERENCED_PARAMETER(C);
    OHCI_EP_CTX *ep = OhciEp(Ep);
    OhciCancelEndpointActive(ep);
    OhciIsoRestart(ep);
    UcxEndpointAbortComplete(Ep);
}

static VOID OhciEpReset(_In_ UCXCONTROLLER C, _In_ UCXENDPOINT Ep, _In_ WDFREQUEST Req)
{
    OHCI_CONTROLLER *c = OhciCtrlRef(C)->Ctrl;
    OHCI_EP_CTX *ep = OhciEp(Ep);
    KIRQL oldIrql;
    KeAcquireSpinLock(&c->Lock, &oldIrql);
    /* An isochronous endpoint has no toggle and never halts. */
    if (c->DmaVa && ep->EdSlot < OHCI_MAX_EDS && !ep->Isoch) {
        OHCI_ED *ed = &c->DmaVa->Eds[ep->EdSlot];
        /* Clear HALTED and reset data toggle to DATA0 */
        ed->HeadP &= ~(OHCI_ED_HEAD_HALTED | OHCI_ED_HEAD_CARRY);
    }
    KeReleaseSpinLock(&c->Lock, oldIrql);
    WdfRequestComplete(Req, STATUS_SUCCESS);
}

static VOID OhciEpOkToCancel(_In_ UCXENDPOINT Ep)
{
    UNREFERENCED_PARAMETER(Ep);
}

static VOID OhciDefaultEpUpdate(_In_ UCXCONTROLLER C, _In_ WDFREQUEST Req)
{
    OHCI_CONTROLLER *c = OhciCtrlRef(C)->Ctrl;
    WDF_REQUEST_PARAMETERS p;
    WDF_REQUEST_PARAMETERS_INIT(&p);
    WdfRequestGetParameters(Req, &p);
    PDEFAULT_ENDPOINT_UPDATE upd = (PDEFAULT_ENDPOINT_UPDATE)p.Parameters.Others.Arg1;
    if (upd && upd->DefaultEndpoint && upd->MaxPacketSize > 0u) {
        OHCI_EP_CTX *ep = OhciEp(upd->DefaultEndpoint);
        KIRQL oldIrql;
        KeAcquireSpinLock(&c->Lock, &oldIrql);
        ep->MaxPacket = (USHORT)upd->MaxPacketSize;
        if (c->DmaVa && ep->EdSlot < OHCI_MAX_EDS) {
            OHCI_ED *ed = &c->DmaVa->Eds[ep->EdSlot];
            BOOLEAN skip = (ed->Control & OHCI_ED_SKIP) != 0u;
            ed->Control = OhciMakeEdControl(
                ep->UsbDev ? ep->UsbDev->Address : 0u,
                0u, ep->MaxPacket,
                ep->UsbDev ? ep->UsbDev->LowSpeed : FALSE,
                skip);
        }
        KeReleaseSpinLock(&c->Lock, oldIrql);
    }
    WdfRequestComplete(Req, STATUS_SUCCESS);
}

static VOID OhciEpCleanup(_In_ WDFOBJECT Object)
{
    OHCI_EP_CTX *ep = OhciEp(Object);
    OHCI_CONTROLLER *c = ep ? ep->Ctrl : NULL;
    if (!c) return;
    OhciCancelEndpointActive(ep);
    KIRQL oldIrql;
    KeAcquireSpinLock(&c->Lock, &oldIrql);
    OhciUnlinkEdLocked(c, ep);
    if (ep->Isoch && ep->Linked) {
        /* The controller has been released before the endpoint. */
        RemoveEntryList(&ep->IsoLink);
        ep->Linked = FALSE;
    }
    if (ep->EdSlot < OHCI_MAX_EDS) {
        c->EdAllocMask &= ~(1ULL << ep->EdSlot);
        ep->EdSlot = OHCI_MAX_EDS;
    }
    if (ep->IsoBuf) {
        /* Without the DMA enabler the common buffer is gone already. */
        if (c->DmaVa) InsertTailList(&c->FreeIsoBufs, &ep->IsoBuf->Link);
        else ExFreePoolWithTag(ep->IsoBuf, OHCI_POOL_TAG);
        ep->IsoBuf = NULL;
    }
    if (ep->UsbDev && ep->UsbDev->DefaultEp == ep) {
        ep->UsbDev->DefaultEp = NULL;
    }
    KeReleaseSpinLock(&c->Lock, oldIrql);
}

static NTSTATUS OhciCreateEndpointCommon(
    UCXCONTROLLER ucxCtrl,
    UCXUSBDEVICE usbDev,
    PUCXENDPOINT_INIT epInit,
    UCHAR epAddr,
    UCHAR transferType,
    UCHAR intervalMs,
    USHORT maxPacket,
    BOOLEAN isDefault)
{
    OHCI_CONTROLLER *c = OhciCtrlRef(ucxCtrl)->Ctrl;
    ULONG slot = OHCI_MAX_EDS;
    KIRQL oldIrql;
    KeAcquireSpinLock(&c->Lock, &oldIrql);
    for (ULONG i = 0; i < OHCI_MAX_EDS; ++i) {
        if ((c->EdAllocMask & (1ULL << i)) == 0ULL) {
            c->EdAllocMask |= (1ULL << i);
            slot = i;
            break;
        }
    }
    KeReleaseSpinLock(&c->Lock, oldIrql);
    if (slot >= OHCI_MAX_EDS) return STATUS_INSUFFICIENT_RESOURCES;

    /*
     * An isochronous endpoint we cannot serve is still accepted, see
     * OhciEndpointAdd. Its URBs complete with STATUS_NOT_SUPPORTED.
     */
    OHCI_ISO_BUF *isoBuf = NULL;
    if (transferType == USB_ENDPOINT_TYPE_ISOCHRONOUS) {
        const ULONG slotBytes = OhciIsoSlotBytes(maxPacket);
        if (slotBytes && maxPacket && OhciIsoFrameStep(intervalMs) && !OhciUsbDev(usbDev)->LowSpeed) {
            isoBuf = OhciGetIsoBuf(c, OHCI_ISO_TDS * slotBytes);
        }
        OhciLog("SUNXI_OHCI: ep 0x%02x isochronous, max packet %u, interval %u: %s\n", epAddr, maxPacket, intervalMs,
                isoBuf ? "ok" : "not scheduled");
    }

    if (isDefault) {
        UCX_DEFAULT_ENDPOINT_EVENT_CALLBACKS cb;
        UCX_DEFAULT_ENDPOINT_EVENT_CALLBACKS_INIT(&cb,
            OhciEpPurge, OhciEpStart, OhciEpAbort, OhciEpOkToCancel, OhciDefaultEpUpdate);
        UcxDefaultEndpointInitSetEventCallbacks(epInit, &cb);
    } else {
        UCX_ENDPOINT_EVENT_CALLBACKS cb;
        UCX_ENDPOINT_EVENT_CALLBACKS_INIT(&cb,
            OhciEpPurge, OhciEpStart, OhciEpAbort, OhciEpReset, OhciEpOkToCancel,
            NULL, NULL, NULL);
        UcxEndpointInitSetEventCallbacks(epInit, &cb);
    }

    WDF_OBJECT_ATTRIBUTES attr;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, OHCI_EP_CTX);
    attr.EvtCleanupCallback = OhciEpCleanup;
    UCXENDPOINT ep = NULL;
    NTSTATUS status = UcxEndpointCreate(usbDev, &epInit, &attr, &ep);
    if (!NT_SUCCESS(status)) {
        KeAcquireSpinLock(&c->Lock, &oldIrql);
        c->EdAllocMask &= ~(1ULL << slot);
        if (isoBuf) InsertTailList(&c->FreeIsoBufs, &isoBuf->Link);
        KeReleaseSpinLock(&c->Lock, oldIrql);
        return status;
    }

    OHCI_EP_CTX *ectx = OhciEp(ep);
    RtlZeroMemory(ectx, sizeof(*ectx));
    ectx->Ctrl = c;
    ectx->UsbDev = OhciUsbDev(usbDev);
    ectx->UcxEp = ep;
    ectx->EpAddr = epAddr;
    ectx->TransferType = transferType;
    ectx->IntervalMs = intervalMs ? intervalMs : 1u;
    ectx->MaxPacket = maxPacket ? maxPacket : 8u;
    ectx->EdSlot = slot;
    if (isoBuf) {
        ectx->Isoch = TRUE;
        ectx->IsoStep = OhciIsoFrameStep(intervalMs);
        ectx->IsoBuf = isoBuf;
        ectx->IsoData = isoBuf->Va + OHCI_ISO_DATA_OFF;
    }
    if (isDefault && ectx->UsbDev) {
        ectx->UsbDev->DefaultEp = ectx;
    }

    WDF_IO_QUEUE_CONFIG qcfg;
    /* An isochronous endpoint takes its requests itself, see OhciIsoReady. */
    WDF_IO_QUEUE_CONFIG_INIT(&qcfg, isoBuf ? WdfIoQueueDispatchManual : WdfIoQueueDispatchSequential);
    if (!isoBuf) qcfg.EvtIoInternalDeviceControl = OhciEndpointIo;
    WDF_OBJECT_ATTRIBUTES qattr;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&qattr, OHCI_QUEUE_CTX);
    qattr.ParentObject = ep;
    status = WdfIoQueueCreate(c->Device, &qcfg, &qattr, &ectx->Queue);
    if (!NT_SUCCESS(status)) return status;
    OhciQueueCtx(ectx->Queue)->Ep = ectx;
    if (isoBuf) {
        status = WdfIoQueueReadyNotify(ectx->Queue, OhciIsoReady, ectx);
        if (!NT_SUCCESS(status)) return status;
    }

    UcxEndpointSetWdfIoQueue(ep, ectx->Queue);

    if (isDefault) {
        KeAcquireSpinLock(&c->Lock, &oldIrql);
        OhciLinkEdLocked(c, ectx);
        ectx->Enabled = TRUE;
        KeReleaseSpinLock(&c->Lock, oldIrql);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS OhciDefaultEndpointAdd(
    _In_ UCXCONTROLLER UcxController,
    _In_ UCXUSBDEVICE UcxUsbDevice,
    _In_ ULONG MaxPacketSize,
    _In_ PUCXENDPOINT_INIT EndpointInit)
{
    return OhciCreateEndpointCommon(
        UcxController, UcxUsbDevice, EndpointInit,
        0u, USB_ENDPOINT_TYPE_CONTROL, 0u, (USHORT)MaxPacketSize, TRUE);
}

static NTSTATUS OhciEndpointAdd(
    _In_ UCXCONTROLLER UcxController,
    _In_ UCXUSBDEVICE UcxUsbDevice,
    _In_ PUSB_ENDPOINT_DESCRIPTOR EpDesc,
    _In_ ULONG EpDescBufLen,
    _In_opt_ PUSB_SUPERSPEED_ENDPOINT_COMPANION_DESCRIPTOR CompDesc,
    _In_ PUCXENDPOINT_INIT EndpointInit)
{
    UNREFERENCED_PARAMETER(EpDescBufLen);
    UNREFERENCED_PARAMETER(CompDesc);
    UCHAR xferType = EpDesc ? (EpDesc->bmAttributes & USB_ENDPOINT_TYPE_MASK) : USB_ENDPOINT_TYPE_BULK;
    /*
     * An isochronous endpoint must be accepted even if it cannot be served
     * (OhciCreateEndpointCommon decides that): SELECT_CONFIGURATION adds every
     * endpoint of alternate setting 0 (Bluetooth SCO, audio) and one failure
     * fails the whole configuration.
     */
    return OhciCreateEndpointCommon(
        UcxController, UcxUsbDevice, EndpointInit,
        EpDesc ? EpDesc->bEndpointAddress : 0u,
        xferType,
        EpDesc ? EpDesc->bInterval : 1u,
        EpDesc ? (EpDesc->wMaxPacketSize & 0x7FFu) : 8u,
        FALSE);
}

NTSTATUS OhciUsbDeviceAdd(
    _In_ UCXCONTROLLER UcxController,
    _In_ PUCXUSBDEVICE_INFO UsbDeviceInfo,
    _In_ PUCXUSBDEVICE_INIT UsbDeviceInit)
{
    OHCI_CONTROLLER *c = OhciCtrlRef(UcxController)->Ctrl;
    UCX_USBDEVICE_EVENT_CALLBACKS cb;
    UCX_USBDEVICE_EVENT_CALLBACKS_INIT(&cb,
        OhciDevEndpointsConfigure, OhciDevEnable, OhciDevDisable,
        OhciDevReset, OhciDevAddress, OhciDevUpdate, OhciDevHubInfo,
        OhciDefaultEndpointAdd, OhciEndpointAdd);
    UcxUsbDeviceInitSetEventCallbacks(UsbDeviceInit, &cb);

    WDF_OBJECT_ATTRIBUTES attr;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, OHCI_USBDEV_CTX);
    UCXUSBDEVICE usbDev = NULL;
    NTSTATUS status = UcxUsbDeviceCreate(UcxController, &UsbDeviceInit, &attr, &usbDev);
    if (!NT_SUCCESS(status)) return status;

    OHCI_USBDEV_CTX *dctx = OhciUsbDev(usbDev);
    RtlZeroMemory(dctx, sizeof(*dctx));
    dctx->Ctrl = c;
    dctx->Address = 0u;
    dctx->LowSpeed = (UsbDeviceInfo && UsbDeviceInfo->DeviceSpeed == UsbLowSpeed) ? TRUE : FALSE;
    return STATUS_SUCCESS;
}

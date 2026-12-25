/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * sunxi_ehci: UCX USB device and endpoint callbacks and DMA buffer pool.
 */
#include "ehci_internal.h"

/* --- USB device and endpoint callbacks --- */
static EVT_UCX_USBDEVICE_ENDPOINTS_CONFIGURE EhciDevEndpointsConfigure;
static EVT_UCX_USBDEVICE_ENABLE EhciDevEnable;
static EVT_UCX_USBDEVICE_DISABLE EhciDevDisable;
static EVT_UCX_USBDEVICE_RESET EhciDevReset;
static EVT_UCX_USBDEVICE_ADDRESS EhciDevAddress;
static EVT_UCX_USBDEVICE_UPDATE EhciDevUpdate;
static EVT_UCX_USBDEVICE_HUB_INFO EhciDevHubInfo;
static EVT_UCX_USBDEVICE_DEFAULT_ENDPOINT_ADD EhciDefaultEndpointAdd;
static EVT_UCX_USBDEVICE_ENDPOINT_ADD EhciEndpointAdd;
static EVT_UCX_ENDPOINT_PURGE EhciEpPurge;
static EVT_UCX_ENDPOINT_START EhciEpStart;
static EVT_UCX_ENDPOINT_ABORT EhciEpAbort;
static EVT_UCX_ENDPOINT_RESET EhciEpReset;
static EVT_UCX_ENDPOINT_OK_TO_CANCEL_TRANSFERS EhciEpOkToCancel;
static EVT_UCX_DEFAULT_ENDPOINT_UPDATE EhciDefaultEpUpdate;
static EVT_WDF_OBJECT_CONTEXT_CLEANUP EhciEpCleanup;

static VOID EhciDevEndpointsConfigure(_In_ UCXCONTROLLER C, _In_ WDFREQUEST Req)
{
    EHCI_CONTROLLER *c = EhciCtrlRef(C)->Ctrl;
    WDF_REQUEST_PARAMETERS p;
    WDF_REQUEST_PARAMETERS_INIT(&p);
    WdfRequestGetParameters(Req, &p);
    PENDPOINTS_CONFIGURE cfg = (PENDPOINTS_CONFIGURE)p.Parameters.Others.Arg1;
    EhciLog("SUNXI_EHCI: endpoints configure: enable %u disable %u\n",
            cfg ? cfg->EndpointsToEnableCount : 0u, cfg ? cfg->EndpointsToDisableCount : 0u);
    if (cfg) {
        for (ULONG i = 0; i < cfg->EndpointsToDisableCount; ++i) {
            EHCI_EP_CTX *ep = EhciEp(cfg->EndpointsToDisable[i]);
            EhciCancelActive(ep);
            KIRQL irql;
            KeAcquireSpinLock(&c->Lock, &irql);
            EhciUnlinkLocked(c, ep);
            KeReleaseSpinLock(&c->Lock, irql);
        }
        for (ULONG i = 0; i < cfg->EndpointsToEnableCount; ++i) {
            EHCI_EP_CTX *ep = EhciEp(cfg->EndpointsToEnable[i]);
            KIRQL irql;
            KeAcquireSpinLock(&c->Lock, &irql);
            EhciIdleOverlayLocked(ep, TRUE);   /* new configuration: DATA0 */
            EhciLinkLocked(c, ep);
            KeReleaseSpinLock(&c->Lock, irql);
        }
    }
    WdfRequestComplete(Req, STATUS_SUCCESS);
}

static VOID EhciDevEnable(_In_ UCXCONTROLLER C, _In_ WDFREQUEST Req)
{
    UNREFERENCED_PARAMETER(C);
    WdfRequestComplete(Req, STATUS_SUCCESS);
}

static VOID EhciDevForgetAddress(EHCI_CONTROLLER *c, UCXUSBDEVICE dev)
{
    EHCI_USBDEV_CTX *d = EhciUsbDev(dev);
    KIRQL irql;
    KeAcquireSpinLock(&c->Lock, &irql);
    if (d->Address) {
        EhciFreeUsbAddrLocked(c, d->Address);
        d->Address = 0u;
    }
    if (d->DefaultEp && d->DefaultEp->Qh) EhciUpdateQhLocked(d->DefaultEp);
    KeReleaseSpinLock(&c->Lock, irql);
}

static VOID EhciDevDisable(_In_ UCXCONTROLLER C, _In_ WDFREQUEST Req)
{
    EHCI_CONTROLLER *c = EhciCtrlRef(C)->Ctrl;
    WDF_REQUEST_PARAMETERS p;
    WDF_REQUEST_PARAMETERS_INIT(&p);
    WdfRequestGetParameters(Req, &p);
    PUSBDEVICE_DISABLE dis = (PUSBDEVICE_DISABLE)p.Parameters.Others.Arg1;
    if (dis && dis->UsbDevice) EhciDevForgetAddress(c, dis->UsbDevice);
    WdfRequestComplete(Req, STATUS_SUCCESS);
}

static VOID EhciDevReset(_In_ UCXCONTROLLER C, _In_ WDFREQUEST Req)
{
    EHCI_CONTROLLER *c = EhciCtrlRef(C)->Ctrl;
    WDF_REQUEST_PARAMETERS p;
    WDF_REQUEST_PARAMETERS_INIT(&p);
    WdfRequestGetParameters(Req, &p);
    PUSBDEVICE_RESET rst = (PUSBDEVICE_RESET)p.Parameters.Others.Arg1;
    if (rst && rst->UsbDevice) EhciDevForgetAddress(c, rst->UsbDevice);
    WdfRequestComplete(Req, STATUS_SUCCESS);
}

static VOID EhciDevAddress(_In_ UCXCONTROLLER C, _In_ WDFREQUEST Req)
{
    EHCI_CONTROLLER *c = EhciCtrlRef(C)->Ctrl;
    WDF_REQUEST_PARAMETERS p;
    WDF_REQUEST_PARAMETERS_INIT(&p);
    WdfRequestGetParameters(Req, &p);
    PUSBDEVICE_ADDRESS a = (PUSBDEVICE_ADDRESS)p.Parameters.Others.Arg1;
    if (!a || !a->UsbDevice || !c->Running) {
        WdfRequestComplete(Req, STATUS_INVALID_DEVICE_STATE);
        return;
    }
    EHCI_USBDEV_CTX *d = EhciUsbDev(a->UsbDevice);
    if (!d->DefaultEp) {
        WdfRequestComplete(Req, STATUS_INVALID_DEVICE_STATE);
        return;
    }

    KIRQL irql;
    KeAcquireSpinLock(&c->Lock, &irql);
    UCHAR addr = d->Address ? d->Address : EhciAllocUsbAddrLocked(c);
    NTSTATUS st = STATUS_INSUFFICIENT_RESOURCES;
    if (addr) {
        UCHAR setup[8] = { 0x00u, 0x05u, addr, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u };
        st = EhciSubmitLocked(c, d->DefaultEp, Req, TRUE, setup, FALSE, NULL, NULL, 0u, TRUE, addr);
        if (st != STATUS_PENDING && d->Address != addr) EhciFreeUsbAddrLocked(c, addr);
    }
    KeReleaseSpinLock(&c->Lock, irql);
    if (st != STATUS_PENDING) WdfRequestComplete(Req, st);
}

static VOID EhciDevUpdate(_In_ UCXCONTROLLER C, _In_ WDFREQUEST Req)
{
    UNREFERENCED_PARAMETER(C);
    WdfRequestComplete(Req, STATUS_SUCCESS);
}

static VOID EhciDevHubInfo(_In_ UCXCONTROLLER C, _In_ WDFREQUEST Req)
{
    UNREFERENCED_PARAMETER(C);
    WdfRequestComplete(Req, STATUS_SUCCESS);
}

static VOID EhciEpPurgeDone(_In_ WDFQUEUE Queue, _In_ WDFCONTEXT Context)
{
    UNREFERENCED_PARAMETER(Queue);
    UcxEndpointPurgeComplete((UCXENDPOINT)Context);
}

/*
 * UCX may call EvtEndpointPurge at DISPATCH_LEVEL: UsbHub3 sends its next
 * request from the completion routine of one we complete in EhciDpc. So the
 * purge must not wait (WdfIoQueuePurgeSynchronously there is bugcheck 0xB8);
 * report completion from the queue's purge callback.
 */
static VOID EhciEpPurge(_In_ UCXCONTROLLER C, _In_ UCXENDPOINT Ep)
{
    UNREFERENCED_PARAMETER(C);
    EHCI_EP_CTX *ep = EhciEp(Ep);
    EhciCancelActive(ep);
    if (ep->Queue) WdfIoQueuePurge(ep->Queue, EhciEpPurgeDone, (WDFCONTEXT)Ep);
    else UcxEndpointPurgeComplete(Ep);
}

static VOID EhciEpStart(_In_ UCXCONTROLLER C, _In_ UCXENDPOINT Ep)
{
    UNREFERENCED_PARAMETER(C);
    EHCI_EP_CTX *ep = EhciEp(Ep);
    if (ep->Queue) WdfIoQueueStart(ep->Queue);
}

static VOID EhciEpAbort(_In_ UCXCONTROLLER C, _In_ UCXENDPOINT Ep)
{
    UNREFERENCED_PARAMETER(C);
    EhciCancelActive(EhciEp(Ep));
    EhciBulkRestart(EhciEp(Ep), FALSE);
    UcxEndpointAbortComplete(Ep);
}

/* After CLEAR_FEATURE(ENDPOINT_HALT): clear the halt and restart at DATA0. */
static VOID EhciEpReset(_In_ UCXCONTROLLER C, _In_ UCXENDPOINT Ep, _In_ WDFREQUEST Req)
{
    EHCI_CONTROLLER *c = EhciCtrlRef(C)->Ctrl;
    EHCI_EP_CTX *ep = EhciEp(Ep);
    KIRQL irql;
    KeAcquireSpinLock(&c->Lock, &irql);
    if (!ep->Queued && ep->Qh && !ep->Xfer.Active) EhciIdleOverlayLocked(ep, TRUE);
    KeReleaseSpinLock(&c->Lock, irql);
    WdfRequestComplete(Req, STATUS_SUCCESS);
}

static VOID EhciEpOkToCancel(_In_ UCXENDPOINT Ep)
{
    UNREFERENCED_PARAMETER(Ep);
}

static VOID EhciDefaultEpUpdate(_In_ UCXCONTROLLER C, _In_ WDFREQUEST Req)
{
    EHCI_CONTROLLER *c = EhciCtrlRef(C)->Ctrl;
    WDF_REQUEST_PARAMETERS p;
    WDF_REQUEST_PARAMETERS_INIT(&p);
    WdfRequestGetParameters(Req, &p);
    PDEFAULT_ENDPOINT_UPDATE upd = (PDEFAULT_ENDPOINT_UPDATE)p.Parameters.Others.Arg1;
    if (upd && upd->DefaultEndpoint && upd->MaxPacketSize > 0u) {
        EHCI_EP_CTX *ep = EhciEp(upd->DefaultEndpoint);
        KIRQL irql;
        KeAcquireSpinLock(&c->Lock, &irql);
        ep->MaxPacket = (USHORT)upd->MaxPacketSize;
        if (ep->Qh) EhciUpdateQhLocked(ep);
        KeReleaseSpinLock(&c->Lock, irql);
    }
    WdfRequestComplete(Req, STATUS_SUCCESS);
}

static VOID EhciEpCleanup(_In_ WDFOBJECT Object)
{
    EHCI_EP_CTX *ep = EhciEp(Object);
    EHCI_CONTROLLER *c = ep ? ep->Ctrl : NULL;
    if (!c) return;
    EhciCancelActive(ep);
    KIRQL irql;
    KeAcquireSpinLock(&c->Lock, &irql);
    EhciUnlinkLocked(c, ep);
    if (ep->InList) {
        RemoveEntryList(&ep->Link);
        ep->InList = FALSE;
    }
    if (ep->Buf) {
        InsertTailList(&c->FreeBufs, &ep->Buf->Link);
        ep->Buf = NULL;
        ep->Qh = NULL;
    }
    if (ep->UsbDev && ep->UsbDev->DefaultEp == ep) ep->UsbDev->DefaultEp = NULL;
    KeReleaseSpinLock(&c->Lock, irql);
}

/* PASSIVE_LEVEL. A free block with a large enough bounce, or a new one. */
static EHCI_EPBUF *EhciGetEpBuf(EHCI_CONTROLLER *c, ULONG bounceBytes)
{
    KIRQL irql;
    KeAcquireSpinLock(&c->Lock, &irql);
    for (PLIST_ENTRY e = c->FreeBufs.Flink; e != &c->FreeBufs; e = e->Flink) {
        EHCI_EPBUF *b = CONTAINING_RECORD(e, EHCI_EPBUF, Link);
        if (b->BounceBytes >= bounceBytes) {
            RemoveEntryList(e);
            KeReleaseSpinLock(&c->Lock, irql);
            return b;
        }
    }
    KeReleaseSpinLock(&c->Lock, irql);

    EHCI_EPBUF *b = (EHCI_EPBUF *)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*b), EHCI_POOL_TAG);
    if (!b) return NULL;
    NTSTATUS st = WdfCommonBufferCreate(c->DmaEnabler, EHCI_EP_BOUNCE_OFF + bounceBytes, WDF_NO_OBJECT_ATTRIBUTES, &b->Buf);
    if (!NT_SUCCESS(st)) {
        EhciLog("SUNXI_EHCI: WdfCommonBufferCreate(%u) 0x%08x\n", EHCI_EP_BOUNCE_OFF + bounceBytes, st);
        ExFreePoolWithTag(b, EHCI_POOL_TAG);
        return NULL;
    }
    PHYSICAL_ADDRESS pa = WdfCommonBufferGetAlignedLogicalAddress(b->Buf);
    if ((pa.LowPart & 0xFFFu) || pa.HighPart) {
        EhciLog("SUNXI_EHCI: endpoint buffer at 0x%llx is not a page below 4 GiB\n", pa.QuadPart);
        WdfObjectDelete(b->Buf);
        ExFreePoolWithTag(b, EHCI_POOL_TAG);
        return NULL;
    }
    b->Va = (PUCHAR)WdfCommonBufferGetAlignedVirtualAddress(b->Buf);
    b->Pa = pa.LowPart;
    b->BounceBytes = bounceBytes;
    return b;
}

static NTSTATUS EhciCreateEndpoint(
    UCXCONTROLLER ucxCtrl, UCXUSBDEVICE usbDev, PUCXENDPOINT_INIT epInit, UCHAR epAddr, UCHAR type,
    UCHAR interval, USHORT maxPacket, UCHAR mult, const EHCI_ISO_DESC *iso, BOOLEAN isDefault)
{
    EHCI_CONTROLLER *c = EhciCtrlRef(ucxCtrl)->Ctrl;
    ULONG bounce = type == USB_ENDPOINT_TYPE_BULK ? EHCI_BOUNCE_BULK :
                   type == USB_ENDPOINT_TYPE_INTERRUPT || type == USB_ENDPOINT_TYPE_ISOCHRONOUS ? EHCI_BOUNCE_INTERRUPT :
                   EHCI_BOUNCE_CONTROL;
    BOOLEAN isIn = (epAddr & 0x80u) != 0u;
    BOOLEAN queued = type == USB_ENDPOINT_TYPE_BULK && c->BulkQueue;
    ULONG slotBytes = isIn ? EHCI_SLOT_IN : EHCI_SLOT_OUT;
    ULONG slots = isIn ? EHCI_RING_IN : EHCI_RING_OUT;
    EHCI_EPBUF *buf = NULL;
    if (iso) {
        buf = EhciGetEpBuf(c, EHCI_EP_ISO_DATA_OFF - EHCI_EP_BOUNCE_OFF + EHCI_ISO_FRAMES * EhciIsoSlotBytes(iso));
        if (!buf) {
            /* As without isochronous support, see EhciEndpointAdd. */
            iso = NULL;
            EhciLog("SUNXI_EHCI: ep 0x%02x: no isochronous buffer, not scheduled\n", epAddr);
        }
    }
    if (queued) buf = EhciGetEpBuf(c, slots * slotBytes);
    if (!buf) {
        queued = FALSE;
        buf = EhciGetEpBuf(c, bounce);
    }
    if (!buf) {
        EhciLog("SUNXI_EHCI: ep 0x%02x type %u: no endpoint buffer (%u bytes)\n", epAddr, type, bounce);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    if (isDefault) {
        UCX_DEFAULT_ENDPOINT_EVENT_CALLBACKS cb;
        UCX_DEFAULT_ENDPOINT_EVENT_CALLBACKS_INIT(&cb, EhciEpPurge, EhciEpStart, EhciEpAbort, EhciEpOkToCancel,
                                                  EhciDefaultEpUpdate);
        UcxDefaultEndpointInitSetEventCallbacks(epInit, &cb);
    } else {
        UCX_ENDPOINT_EVENT_CALLBACKS cb;
        UCX_ENDPOINT_EVENT_CALLBACKS_INIT(&cb, EhciEpPurge, EhciEpStart, EhciEpAbort, EhciEpReset,
                                          EhciEpOkToCancel, NULL, NULL, NULL);
        UcxEndpointInitSetEventCallbacks(epInit, &cb);
    }

    WDF_OBJECT_ATTRIBUTES attr;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, EHCI_EP_CTX);
    attr.EvtCleanupCallback = EhciEpCleanup;
    UCXENDPOINT ucxEp = NULL;
    NTSTATUS status = UcxEndpointCreate(usbDev, &epInit, &attr, &ucxEp);
    if (!NT_SUCCESS(status)) {
        EhciLog("SUNXI_EHCI: ep 0x%02x type %u: UcxEndpointCreate 0x%08x\n", epAddr, type, status);
        KIRQL irql;
        KeAcquireSpinLock(&c->Lock, &irql);
        InsertTailList(&c->FreeBufs, &buf->Link);
        KeReleaseSpinLock(&c->Lock, irql);
        return status;
    }

    EHCI_EP_CTX *ep = EhciEp(ucxEp);
    RtlZeroMemory(ep, sizeof(*ep));
    ep->Ctrl = c;
    ep->UsbDev = EhciUsbDev(usbDev);
    ep->UcxEp = ucxEp;
    ep->EpAddr = epAddr;
    ep->TransferType = type;
    ep->Interval = interval ? interval : 1u;
    ep->Mult = mult;
    ep->MaxPacket = maxPacket ? maxPacket : 8u;
    ep->Buf = buf;
    RtlZeroMemory(buf->Va, EHCI_EP_BOUNCE_OFF);
    ep->Qh = (EHCI_QH *)(buf->Va + EHCI_EP_QH_OFF);
    ep->QhPa = buf->Pa + EHCI_EP_QH_OFF;
    for (ULONG i = 0; i < EHCI_TDS; ++i) {
        ep->Td[i] = (EHCI_QTD *)(buf->Va + EHCI_EP_TD_OFF + i * sizeof(EHCI_QTD));
        ep->TdPa[i] = buf->Pa + EHCI_EP_TD_OFF + i * (ULONG)sizeof(EHCI_QTD);
    }
    ep->Qh->Current = 0u;
    ep->Qh->Horizontal = EHCI_LINK_T;
    ep->Queued = queued;
    if (queued) {
        ep->SlotBytes = slotBytes;
        EhciRingSetup(&ep->Ring, ep->Qh, (EHCI_QTD *)(buf->Va + EHCI_EP_RING_OFF), buf->Pa + EHCI_EP_RING_OFF, slots,
                      buf->Pa + EHCI_EP_BOUNCE_OFF, slotBytes, isIn ? EHCI_TD_PID_IN : EHCI_TD_PID_OUT);
    }
    if (iso) {
        ep->Isoch = TRUE;
        ep->IsoDesc = *iso;
        ep->IsoData = buf->Va + EHCI_EP_ISO_DATA_OFF;
    }

    KIRQL irql;
    KeAcquireSpinLock(&c->Lock, &irql);
    EhciUpdateQhLocked(ep);
    EhciIdleOverlayLocked(ep, TRUE);
    InsertTailList(&c->Endpoints, &ep->Link);
    ep->InList = TRUE;
    if (isDefault) ep->UsbDev->DefaultEp = ep;
    KeReleaseSpinLock(&c->Lock, irql);

    WDF_IO_QUEUE_CONFIG qcfg;
    /* A queued or isochronous endpoint takes its requests itself, in EhciPumpLocked or EhciIsoPumpLocked. */
    BOOLEAN manual = queued || iso;
    WDF_IO_QUEUE_CONFIG_INIT(&qcfg, manual ? WdfIoQueueDispatchManual : WdfIoQueueDispatchSequential);
    if (!manual) qcfg.EvtIoInternalDeviceControl = EhciEndpointIo;
    WDF_OBJECT_ATTRIBUTES qattr;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&qattr, EHCI_QUEUE_CTX);
    qattr.ParentObject = ucxEp;
    status = WdfIoQueueCreate(c->Device, &qcfg, &qattr, &ep->Queue);
    if (!NT_SUCCESS(status)) {
        EhciLog("SUNXI_EHCI: ep 0x%02x type %u: WdfIoQueueCreate 0x%08x\n", epAddr, type, status);
        return status;
    }
    EhciQueueCtx(ep->Queue)->Ep = ep;
    if (manual) {
        status = WdfIoQueueReadyNotify(ep->Queue, EhciBulkReady, ep);
        if (!NT_SUCCESS(status)) {
            EhciLog("SUNXI_EHCI: ep 0x%02x: WdfIoQueueReadyNotify 0x%08x\n", epAddr, status);
            return status;
        }
    }
    UcxEndpointSetWdfIoQueue(ucxEp, ep->Queue);

    if (isDefault) {
        KeAcquireSpinLock(&c->Lock, &irql);
        EhciLinkLocked(c, ep);
        KeReleaseSpinLock(&c->Lock, irql);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS EhciDefaultEndpointAdd(
    _In_ UCXCONTROLLER UcxController, _In_ UCXUSBDEVICE UcxUsbDevice, _In_ ULONG MaxPacketSize,
    _In_ PUCXENDPOINT_INIT EndpointInit)
{
    return EhciCreateEndpoint(UcxController, UcxUsbDevice, EndpointInit, 0u, USB_ENDPOINT_TYPE_CONTROL, 0u,
                              (USHORT)MaxPacketSize, 1u, NULL, TRUE);
}

static NTSTATUS EhciEndpointAdd(
    _In_ UCXCONTROLLER UcxController, _In_ UCXUSBDEVICE UcxUsbDevice, _In_ PUSB_ENDPOINT_DESCRIPTOR EpDesc,
    _In_ ULONG EpDescBufLen, _In_opt_ PUSB_SUPERSPEED_ENDPOINT_COMPANION_DESCRIPTOR CompDesc,
    _In_ PUCXENDPOINT_INIT EndpointInit)
{
    UNREFERENCED_PARAMETER(EpDescBufLen);
    UNREFERENCED_PARAMETER(CompDesc);
    if (!EpDesc) return STATUS_INVALID_PARAMETER;
    UCHAR type = EpDesc->bmAttributes & USB_ENDPOINT_TYPE_MASK;
    USHORT maxPacket = EpDesc->wMaxPacketSize & 0x7FFu;
    UCHAR mult = (UCHAR)(((EpDesc->wMaxPacketSize >> 11) & 3u) + 1u);
    EHCI_ISO_DESC iso;
    BOOLEAN isoch = FALSE;
    /*
     * An isochronous endpoint we cannot serve must still be accepted:
     * SELECT_CONFIGURATION adds every endpoint of alternate setting 0, and one
     * failure fails the whole configuration. Such an endpoint is never
     * scheduled; its transfers complete with STATUS_NOT_SUPPORTED. That goes
     * for those without bandwidth (max packet 0, as in alternate setting 0 of
     * Bluetooth voice), with a period the ring is too short for, and full-speed
     * IN endpoints with more than 752 bytes, see EhciSplitFits.
     */
    if (type == USB_ENDPOINT_TYPE_ISOCHRONOUS) {
        const EHCI_USBDEV_CTX *dev = EhciUsbDev(UcxUsbDevice);
        RtlZeroMemory(&iso, sizeof(iso));
        iso.Endpoint = EpDesc->bEndpointAddress & 0x0Fu;
        iso.In = (EpDesc->bEndpointAddress & 0x80u) != 0u;
        iso.MaxPacket = maxPacket;
        iso.Mult = mult;
        iso.Interval = EpDesc->bInterval;
        iso.Split = dev->Speed == EHCI_QH_EPS_FULL && dev->TtHub;
        isoch = (dev->Speed == EHCI_QH_EPS_HIGH || iso.Split) && EhciIsoSlotBytes(&iso) != 0u;
        EhciLog("SUNXI_EHCI: ep 0x%02x isochronous, max packet 0x%x, interval %u: %s\n", EpDesc->bEndpointAddress,
                EpDesc->wMaxPacketSize, EpDesc->bInterval, isoch ? "ok" : "not scheduled");
    }
    return EhciCreateEndpoint(UcxController, UcxUsbDevice, EndpointInit, EpDesc->bEndpointAddress, type,
                              EpDesc->bInterval, maxPacket, mult, isoch ? &iso : NULL, FALSE);
}

NTSTATUS EhciUsbDeviceAdd(
    _In_ UCXCONTROLLER UcxController, _In_ PUCXUSBDEVICE_INFO Info, _In_ PUCXUSBDEVICE_INIT UsbDeviceInit)
{
    EHCI_CONTROLLER *c = EhciCtrlRef(UcxController)->Ctrl;
    UCX_USBDEVICE_EVENT_CALLBACKS cb;
    UCX_USBDEVICE_EVENT_CALLBACKS_INIT(&cb, EhciDevEndpointsConfigure, EhciDevEnable, EhciDevDisable,
                                       EhciDevReset, EhciDevAddress, EhciDevUpdate, EhciDevHubInfo,
                                       EhciDefaultEndpointAdd, EhciEndpointAdd);
    UcxUsbDeviceInitSetEventCallbacks(UsbDeviceInit, &cb);

    WDF_OBJECT_ATTRIBUTES attr;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, EHCI_USBDEV_CTX);
    UCXUSBDEVICE dev = NULL;
    NTSTATUS status = UcxUsbDeviceCreate(UcxController, &UsbDeviceInit, &attr, &dev);
    if (!NT_SUCCESS(status)) return status;

    EHCI_USBDEV_CTX *d = EhciUsbDev(dev);
    RtlZeroMemory(d, sizeof(*d));
    d->Ctrl = c;
    d->Speed = EHCI_QH_EPS_HIGH;
    if (Info) {
        if (Info->DeviceSpeed == UsbFullSpeed) d->Speed = EHCI_QH_EPS_FULL;
        else if (Info->DeviceSpeed == UsbLowSpeed) d->Speed = EHCI_QH_EPS_LOW;
        if (d->Speed != EHCI_QH_EPS_HIGH && Info->TtHub) {
            /* Port on the TT hub: PortPath[TTHubDepth] (the hub sits at depth TTHubDepth). */
            d->TtHub = EhciUsbDev(Info->TtHub);
            if (Info->PortPath.TTHubDepth < Info->PortPath.PortPathDepth &&
                Info->PortPath.TTHubDepth < MAX_USB_DEVICE_DEPTH) {
                d->TtPort = (UCHAR)Info->PortPath.PortPath[Info->PortPath.TTHubDepth];
            }
        }
        EhciLog("SUNXI_EHCI: device add speed %d tt depth %lu port %u\n", (int)Info->DeviceSpeed,
                Info->PortPath.TTHubDepth, d->TtPort);
    }
    return STATUS_SUCCESS;
}

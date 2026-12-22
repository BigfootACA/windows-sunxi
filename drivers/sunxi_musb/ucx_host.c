/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * UCX 1.4 USB 2.0 High-Speed Host Controller personality for sunxi_musb.sys.
 *
 * Implements a 1-port USB 2.0 Root Hub, device addressing (SET_ADDRESS),
 * dynamic endpoint configuration, and Control/Bulk/Interrupt URB transfers
 * over Mentor MUSB Host mode.
 */
#include <ntddk.h>
#include <wdf.h>
#include <usb.h>
#include <usbioctl.h>
#pragma warning(push)
#pragma warning(disable: 4201)
#include <ucxclass.h>
#pragma warning(pop)
#include "../../lib/sunxi_common/sunxi_common.h"
#include "musb_drv.h"

#define MUSB_HOST_MAX_ADDR 127u

typedef struct _MUSB_UCX_CTX {
    WDFDEVICE             Device;
    UCXCONTROLLER         Controller;
    UCXROOTHUB            RootHub;
    WDFINTERRUPT          Interrupt;
    KMUTEX                HwLock;
    WDFSPINLOCK           PortLock;
    SUNXI_MUSB_MMIO       Mmio;
    SUNXI_MUSB_FIFO_ALLOC FifoAlloc;
    WDFREQUEST            PendingRhIntrReq;
    USHORT                PortStatus;
    USHORT                PortChange;
    UCHAR                 AddrBitmap[16];
    volatile LONG         PendingUsbIrq;
    BOOLEAN               Mapped;
} MUSB_UCX_CTX;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(MUSB_UCX_CTX, MusbUcxCtx)

typedef struct _MUSB_UCX_LINK {
    MUSB_UCX_CTX *Ctx;
} MUSB_UCX_LINK;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(MUSB_UCX_LINK, MusbUcxLink)

typedef struct _MUSB_UCX_DEV {
    MUSB_UCX_CTX     *Hc;
    uint8_t           Address;
    SUNXI_MUSB_SPEED  Speed;
    uint16_t          Ep0MaxPacket;
} MUSB_UCX_DEV;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(MUSB_UCX_DEV, MusbUcxDev)

typedef struct _MUSB_UCX_EP {
    MUSB_UCX_CTX *Hc;
    MUSB_UCX_DEV *Dev;
    uint8_t       EpNum;
    uint8_t       LocalEp;
    BOOLEAN       IsIn;
    uint8_t       XferType;
    uint16_t      MaxPacket;
    uint8_t       Interval;
} MUSB_UCX_EP;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(MUSB_UCX_EP, MusbUcxEp)

typedef struct _MUSB_UCX_QCTX {
    MUSB_UCX_EP *Ep;
} MUSB_UCX_QCTX;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(MUSB_UCX_QCTX, MusbUcxQCtx)

static USBD_STATUS MusbXferToUsbd(SUNXI_MUSB_XFER_STATUS s)
{
    switch (s) {
    case SunxiMusbXferOk:         return USBD_STATUS_SUCCESS;
    case SunxiMusbXferStall:      return USBD_STATUS_STALL_PID;
    case SunxiMusbXferNakTimeout: return USBD_STATUS_TIMEOUT;
    case SunxiMusbXferTimeout:    return USBD_STATUS_TIMEOUT;
    default:                      return USBD_STATUS_XACT_ERROR;
    }
}

static uint8_t MusbAllocAddr(MUSB_UCX_CTX *hc)
{
    for (uint8_t a = 1u; a <= MUSB_HOST_MAX_ADDR; ++a) {
        if ((hc->AddrBitmap[a >> 3] & (1u << (a & 7u))) == 0u) {
            hc->AddrBitmap[a >> 3] |= (UCHAR)(1u << (a & 7u));
            return a;
        }
    }
    return 0u;
}

static VOID MusbFreeAddr(MUSB_UCX_CTX *hc, uint8_t a)
{
    if (a >= 1u && a <= MUSB_HOST_MAX_ADDR) {
        hc->AddrBitmap[a >> 3] &= (UCHAR)~(1u << (a & 7u));
    }
}

static PVOID MusbMapTransferBuffer(PVOID va, PMDL mdl)
{
    if (va) return va;
    if (mdl) return MmGetSystemAddressForMdlSafe(mdl, NormalPagePriority | MdlMappingNoExecute);
    return NULL;
}

static VOID MusbCompleteRhIntrLocked(MUSB_UCX_CTX *hc, WDFREQUEST *outReq)
{
    *outReq = NULL;
    if (hc->PortChange != 0u && hc->PendingRhIntrReq != NULL) {
        *outReq = hc->PendingRhIntrReq;
        hc->PendingRhIntrReq = NULL;
    }
}

static VOID MusbFinishRhIntr(WDFREQUEST req)
{
    if (!req) return;
    WDF_REQUEST_PARAMETERS params;
    WDF_REQUEST_PARAMETERS_INIT(&params);
    WdfRequestGetParameters(req, &params);
    PURB urb = (PURB)params.Parameters.Others.Arg1;
    if (urb && urb->UrbBulkOrInterruptTransfer.TransferBufferLength >= 1u) {
        PUCHAR dst = (PUCHAR)MusbMapTransferBuffer(
            urb->UrbBulkOrInterruptTransfer.TransferBuffer,
            urb->UrbBulkOrInterruptTransfer.TransferBufferMDL);
        if (dst) {
            dst[0] = 0x02u; /* Bit 1 = Port 1 status changed */
            urb->UrbBulkOrInterruptTransfer.TransferBufferLength = 1u;
            urb->UrbHeader.Status = USBD_STATUS_SUCCESS;
        }
    }
    WdfRequestComplete(req, STATUS_SUCCESS);
}

/* ---------- UCX Endpoint Transfer Queue ---------- */

static EVT_WDF_IO_QUEUE_IO_INTERNAL_DEVICE_CONTROL UcxEpUrbIoControl;

static VOID UcxEpUrbIoControl(
    _In_ WDFQUEUE Queue,
    _In_ WDFREQUEST Request,
    _In_ size_t OutputBufferLength,
    _In_ size_t InputBufferLength,
    _In_ ULONG IoControlCode)
{
    UNREFERENCED_PARAMETER(OutputBufferLength);
    UNREFERENCED_PARAMETER(InputBufferLength);
    MUSB_UCX_EP *ep = MusbUcxQCtx(Queue)->Ep;
    MUSB_UCX_CTX *hc = ep ? ep->Hc : NULL;
    if (!ep || !ep->Dev || !hc || !hc->Mapped || IoControlCode != IOCTL_INTERNAL_USB_SUBMIT_URB) {
        WdfRequestComplete(Request, STATUS_INVALID_DEVICE_REQUEST);
        return;
    }

    WDF_REQUEST_PARAMETERS params;
    WDF_REQUEST_PARAMETERS_INIT(&params);
    WdfRequestGetParameters(Request, &params);
    PURB urb = (PURB)params.Parameters.Others.Arg1;
    if (!urb) {
        WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return;
    }

    NTSTATUS st = STATUS_SUCCESS;
    KeWaitForSingleObject(&hc->HwLock, Executive, KernelMode, FALSE, NULL);
    SUNXI_MUSB_HW_IO io = MusbMakeIo(&hc->Mmio);

    if (urb->UrbHeader.Function == URB_FUNCTION_CONTROL_TRANSFER ||
        urb->UrbHeader.Function == URB_FUNCTION_CONTROL_TRANSFER_EX) {
        struct _URB_CONTROL_TRANSFER *ct = &urb->UrbControlTransfer;
        PUCHAR buf = (PUCHAR)MusbMapTransferBuffer(ct->TransferBuffer, ct->TransferBufferMDL);
        BOOLEAN isIn = ((ct->TransferFlags & USBD_TRANSFER_DIRECTION_IN) != 0u);
        uint32_t actual = 0u;
        SUNXI_MUSB_XFER_STATUS xs = SunxiMusbHwHostEp0Transfer(
            &io, ep->Dev->Address, ep->Dev->Speed,
            ep->Dev->Ep0MaxPacket ? ep->Dev->Ep0MaxPacket : 64u,
            ct->SetupPacket, buf, ct->TransferBufferLength,
            isIn ? true : false, &actual, 2000u);
        ct->TransferBufferLength = actual;
        urb->UrbHeader.Status = MusbXferToUsbd(xs);
        st = (xs == SunxiMusbXferOk) ? STATUS_SUCCESS : STATUS_UNSUCCESSFUL;
    } else if (urb->UrbHeader.Function == URB_FUNCTION_BULK_OR_INTERRUPT_TRANSFER) {
        struct _URB_BULK_OR_INTERRUPT_TRANSFER *bt = &urb->UrbBulkOrInterruptTransfer;
        PUCHAR buf = (PUCHAR)MusbMapTransferBuffer(bt->TransferBuffer, bt->TransferBufferMDL);
        uint32_t actual = 0u;
        SUNXI_MUSB_XFER_STATUS xs = SunxiMusbHwHostBulkIntrTransfer(
            &io, ep->LocalEp, ep->MaxPacket ? ep->MaxPacket : 512u,
            ep->IsIn ? true : false, buf, bt->TransferBufferLength, &actual, 2000u);
        bt->TransferBufferLength = actual;
        urb->UrbHeader.Status = MusbXferToUsbd(xs);
        st = (xs == SunxiMusbXferOk) ? STATUS_SUCCESS : STATUS_UNSUCCESSFUL;
    } else {
        urb->UrbHeader.Status = USBD_STATUS_NOT_SUPPORTED;
        st = STATUS_NOT_SUPPORTED;
    }

    KeReleaseMutex(&hc->HwLock, FALSE);
    WdfRequestComplete(Request, st);
}

/* ---------- UCX Endpoint & USB Device Callbacks ---------- */

static EVT_UCX_ENDPOINT_PURGE UcxEpPurge;
static EVT_UCX_ENDPOINT_START UcxEpStart;
static EVT_UCX_ENDPOINT_ABORT UcxEpAbort;
static EVT_UCX_ENDPOINT_RESET UcxEpReset;
static EVT_UCX_ENDPOINT_OK_TO_CANCEL_TRANSFERS UcxEpOkCancel;

static VOID UcxEpPurge(_In_ UCXCONTROLLER c, _In_ UCXENDPOINT e) { UNREFERENCED_PARAMETER(c); UcxEndpointPurgeComplete(e); }
static VOID UcxEpStart(_In_ UCXCONTROLLER c, _In_ UCXENDPOINT e) { UNREFERENCED_PARAMETER(c); UNREFERENCED_PARAMETER(e); }
static VOID UcxEpAbort(_In_ UCXCONTROLLER c, _In_ UCXENDPOINT e) { UNREFERENCED_PARAMETER(c); UcxEndpointAbortComplete(e); }
static VOID UcxEpReset(_In_ UCXCONTROLLER c, _In_ UCXENDPOINT e, _In_ WDFREQUEST r) { UNREFERENCED_PARAMETER(c); UNREFERENCED_PARAMETER(e); WdfRequestComplete(r, STATUS_SUCCESS); }
static VOID UcxEpOkCancel(_In_ UCXENDPOINT e) { UNREFERENCED_PARAMETER(e); }

static NTSTATUS UcxCreateEndpointHelper(
    MUSB_UCX_CTX *hc,
    MUSB_UCX_DEV *dev,
    PUCXENDPOINT_INIT EpInit,
    uint8_t epNum,
    BOOLEAN isIn,
    uint8_t xferType,
    uint16_t maxPacket,
    uint8_t interval)
{
    UCX_ENDPOINT_EVENT_CALLBACKS cb;
    UCX_ENDPOINT_EVENT_CALLBACKS_INIT(&cb, UcxEpPurge, UcxEpStart, UcxEpAbort, UcxEpReset, UcxEpOkCancel, NULL, NULL, NULL);
    UcxEndpointInitSetEventCallbacks(EpInit, &cb);

    WDF_OBJECT_ATTRIBUTES attr;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, MUSB_UCX_EP);
    UCXENDPOINT epHandle = NULL;
    NTSTATUS st = UcxEndpointCreate(dev ? (UCXUSBDEVICE)WdfObjectContextGetObject(dev) : NULL, &EpInit, &attr, &epHandle);
    if (!NT_SUCCESS(st)) return st;

    MUSB_UCX_EP *ep = MusbUcxEp(epHandle);
    RtlZeroMemory(ep, sizeof(*ep));
    ep->Hc = hc;
    ep->Dev = dev;
    ep->EpNum = epNum;
    ep->LocalEp = (epNum == 0u) ? 0u : (uint8_t)(((epNum - 1u) % (SUNXI_MUSB_MAX_EPS - 1u)) + 1u);
    ep->IsIn = isIn;
    ep->XferType = xferType;
    ep->MaxPacket = maxPacket;
    ep->Interval = interval;

    WDF_IO_QUEUE_CONFIG qcfg;
    WDF_IO_QUEUE_CONFIG_INIT(&qcfg, WdfIoQueueDispatchSequential);
    qcfg.EvtIoInternalDeviceControl = UcxEpUrbIoControl;
    WDF_OBJECT_ATTRIBUTES qattr;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&qattr, MUSB_UCX_QCTX);
    WDFQUEUE q = NULL;
    st = WdfIoQueueCreate(hc->Device, &qcfg, &qattr, &q);
    if (!NT_SUCCESS(st)) return st;
    MusbUcxQCtx(q)->Ep = ep;
    UcxEndpointSetWdfIoQueue(epHandle, q);

    if (epNum > 0u && hc->Mapped) {
        KeWaitForSingleObject(&hc->HwLock, Executive, KernelMode, FALSE, NULL);
        SUNXI_MUSB_HW_IO io = MusbMakeIo(&hc->Mmio);
        SunxiMusbHwHostConfigEp(&io, &hc->FifoAlloc, ep->LocalEp, dev->Address, epNum,
                                isIn ? true : false, xferType, dev->Speed, maxPacket, interval);
        KeReleaseMutex(&hc->HwLock, FALSE);
    }
    return STATUS_SUCCESS;
}

static EVT_UCX_USBDEVICE_DEFAULT_ENDPOINT_ADD UcxDevDefaultEpAdd;
static EVT_UCX_USBDEVICE_ENDPOINT_ADD UcxDevEpAdd;
static EVT_UCX_USBDEVICE_ADDRESS UcxDevAddress;
static EVT_UCX_USBDEVICE_ENDPOINTS_CONFIGURE UcxDevEpsConfig;
static EVT_UCX_USBDEVICE_ENABLE UcxDevEnable;
static EVT_UCX_USBDEVICE_DISABLE UcxDevDisable;
static EVT_UCX_USBDEVICE_RESET UcxDevReset;
static EVT_UCX_USBDEVICE_UPDATE UcxDevUpdate;

static NTSTATUS UcxDevDefaultEpAdd(
    _In_ UCXCONTROLLER c,
    _In_ UCXUSBDEVICE u,
    _In_ ULONG MaxPacketSize,
    _In_ PUCXENDPOINT_INIT EpInit)
{
    MUSB_UCX_CTX *hc = MusbUcxLink(c)->Ctx;
    MUSB_UCX_DEV *dev = MusbUcxDev(u);
    dev->Ep0MaxPacket = (MaxPacketSize > 0u) ? (uint16_t)MaxPacketSize : 64u;
    return UcxCreateEndpointHelper(hc, dev, EpInit, 0u, TRUE, 0u, dev->Ep0MaxPacket, 0u);
}

static NTSTATUS UcxDevEpAdd(
    _In_ UCXCONTROLLER c,
    _In_ UCXUSBDEVICE u,
    _In_ PUSB_ENDPOINT_DESCRIPTOR Desc,
    _In_ ULONG DescLen,
    _In_opt_ PUSB_SUPERSPEED_ENDPOINT_COMPANION_DESCRIPTOR SsDesc,
    _In_ PUCXENDPOINT_INIT EpInit)
{
    UNREFERENCED_PARAMETER(DescLen);
    UNREFERENCED_PARAMETER(SsDesc);
    MUSB_UCX_CTX *hc = MusbUcxLink(c)->Ctx;
    MUSB_UCX_DEV *dev = MusbUcxDev(u);
    uint8_t epNum = (uint8_t)(Desc->bEndpointAddress & 0x0Fu);
    BOOLEAN isIn = ((Desc->bEndpointAddress & 0x80u) != 0u);
    return UcxCreateEndpointHelper(
        hc, dev, EpInit, epNum, isIn,
        (uint8_t)(Desc->bmAttributes & 0x03u),
        (uint16_t)(Desc->wMaxPacketSize & 0x07FFu),
        Desc->bInterval);
}

static VOID UcxDevAddress(_In_ UCXCONTROLLER c, _In_ WDFREQUEST Request)
{
    MUSB_UCX_CTX *hc = MusbUcxLink(c)->Ctx;
    WDF_REQUEST_PARAMETERS params;
    WDF_REQUEST_PARAMETERS_INIT(&params);
    WdfRequestGetParameters(Request, &params);
    PUSBDEVICE_ADDRESS arg = (PUSBDEVICE_ADDRESS)params.Parameters.Others.Arg1;
    MUSB_UCX_DEV *dev = (arg && arg->UsbDevice) ? MusbUcxDev(arg->UsbDevice) : NULL;

    NTSTATUS st = STATUS_INVALID_PARAMETER;
    if (hc && dev) {
        KeWaitForSingleObject(&hc->HwLock, Executive, KernelMode, FALSE, NULL);
        uint8_t addr = MusbAllocAddr(hc);
        if (addr == 0u) {
            st = STATUS_INSUFFICIENT_RESOURCES;
        } else {
            uint8_t setup[8] = { 0x00u, 0x05u, addr, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u };
            SUNXI_MUSB_HW_IO io = MusbMakeIo(&hc->Mmio);
            SUNXI_MUSB_XFER_STATUS xs = SunxiMusbHwHostEp0Transfer(
                &io, 0u, dev->Speed, dev->Ep0MaxPacket ? dev->Ep0MaxPacket : 64u,
                setup, NULL, 0u, false, NULL, 2000u);
            if (xs == SunxiMusbXferOk) {
                dev->Address = addr;
                st = STATUS_SUCCESS;
            } else {
                MusbFreeAddr(hc, addr);
                st = STATUS_IO_DEVICE_ERROR;
            }
        }
        KeReleaseMutex(&hc->HwLock, FALSE);
    }
    WdfRequestComplete(Request, st);
}

static VOID UcxDevEpsConfig(_In_ UCXCONTROLLER c, _In_ WDFREQUEST Request)
{
    UNREFERENCED_PARAMETER(c);
    WdfRequestComplete(Request, STATUS_SUCCESS);
}

static VOID UcxDevEnable(_In_ UCXCONTROLLER c, _In_ WDFREQUEST Request)
{
    UNREFERENCED_PARAMETER(c);
    WdfRequestComplete(Request, STATUS_SUCCESS);
}

static VOID UcxDevDisable(_In_ UCXCONTROLLER c, _In_ WDFREQUEST Request)
{
    MUSB_UCX_CTX *hc = MusbUcxLink(c)->Ctx;
    WDF_REQUEST_PARAMETERS params;
    WDF_REQUEST_PARAMETERS_INIT(&params);
    WdfRequestGetParameters(Request, &params);
    PUSBDEVICE_DISABLE arg = (PUSBDEVICE_DISABLE)params.Parameters.Others.Arg1;
    if (hc && arg && arg->UsbDevice) {
        MUSB_UCX_DEV *dev = MusbUcxDev(arg->UsbDevice);
        KeWaitForSingleObject(&hc->HwLock, Executive, KernelMode, FALSE, NULL);
        MusbFreeAddr(hc, dev->Address);
        dev->Address = 0u;
        KeReleaseMutex(&hc->HwLock, FALSE);
    }
    WdfRequestComplete(Request, STATUS_SUCCESS);
}

static VOID UcxDevReset(_In_ UCXCONTROLLER c, _In_ WDFREQUEST Request)
{
    UNREFERENCED_PARAMETER(c);
    WdfRequestComplete(Request, STATUS_SUCCESS);
}

static VOID UcxDevUpdate(_In_ UCXCONTROLLER c, _In_ WDFREQUEST Request)
{
    UNREFERENCED_PARAMETER(c);
    WdfRequestComplete(Request, STATUS_SUCCESS);
}

static EVT_UCX_CONTROLLER_USBDEVICE_ADD UcxUsbDeviceAdd;
static NTSTATUS UcxUsbDeviceAdd(
    _In_ UCXCONTROLLER c,
    _In_ PUCXUSBDEVICE_INFO Info,
    _In_ PUCXUSBDEVICE_INIT DevInit)
{
    MUSB_UCX_CTX *hc = MusbUcxLink(c)->Ctx;
    UCX_USBDEVICE_EVENT_CALLBACKS cb;
    UCX_USBDEVICE_EVENT_CALLBACKS_INIT(
        &cb, UcxDevEpsConfig, UcxDevEnable, UcxDevDisable, UcxDevReset,
        UcxDevAddress, UcxDevUpdate, NULL, UcxDevDefaultEpAdd, UcxDevEpAdd);
    UcxUsbDeviceInitSetEventCallbacks(DevInit, &cb);

    WDF_OBJECT_ATTRIBUTES attr;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, MUSB_UCX_DEV);
    UCXUSBDEVICE udev = NULL;
    NTSTATUS st = UcxUsbDeviceCreate(c, &DevInit, &attr, &udev);
    if (!NT_SUCCESS(st)) return st;

    MUSB_UCX_DEV *dev = MusbUcxDev(udev);
    RtlZeroMemory(dev, sizeof(*dev));
    dev->Hc = hc;
    dev->Address = 0u;
    dev->Ep0MaxPacket = 64u;
    if (Info) {
        if (Info->DeviceSpeed == UsbHighSpeed) dev->Speed = SunxiMusbSpeedHigh;
        else if (Info->DeviceSpeed == UsbLowSpeed) dev->Speed = SunxiMusbSpeedLow;
        else dev->Speed = SunxiMusbSpeedFull;
    } else {
        dev->Speed = SunxiMusbSpeedHigh;
    }
    return STATUS_SUCCESS;
}

/* ---------- Root Hub Callbacks ---------- */

static EVT_UCX_ROOTHUB_GET_INFO UcxRhGetInfo;
static EVT_UCX_ROOTHUB_GET_20PORT_INFO UcxRhGet20PortInfo;
static EVT_UCX_ROOTHUB_GET_30PORT_INFO UcxRhGet30PortInfo;
static EVT_UCX_ROOTHUB_CONTROL_URB UcxRhControlUrb;
static EVT_UCX_ROOTHUB_INTERRUPT_TX UcxRhInterruptTx;

static VOID UcxRhGetInfo(_In_ UCXROOTHUB rh, _In_ WDFREQUEST Request)
{
    UNREFERENCED_PARAMETER(rh);
    WDF_REQUEST_PARAMETERS params;
    WDF_REQUEST_PARAMETERS_INIT(&params);
    WdfRequestGetParameters(Request, &params);
    PROOTHUB_INFO info = (PROOTHUB_INFO)params.Parameters.Others.Arg1;
    if (info) {
        info->ControllerType = ControllerTypeSoftXhci;
        info->NumberOf20Ports = 1u;
        info->NumberOf30Ports = 0u;
        info->MaxU1ExitLatency = 0u;
        info->MaxU2ExitLatency = 0u;
    }
    WdfRequestComplete(Request, STATUS_SUCCESS);
}

static VOID UcxRhGet20PortInfo(_In_ UCXROOTHUB rh, _In_ WDFREQUEST Request)
{
    UNREFERENCED_PARAMETER(rh);
    WDF_REQUEST_PARAMETERS params;
    WDF_REQUEST_PARAMETERS_INIT(&params);
    WdfRequestGetParameters(Request, &params);
    PROOTHUB_20PORTS_INFO info = (PROOTHUB_20PORTS_INFO)params.Parameters.Others.Arg1;
    if (info && info->NumberOfPorts >= 1u && info->PortInfoArray && info->PortInfoArray[0]) {
        info->PortInfoArray[0]->PortNumber = 1u;
        info->PortInfoArray[0]->Removable = TriStateTrue;
        info->PortInfoArray[0]->IntegratedHubImplemented = TriStateFalse;
        info->PortInfoArray[0]->DebugCapable = TriStateFalse;
        info->PortInfoArray[0]->ControllerUsb20HardwareLpmFlags.AsUchar = 0;
    }
    WdfRequestComplete(Request, STATUS_SUCCESS);
}

static VOID UcxRhGet30PortInfo(_In_ UCXROOTHUB rh, _In_ WDFREQUEST Request)
{
    UNREFERENCED_PARAMETER(rh);
    WdfRequestComplete(Request, STATUS_SUCCESS);
}

static VOID UcxRhControlUrb(_In_ UCXROOTHUB rh, _In_ WDFREQUEST Request)
{
    MUSB_UCX_CTX *hc = MusbUcxLink(rh)->Ctx;
    WDF_REQUEST_PARAMETERS params;
    WDF_REQUEST_PARAMETERS_INIT(&params);
    WdfRequestGetParameters(Request, &params);
    PURB urb = (PURB)params.Parameters.Others.Arg1;
    if (!hc || !urb) {
        WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return;
    }

    const UCHAR *setup = urb->UrbControlTransfer.SetupPacket;
    UCHAR bmReq = setup[0];
    UCHAR bReq = setup[1];
    USHORT wValue = (USHORT)(setup[2] | ((USHORT)setup[3] << 8));
    PUCHAR buf = (PUCHAR)MusbMapTransferBuffer(
        urb->UrbControlTransfer.TransferBuffer,
        urb->UrbControlTransfer.TransferBufferMDL);
    ULONG bufLen = urb->UrbControlTransfer.TransferBufferLength;

    if (bmReq == 0xA0u && bReq == 0x06u && (wValue >> 8) == 0x29u) {
        /* GET_DESCRIPTOR (USB 2.0 Hub Descriptor) */
        const UCHAR hubDesc[9] = { 9u, 0x29u, 1u, 0x00u, 0x00u, 50u, 0u, 0x00u, 0xFFu };
        ULONG copy = (bufLen < sizeof(hubDesc)) ? bufLen : (ULONG)sizeof(hubDesc);
        if (buf && copy) RtlCopyMemory(buf, hubDesc, copy);
        urb->UrbControlTransfer.TransferBufferLength = copy;
    } else if (bmReq == 0xA0u && bReq == 0x00u && buf && bufLen >= 4u) {
        /* GET_HUB_STATUS */
        RtlZeroMemory(buf, 4u);
        urb->UrbControlTransfer.TransferBufferLength = 4u;
    } else if (bmReq == 0xA3u && bReq == 0x00u && buf && bufLen >= 4u) {
        /* GET_PORT_STATUS */
        WdfSpinLockAcquire(hc->PortLock);
        if (hc->Mapped) {
            SUNXI_MUSB_HW_IO io = MusbMakeIo(&hc->Mmio);
            if (SunxiMusbHwHostIsConnected(&io)) {
                hc->PortStatus |= 0x0001u; /* PORT_CONNECTION */
                SUNXI_MUSB_SPEED spd = SunxiMusbHwHostGetSpeed(&io);
                hc->PortStatus &= (USHORT)(~(0x0200u | 0x0400u) & 0xFFFFu);
                if (spd == SunxiMusbSpeedHigh) hc->PortStatus |= 0x0400u;
                else if (spd == SunxiMusbSpeedLow) hc->PortStatus |= 0x0200u;
            } else {
                hc->PortStatus &= (USHORT)(~(0x0001u | 0x0002u) & 0xFFFFu);
            }
        }
        USHORT ps = hc->PortStatus;
        USHORT pc = hc->PortChange;
        WdfSpinLockRelease(hc->PortLock);
        buf[0] = (UCHAR)(ps & 0xFFu);
        buf[1] = (UCHAR)(ps >> 8);
        buf[2] = (UCHAR)(pc & 0xFFu);
        buf[3] = (UCHAR)(pc >> 8);
        urb->UrbControlTransfer.TransferBufferLength = 4u;
    } else if (bmReq == 0x23u && bReq == 0x03u) {
        /* SET_PORT_FEATURE */
        WDFREQUEST intrReq = NULL;
        if (wValue == 8u) { /* PORT_POWER */
            WdfSpinLockAcquire(hc->PortLock);
            hc->PortStatus |= 0x0100u;
            WdfSpinLockRelease(hc->PortLock);
        } else if (wValue == 4u) { /* PORT_RESET */
            if (hc->Mapped) {
                KeWaitForSingleObject(&hc->HwLock, Executive, KernelMode, FALSE, NULL);
                SUNXI_MUSB_HW_IO io = MusbMakeIo(&hc->Mmio);
                SunxiMusbHwHostPortReset(&io, true);
                KeStallExecutionProcessor(50000u);
                SunxiMusbHwHostPortReset(&io, false);
                KeReleaseMutex(&hc->HwLock, FALSE);
            }
            WdfSpinLockAcquire(hc->PortLock);
            hc->PortStatus |= 0x0002u; /* PORT_ENABLE */
            hc->PortChange |= 0x0010u; /* C_PORT_RESET */
            MusbCompleteRhIntrLocked(hc, &intrReq);
            WdfSpinLockRelease(hc->PortLock);
            MusbFinishRhIntr(intrReq);
        }
    } else if (bmReq == 0x23u && bReq == 0x01u) {
        /* CLEAR_PORT_FEATURE */
        WdfSpinLockAcquire(hc->PortLock);
        if (wValue == 16u) hc->PortChange &= (USHORT)((~0x0001u) & 0xFFFFu);      /* C_PORT_CONNECTION */
        else if (wValue == 17u) hc->PortChange &= (USHORT)((~0x0002u) & 0xFFFFu); /* C_PORT_ENABLE */
        else if (wValue == 20u) hc->PortChange &= (USHORT)((~0x0010u) & 0xFFFFu); /* C_PORT_RESET */
        WdfSpinLockRelease(hc->PortLock);
    }

    urb->UrbHeader.Status = USBD_STATUS_SUCCESS;
    WdfRequestComplete(Request, STATUS_SUCCESS);
}

static VOID UcxRhInterruptTx(_In_ UCXROOTHUB rh, _In_ WDFREQUEST Request)
{
    MUSB_UCX_CTX *hc = MusbUcxLink(rh)->Ctx;
    WDFREQUEST immediate = NULL;
    WdfSpinLockAcquire(hc->PortLock);
    if (hc->PortChange != 0u) {
        immediate = Request;
    } else {
        hc->PendingRhIntrReq = Request;
    }
    WdfSpinLockRelease(hc->PortLock);
    MusbFinishRhIntr(immediate);
}

/* ---------- UCX Controller Callbacks & ISR/DPC ---------- */

static EVT_UCX_CONTROLLER_QUERY_USB_CAPABILITY UcxQueryCap;
static EVT_UCX_CONTROLLER_RESET UcxCtrlReset;
static EVT_UCX_CONTROLLER_GET_CURRENT_FRAMENUMBER UcxGetFrame;

static NTSTATUS UcxQueryCap(
    _In_ UCXCONTROLLER c,
    _In_ PGUID CapType,
    _In_ ULONG OutLen,
    _Out_writes_bytes_opt_(OutLen) PVOID OutBuf,
    _Out_ PULONG ResLen)
{
    UNREFERENCED_PARAMETER(c);
    UNREFERENCED_PARAMETER(CapType);
    UNREFERENCED_PARAMETER(OutLen);
    UNREFERENCED_PARAMETER(OutBuf);
    if (ResLen) *ResLen = 0u;
    return STATUS_NOT_SUPPORTED;
}

static VOID UcxCtrlReset(_In_ UCXCONTROLLER c)
{
    MUSB_UCX_CTX *hc = MusbUcxLink(c)->Ctx;
    if (hc && hc->Mapped) {
        SUNXI_MUSB_HW_IO io = MusbMakeIo(&hc->Mmio);
        SunxiMusbHwEnterHostMode(&io, true);
    }
    UCX_CONTROLLER_RESET_COMPLETE_INFO info;
    UCX_CONTROLLER_RESET_COMPLETE_INFO_INIT(&info, UcxControllerStateLost, TRUE);
    UcxControllerResetComplete(c, &info);
}

static NTSTATUS UcxGetFrame(_In_ UCXCONTROLLER c, _Out_ PULONG FrameNumber)
{
    MUSB_UCX_CTX *hc = MusbUcxLink(c)->Ctx;
    if (FrameNumber) {
        *FrameNumber = (hc && hc->Mapped) ? MusbMmioRead16(&hc->Mmio, MUSB_REG_FRAME) : 0u;
    }
    return STATUS_SUCCESS;
}

static EVT_WDF_INTERRUPT_ISR UcxMusbIsr;
static EVT_WDF_INTERRUPT_DPC UcxMusbDpc;

static BOOLEAN UcxMusbIsr(_In_ WDFINTERRUPT Interrupt, _In_ ULONG MessageID)
{
    UNREFERENCED_PARAMETER(MessageID);
    MUSB_UCX_CTX *hc = MusbUcxCtx(WdfInterruptGetDevice(Interrupt));
    if (!hc || !hc->Mapped) return FALSE;
    SUNXI_MUSB_HW_IO io = MusbMakeIo(&hc->Mmio);
    uint8_t u = 0u; uint16_t tx = 0u, rx = 0u;
    SunxiMusbHwAckIrqs(&io, &u, &tx, &rx);
    if (u == 0u && tx == 0u && rx == 0u) return FALSE;
    if (u) InterlockedOr(&hc->PendingUsbIrq, (LONG)u);
    WdfInterruptQueueDpcForIsr(Interrupt);
    return TRUE;
}

static VOID UcxMusbDpc(_In_ WDFINTERRUPT Interrupt, _In_ WDFOBJECT AssociatedObject)
{
    UNREFERENCED_PARAMETER(Interrupt);
    MUSB_UCX_CTX *hc = MusbUcxCtx(AssociatedObject);
    if (!hc) return;

    uint8_t u = (uint8_t)InterlockedExchange(&hc->PendingUsbIrq, 0);
    if (u & (MUSB_INTR_CONNECT | MUSB_INTR_DISCONNECT)) {
        WDFREQUEST intrReq = NULL;
        WdfSpinLockAcquire(hc->PortLock);
        if (u & MUSB_INTR_CONNECT) {
            hc->PortStatus |= 0x0001u;
            hc->PortChange |= 0x0001u;
        }
        if (u & MUSB_INTR_DISCONNECT) {
            hc->PortStatus &= (USHORT)(~(0x0001u | 0x0002u) & 0xFFFFu);
            hc->PortChange |= 0x0001u;
        }
        MusbCompleteRhIntrLocked(hc, &intrReq);
        WdfSpinLockRelease(hc->PortLock);
        MusbFinishRhIntr(intrReq);
    }
}

/* ---------- PnP / Power ---------- */

static EVT_WDF_DEVICE_PREPARE_HARDWARE UcxMusbPrepare;
static EVT_WDF_DEVICE_RELEASE_HARDWARE UcxMusbRelease;
static EVT_WDF_DEVICE_D0_ENTRY UcxMusbD0Entry;
static EVT_WDF_DEVICE_D0_EXIT UcxMusbD0Exit;

static NTSTATUS UcxMusbPrepare(_In_ WDFDEVICE Device, _In_ WDFCMRESLIST Raw, _In_ WDFCMRESLIST Translated)
{
    UNREFERENCED_PARAMETER(Raw);
    MUSB_UCX_CTX *hc = MusbUcxCtx(Device);
    PCM_PARTIAL_RESOURCE_DESCRIPTOR mem = SunxiResource(Translated, CmResourceTypeMemory, 0, 0);
    if (!mem || mem->u.Memory.Length < SUNXI_MUSB_MIN_MMIO_BYTES) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    hc->Mmio.Regs = (PUCHAR)MmMapIoSpaceEx(mem->u.Memory.Start, mem->u.Memory.Length, PAGE_READWRITE | PAGE_NOCACHE);
    if (!hc->Mmio.Regs) return STATUS_INSUFFICIENT_RESOURCES;
    hc->Mmio.RegBytes = mem->u.Memory.Length;
    hc->Mapped = TRUE;
    SunxiMusbFifoReset(&hc->FifoAlloc);
    return STATUS_SUCCESS;
}

static NTSTATUS UcxMusbD0Entry(_In_ WDFDEVICE Device, _In_ WDF_POWER_DEVICE_STATE Prev)
{
    UNREFERENCED_PARAMETER(Prev);
    MUSB_UCX_CTX *hc = MusbUcxCtx(Device);
    if (hc->Mapped) {
        SUNXI_MUSB_HW_IO io = MusbMakeIo(&hc->Mmio);
        SunxiMusbHwEnterHostMode(&io, true);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS UcxMusbD0Exit(_In_ WDFDEVICE Device, _In_ WDF_POWER_DEVICE_STATE Target)
{
    UNREFERENCED_PARAMETER(Target);
    MUSB_UCX_CTX *hc = MusbUcxCtx(Device);
    if (hc->Mapped) {
        SUNXI_MUSB_HW_IO io = MusbMakeIo(&hc->Mmio);
        SunxiMusbHwQuiesce(&io);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS UcxMusbRelease(_In_ WDFDEVICE Device, _In_ WDFCMRESLIST Translated)
{
    UNREFERENCED_PARAMETER(Translated);
    MUSB_UCX_CTX *hc = MusbUcxCtx(Device);
    if (hc->Mapped && hc->Mmio.Regs) {
        SUNXI_MUSB_HW_IO io = MusbMakeIo(&hc->Mmio);
        SunxiMusbHwQuiesce(&io);
        MmUnmapIoSpace(hc->Mmio.Regs, hc->Mmio.RegBytes);
        hc->Mmio.Regs = NULL;
        hc->Mmio.RegBytes = 0u;
        hc->Mapped = FALSE;
    }
    return STATUS_SUCCESS;
}

NTSTATUS MusbAddUcxHost(_In_ WDFDRIVER Driver, _Inout_ PWDFDEVICE_INIT DeviceInit)
{
    UNREFERENCED_PARAMETER(Driver);

    NTSTATUS st = UcxInitializeDeviceInit(DeviceInit);
    if (!NT_SUCCESS(st)) return st;

    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = UcxMusbPrepare;
    pnp.EvtDeviceReleaseHardware = UcxMusbRelease;
    pnp.EvtDeviceD0Entry = UcxMusbD0Entry;
    pnp.EvtDeviceD0Exit = UcxMusbD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnp);

    WDF_OBJECT_ATTRIBUTES attr;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, MUSB_UCX_CTX);
    WDFDEVICE device = NULL;
    st = WdfDeviceCreate(&DeviceInit, &attr, &device);
    if (!NT_SUCCESS(st)) return st;

    MUSB_UCX_CTX *hc = MusbUcxCtx(device);
    RtlZeroMemory(hc, sizeof(*hc));
    hc->Device = device;
    KeInitializeMutex(&hc->HwLock, 0);
    st = WdfSpinLockCreate(WDF_NO_OBJECT_ATTRIBUTES, &hc->PortLock);
    if (!NT_SUCCESS(st)) return st;

    UCX_CONTROLLER_CONFIG ccfg;
    UCX_CONTROLLER_CONFIG_INIT(&ccfg, "sunxi_musb_host");
    ccfg.ParentBusType = UcxControllerParentBusTypeAcpi;
    ccfg.EvtControllerQueryUsbCapability = UcxQueryCap;
    ccfg.EvtControllerReset = UcxCtrlReset;
    ccfg.EvtControllerUsbDeviceAdd = UcxUsbDeviceAdd;
    ccfg.EvtControllerGetCurrentFrameNumber = UcxGetFrame;

    WDF_OBJECT_ATTRIBUTES cattr;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&cattr, MUSB_UCX_LINK);
    st = UcxControllerCreate(device, &ccfg, &cattr, &hc->Controller);
    if (!NT_SUCCESS(st)) return st;
    MusbUcxLink(hc->Controller)->Ctx = hc;

    UCX_ROOTHUB_CONFIG rcfg;
    UCX_ROOTHUB_CONFIG_INIT(
        &rcfg,
        UcxRhControlUrb, UcxRhControlUrb, UcxRhControlUrb,
        UcxRhControlUrb, UcxRhControlUrb, UcxRhControlUrb,
        UcxRhControlUrb, UcxRhInterruptTx,
        UcxRhGetInfo, UcxRhGet20PortInfo, UcxRhGet30PortInfo);

    WDF_OBJECT_ATTRIBUTES rattr;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&rattr, MUSB_UCX_LINK);
    st = UcxRootHubCreate(hc->Controller, &rcfg, &rattr, &hc->RootHub);
    if (!NT_SUCCESS(st)) return st;
    MusbUcxLink(hc->RootHub)->Ctx = hc;

    WDF_INTERRUPT_CONFIG icfg;
    WDF_INTERRUPT_CONFIG_INIT(&icfg, UcxMusbIsr, UcxMusbDpc);
    return WdfInterruptCreate(device, &icfg, WDF_NO_OBJECT_ATTRIBUTES, &hc->Interrupt);
}

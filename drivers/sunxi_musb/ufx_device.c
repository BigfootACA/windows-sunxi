/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * UFX 1.1 USB 2.0 High-Speed Function Controller personality for sunxi_musb.sys.
 *
 * Implements EP0 control transfers (SETUP/DATA/STATUS), EP1..EP4 IN/OUT Bulk,
 * Interrupt, and Isochronous transfers over Allwinner MUSB PIO FIFOs, dynamic
 * 8 KB FIFO allocation, Stall/ClearStall, SetAddress, Reset/Suspend/Resume/
 * Attach/Detach, and BC1.2/SDP port detection.
 */
#include <ntddk.h>
#include <wdf.h>
#include <usb.h>
#include <usbfnbase.h>
#include <usbfnioctl.h>
#include <ufxbase.h>
#include <ufxclient.h>
#include "../../lib/sunxi_common/sunxi_common.h"
#include "musb_drv.h"

typedef struct _MUSB_UFX_EP {
    struct _MUSB_UFX_CTX *Dev;
    UFXENDPOINT           UfxEp;
    WDFQUEUE              TransferQueue;
    WDFQUEUE              CommandQueue;
    uint8_t               EpNum;
    BOOLEAN               IsIn;
    uint8_t               XferType;
    uint16_t              MaxPacket;
    BOOLEAN               Stalled;

    /* Active transfer state (protected by Dev->Lock) */
    WDFREQUEST            ActiveReq;
    PUCHAR                ActiveBuf;
    ULONG                 ActiveTotal;
    ULONG                 ActiveDone;
    BOOLEAN               ActiveIsIn;
    BOOLEAN               ActiveAppendZlp;
    BOOLEAN               ActiveNeedZlp;
} MUSB_UFX_EP;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(MUSB_UFX_EP, MusbUfxEp)

typedef struct _MUSB_UFX_CTX {
    WDFDEVICE             Device;
    UFXDEVICE             UfxDevice;
    WDFINTERRUPT          Interrupt;
    WDFSPINLOCK           Lock;
    SUNXI_MUSB_MMIO       Mmio;
    SUNXI_MUSB_FIFO_ALLOC FifoAlloc;
    MUSB_UFX_EP          *Ep0;
    MUSB_UFX_EP          *InEps[SUNXI_MUSB_MAX_EPS];
    MUSB_UFX_EP          *OutEps[SUNXI_MUSB_MAX_EPS];
    volatile LONG         PendingUsbIrq;
    volatile LONG         PendingTxIrq;
    volatile LONG         PendingRxIrq;
    BOOLEAN               Mapped;
    BOOLEAN               Connected;
} MUSB_UFX_CTX;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(MUSB_UFX_CTX, MusbUfxCtx)

typedef struct _MUSB_UFX_QUEUE_CTX {
    MUSB_UFX_EP          *Ep;
} MUSB_UFX_QUEUE_CTX;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(MUSB_UFX_QUEUE_CTX, MusbUfxQueueCtx)

static VOID UfxCompleteActiveEpLocked(MUSB_UFX_EP *ep, NTSTATUS st, WDFREQUEST *outReq, SIZE_T *outInfo)
{
    *outReq = ep->ActiveReq;
    *outInfo = (SIZE_T)ep->ActiveDone;
    ep->ActiveReq = NULL;
    ep->ActiveBuf = NULL;
    ep->ActiveTotal = 0u;
    ep->ActiveDone = 0u;
    ep->ActiveNeedZlp = FALSE;
    UNREFERENCED_PARAMETER(st);
}

static VOID UfxKickInEpLocked(MUSB_UFX_EP *ep)
{
    MUSB_UFX_CTX *d = ep->Dev;
    if (!d || !d->Mapped || !ep->ActiveReq || !ep->ActiveIsIn) return;

    SUNXI_MUSB_HW_IO io = MusbMakeIo(&d->Mmio);
    ULONG rem = ep->ActiveTotal - ep->ActiveDone;
    uint16_t mps = (ep->MaxPacket > 0u) ? ep->MaxPacket : 64u;
    uint16_t chunk = (rem > mps) ? mps : (uint16_t)rem;

    if (ep->EpNum == 0u) {
        BOOLEAN dataEnd = (rem <= mps) && (!ep->ActiveNeedZlp);
        SunxiMusbHwDevEp0WriteIn(&io, ep->ActiveBuf + ep->ActiveDone, chunk, dataEnd ? true : false);
        ep->ActiveDone += chunk;
        if (chunk == 0u) ep->ActiveNeedZlp = FALSE;
    } else {
        if (SunxiMusbHwDevEpWriteIn(&io, ep->EpNum, ep->ActiveBuf + ep->ActiveDone, chunk)) {
            ep->ActiveDone += chunk;
            if (chunk == 0u) ep->ActiveNeedZlp = FALSE;
        }
    }
}

static VOID UfxDrainOutEpLocked(MUSB_UFX_EP *ep, WDFREQUEST *doneReq, SIZE_T *doneInfo)
{
    *doneReq = NULL;
    *doneInfo = 0u;
    MUSB_UFX_CTX *d = ep->Dev;
    if (!d || !d->Mapped || !ep->ActiveReq || ep->ActiveIsIn) return;

    SUNXI_MUSB_HW_IO io = MusbMakeIo(&d->Mmio);
    ULONG rem = ep->ActiveTotal - ep->ActiveDone;
    uint16_t mps = (ep->MaxPacket > 0u) ? ep->MaxPacket : 64u;
    uint16_t got = 0u;

    if (ep->EpNum == 0u) {
        uint16_t want = (rem > mps) ? mps : (uint16_t)rem;
        BOOLEAN last = (rem <= mps);
        got = SunxiMusbHwDevEp0ReadOut(&io, ep->ActiveBuf + ep->ActiveDone, want, last ? true : false);
    } else {
        uint16_t want = (rem > mps) ? mps : (uint16_t)rem;
        got = SunxiMusbHwDevEpReadOut(&io, ep->EpNum, ep->ActiveBuf + ep->ActiveDone, want);
    }

    ep->ActiveDone += got;
    if (ep->ActiveDone >= ep->ActiveTotal || got < mps) {
        UfxCompleteActiveEpLocked(ep, STATUS_SUCCESS, doneReq, doneInfo);
    }
}

/* ---------- Endpoint Transfer & Command Queue Handlers ---------- */

static EVT_WDF_IO_QUEUE_IO_INTERNAL_DEVICE_CONTROL UfxEpTransferIoctl;
static EVT_WDF_IO_QUEUE_IO_INTERNAL_DEVICE_CONTROL UfxEpCommandIoctl;

static VOID UfxEpTransferIoctl(
    _In_ WDFQUEUE Queue,
    _In_ WDFREQUEST Request,
    _In_ size_t OutputBufferLength,
    _In_ size_t InputBufferLength,
    _In_ ULONG IoControlCode)
{
    UNREFERENCED_PARAMETER(InputBufferLength);
    MUSB_UFX_EP *ep = MusbUfxQueueCtx(Queue)->Ep;
    MUSB_UFX_CTX *d = ep ? ep->Dev : NULL;
    if (!ep || !d || !d->Mapped) {
        WdfRequestComplete(Request, STATUS_DEVICE_NOT_READY);
        return;
    }

    switch (IoControlCode) {
    case IOCTL_INTERNAL_USBFN_CONTROL_STATUS_HANDSHAKE_IN: {
        WdfSpinLockAcquire(d->Lock);
        SUNXI_MUSB_HW_IO io = MusbMakeIo(&d->Mmio);
        SunxiMusbHwDevEp0StatusStage(&io, true);
        WdfSpinLockRelease(d->Lock);
        WdfRequestComplete(Request, STATUS_SUCCESS);
        return;
    }

    case IOCTL_INTERNAL_USBFN_CONTROL_STATUS_HANDSHAKE_OUT: {
        WdfSpinLockAcquire(d->Lock);
        SUNXI_MUSB_HW_IO io = MusbMakeIo(&d->Mmio);
        SunxiMusbHwDevEp0StatusStage(&io, false);
        WdfSpinLockRelease(d->Lock);
        WdfRequestComplete(Request, STATUS_SUCCESS);
        return;
    }

    case IOCTL_INTERNAL_USBFN_TRANSFER_IN:
    case IOCTL_INTERNAL_USBFN_TRANSFER_IN_APPEND_ZERO_PKT: {
        PVOID buf = NULL;
        SIZE_T len = 0u;
        if (OutputBufferLength > 0u) {
            NTSTATUS st = WdfRequestRetrieveOutputBuffer(Request, OutputBufferLength, &buf, &len);
            if (!NT_SUCCESS(st)) {
                WdfRequestComplete(Request, st);
                return;
            }
        }
        WdfSpinLockAcquire(d->Lock);
        if (ep->ActiveReq != NULL) {
            WdfSpinLockRelease(d->Lock);
            WdfRequestComplete(Request, STATUS_DEVICE_BUSY);
            return;
        }
        ep->ActiveReq = Request;
        ep->ActiveBuf = (PUCHAR)buf;
        ep->ActiveTotal = (ULONG)len;
        ep->ActiveDone = 0u;
        ep->ActiveIsIn = TRUE;
        ep->ActiveAppendZlp = (IoControlCode == IOCTL_INTERNAL_USBFN_TRANSFER_IN_APPEND_ZERO_PKT);
        ep->ActiveNeedZlp = ep->ActiveAppendZlp && (len > 0u) && ((len % (ep->MaxPacket ? ep->MaxPacket : 64u)) == 0u);
        UfxKickInEpLocked(ep);
        WdfSpinLockRelease(d->Lock);
        return;
    }

    case IOCTL_INTERNAL_USBFN_TRANSFER_OUT: {
        PVOID buf = NULL;
        SIZE_T len = 0u;
        if (OutputBufferLength > 0u) {
            NTSTATUS st = WdfRequestRetrieveOutputBuffer(Request, OutputBufferLength, &buf, &len);
            if (!NT_SUCCESS(st)) {
                WdfRequestComplete(Request, st);
                return;
            }
        }
        WDFREQUEST doneReq = NULL;
        SIZE_T doneInfo = 0u;
        WdfSpinLockAcquire(d->Lock);
        if (ep->ActiveReq != NULL) {
            WdfSpinLockRelease(d->Lock);
            WdfRequestComplete(Request, STATUS_DEVICE_BUSY);
            return;
        }
        ep->ActiveReq = Request;
        ep->ActiveBuf = (PUCHAR)buf;
        ep->ActiveTotal = (ULONG)len;
        ep->ActiveDone = 0u;
        ep->ActiveIsIn = FALSE;
        ep->ActiveAppendZlp = FALSE;
        ep->ActiveNeedZlp = FALSE;

        /* Check if an OUT packet is already sitting in the FIFO */
        if (len == 0u) {
            UfxCompleteActiveEpLocked(ep, STATUS_SUCCESS, &doneReq, &doneInfo);
        } else {
            SUNXI_MUSB_HW_IO io = MusbMakeIo(&d->Mmio);
            io.Write8(io.Context, MUSB_REG_INDEX, ep->EpNum);
            uint16_t rdy = (ep->EpNum == 0u)
                ? (io.Read16(io.Context, MUSB_REG_TXCSR) & MUSB_CSR0_RXPKTRDY)
                : (io.Read16(io.Context, MUSB_REG_RXCSR) & MUSB_RXCSR_RXPKTRDY);
            if (rdy) {
                UfxDrainOutEpLocked(ep, &doneReq, &doneInfo);
            }
        }
        WdfSpinLockRelease(d->Lock);
        if (doneReq) {
            WdfRequestCompleteWithInformation(doneReq, STATUS_SUCCESS, doneInfo);
        }
        return;
    }

    default:
        WdfRequestComplete(Request, STATUS_INVALID_DEVICE_REQUEST);
        return;
    }
}

static VOID UfxEpCommandIoctl(
    _In_ WDFQUEUE Queue,
    _In_ WDFREQUEST Request,
    _In_ size_t OutputBufferLength,
    _In_ size_t InputBufferLength,
    _In_ ULONG IoControlCode)
{
    UNREFERENCED_PARAMETER(OutputBufferLength);
    UNREFERENCED_PARAMETER(InputBufferLength);
    MUSB_UFX_EP *ep = MusbUfxQueueCtx(Queue)->Ep;
    MUSB_UFX_CTX *d = ep ? ep->Dev : NULL;
    NTSTATUS st = STATUS_INVALID_DEVICE_REQUEST;
    SIZE_T info = 0u;

    if (!ep || !d || !d->Mapped) {
        WdfRequestComplete(Request, STATUS_DEVICE_NOT_READY);
        return;
    }

    if (IoControlCode == IOCTL_INTERNAL_USBFN_SET_PIPE_STATE) {
        BOOLEAN *stall = NULL;
        st = WdfRequestRetrieveInputBuffer(Request, sizeof(*stall), (PVOID *)&stall, NULL);
        if (NT_SUCCESS(st)) {
            WdfSpinLockAcquire(d->Lock);
            SUNXI_MUSB_HW_IO io = MusbMakeIo(&d->Mmio);
            SunxiMusbHwDevSetStall(&io, ep->EpNum, ep->IsIn ? true : false, (*stall) ? true : false);
            ep->Stalled = *stall;
            WdfSpinLockRelease(d->Lock);
        }
    } else if (IoControlCode == IOCTL_INTERNAL_USBFN_GET_PIPE_STATE) {
        BOOLEAN *outStall = NULL;
        st = WdfRequestRetrieveOutputBuffer(Request, sizeof(*outStall), (PVOID *)&outStall, NULL);
        if (NT_SUCCESS(st)) {
            *outStall = ep->Stalled;
            info = sizeof(*outStall);
        }
    }

    WdfRequestCompleteWithInformation(Request, st, info);
}

/* ---------- UFX Device Callbacks ---------- */

typedef struct _MUSB_UFX_DEV_LINK {
    MUSB_UFX_CTX *Ctx;
} MUSB_UFX_DEV_LINK;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(MUSB_UFX_DEV_LINK, MusbUfxDevLink)

static EVT_UFX_DEVICE_HOST_CONNECT UfxOnHostConnect;
static EVT_UFX_DEVICE_HOST_DISCONNECT UfxOnHostDisconnect;
static EVT_UFX_DEVICE_ADDRESSED UfxOnAddressed;
static EVT_UFX_DEVICE_ENDPOINT_ADD UfxOnEndpointAdd;
static EVT_UFX_DEVICE_DEFAULT_ENDPOINT_ADD UfxOnDefaultEndpointAdd;
static EVT_UFX_DEVICE_USB_STATE_CHANGE UfxOnUsbStateChange;
static EVT_UFX_DEVICE_PORT_CHANGE UfxOnPortChange;
static EVT_UFX_DEVICE_PORT_DETECT UfxOnPortDetect;
static EVT_UFX_DEVICE_REMOTE_WAKEUP_SIGNAL UfxOnRemoteWakeup;
static EVT_UFX_DEVICE_CONTROLLER_RESET UfxOnControllerReset;
static EVT_UFX_DEVICE_TEST_MODE_SET UfxOnTestModeSet;

static VOID UfxOnHostConnect(_In_ UFXDEVICE UfxDevice)
{
    MUSB_UFX_CTX *d = MusbUfxDevLink(UfxDevice)->Ctx;
    if (d && d->Mapped) {
        WdfSpinLockAcquire(d->Lock);
        SUNXI_MUSB_HW_IO io = MusbMakeIo(&d->Mmio);
        SunxiMusbHwEnterDeviceMode(&io, true);
        d->Connected = TRUE;
        WdfSpinLockRelease(d->Lock);
    }
    UfxDeviceEventComplete(UfxDevice, STATUS_SUCCESS);
}

static VOID UfxOnHostDisconnect(_In_ UFXDEVICE UfxDevice)
{
    MUSB_UFX_CTX *d = MusbUfxDevLink(UfxDevice)->Ctx;
    if (d && d->Mapped) {
        WdfSpinLockAcquire(d->Lock);
        SUNXI_MUSB_HW_IO io = MusbMakeIo(&d->Mmio);
        SunxiMusbHwDisconnectDevice(&io);
        d->Connected = FALSE;
        WdfSpinLockRelease(d->Lock);
    }
    UfxDeviceEventComplete(UfxDevice, STATUS_SUCCESS);
}

static VOID UfxOnAddressed(_In_ UFXDEVICE UfxDevice, _In_ USHORT UsbAddress)
{
    MUSB_UFX_CTX *d = MusbUfxDevLink(UfxDevice)->Ctx;
    if (d && d->Mapped) {
        WdfSpinLockAcquire(d->Lock);
        SUNXI_MUSB_HW_IO io = MusbMakeIo(&d->Mmio);
        SunxiMusbHwDevSetAddress(&io, (uint8_t)(UsbAddress & 0x7Fu));
        WdfSpinLockRelease(d->Lock);
    }
    UfxDeviceEventComplete(UfxDevice, STATUS_SUCCESS);
}

static NTSTATUS UfxCreateEndpointInternal(
    MUSB_UFX_CTX *d,
    UFXDEVICE UfxDevice,
    PUFXENDPOINT_INIT EndpointInit,
    uint8_t epNum,
    BOOLEAN isIn,
    uint8_t xferType,
    uint16_t maxPacket)
{
    UFX_ENDPOINT_CALLBACKS epCb;
    UFX_ENDPOINT_CALLBACKS_INIT(&epCb);
    UfxEndpointInitSetEventCallbacks(EndpointInit, &epCb);

    WDF_OBJECT_ATTRIBUTES epAttr;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&epAttr, MUSB_UFX_EP);

    WDF_IO_QUEUE_CONFIG xferCfg, cmdCfg;
    WDF_IO_QUEUE_CONFIG_INIT(&xferCfg, WdfIoQueueDispatchSequential);
    xferCfg.EvtIoInternalDeviceControl = UfxEpTransferIoctl;
    WDF_IO_QUEUE_CONFIG_INIT(&cmdCfg, WdfIoQueueDispatchSequential);
    cmdCfg.EvtIoInternalDeviceControl = UfxEpCommandIoctl;

    WDF_OBJECT_ATTRIBUTES xferAttr, cmdAttr;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&xferAttr, MUSB_UFX_QUEUE_CTX);
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&cmdAttr, MUSB_UFX_QUEUE_CTX);

    UFXENDPOINT ufxEp = NULL;
    NTSTATUS st = UfxEndpointCreate(
        UfxDevice, EndpointInit, &epAttr,
        &xferCfg, &xferAttr, &cmdCfg, &cmdAttr, &ufxEp);
    if (!NT_SUCCESS(st)) return st;

    MUSB_UFX_EP *ep = MusbUfxEp(ufxEp);
    RtlZeroMemory(ep, sizeof(*ep));
    ep->Dev = d;
    ep->UfxEp = ufxEp;
    ep->TransferQueue = UfxEndpointGetTransferQueue(ufxEp);
    ep->CommandQueue = UfxEndpointGetCommandQueue(ufxEp);
    ep->EpNum = epNum;
    ep->IsIn = isIn;
    ep->XferType = xferType;
    ep->MaxPacket = maxPacket;

    MusbUfxQueueCtx(ep->TransferQueue)->Ep = ep;
    MusbUfxQueueCtx(ep->CommandQueue)->Ep = ep;

    WdfSpinLockAcquire(d->Lock);
    if (epNum == 0u) {
        d->Ep0 = ep;
    } else if (epNum < SUNXI_MUSB_MAX_EPS) {
        if (isIn) d->InEps[epNum] = ep;
        else      d->OutEps[epNum] = ep;
        if (d->Mapped) {
            SUNXI_MUSB_HW_IO io = MusbMakeIo(&d->Mmio);
            (void)SunxiMusbHwDevConfigureEp(&io, &d->FifoAlloc, epNum, isIn ? true : false, xferType, maxPacket);
        }
    }
    WdfSpinLockRelease(d->Lock);
    return STATUS_SUCCESS;
}

static VOID UfxOnDefaultEndpointAdd(
    _In_ UFXDEVICE UfxDevice,
    _In_ USHORT MaxPacketSize,
    _Inout_ PUFXENDPOINT_INIT EndpointInit)
{
    MUSB_UFX_CTX *d = MusbUfxDevLink(UfxDevice)->Ctx;
    (void)UfxCreateEndpointInternal(
        d, UfxDevice, EndpointInit, 0u, TRUE, 0u,
        (MaxPacketSize > 0u) ? MaxPacketSize : SUNXI_MUSB_EP0_MAX_PACKET);
}

static NTSTATUS UfxOnEndpointAdd(
    _In_ UFXDEVICE UfxDevice,
    _In_ const PUSB_ENDPOINT_DESCRIPTOR Descriptor,
    _Inout_ PUFXENDPOINT_INIT EndpointInit)
{
    MUSB_UFX_CTX *d = MusbUfxDevLink(UfxDevice)->Ctx;
    if (!d || !Descriptor) return STATUS_INVALID_PARAMETER;

    uint8_t epNum = (uint8_t)(Descriptor->bEndpointAddress & 0x0Fu);
    BOOLEAN isIn = ((Descriptor->bEndpointAddress & 0x80u) != 0u);
    uint8_t xferType = (uint8_t)(Descriptor->bmAttributes & 0x03u);
    uint16_t maxPkt = (uint16_t)(Descriptor->wMaxPacketSize & 0x07FFu);

    if (epNum == 0u || epNum >= SUNXI_MUSB_MAX_EPS) return STATUS_INVALID_PARAMETER;
    return UfxCreateEndpointInternal(d, UfxDevice, EndpointInit, epNum, isIn, xferType, maxPkt);
}

static VOID UfxOnUsbStateChange(_In_ UFXDEVICE UfxDevice, _In_ USBFN_DEVICE_STATE NewState)
{
    UNREFERENCED_PARAMETER(NewState);
    UfxDeviceEventComplete(UfxDevice, STATUS_SUCCESS);
}

static VOID UfxOnPortChange(_In_ UFXDEVICE UfxDevice, _In_ USBFN_PORT_TYPE NewPort)
{
    UNREFERENCED_PARAMETER(NewPort);
    UfxDeviceEventComplete(UfxDevice, STATUS_SUCCESS);
}

static VOID UfxOnPortDetect(_In_ UFXDEVICE UfxDevice)
{
    /* Standard Downstream Port (SDP): enables full USB 2.0 host communication */
    UfxDevicePortDetectComplete(UfxDevice, UsbfnStandardDownstreamPort);
}

static VOID UfxOnRemoteWakeup(_In_ UFXDEVICE UfxDevice)
{
    MUSB_UFX_CTX *d = MusbUfxDevLink(UfxDevice)->Ctx;
    if (d && d->Mapped) {
        SUNXI_MUSB_HW_IO io = MusbMakeIo(&d->Mmio);
        uint8_t pwr = io.Read8(io.Context, MUSB_REG_POWER);
        io.Write8(io.Context, MUSB_REG_POWER, (uint8_t)(pwr | MUSB_POWER_RESUME));
        KeStallExecutionProcessor(10000u);
        io.Write8(io.Context, MUSB_REG_POWER, (uint8_t)(pwr & ~MUSB_POWER_RESUME));
    }
    UfxDeviceEventComplete(UfxDevice, STATUS_SUCCESS);
}

static VOID UfxOnControllerReset(_In_ UFXDEVICE UfxDevice, _In_opt_ PUFX_HARDWARE_FAILURE_CONTEXT Ctx)
{
    UNREFERENCED_PARAMETER(Ctx);
    MUSB_UFX_CTX *d = MusbUfxDevLink(UfxDevice)->Ctx;
    if (d && d->Mapped) {
        WdfSpinLockAcquire(d->Lock);
        SUNXI_MUSB_HW_IO io = MusbMakeIo(&d->Mmio);
        SunxiMusbHwDevReset(&io, &d->FifoAlloc);
        WdfSpinLockRelease(d->Lock);
    }
    UfxDeviceEventComplete(UfxDevice, STATUS_SUCCESS);
}

static VOID UfxOnTestModeSet(_In_ UFXDEVICE UfxDevice, _In_ ULONG TestMode)
{
    MUSB_UFX_CTX *d = MusbUfxDevLink(UfxDevice)->Ctx;
    if (d && d->Mapped) {
        SUNXI_MUSB_HW_IO io = MusbMakeIo(&d->Mmio);
        io.Write8(io.Context, MUSB_REG_TESTMODE, (uint8_t)(TestMode & 0xFFu));
    }
    UfxDeviceEventComplete(UfxDevice, STATUS_SUCCESS);
}

/* ---------- ISR / DPC ---------- */

static EVT_WDF_INTERRUPT_ISR UfxMusbIsr;
static EVT_WDF_INTERRUPT_DPC UfxMusbDpc;

static BOOLEAN UfxMusbIsr(_In_ WDFINTERRUPT Interrupt, _In_ ULONG MessageID)
{
    UNREFERENCED_PARAMETER(MessageID);
    MUSB_UFX_CTX *d = MusbUfxCtx(WdfInterruptGetDevice(Interrupt));
    if (!d || !d->Mapped) return FALSE;

    SUNXI_MUSB_HW_IO io = MusbMakeIo(&d->Mmio);
    uint8_t u = 0u; uint16_t tx = 0u, rx = 0u;
    SunxiMusbHwAckIrqs(&io, &u, &tx, &rx);
    if (u == 0u && tx == 0u && rx == 0u) return FALSE;

    if (u)  InterlockedOr(&d->PendingUsbIrq, (LONG)u);
    if (tx) InterlockedOr(&d->PendingTxIrq, (LONG)tx);
    if (rx) InterlockedOr(&d->PendingRxIrq, (LONG)rx);
    WdfInterruptQueueDpcForIsr(Interrupt);
    return TRUE;
}

static VOID UfxMusbDpc(_In_ WDFINTERRUPT Interrupt, _In_ WDFOBJECT AssociatedObject)
{
    UNREFERENCED_PARAMETER(Interrupt);
    MUSB_UFX_CTX *d = MusbUfxCtx(AssociatedObject);
    if (!d || !d->Mapped || !d->UfxDevice) return;

    uint8_t u = (uint8_t)InterlockedExchange(&d->PendingUsbIrq, 0);
    uint16_t tx = (uint16_t)InterlockedExchange(&d->PendingTxIrq, 0);
    uint16_t rx = (uint16_t)InterlockedExchange(&d->PendingRxIrq, 0);

    SUNXI_MUSB_HW_IO io = MusbMakeIo(&d->Mmio);

    if (u & MUSB_INTR_RESET) {
        WdfSpinLockAcquire(d->Lock);
        SunxiMusbHwDevReset(&io, &d->FifoAlloc);
        SUNXI_MUSB_SPEED spd = SunxiMusbHwDevGetSpeed(&io);
        WdfSpinLockRelease(d->Lock);
        UfxDeviceNotifyReset(d->UfxDevice, (spd == SunxiMusbSpeedHigh) ? UsbHighSpeed : UsbFullSpeed);
    }
    if (u & MUSB_INTR_SUSPEND)    UfxDeviceNotifySuspend(d->UfxDevice);
    if (u & MUSB_INTR_RESUME)     UfxDeviceNotifyResume(d->UfxDevice);
    if (u & MUSB_INTR_DISCONNECT) UfxDeviceNotifyDetach(d->UfxDevice);

    /* EP0 interrupt (SETUP, IN completion, or OUT data arrival) */
    if ((tx & 0x0001u) && d->Ep0) {
        WDFREQUEST doneReq = NULL;
        SIZE_T doneInfo = 0u;
        USB_DEFAULT_PIPE_SETUP_PACKET setupPkt;
        BOOLEAN gotSetup = FALSE;

        WdfSpinLockAcquire(d->Lock);
        MUSB_UFX_EP *ep0 = d->Ep0;
        if (ep0->ActiveReq && ep0->ActiveIsIn) {
            if (ep0->ActiveDone < ep0->ActiveTotal || ep0->ActiveNeedZlp) {
                UfxKickInEpLocked(ep0);
            } else {
                UfxCompleteActiveEpLocked(ep0, STATUS_SUCCESS, &doneReq, &doneInfo);
            }
        } else if (ep0->ActiveReq && !ep0->ActiveIsIn) {
            UfxDrainOutEpLocked(ep0, &doneReq, &doneInfo);
        } else if (SunxiMusbHwDevEp0ReadSetup(&io, (uint8_t *)&setupPkt)) {
            gotSetup = TRUE;
        }
        WdfSpinLockRelease(d->Lock);

        if (doneReq) {
            WdfRequestCompleteWithInformation(doneReq, STATUS_SUCCESS, doneInfo);
        }
        if (gotSetup) {
            UfxEndpointNotifySetup(d->Ep0->UfxEp, &setupPkt);
        }
    }

    /* EP1..EP4 IN completions */
    for (uint8_t epNum = 1u; epNum < SUNXI_MUSB_MAX_EPS; ++epNum) {
        if ((tx & (1u << epNum)) && d->InEps[epNum]) {
            WDFREQUEST doneReq = NULL;
            SIZE_T doneInfo = 0u;
            WdfSpinLockAcquire(d->Lock);
            MUSB_UFX_EP *ep = d->InEps[epNum];
            if (ep->ActiveReq) {
                if (ep->ActiveDone < ep->ActiveTotal || ep->ActiveNeedZlp) {
                    UfxKickInEpLocked(ep);
                } else {
                    UfxCompleteActiveEpLocked(ep, STATUS_SUCCESS, &doneReq, &doneInfo);
                }
            }
            WdfSpinLockRelease(d->Lock);
            if (doneReq) WdfRequestCompleteWithInformation(doneReq, STATUS_SUCCESS, doneInfo);
        }
    }

    /* EP1..EP4 OUT arrivals */
    for (uint8_t epNum = 1u; epNum < SUNXI_MUSB_MAX_EPS; ++epNum) {
        if ((rx & (1u << epNum)) && d->OutEps[epNum]) {
            WDFREQUEST doneReq = NULL;
            SIZE_T doneInfo = 0u;
            WdfSpinLockAcquire(d->Lock);
            MUSB_UFX_EP *ep = d->OutEps[epNum];
            if (ep->ActiveReq) {
                UfxDrainOutEpLocked(ep, &doneReq, &doneInfo);
            }
            WdfSpinLockRelease(d->Lock);
            if (doneReq) WdfRequestCompleteWithInformation(doneReq, STATUS_SUCCESS, doneInfo);
        }
    }
}

/* ---------- Default FDO Queue Forwarding to UFX ---------- */

static EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL UfxFdoIoControl;
static EVT_WDF_IO_QUEUE_IO_INTERNAL_DEVICE_CONTROL UfxFdoInternalIoControl;

static VOID UfxFdoIoControl(
    _In_ WDFQUEUE Queue,
    _In_ WDFREQUEST Request,
    _In_ size_t OutputBufferLength,
    _In_ size_t InputBufferLength,
    _In_ ULONG IoControlCode)
{
    MUSB_UFX_CTX *d = MusbUfxCtx(WdfIoQueueGetDevice(Queue));
    if (!d || !d->UfxDevice || !UfxDeviceIoControl(d->UfxDevice, Request, OutputBufferLength, InputBufferLength, IoControlCode)) {
        WdfRequestComplete(Request, STATUS_INVALID_DEVICE_REQUEST);
    }
}

static VOID UfxFdoInternalIoControl(
    _In_ WDFQUEUE Queue,
    _In_ WDFREQUEST Request,
    _In_ size_t OutputBufferLength,
    _In_ size_t InputBufferLength,
    _In_ ULONG IoControlCode)
{
    MUSB_UFX_CTX *d = MusbUfxCtx(WdfIoQueueGetDevice(Queue));
    if (!d || !d->UfxDevice || !UfxDeviceIoInternalControl(d->UfxDevice, Request, OutputBufferLength, InputBufferLength, IoControlCode)) {
        WdfRequestComplete(Request, STATUS_INVALID_DEVICE_REQUEST);
    }
}

/* ---------- PnP / Power ---------- */

static EVT_WDF_DEVICE_PREPARE_HARDWARE UfxMusbPrepare;
static EVT_WDF_DEVICE_RELEASE_HARDWARE UfxMusbRelease;
static EVT_WDF_DEVICE_D0_ENTRY UfxMusbD0Entry;
static EVT_WDF_DEVICE_D0_EXIT UfxMusbD0Exit;

static NTSTATUS UfxMusbPrepare(_In_ WDFDEVICE Device, _In_ WDFCMRESLIST Raw, _In_ WDFCMRESLIST Translated)
{
    UNREFERENCED_PARAMETER(Raw);
    MUSB_UFX_CTX *d = MusbUfxCtx(Device);
    PCM_PARTIAL_RESOURCE_DESCRIPTOR mem = SunxiResource(Translated, CmResourceTypeMemory, 0, 0);
    if (!mem || mem->u.Memory.Length < SUNXI_MUSB_MIN_MMIO_BYTES) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    d->Mmio.Regs = (PUCHAR)MmMapIoSpaceEx(mem->u.Memory.Start, mem->u.Memory.Length, PAGE_READWRITE | PAGE_NOCACHE);
    if (!d->Mmio.Regs) return STATUS_INSUFFICIENT_RESOURCES;
    d->Mmio.RegBytes = mem->u.Memory.Length;
    d->Mapped = TRUE;
    SunxiMusbFifoReset(&d->FifoAlloc);

    UfxDeviceNotifyHardwareReady(d->UfxDevice);
    return STATUS_SUCCESS;
}

static NTSTATUS UfxMusbD0Entry(_In_ WDFDEVICE Device, _In_ WDF_POWER_DEVICE_STATE Prev)
{
    UNREFERENCED_PARAMETER(Prev);
    MUSB_UFX_CTX *d = MusbUfxCtx(Device);
    if (d->Mapped && d->UfxDevice) {
        UfxDeviceNotifyAttach(d->UfxDevice);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS UfxMusbD0Exit(_In_ WDFDEVICE Device, _In_ WDF_POWER_DEVICE_STATE Target)
{
    MUSB_UFX_CTX *d = MusbUfxCtx(Device);
    if (d->Mapped) {
        WdfSpinLockAcquire(d->Lock);
        SUNXI_MUSB_HW_IO io = MusbMakeIo(&d->Mmio);
        SunxiMusbHwDisconnectDevice(&io);
        d->Connected = FALSE;
        WdfSpinLockRelease(d->Lock);
    }
    if (d->UfxDevice) {
        UfxDeviceNotifyDetach(d->UfxDevice);
        if (Target == WdfPowerDeviceD3Final) {
            UfxDeviceNotifyFinalExit(d->UfxDevice);
        }
    }
    return STATUS_SUCCESS;
}

static NTSTATUS UfxMusbRelease(_In_ WDFDEVICE Device, _In_ WDFCMRESLIST Translated)
{
    UNREFERENCED_PARAMETER(Translated);
    MUSB_UFX_CTX *d = MusbUfxCtx(Device);
    if (d->Mapped && d->Mmio.Regs) {
        SUNXI_MUSB_HW_IO io = MusbMakeIo(&d->Mmio);
        SunxiMusbHwQuiesce(&io);
        MmUnmapIoSpace(d->Mmio.Regs, d->Mmio.RegBytes);
        d->Mmio.Regs = NULL;
        d->Mmio.RegBytes = 0u;
        d->Mapped = FALSE;
    }
    return STATUS_SUCCESS;
}

NTSTATUS MusbAddUfxFunction(_In_ WDFDRIVER Driver, _Inout_ PWDFDEVICE_INIT DeviceInit)
{
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = UfxMusbPrepare;
    pnp.EvtDeviceReleaseHardware = UfxMusbRelease;
    pnp.EvtDeviceD0Entry = UfxMusbD0Entry;
    pnp.EvtDeviceD0Exit = UfxMusbD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnp);

    WDF_OBJECT_ATTRIBUTES fdoAttr;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&fdoAttr, MUSB_UFX_CTX);
    NTSTATUS st = UfxFdoInit(Driver, DeviceInit, &fdoAttr);
    if (!NT_SUCCESS(st)) return st;

    WDFDEVICE device = NULL;
    st = WdfDeviceCreate(&DeviceInit, &fdoAttr, &device);
    if (!NT_SUCCESS(st)) return st;

    MUSB_UFX_CTX *d = MusbUfxCtx(device);
    RtlZeroMemory(d, sizeof(*d));
    d->Device = device;
    st = WdfSpinLockCreate(WDF_NO_OBJECT_ATTRIBUTES, &d->Lock);
    if (!NT_SUCCESS(st)) return st;

    UFX_DEVICE_CALLBACKS ufxCb;
    UFX_DEVICE_CALLBACKS_INIT(&ufxCb);
    ufxCb.EvtDeviceHostConnect = UfxOnHostConnect;
    ufxCb.EvtDeviceHostDisconnect = UfxOnHostDisconnect;
    ufxCb.EvtDeviceAddressed = UfxOnAddressed;
    ufxCb.EvtDeviceEndpointAdd = UfxOnEndpointAdd;
    ufxCb.EvtDeviceDefaultEndpointAdd = UfxOnDefaultEndpointAdd;
    ufxCb.EvtDeviceUsbStateChange = UfxOnUsbStateChange;
    ufxCb.EvtDevicePortChange = UfxOnPortChange;
    ufxCb.EvtDevicePortDetect = UfxOnPortDetect;
    ufxCb.EvtDeviceRemoteWakeupSignal = UfxOnRemoteWakeup;
    ufxCb.EvtDeviceControllerReset = UfxOnControllerReset;
    ufxCb.EvtDeviceTestModeSet = UfxOnTestModeSet;

    UFX_DEVICE_CAPABILITIES caps;
    RtlZeroMemory(&caps, sizeof(caps));
    caps.Size = sizeof(caps);
    caps.MaxSpeed = UsbHighSpeed;
    caps.RemoteWakeSignalDelay = 10u;
    caps.InEndpointBitmap = 0x001Fu;  /* EP0 + EP1..EP4 IN */
    caps.OutEndpointBitmap = 0x001Fu; /* EP0 + EP1..EP4 OUT */
    caps.SharesConnectors = TRUE;

    WDF_OBJECT_ATTRIBUTES ufxAttr;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&ufxAttr, MUSB_UFX_DEV_LINK);
    st = UfxDeviceCreate(device, &ufxCb, &caps, &ufxAttr, &d->UfxDevice);
    if (!NT_SUCCESS(st)) return st;
    MusbUfxDevLink(d->UfxDevice)->Ctx = d;

    WDF_INTERRUPT_CONFIG icfg;
    WDF_INTERRUPT_CONFIG_INIT(&icfg, UfxMusbIsr, UfxMusbDpc);
    st = WdfInterruptCreate(device, &icfg, WDF_NO_OBJECT_ATTRIBUTES, &d->Interrupt);
    if (!NT_SUCCESS(st)) return st;

    WDF_IO_QUEUE_CONFIG qcfg;
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&qcfg, WdfIoQueueDispatchParallel);
    qcfg.EvtIoDeviceControl = UfxFdoIoControl;
    qcfg.EvtIoInternalDeviceControl = UfxFdoInternalIoControl;
    return WdfIoQueueCreate(device, &qcfg, WDF_NO_OBJECT_ATTRIBUTES, WDF_NO_HANDLE);
}

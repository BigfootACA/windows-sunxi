/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * UCX 1.4 USB 2.0 High-Speed Host Controller personality for sunxi_musb.sys.
 *
 * Implements a 1-port USB 2.0 Root Hub, device addressing (SET_ADDRESS),
 * dynamic endpoint configuration, babble/VBUS-error recovery, and
 * Control/Bulk/Interrupt URB transfers over Mentor MUSB Host mode.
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

struct _MUSB_UCX_EP;

typedef struct _MUSB_UCX_CTX {
    WDFDEVICE             Device;
    UCXCONTROLLER         Controller;
    UCXROOTHUB            RootHub;
    WDFINTERRUPT          Interrupt;
    KMUTEX                HwLock;
    WDFSPINLOCK           PortLock;
    KEVENT                WorkDrainEvent;
    LONG                  ActiveWorkItems;
    WDFWORKITEM           PortResetWork;
    WDFREQUEST            PendingPortResetReq;
    WDFWORKITEM           CtrlResetWork;
    WDFWORKITEM           BabbleWork;
    SUNXI_MUSB_MMIO       Mmio;
    SUNXI_MUSB_FIFO_ALLOC FifoAlloc;
    WDFREQUEST            PendingRhIntrReq;
    struct _MUSB_UCX_EP  *ActiveInEp[SUNXI_MUSB_MAX_EPS];
    struct _MUSB_UCX_EP  *ActiveOutEp[SUNXI_MUSB_MAX_EPS];
    uint16_t              HostInFifoBytes[SUNXI_MUSB_MAX_EPS];
    uint16_t              HostOutFifoBytes[SUNXI_MUSB_MAX_EPS];
    USHORT                PortStatus;
    USHORT                PortChange;
    UCHAR                 AddrBitmap[16];
    volatile LONG         PendingUsbIrq;
    BOOLEAN               Mapped;
    BOOLEAN               PoweredUp;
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
    WDFQUEUE      Queue;
    uint8_t       EpNum;
    uint8_t       LocalEp;
    uint8_t       ConfiguredAddr;
    BOOLEAN       IsIn;
    BOOLEAN       NeedReset;
    BOOLEAN       DataToggle;
    BOOLEAN       Purged;
    uint8_t       XferType;
    uint16_t      MaxPacket;
    uint8_t       Interval;
} MUSB_UCX_EP;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(MUSB_UCX_EP, MusbUcxEp)

typedef struct _MUSB_UCX_QCTX {
    MUSB_UCX_EP *Ep;
} MUSB_UCX_QCTX;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(MUSB_UCX_QCTX, MusbUcxQCtx)

typedef struct _MUSB_UCX_WORK_CTX {
    MUSB_UCX_CTX *Hc;
    MUSB_UCX_DEV *Dev;
    MUSB_UCX_EP  *Ep;
    WDFREQUEST    Request;
} MUSB_UCX_WORK_CTX;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(MUSB_UCX_WORK_CTX, MusbUcxWorkCtx)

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

static uint8_t MusbAllocAddrLocked(MUSB_UCX_CTX *hc)
{
    for (uint8_t a = 1u; a <= MUSB_HOST_MAX_ADDR; ++a) {
        if ((hc->AddrBitmap[a >> 3] & (1u << (a & 7u))) == 0u) {
            hc->AddrBitmap[a >> 3] |= (UCHAR)(1u << (a & 7u));
            return a;
        }
    }
    return 0u;
}

static VOID MusbFreeAddrLocked(MUSB_UCX_CTX *hc, uint8_t a)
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

static BOOLEAN MusbBeginDynamicWork(MUSB_UCX_CTX *hc)
{
    BOOLEAN ok = FALSE;
    WdfSpinLockAcquire(hc->PortLock);
    if (hc->PoweredUp && hc->Mapped) {
        if (++hc->ActiveWorkItems == 1) {
            KeClearEvent(&hc->WorkDrainEvent);
        }
        ok = TRUE;
    }
    WdfSpinLockRelease(hc->PortLock);
    return ok;
}

static VOID MusbEndDynamicWork(MUSB_UCX_CTX *hc)
{
    WdfSpinLockAcquire(hc->PortLock);
    if (--hc->ActiveWorkItems == 0) {
        KeSetEvent(&hc->WorkDrainEvent, IO_NO_INCREMENT, FALSE);
    }
    WdfSpinLockRelease(hc->PortLock);
}

static VOID MusbInitHostFifosLocked(MUSB_UCX_CTX *hc)
{
    SUNXI_MUSB_HW_IO io = MusbMakeIo(&hc->Mmio);
    SunxiMusbFifoReset(&hc->FifoAlloc);
    /* Pre-assign non-overlapping 512B-aligned FIFO slots for Host EP1..EP4 TX/RX */
    for (uint8_t ep = 1u; ep < SUNXI_MUSB_MAX_EPS; ++ep) {
        uint8_t szReg = 6u; /* 512B */
        uint16_t txAdd = (uint16_t)(64u + ((uint16_t)(ep - 1u) * 128u));
        uint16_t rxAdd = (uint16_t)(txAdd + 64u);
        io.Write8(io.Context, MUSB_REG_INDEX, ep);
        io.Write8(io.Context, MUSB_REG_TXFIFOSZ, szReg);
        io.Write16(io.Context, MUSB_REG_TXFIFOADD, txAdd);
        io.Write8(io.Context, MUSB_REG_RXFIFOSZ, szReg);
        io.Write16(io.Context, MUSB_REG_RXFIFOADD, rxAdd);
        hc->HostOutFifoBytes[ep] = 512u;
        hc->HostInFifoBytes[ep] = 512u;
    }
    io.Write8(io.Context, MUSB_REG_INDEX, 0u);
    hc->FifoAlloc.NextOffsetUnits8 = (uint16_t)(64u + ((SUNXI_MUSB_MAX_EPS - 1u) * 128u));

    WdfSpinLockAcquire(hc->PortLock);
    for (uint8_t ep = 1u; ep < SUNXI_MUSB_MAX_EPS; ++ep) {
        hc->ActiveInEp[ep] = NULL;
        hc->ActiveOutEp[ep] = NULL;
    }
    WdfSpinLockRelease(hc->PortLock);
}

static VOID MusbTakeRhIntrLocked(MUSB_UCX_CTX *hc, WDFREQUEST *outReq)
{
    *outReq = NULL;
    if (hc->PendingRhIntrReq != NULL) {
        WDFREQUEST req = hc->PendingRhIntrReq;
        hc->PendingRhIntrReq = NULL;
        if (WdfRequestUnmarkCancelable(req) != STATUS_CANCELLED) {
            *outReq = req;
        }
    }
}

static VOID MusbCompleteRhIntrLocked(MUSB_UCX_CTX *hc, WDFREQUEST *outReq)
{
    *outReq = NULL;
    if (hc->PortChange != 0u) {
        MusbTakeRhIntrLocked(hc, outReq);
    }
}

static VOID MusbFinishRhIntr(WDFREQUEST req)
{
    if (!req) return;
    WDF_REQUEST_PARAMETERS params;
    WDF_REQUEST_PARAMETERS_INIT(&params);
    WdfRequestGetParameters(req, &params);
    PURB urb = (PURB)params.Parameters.Others.Arg1;
    NTSTATUS st = STATUS_SUCCESS;
    if (urb && urb->UrbBulkOrInterruptTransfer.TransferBufferLength >= 1u) {
        PUCHAR dst = (PUCHAR)MusbMapTransferBuffer(
            urb->UrbBulkOrInterruptTransfer.TransferBuffer,
            urb->UrbBulkOrInterruptTransfer.TransferBufferMDL);
        if (dst) {
            dst[0] = 0x02u; /* Bit 1 = Port 1 status changed */
            urb->UrbBulkOrInterruptTransfer.TransferBufferLength = 1u;
            urb->UrbHeader.Status = USBD_STATUS_SUCCESS;
        } else {
            urb->UrbBulkOrInterruptTransfer.TransferBufferLength = 0u;
            urb->UrbHeader.Status = USBD_STATUS_INSUFFICIENT_RESOURCES;
            st = STATUS_INSUFFICIENT_RESOURCES;
        }
    }
    WdfRequestComplete(req, st);
}

static EVT_WDF_REQUEST_CANCEL UcxRhIntrCancel;
static VOID UcxRhIntrCancel(_In_ WDFREQUEST Request)
{
    MUSB_UCX_CTX *hc = MusbUcxLink(Request)->Ctx;
    if (hc) {
        WdfSpinLockAcquire(hc->PortLock);
        if (hc->PendingRhIntrReq == Request) {
            hc->PendingRhIntrReq = NULL;
        }
        WdfSpinLockRelease(hc->PortLock);
    }
    WdfRequestComplete(Request, STATUS_CANCELLED);
}

/* ---------- UCX Endpoint Transfer Queue (PASSIVE_LEVEL) ---------- */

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
    if (!ep || !ep->Dev || !hc || IoControlCode != IOCTL_INTERNAL_USB_SUBMIT_URB) {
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
    if (!hc->Mapped || !hc->PoweredUp) {
        urb->UrbHeader.Status = USBD_STATUS_DEVICE_GONE;
        KeReleaseMutex(&hc->HwLock, FALSE);
        WdfRequestComplete(Request, STATUS_DEVICE_NOT_CONNECTED);
        return;
    }

    SUNXI_MUSB_HW_IO io = MusbMakeIo(&hc->Mmio);

    if (urb->UrbHeader.Function == URB_FUNCTION_CONTROL_TRANSFER ||
        urb->UrbHeader.Function == URB_FUNCTION_CONTROL_TRANSFER_EX) {
        struct _URB_CONTROL_TRANSFER *ct = &urb->UrbControlTransfer;
        PUCHAR buf = (PUCHAR)MusbMapTransferBuffer(ct->TransferBuffer, ct->TransferBufferMDL);
        if (ct->TransferBufferLength > 0u && !buf) {
            ct->TransferBufferLength = 0u;
            urb->UrbHeader.Status = USBD_STATUS_INSUFFICIENT_RESOURCES;
            st = STATUS_INSUFFICIENT_RESOURCES;
        } else {
            BOOLEAN isIn = ((ct->TransferFlags & USBD_TRANSFER_DIRECTION_IN) != 0u) ||
                           ((ct->SetupPacket[0] & 0x80u) != 0u);
            WdfSpinLockAcquire(hc->PortLock);
            uint8_t addr = ep->Dev->Address;
            uint16_t ep0Mps = ep->Dev->Ep0MaxPacket ? ep->Dev->Ep0MaxPacket : 64u;
            WdfSpinLockRelease(hc->PortLock);

            uint32_t actual = 0u;
            SUNXI_MUSB_XFER_STATUS xs = SunxiMusbHwHostEp0Transfer(
                &io, addr, ep->Dev->Speed, ep0Mps,
                ct->SetupPacket, buf, ct->TransferBufferLength,
                isIn ? true : false, &actual, 2000u);
            ct->TransferBufferLength = actual;
            urb->UrbHeader.Status = MusbXferToUsbd(xs);
            st = (xs == SunxiMusbXferOk) ? STATUS_SUCCESS : STATUS_UNSUCCESSFUL;
        }
    } else if (urb->UrbHeader.Function == URB_FUNCTION_BULK_OR_INTERRUPT_TRANSFER) {
        struct _URB_BULK_OR_INTERRUPT_TRANSFER *bt = &urb->UrbBulkOrInterruptTransfer;
        PUCHAR buf = (PUCHAR)MusbMapTransferBuffer(bt->TransferBuffer, bt->TransferBufferMDL);
        if (bt->TransferBufferLength > 0u && !buf) {
            bt->TransferBufferLength = 0u;
            urb->UrbHeader.Status = USBD_STATUS_INSUFFICIENT_RESOURCES;
            st = STATUS_INSUFFICIENT_RESOURCES;
        } else {
            WdfSpinLockAcquire(hc->PortLock);
            uint8_t addr = ep->Dev->Address;
            BOOLEAN needReset = ep->NeedReset;
            ep->NeedReset = FALSE;
            MUSB_UCX_EP *curSlot = ep->IsIn ? hc->ActiveInEp[ep->LocalEp] : hc->ActiveOutEp[ep->LocalEp];
            WdfSpinLockRelease(hc->PortLock);

            uint16_t mps = ep->MaxPacket ? ep->MaxPacket : 512u;
            BOOLEAN fifoOk = TRUE;
            if (curSlot != ep || ep->ConfiguredAddr != addr || needReset) {
                /*
                 * Note: never dereference curSlot here (UcxEpCleanup can free
                 * another endpoint concurrently at DISPATCH_LEVEL). Every
                 * endpoint records its own DataToggle right after each transfer.
                 */
                /* Allocate a larger (>512B) FIFO slot at most once per LocalEp/direction */
                uint16_t *slotBytes = ep->IsIn ? &hc->HostInFifoBytes[ep->LocalEp]
                                               : &hc->HostOutFifoBytes[ep->LocalEp];
                if (mps > *slotBytes) {
                    uint8_t szReg = 0u;
                    uint16_t addReg = 0u;
                    if (!SunxiMusbFifoAlloc(&hc->FifoAlloc, mps, false, &szReg, &addReg)) {
                        fifoOk = FALSE;
                    } else {
                        io.Write8(io.Context, MUSB_REG_INDEX, ep->LocalEp);
                        if (ep->IsIn) {
                            io.Write8(io.Context, MUSB_REG_RXFIFOSZ, szReg);
                            io.Write16(io.Context, MUSB_REG_RXFIFOADD, addReg);
                        } else {
                            io.Write8(io.Context, MUSB_REG_TXFIFOSZ, szReg);
                            io.Write16(io.Context, MUSB_REG_TXFIFOADD, addReg);
                        }
                        io.Write8(io.Context, MUSB_REG_INDEX, 0u);
                        *slotBytes = (uint16_t)(8u << (szReg & 0x0Fu));
                    }
                }

                if (fifoOk) {
                    SunxiMusbHwHostSelectEp(
                        &io, ep->LocalEp, addr, ep->EpNum,
                        ep->IsIn ? true : false, ep->XferType, ep->Dev->Speed, mps, ep->Interval,
                        needReset ? true : false);
                    if (needReset) {
                        ep->DataToggle = FALSE;
                    } else if (curSlot != ep) {
                        SunxiMusbHwHostSetToggle(
                            &io, ep->LocalEp, ep->IsIn ? true : false, ep->DataToggle ? true : false);
                    }
                    WdfSpinLockAcquire(hc->PortLock);
                    if (ep->IsIn) hc->ActiveInEp[ep->LocalEp] = ep;
                    else          hc->ActiveOutEp[ep->LocalEp] = ep;
                    ep->ConfiguredAddr = addr;
                    WdfSpinLockRelease(hc->PortLock);
                }
            }

            if (!fifoOk) {
                bt->TransferBufferLength = 0u;
                urb->UrbHeader.Status = USBD_STATUS_INSUFFICIENT_RESOURCES;
                st = STATUS_INSUFFICIENT_RESOURCES;
            } else {
                uint32_t actual = 0u;
                SUNXI_MUSB_XFER_STATUS xs = SunxiMusbHwHostBulkIntrTransfer(
                    &io, ep->LocalEp, mps,
                    ep->IsIn ? true : false, buf, bt->TransferBufferLength, &actual, 2000u);
                ep->DataToggle = SunxiMusbHwHostGetToggle(
                    &io, ep->LocalEp, ep->IsIn ? true : false) ? TRUE : FALSE;
                bt->TransferBufferLength = actual;
                urb->UrbHeader.Status = MusbXferToUsbd(xs);
                st = (xs == SunxiMusbXferOk) ? STATUS_SUCCESS : STATUS_UNSUCCESSFUL;
            }
        }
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
static EVT_UCX_DEFAULT_ENDPOINT_UPDATE UcxDefaultEpUpdate;
static EVT_WDF_OBJECT_CONTEXT_CLEANUP UcxEpCleanup;
static EVT_WDF_OBJECT_CONTEXT_CLEANUP UcxDevCleanup;
static EVT_WDF_WORKITEM UcxEpResetWorkCb;
static EVT_WDF_WORKITEM UcxDevAddressWorkCb;

static VOID UcxEpPurgeDone(_In_ WDFQUEUE Queue, _In_ WDFCONTEXT Context)
{
    UNREFERENCED_PARAMETER(Queue);
    UcxEndpointPurgeComplete((UCXENDPOINT)Context);
}

static VOID UcxEpPurge(_In_ UCXCONTROLLER c, _In_ UCXENDPOINT e)
{
    MUSB_UCX_CTX *hc = MusbUcxLink(c)->Ctx;
    MUSB_UCX_EP *ep = MusbUcxEp(e);
    if (hc && ep) {
        WdfSpinLockAcquire(hc->PortLock);
        ep->Purged = TRUE;
        WdfSpinLockRelease(hc->PortLock);
    }
    if (ep && ep->Queue) {
        WdfIoQueuePurge(ep->Queue, UcxEpPurgeDone, (WDFCONTEXT)e);
    } else {
        UcxEndpointPurgeComplete(e);
    }
}

static VOID UcxEpStart(_In_ UCXCONTROLLER c, _In_ UCXENDPOINT e)
{
    MUSB_UCX_CTX *hc = MusbUcxLink(c)->Ctx;
    MUSB_UCX_EP *ep = MusbUcxEp(e);
    if (hc && ep) {
        WdfSpinLockAcquire(hc->PortLock);
        ep->Purged = FALSE;
        WdfSpinLockRelease(hc->PortLock);
    }
    if (ep && ep->Queue) {
        WdfIoQueueStart(ep->Queue);
    }
}

static VOID UcxEpAbortDone(_In_ WDFQUEUE Queue, _In_ WDFCONTEXT Context)
{
    UCXENDPOINT ucxEp = (UCXENDPOINT)Context;
    MUSB_UCX_EP *ep = MusbUcxEp(ucxEp);
    BOOLEAN purged = FALSE;
    if (ep && ep->Hc) {
        WdfSpinLockAcquire(ep->Hc->PortLock);
        purged = ep->Purged;
        WdfSpinLockRelease(ep->Hc->PortLock);
    }
    if (!purged) {
        WdfIoQueueStart(Queue);
    }
    UcxEndpointAbortComplete(ucxEp);
}

static VOID UcxEpAbort(_In_ UCXCONTROLLER c, _In_ UCXENDPOINT e)
{
    UNREFERENCED_PARAMETER(c);
    MUSB_UCX_EP *ep = MusbUcxEp(e);
    if (ep && ep->Queue) {
        WdfIoQueuePurge(ep->Queue, UcxEpAbortDone, (WDFCONTEXT)e);
    } else {
        UcxEndpointAbortComplete(e);
    }
}

static VOID UcxEpResetWorkCb(_In_ WDFWORKITEM WorkItem)
{
    MUSB_UCX_WORK_CTX *w = MusbUcxWorkCtx(WorkItem);
    MUSB_UCX_CTX *hc = w->Hc;
    MUSB_UCX_EP *ep = w->Ep;
    WDFREQUEST req = w->Request;

    KeWaitForSingleObject(&hc->HwLock, Executive, KernelMode, FALSE, NULL);
    if (hc->Mapped && hc->PoweredUp && ep) {
        SUNXI_MUSB_HW_IO io = MusbMakeIo(&hc->Mmio);
        SunxiMusbHwHostResetEp(&io, ep->LocalEp, ep->IsIn ? true : false);
    }
    KeReleaseMutex(&hc->HwLock, FALSE);

    WdfRequestComplete(req, STATUS_SUCCESS);
    WdfObjectDelete(WorkItem);
    MusbEndDynamicWork(hc);
}

static VOID UcxEpReset(_In_ UCXCONTROLLER c, _In_ UCXENDPOINT e, _In_ WDFREQUEST r)
{
    MUSB_UCX_CTX *hc = MusbUcxLink(c)->Ctx;
    MUSB_UCX_EP *ep = MusbUcxEp(e);
    if (!hc || !ep) {
        WdfRequestComplete(r, STATUS_SUCCESS);
        return;
    }

    WdfSpinLockAcquire(hc->PortLock);
    ep->NeedReset = TRUE;
    WdfSpinLockRelease(hc->PortLock);

    if (!MusbBeginDynamicWork(hc)) {
        WdfRequestComplete(r, STATUS_SUCCESS);
        return;
    }

    WDF_WORKITEM_CONFIG wcfg;
    WDF_WORKITEM_CONFIG_INIT(&wcfg, UcxEpResetWorkCb);
    wcfg.AutomaticSerialization = FALSE;
    WDF_OBJECT_ATTRIBUTES wattr;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&wattr, MUSB_UCX_WORK_CTX);
    wattr.ParentObject = hc->Device;

    WDFWORKITEM wi = NULL;
    NTSTATUS st = WdfWorkItemCreate(&wcfg, &wattr, &wi);
    if (!NT_SUCCESS(st)) {
        MusbEndDynamicWork(hc);
        WdfRequestComplete(r, STATUS_SUCCESS);
        return;
    }

    MUSB_UCX_WORK_CTX *w = MusbUcxWorkCtx(wi);
    w->Hc = hc;
    w->Dev = ep->Dev;
    w->Ep = ep;
    w->Request = r;
    WdfWorkItemEnqueue(wi);
}

static VOID UcxEpOkCancel(_In_ UCXENDPOINT e) { UNREFERENCED_PARAMETER(e); }

static VOID UcxDefaultEpUpdate(_In_ UCXCONTROLLER c, _In_ WDFREQUEST Request)
{
    MUSB_UCX_CTX *hc = MusbUcxLink(c)->Ctx;
    WDF_REQUEST_PARAMETERS params;
    WDF_REQUEST_PARAMETERS_INIT(&params);
    WdfRequestGetParameters(Request, &params);
    PDEFAULT_ENDPOINT_UPDATE upd = (PDEFAULT_ENDPOINT_UPDATE)params.Parameters.Others.Arg1;
    if (hc && upd && upd->DefaultEndpoint && upd->MaxPacketSize > 0u) {
        MUSB_UCX_EP *ep = MusbUcxEp(upd->DefaultEndpoint);
        WdfSpinLockAcquire(hc->PortLock);
        ep->MaxPacket = (uint16_t)upd->MaxPacketSize;
        if (ep->Dev) ep->Dev->Ep0MaxPacket = (uint16_t)upd->MaxPacketSize;
        WdfSpinLockRelease(hc->PortLock);
    }
    WdfRequestComplete(Request, STATUS_SUCCESS);
}

static VOID UcxEpCleanup(_In_ WDFOBJECT Object)
{
    MUSB_UCX_EP *ep = MusbUcxEp(Object);
    MUSB_UCX_CTX *hc = ep ? ep->Hc : NULL;
    if (!hc || ep->LocalEp == 0u || ep->LocalEp >= SUNXI_MUSB_MAX_EPS) return;
    WdfSpinLockAcquire(hc->PortLock);
    if (hc->ActiveInEp[ep->LocalEp] == ep)  hc->ActiveInEp[ep->LocalEp] = NULL;
    if (hc->ActiveOutEp[ep->LocalEp] == ep) hc->ActiveOutEp[ep->LocalEp] = NULL;
    WdfSpinLockRelease(hc->PortLock);
}

static VOID UcxDevCleanup(_In_ WDFOBJECT Object)
{
    MUSB_UCX_DEV *dev = MusbUcxDev(Object);
    MUSB_UCX_CTX *hc = dev ? dev->Hc : NULL;
    if (!hc) return;
    WdfSpinLockAcquire(hc->PortLock);
    if (dev->Address != 0u) {
        MusbFreeAddrLocked(hc, dev->Address);
        dev->Address = 0u;
    }
    WdfSpinLockRelease(hc->PortLock);
}

static NTSTATUS UcxCreateEndpointHelper(
    MUSB_UCX_CTX *hc,
    UCXUSBDEVICE usbDev,
    MUSB_UCX_DEV *dev,
    PUCXENDPOINT_INIT EpInit,
    uint8_t epNum,
    BOOLEAN isIn,
    uint8_t xferType,
    uint16_t maxPacket,
    uint8_t interval)
{
    if (epNum == 0u) {
        UCX_DEFAULT_ENDPOINT_EVENT_CALLBACKS cb;
        UCX_DEFAULT_ENDPOINT_EVENT_CALLBACKS_INIT(
            &cb, UcxEpPurge, UcxEpStart, UcxEpAbort, UcxEpOkCancel, UcxDefaultEpUpdate);
        UcxDefaultEndpointInitSetEventCallbacks(EpInit, &cb);
    } else {
        UCX_ENDPOINT_EVENT_CALLBACKS cb;
        UCX_ENDPOINT_EVENT_CALLBACKS_INIT(
            &cb, UcxEpPurge, UcxEpStart, UcxEpAbort, UcxEpReset, UcxEpOkCancel, NULL, NULL, NULL);
        UcxEndpointInitSetEventCallbacks(EpInit, &cb);
    }

    WDF_OBJECT_ATTRIBUTES attr;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, MUSB_UCX_EP);
    attr.EvtCleanupCallback = UcxEpCleanup;
    UCXENDPOINT epHandle = NULL;
    NTSTATUS st = UcxEndpointCreate(usbDev, &EpInit, &attr, &epHandle);
    if (!NT_SUCCESS(st)) return st;

    MUSB_UCX_EP *ep = MusbUcxEp(epHandle);
    RtlZeroMemory(ep, sizeof(*ep));
    ep->Hc = hc;
    ep->Dev = dev;
    ep->EpNum = epNum;
    ep->LocalEp = (epNum == 0u) ? 0u : (uint8_t)(((epNum - 1u) % (SUNXI_MUSB_MAX_EPS - 1u)) + 1u);
    ep->IsIn = isIn;
    ep->NeedReset = TRUE;
    ep->XferType = xferType;
    ep->MaxPacket = maxPacket ? maxPacket : 64u;
    ep->Interval = interval;

    WDF_IO_QUEUE_CONFIG qcfg;
    WDF_IO_QUEUE_CONFIG_INIT(&qcfg, WdfIoQueueDispatchSequential);
    qcfg.PowerManaged = WdfFalse;
    qcfg.EvtIoInternalDeviceControl = UcxEpUrbIoControl;
    WDF_OBJECT_ATTRIBUTES qattr;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&qattr, MUSB_UCX_QCTX);
    qattr.ParentObject = epHandle;
    qattr.ExecutionLevel = WdfExecutionLevelPassive;
    WDFQUEUE q = NULL;
    st = WdfIoQueueCreate(hc->Device, &qcfg, &qattr, &q);
    if (!NT_SUCCESS(st)) return st;
    MusbUcxQCtx(q)->Ep = ep;
    ep->Queue = q;
    UcxEndpointSetWdfIoQueue(epHandle, q);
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
    return UcxCreateEndpointHelper(hc, u, dev, EpInit, 0u, TRUE, 0u, dev->Ep0MaxPacket, 0u);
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
    if (!Desc) return STATUS_INVALID_PARAMETER;
    MUSB_UCX_CTX *hc = MusbUcxLink(c)->Ctx;
    MUSB_UCX_DEV *dev = MusbUcxDev(u);
    uint8_t epNum = (uint8_t)(Desc->bEndpointAddress & 0x0Fu);
    BOOLEAN isIn = ((Desc->bEndpointAddress & 0x80u) != 0u);
    return UcxCreateEndpointHelper(
        hc, u, dev, EpInit, epNum, isIn,
        (uint8_t)(Desc->bmAttributes & 0x03u),
        (uint16_t)(Desc->wMaxPacketSize & 0x07FFu),
        Desc->bInterval);
}

static VOID UcxDevAddressWorkCb(_In_ WDFWORKITEM WorkItem)
{
    MUSB_UCX_WORK_CTX *w = MusbUcxWorkCtx(WorkItem);
    MUSB_UCX_CTX *hc = w->Hc;
    MUSB_UCX_DEV *dev = w->Dev;
    WDFREQUEST req = w->Request;
    NTSTATUS st = STATUS_DEVICE_NOT_READY;

    KeWaitForSingleObject(&hc->HwLock, Executive, KernelMode, FALSE, NULL);
    if (hc->Mapped && hc->PoweredUp && dev) {
        WdfSpinLockAcquire(hc->PortLock);
        uint8_t addr = dev->Address ? dev->Address : MusbAllocAddrLocked(hc);
        uint8_t prevAddr = dev->Address;
        uint16_t ep0Mps = dev->Ep0MaxPacket ? dev->Ep0MaxPacket : 64u;
        WdfSpinLockRelease(hc->PortLock);

        if (addr == 0u) {
            st = STATUS_INSUFFICIENT_RESOURCES;
        } else {
            uint8_t setup[8] = { 0x00u, 0x05u, addr, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u };
            SUNXI_MUSB_HW_IO io = MusbMakeIo(&hc->Mmio);
            SUNXI_MUSB_XFER_STATUS xs = SunxiMusbHwHostEp0Transfer(
                &io, 0u, dev->Speed, ep0Mps,
                setup, NULL, 0u, false, NULL, 2000u);
            WdfSpinLockAcquire(hc->PortLock);
            if (xs == SunxiMusbXferOk) {
                dev->Address = addr;
                st = STATUS_SUCCESS;
            } else {
                if (prevAddr != addr) MusbFreeAddrLocked(hc, addr);
                st = STATUS_IO_DEVICE_ERROR;
            }
            WdfSpinLockRelease(hc->PortLock);
            if (NT_SUCCESS(st)) {
                WDF_REQUEST_PARAMETERS rparams;
                WDF_REQUEST_PARAMETERS_INIT(&rparams);
                WdfRequestGetParameters(req, &rparams);
                PUSBDEVICE_ADDRESS rarg = (PUSBDEVICE_ADDRESS)rparams.Parameters.Others.Arg1;
                if (rarg) rarg->Address = addr;
            }
        }
    }
    KeReleaseMutex(&hc->HwLock, FALSE);

    WdfRequestComplete(req, st);
    WdfObjectDelete(WorkItem);
    MusbEndDynamicWork(hc);
}

static VOID UcxDevAddress(_In_ UCXCONTROLLER c, _In_ WDFREQUEST Request)
{
    MUSB_UCX_CTX *hc = MusbUcxLink(c)->Ctx;
    WDF_REQUEST_PARAMETERS params;
    WDF_REQUEST_PARAMETERS_INIT(&params);
    WdfRequestGetParameters(Request, &params);
    PUSBDEVICE_ADDRESS arg = (PUSBDEVICE_ADDRESS)params.Parameters.Others.Arg1;
    MUSB_UCX_DEV *dev = (arg && arg->UsbDevice) ? MusbUcxDev(arg->UsbDevice) : NULL;

    if (!hc || !dev) {
        WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return;
    }
    if (!MusbBeginDynamicWork(hc)) {
        WdfRequestComplete(Request, STATUS_DEVICE_NOT_READY);
        return;
    }

    WDF_WORKITEM_CONFIG wcfg;
    WDF_WORKITEM_CONFIG_INIT(&wcfg, UcxDevAddressWorkCb);
    wcfg.AutomaticSerialization = FALSE;
    WDF_OBJECT_ATTRIBUTES wattr;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&wattr, MUSB_UCX_WORK_CTX);
    wattr.ParentObject = hc->Device;

    WDFWORKITEM wi = NULL;
    NTSTATUS st = WdfWorkItemCreate(&wcfg, &wattr, &wi);
    if (!NT_SUCCESS(st)) {
        MusbEndDynamicWork(hc);
        WdfRequestComplete(Request, st);
        return;
    }

    MUSB_UCX_WORK_CTX *w = MusbUcxWorkCtx(wi);
    w->Hc = hc;
    w->Dev = dev;
    w->Ep = NULL;
    w->Request = Request;
    WdfWorkItemEnqueue(wi);
}

static VOID UcxDevEpsConfig(_In_ UCXCONTROLLER c, _In_ WDFREQUEST Request)
{
    MUSB_UCX_CTX *hc = MusbUcxLink(c)->Ctx;
    WDF_REQUEST_PARAMETERS params;
    WDF_REQUEST_PARAMETERS_INIT(&params);
    WdfRequestGetParameters(Request, &params);
    PENDPOINTS_CONFIGURE cfg = (PENDPOINTS_CONFIGURE)params.Parameters.Others.Arg1;
    if (hc && cfg) {
        WdfSpinLockAcquire(hc->PortLock);
        for (ULONG i = 0u; i < cfg->EndpointsToEnableCount; ++i) {
            MUSB_UCX_EP *ep = MusbUcxEp(cfg->EndpointsToEnable[i]);
            if (ep) ep->NeedReset = TRUE;
        }
        WdfSpinLockRelease(hc->PortLock);
    }
    WdfRequestComplete(Request, STATUS_SUCCESS);
}

static VOID UcxDevEnable(_In_ UCXCONTROLLER c, _In_ WDFREQUEST Request)
{
    UNREFERENCED_PARAMETER(c);
    WdfRequestComplete(Request, STATUS_SUCCESS);
}

static VOID UcxDevForgetAddr(MUSB_UCX_CTX *hc, UCXUSBDEVICE usbDev)
{
    if (!hc || !usbDev) return;
    MUSB_UCX_DEV *dev = MusbUcxDev(usbDev);
    WdfSpinLockAcquire(hc->PortLock);
    if (dev->Address != 0u) {
        MusbFreeAddrLocked(hc, dev->Address);
        dev->Address = 0u;
    }
    WdfSpinLockRelease(hc->PortLock);
}

static VOID UcxDevDisable(_In_ UCXCONTROLLER c, _In_ WDFREQUEST Request)
{
    MUSB_UCX_CTX *hc = MusbUcxLink(c)->Ctx;
    WDF_REQUEST_PARAMETERS params;
    WDF_REQUEST_PARAMETERS_INIT(&params);
    WdfRequestGetParameters(Request, &params);
    PUSBDEVICE_DISABLE arg = (PUSBDEVICE_DISABLE)params.Parameters.Others.Arg1;
    if (arg && arg->UsbDevice) UcxDevForgetAddr(hc, arg->UsbDevice);
    WdfRequestComplete(Request, STATUS_SUCCESS);
}

static VOID UcxDevReset(_In_ UCXCONTROLLER c, _In_ WDFREQUEST Request)
{
    MUSB_UCX_CTX *hc = MusbUcxLink(c)->Ctx;
    WDF_REQUEST_PARAMETERS params;
    WDF_REQUEST_PARAMETERS_INIT(&params);
    WdfRequestGetParameters(Request, &params);
    PUSBDEVICE_RESET arg = (PUSBDEVICE_RESET)params.Parameters.Others.Arg1;
    if (arg && arg->UsbDevice) UcxDevForgetAddr(hc, arg->UsbDevice);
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
    attr.EvtCleanupCallback = UcxDevCleanup;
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

/* ---------- Root Hub Callbacks & Passive WorkItems ---------- */

static EVT_WDF_WORKITEM UcxPortResetWorkCb;
static EVT_WDF_WORKITEM UcxCtrlResetWorkCb;
static EVT_WDF_WORKITEM UcxBabbleWorkCb;

static VOID UcxPortResetWorkCb(_In_ WDFWORKITEM WorkItem)
{
    MUSB_UCX_CTX *hc = MusbUcxLink(WorkItem)->Ctx;
    if (!hc) return;

    WDFREQUEST req = NULL;
    WdfSpinLockAcquire(hc->PortLock);
    req = hc->PendingPortResetReq;
    hc->PendingPortResetReq = NULL;
    WdfSpinLockRelease(hc->PortLock);

    BOOLEAN didReset = FALSE;
    KeWaitForSingleObject(&hc->HwLock, Executive, KernelMode, FALSE, NULL);
    if (hc->Mapped && hc->PoweredUp) {
        SUNXI_MUSB_HW_IO io = MusbMakeIo(&hc->Mmio);
        SunxiMusbHwHostPortReset(&io, true);
        LARGE_INTEGER delay;
        delay.QuadPart = -500000LL; /* 50 ms USB 2.0 root-port reset */
        KeDelayExecutionThread(KernelMode, FALSE, &delay);
        SunxiMusbHwHostPortReset(&io, false);
        didReset = TRUE;
    }
    KeReleaseMutex(&hc->HwLock, FALSE);

    WDFREQUEST intrReq = NULL;
    BOOLEAN notifyHub = FALSE;
    WdfSpinLockAcquire(hc->PortLock);
    hc->PortStatus &= (USHORT)(~0x0010u & 0xFFFFu); /* Clear PORT_RESET */
    if (didReset) {
        hc->PortStatus |= 0x0002u; /* PORT_ENABLE */
        hc->PortChange |= 0x0010u; /* C_PORT_RESET */
        MusbCompleteRhIntrLocked(hc, &intrReq);
        notifyHub = (intrReq == NULL);
    }
    WdfSpinLockRelease(hc->PortLock);

    if (req) {
        WDF_REQUEST_PARAMETERS params;
        WDF_REQUEST_PARAMETERS_INIT(&params);
        WdfRequestGetParameters(req, &params);
        PURB urb = (PURB)params.Parameters.Others.Arg1;
        if (urb) urb->UrbHeader.Status = didReset ? USBD_STATUS_SUCCESS : USBD_STATUS_DEVICE_GONE;
        WdfRequestComplete(req, didReset ? STATUS_SUCCESS : STATUS_DEVICE_NOT_CONNECTED);
    }
    if (intrReq) {
        MusbFinishRhIntr(intrReq);
    } else if (notifyHub && hc->RootHub) {
        UcxRootHubPortChanged(hc->RootHub);
    }
}

static VOID UcxCtrlResetWorkCb(_In_ WDFWORKITEM WorkItem)
{
    MUSB_UCX_CTX *hc = MusbUcxLink(WorkItem)->Ctx;
    if (!hc) return;

    KeWaitForSingleObject(&hc->HwLock, Executive, KernelMode, FALSE, NULL);
    if (hc->Mapped && hc->PoweredUp) {
        SUNXI_MUSB_HW_IO io = MusbMakeIo(&hc->Mmio);
        SunxiMusbHwEnterHostMode(&io, true);
        MusbInitHostFifosLocked(hc);
    }
    KeReleaseMutex(&hc->HwLock, FALSE);

    UCX_CONTROLLER_RESET_COMPLETE_INFO info;
    UCX_CONTROLLER_RESET_COMPLETE_INFO_INIT(&info, UcxControllerStateLost, TRUE);
    UcxControllerResetComplete(hc->Controller, &info);
}

static VOID UcxBabbleWorkCb(_In_ WDFWORKITEM WorkItem)
{
    MUSB_UCX_CTX *hc = MusbUcxLink(WorkItem)->Ctx;
    if (!hc) return;

    KeWaitForSingleObject(&hc->HwLock, Executive, KernelMode, FALSE, NULL);
    if (hc->Mapped && hc->PoweredUp) {
        SUNXI_MUSB_HW_IO io = MusbMakeIo(&hc->Mmio);
        SunxiMusbHwHostRecoverBabble(&io);
        WdfSpinLockAcquire(hc->PortLock);
        hc->PortStatus &= (USHORT)(~0x0008u & 0xFFFFu); /* Clear PORT_OVER_CURRENT after recovery */
        for (uint8_t ep = 1u; ep < SUNXI_MUSB_MAX_EPS; ++ep) {
            hc->ActiveInEp[ep] = NULL;
            hc->ActiveOutEp[ep] = NULL;
        }
        WdfSpinLockRelease(hc->PortLock);
    }
    KeReleaseMutex(&hc->HwLock, FALSE);
}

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
    NTSTATUS st = STATUS_SUCCESS;
    USBD_STATUS usbdSt = USBD_STATUS_SUCCESS;

    if (bmReq == 0xA0u && bReq == 0x06u && (wValue >> 8) == 0x29u) {
        /* GET_DESCRIPTOR (USB 2.0 Hub Descriptor) */
        const UCHAR hubDesc[9] = { 9u, 0x29u, 1u, 0x00u, 0x00u, 50u, 0u, 0x00u, 0xFFu };
        ULONG copy = (bufLen < sizeof(hubDesc)) ? bufLen : (ULONG)sizeof(hubDesc);
        if (copy > 0u && !buf) {
            usbdSt = USBD_STATUS_INSUFFICIENT_RESOURCES;
            st = STATUS_INSUFFICIENT_RESOURCES;
            urb->UrbControlTransfer.TransferBufferLength = 0u;
        } else {
            if (buf && copy) RtlCopyMemory(buf, hubDesc, copy);
            urb->UrbControlTransfer.TransferBufferLength = copy;
        }
    } else if (bmReq == 0xA0u && bReq == 0x00u && bufLen >= 4u) {
        /* GET_HUB_STATUS */
        if (!buf) {
            usbdSt = USBD_STATUS_INSUFFICIENT_RESOURCES;
            st = STATUS_INSUFFICIENT_RESOURCES;
            urb->UrbControlTransfer.TransferBufferLength = 0u;
        } else {
            RtlZeroMemory(buf, 4u);
            urb->UrbControlTransfer.TransferBufferLength = 4u;
        }
    } else if (bmReq == 0xA3u && bReq == 0x00u && bufLen >= 4u) {
        /* GET_PORT_STATUS */
        if (!buf) {
            usbdSt = USBD_STATUS_INSUFFICIENT_RESOURCES;
            st = STATUS_INSUFFICIENT_RESOURCES;
            urb->UrbControlTransfer.TransferBufferLength = 0u;
        } else {
            WdfSpinLockAcquire(hc->PortLock);
            if (hc->Mapped && hc->PoweredUp) {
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
        }
    } else if (bmReq == 0x23u && bReq == 0x03u) {
        /* SET_PORT_FEATURE */
        if (wValue == 8u) { /* PORT_POWER */
            WdfSpinLockAcquire(hc->PortLock);
            hc->PortStatus |= 0x0100u;
            WdfSpinLockRelease(hc->PortLock);
        } else if (wValue == 2u) { /* PORT_SUSPEND */
            WdfSpinLockAcquire(hc->PortLock);
            hc->PortStatus |= 0x0004u;
            WdfSpinLockRelease(hc->PortLock);
        } else if (wValue == 4u) { /* PORT_RESET */
            WdfSpinLockAcquire(hc->PortLock);
            if (!hc->PoweredUp || !hc->Mapped) {
                WdfSpinLockRelease(hc->PortLock);
                urb->UrbHeader.Status = USBD_STATUS_DEVICE_GONE;
                WdfRequestComplete(Request, STATUS_DEVICE_NOT_CONNECTED);
                return;
            }
            if (hc->PendingPortResetReq != NULL) {
                WdfSpinLockRelease(hc->PortLock);
                urb->UrbHeader.Status = USBD_STATUS_INVALID_PARAMETER;
                WdfRequestComplete(Request, STATUS_DEVICE_BUSY);
                return;
            }
            hc->PortStatus |= 0x0010u; /* PORT_RESET */
            hc->PendingPortResetReq = Request;
            WdfSpinLockRelease(hc->PortLock);
            WdfWorkItemEnqueue(hc->PortResetWork);
            return;
        }
    } else if (bmReq == 0x23u && bReq == 0x01u) {
        /* CLEAR_PORT_FEATURE */
        WdfSpinLockAcquire(hc->PortLock);
        if (wValue == 1u)       hc->PortStatus &= (USHORT)(~0x0002u & 0xFFFFu); /* PORT_ENABLE */
        else if (wValue == 2u)  hc->PortStatus &= (USHORT)(~0x0004u & 0xFFFFu); /* PORT_SUSPEND */
        else if (wValue == 8u)  hc->PortStatus &= (USHORT)(~0x0100u & 0xFFFFu); /* PORT_POWER */
        else if (wValue == 16u) hc->PortChange &= (USHORT)(~0x0001u & 0xFFFFu); /* C_PORT_CONNECTION */
        else if (wValue == 17u) hc->PortChange &= (USHORT)(~0x0002u & 0xFFFFu); /* C_PORT_ENABLE */
        else if (wValue == 18u) hc->PortChange &= (USHORT)(~0x0004u & 0xFFFFu); /* C_PORT_SUSPEND */
        else if (wValue == 19u) hc->PortChange &= (USHORT)(~0x0008u & 0xFFFFu); /* C_PORT_OVER_CURRENT */
        else if (wValue == 20u) hc->PortChange &= (USHORT)(~0x0010u & 0xFFFFu); /* C_PORT_RESET */
        WdfSpinLockRelease(hc->PortLock);
    }

    urb->UrbHeader.Status = usbdSt;
    WdfRequestComplete(Request, st);
}

static VOID UcxRhInterruptTx(_In_ UCXROOTHUB rh, _In_ WDFREQUEST Request)
{
    MUSB_UCX_CTX *hc = MusbUcxLink(rh)->Ctx;
    WDFREQUEST immediate = NULL;

    WdfSpinLockAcquire(hc->PortLock);
    if (!hc->PoweredUp) {
        WdfSpinLockRelease(hc->PortLock);
        WdfRequestComplete(Request, STATUS_CANCELLED);
        return;
    }
    if (hc->PortChange != 0u) {
        immediate = Request;
        WdfSpinLockRelease(hc->PortLock);
        MusbFinishRhIntr(immediate);
        return;
    }
    WdfSpinLockRelease(hc->PortLock);

    WDF_OBJECT_ATTRIBUTES attr;
    MUSB_UCX_LINK *link = NULL;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, MUSB_UCX_LINK);
    NTSTATUS st = WdfObjectAllocateContext(Request, &attr, (PVOID *)&link);
    if ((!NT_SUCCESS(st) && st != STATUS_OBJECT_NAME_EXISTS) || !link) {
        WdfRequestComplete(Request, STATUS_INSUFFICIENT_RESOURCES);
        return;
    }
    link->Ctx = hc;

    WdfSpinLockAcquire(hc->PortLock);
    if (!hc->PoweredUp) {
        WdfSpinLockRelease(hc->PortLock);
        WdfRequestComplete(Request, STATUS_CANCELLED);
        return;
    }
    if (hc->PortChange != 0u) {
        immediate = Request;
        WdfSpinLockRelease(hc->PortLock);
        MusbFinishRhIntr(immediate);
        return;
    }
    if (hc->PendingRhIntrReq != NULL) {
        WdfSpinLockRelease(hc->PortLock);
        WdfRequestComplete(Request, STATUS_DEVICE_BUSY);
        return;
    }
    st = WdfRequestMarkCancelableEx(Request, UcxRhIntrCancel);
    if (!NT_SUCCESS(st)) {
        WdfSpinLockRelease(hc->PortLock);
        WdfRequestComplete(Request, st);
        return;
    }
    hc->PendingRhIntrReq = Request;
    WdfSpinLockRelease(hc->PortLock);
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
    if (hc && hc->CtrlResetWork) {
        WdfWorkItemEnqueue(hc->CtrlResetWork);
        return;
    }
    UCX_CONTROLLER_RESET_COMPLETE_INFO info;
    UCX_CONTROLLER_RESET_COMPLETE_INFO_INIT(&info, UcxControllerStateLost, TRUE);
    UcxControllerResetComplete(c, &info);
}

static NTSTATUS UcxGetFrame(_In_ UCXCONTROLLER c, _Out_ PULONG FrameNumber)
{
    MUSB_UCX_CTX *hc = MusbUcxLink(c)->Ctx;
    if (!hc) {
        if (FrameNumber) *FrameNumber = 0u;
        return STATUS_INVALID_DEVICE_STATE;
    }
    if (FrameNumber) {
        WdfSpinLockAcquire(hc->PortLock);
        *FrameNumber = (hc->Mapped && hc->PoweredUp) ? MusbMmioRead16(&hc->Mmio, MUSB_REG_FRAME) : 0u;
        WdfSpinLockRelease(hc->PortLock);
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
    if (u & (MUSB_INTR_CONNECT | MUSB_INTR_DISCONNECT | MUSB_INTR_RESET | MUSB_INTR_VBUSERROR)) {
        WDFREQUEST intrReq = NULL;
        BOOLEAN notifyHub = FALSE;
        BOOLEAN needBabbleRecovery = FALSE;

        WdfSpinLockAcquire(hc->PortLock);
        if (hc->Mapped && hc->PoweredUp) {
            SUNXI_MUSB_HW_IO io = MusbMakeIo(&hc->Mmio);
            if ((u & (MUSB_INTR_CONNECT | MUSB_INTR_DISCONNECT)) ==
                (MUSB_INTR_CONNECT | MUSB_INTR_DISCONNECT)) {
                if (SunxiMusbHwHostIsConnected(&io)) {
                    hc->PortStatus |= 0x0001u;
                } else {
                    hc->PortStatus &= (USHORT)(~(0x0001u | 0x0002u) & 0xFFFFu);
                }
                hc->PortChange |= 0x0001u;
            } else {
                if (u & MUSB_INTR_CONNECT) {
                    hc->PortStatus |= 0x0001u;
                    hc->PortChange |= 0x0001u;
                }
                if (u & MUSB_INTR_DISCONNECT) {
                    hc->PortStatus &= (USHORT)(~(0x0001u | 0x0002u) & 0xFFFFu);
                    hc->PortChange |= 0x0001u;
                }
            }
            if (u & (MUSB_INTR_RESET | MUSB_INTR_VBUSERROR)) {
                /* Host mode RESET IRQ indicates Babble; VBUSERROR drops host session */
                hc->PortStatus &= (USHORT)(~0x0002u & 0xFFFFu); /* Clear PORT_ENABLE */
                hc->PortChange |= 0x0002u;                      /* C_PORT_ENABLE */
                if (!SunxiMusbHwHostIsConnected(&io)) {
                    hc->PortStatus &= (USHORT)(~0x0001u & 0xFFFFu);
                    hc->PortChange |= 0x0001u;                  /* C_PORT_CONNECTION */
                }
                if (u & MUSB_INTR_VBUSERROR) {
                    hc->PortStatus |= 0x0008u;                  /* PORT_OVER_CURRENT */
                    hc->PortChange |= 0x0008u;                  /* C_PORT_OVER_CURRENT */
                }
                needBabbleRecovery = TRUE;
            }
            MusbCompleteRhIntrLocked(hc, &intrReq);
            notifyHub = (intrReq == NULL && hc->PortChange != 0u);
        }
        WdfSpinLockRelease(hc->PortLock);

        if (needBabbleRecovery && hc->BabbleWork) {
            WdfWorkItemEnqueue(hc->BabbleWork);
        }
        if (intrReq) {
            MusbFinishRhIntr(intrReq);
        } else if (notifyHub && hc->RootHub) {
            UcxRootHubPortChanged(hc->RootHub);
        }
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

    PUCHAR regs = (PUCHAR)MmMapIoSpaceEx(mem->u.Memory.Start, mem->u.Memory.Length, PAGE_READWRITE | PAGE_NOCACHE);
    if (!regs) return STATUS_INSUFFICIENT_RESOURCES;

    KeWaitForSingleObject(&hc->HwLock, Executive, KernelMode, FALSE, NULL);
    WdfSpinLockAcquire(hc->PortLock);
    hc->Mmio.Regs = regs;
    hc->Mmio.RegBytes = mem->u.Memory.Length;
    hc->Mapped = TRUE;
    WdfSpinLockRelease(hc->PortLock);
    MusbInitHostFifosLocked(hc);
    KeReleaseMutex(&hc->HwLock, FALSE);
    return STATUS_SUCCESS;
}

static NTSTATUS UcxMusbD0Entry(_In_ WDFDEVICE Device, _In_ WDF_POWER_DEVICE_STATE Prev)
{
    UNREFERENCED_PARAMETER(Prev);
    MUSB_UCX_CTX *hc = MusbUcxCtx(Device);
    KeWaitForSingleObject(&hc->HwLock, Executive, KernelMode, FALSE, NULL);
    WdfSpinLockAcquire(hc->PortLock);
    hc->PoweredUp = TRUE;
    WdfSpinLockRelease(hc->PortLock);
    if (hc->Mapped) {
        SUNXI_MUSB_HW_IO io = MusbMakeIo(&hc->Mmio);
        SunxiMusbHwEnterHostMode(&io, true);
        MusbInitHostFifosLocked(hc);
    }
    KeReleaseMutex(&hc->HwLock, FALSE);
    return STATUS_SUCCESS;
}

static NTSTATUS UcxMusbD0Exit(_In_ WDFDEVICE Device, _In_ WDF_POWER_DEVICE_STATE Target)
{
    UNREFERENCED_PARAMETER(Target);
    MUSB_UCX_CTX *hc = MusbUcxCtx(Device);

    WDFREQUEST rhReq = NULL;
    WdfSpinLockAcquire(hc->PortLock);
    hc->PoweredUp = FALSE;
    MusbTakeRhIntrLocked(hc, &rhReq);
    WdfSpinLockRelease(hc->PortLock);

    if (rhReq) {
        WdfRequestComplete(rhReq, STATUS_CANCELLED);
    }

    if (hc->PortResetWork) WdfWorkItemFlush(hc->PortResetWork);
    if (hc->CtrlResetWork) WdfWorkItemFlush(hc->CtrlResetWork);
    if (hc->BabbleWork)    WdfWorkItemFlush(hc->BabbleWork);
    KeWaitForSingleObject(&hc->WorkDrainEvent, Executive, KernelMode, FALSE, NULL);

    KeWaitForSingleObject(&hc->HwLock, Executive, KernelMode, FALSE, NULL);
    if (hc->Mapped) {
        SUNXI_MUSB_HW_IO io = MusbMakeIo(&hc->Mmio);
        SunxiMusbHwQuiesce(&io);
    }
    WdfSpinLockAcquire(hc->PortLock);
    for (uint8_t ep = 1u; ep < SUNXI_MUSB_MAX_EPS; ++ep) {
        hc->ActiveInEp[ep] = NULL;
        hc->ActiveOutEp[ep] = NULL;
    }
    WdfSpinLockRelease(hc->PortLock);
    KeReleaseMutex(&hc->HwLock, FALSE);
    return STATUS_SUCCESS;
}

static NTSTATUS UcxMusbRelease(_In_ WDFDEVICE Device, _In_ WDFCMRESLIST Translated)
{
    UNREFERENCED_PARAMETER(Translated);
    MUSB_UCX_CTX *hc = MusbUcxCtx(Device);

    WDFREQUEST rhReq = NULL;
    WdfSpinLockAcquire(hc->PortLock);
    hc->PoweredUp = FALSE;
    MusbTakeRhIntrLocked(hc, &rhReq);
    WdfSpinLockRelease(hc->PortLock);
    if (rhReq) WdfRequestComplete(rhReq, STATUS_CANCELLED);

    if (hc->PortResetWork) WdfWorkItemFlush(hc->PortResetWork);
    if (hc->CtrlResetWork) WdfWorkItemFlush(hc->CtrlResetWork);
    if (hc->BabbleWork)    WdfWorkItemFlush(hc->BabbleWork);
    KeWaitForSingleObject(&hc->WorkDrainEvent, Executive, KernelMode, FALSE, NULL);

    PUCHAR regs = NULL;
    SIZE_T regBytes = 0u;
    KeWaitForSingleObject(&hc->HwLock, Executive, KernelMode, FALSE, NULL);
    WdfSpinLockAcquire(hc->PortLock);
    if (hc->Mapped && hc->Mmio.Regs) {
        SUNXI_MUSB_HW_IO io = MusbMakeIo(&hc->Mmio);
        SunxiMusbHwQuiesce(&io);
        regs = hc->Mmio.Regs;
        regBytes = hc->Mmio.RegBytes;
        hc->Mmio.Regs = NULL;
        hc->Mmio.RegBytes = 0u;
        hc->Mapped = FALSE;
    }
    WdfSpinLockRelease(hc->PortLock);
    KeReleaseMutex(&hc->HwLock, FALSE);

    if (regs) {
        MmUnmapIoSpace(regs, regBytes);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS UcxCreateControllerWorkItem(
    MUSB_UCX_CTX *hc,
    PFN_WDF_WORKITEM Callback,
    WDFWORKITEM *OutWorkItem)
{
    WDF_WORKITEM_CONFIG wcfg;
    WDF_WORKITEM_CONFIG_INIT(&wcfg, Callback);
    wcfg.AutomaticSerialization = FALSE;
    WDF_OBJECT_ATTRIBUTES wattr;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&wattr, MUSB_UCX_LINK);
    wattr.ParentObject = hc->Device;
    NTSTATUS st = WdfWorkItemCreate(&wcfg, &wattr, OutWorkItem);
    if (NT_SUCCESS(st)) {
        MusbUcxLink(*OutWorkItem)->Ctx = hc;
    }
    return st;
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
    KeInitializeEvent(&hc->WorkDrainEvent, NotificationEvent, TRUE);
    st = WdfSpinLockCreate(WDF_NO_OBJECT_ATTRIBUTES, &hc->PortLock);
    if (!NT_SUCCESS(st)) return st;

    st = UcxCreateControllerWorkItem(hc, UcxPortResetWorkCb, &hc->PortResetWork);
    if (!NT_SUCCESS(st)) return st;
    st = UcxCreateControllerWorkItem(hc, UcxCtrlResetWorkCb, &hc->CtrlResetWork);
    if (!NT_SUCCESS(st)) return st;
    st = UcxCreateControllerWorkItem(hc, UcxBabbleWorkCb, &hc->BabbleWork);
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

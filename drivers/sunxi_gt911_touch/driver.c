/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <ntddk.h>
#include <wdf.h>
#include <hidport.h>
#define RESHUB_USE_HELPER_ROUTINES
#include <reshub.h>
#include <spb.h>
#include <gpio.h>
#include "../../lib/sunxi_common/sunxi_common.h"
#include "gt911_hid.h"

#define GT911_REPORT_RING_SIZE  16u
#define GT911_POLL_MS           16u

typedef struct _GT911_DEV {
    WDFIOTARGET             I2c;
    WDFIOTARGET             ResetGpio;
    WDFQUEUE                ReadQueue;
    WDFWORKITEM             DrainWork;
    WDFTIMER                PollTimer;
    WDFWAITLOCK             IoLock;
    WDFSPINLOCK             RingLock;
    BOOLEAN                 Online;
    BOOLEAN                 IrqSeen;
    ULONG                   MaxX;
    ULONG                   MaxY;
    GT911_STATE             TouchState;
    UCHAR                   ReportDesc[sizeof(Gt911ReportDescriptorTemplate)];
    HID_DESCRIPTOR          HidDesc;
    GT911_HID_TOUCH_REPORT  Ring[GT911_REPORT_RING_SIZE];
    ULONG                   RingHead;
    ULONG                   RingCount;
} GT911_DEV;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(GT911_DEV, Gt911GetCtx)

/* Generic Windows Multi-Touch THQA certification placeholder blob */
static const UCHAR Gt911ThqaBlob[256] = {
    0xFC, 0x28, 0xFE, 0x84, 0x40, 0xCB, 0x9A, 0x87, 0x0D, 0xBE, 0x57, 0x3C, 0xB6, 0x70, 0x09, 0x88,
    0x07, 0x97, 0x2D, 0x2B, 0xE3, 0x38, 0x34, 0xB6, 0x6C, 0xED, 0xB0, 0xF7, 0xE5, 0x9C, 0xF6, 0xC2,
    0x2E, 0x84, 0x1B, 0xE8, 0xAC, 0x77, 0xB0, 0x7A, 0x1A, 0xA8, 0x33, 0x82, 0x9B, 0x88, 0x8E, 0xD2,
    0x78, 0x01, 0x9F, 0x45, 0x3B, 0xB2, 0xFA, 0x2E, 0x77, 0x0A, 0x09, 0xF7, 0x30, 0x67, 0x50, 0x39
};

static NTSTATUS OpenConnectionTarget(
    _In_ WDFDEVICE Device,
    _In_ PCM_PARTIAL_RESOURCE_DESCRIPTOR Res,
    _In_ ACCESS_MASK Access,
    _Out_ WDFIOTARGET *OutTarget)
{
    UNICODE_STRING path;
    WCHAR buf[RESOURCE_HUB_PATH_CHARS];
    WDF_IO_TARGET_OPEN_PARAMS open;
    WDFIOTARGET target = NULL;
    NTSTATUS status;

    *OutTarget = NULL;
    RtlInitEmptyUnicodeString(&path, buf, sizeof(buf));
    status = RESOURCE_HUB_CREATE_PATH_FROM_ID(&path, Res->u.Connection.IdLowPart, Res->u.Connection.IdHighPart);
    if (!NT_SUCCESS(status)) return status;

    status = WdfIoTargetCreate(Device, WDF_NO_OBJECT_ATTRIBUTES, &target);
    if (!NT_SUCCESS(status)) return status;

    WDF_IO_TARGET_OPEN_PARAMS_INIT_OPEN_BY_NAME(&open, &path, Access);
    open.ShareAccess = FILE_SHARE_READ | FILE_SHARE_WRITE;
    status = WdfIoTargetOpen(target, &open);
    if (!NT_SUCCESS(status)) {
        WdfObjectDelete(target);
        return status;
    }
    *OutTarget = target;
    return STATUS_SUCCESS;
}

static VOID CloseTarget(_Inout_ WDFIOTARGET *Target)
{
    if (*Target) {
        WdfIoTargetClose(*Target);
        WdfObjectDelete(*Target);
        *Target = NULL;
    }
}

static NTSTATUS WriteGpioPin(_In_ WDFIOTARGET Target, _In_ UCHAR Level)
{
    UCHAR val = Level ? 1u : 0u;
    WDF_MEMORY_DESCRIPTOR inDesc, outDesc;
    WDF_REQUEST_SEND_OPTIONS opt;
    ULONG_PTR bytes = 0;

    if (!Target) return STATUS_SUCCESS;
    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&inDesc, &val, sizeof(val));
    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&outDesc, &val, sizeof(val));
    WDF_REQUEST_SEND_OPTIONS_INIT(&opt, WDF_REQUEST_SEND_OPTION_TIMEOUT);
    WDF_REQUEST_SEND_OPTIONS_SET_TIMEOUT(&opt, WDF_REL_TIMEOUT_IN_MS(500));
    return WdfIoTargetSendIoctlSynchronously(Target, NULL, IOCTL_GPIO_WRITE_PINS, &inDesc, &outDesc, &opt, &bytes);
}

static VOID DelayMs(_In_ ULONG Ms)
{
    LARGE_INTEGER interval;
    interval.QuadPart = -10000LL * (LONGLONG)Ms;
    KeDelayExecutionThread(KernelMode, FALSE, &interval);
}

static NTSTATUS I2cReadReg(_In_ GT911_DEV *Dev, _In_ USHORT Reg, _Out_writes_bytes_(Len) PUCHAR Buf, _In_ ULONG Len)
{
    UCHAR addr[2] = { (UCHAR)(Reg >> 8), (UCHAR)(Reg & 0xFFu) };
    SPB_TRANSFER_LIST_AND_ENTRIES(2) list;
    WDF_MEMORY_DESCRIPTOR desc;
    WDF_REQUEST_SEND_OPTIONS opt;
    ULONG_PTR transferred = 0;

    if (!Dev->I2c) return STATUS_DEVICE_NOT_READY;
    SPB_TRANSFER_LIST_INIT(&list.List, 2);
    list.List.Transfers[0] = SPB_TRANSFER_LIST_ENTRY_INIT_SIMPLE(SpbTransferDirectionToDevice, 0, addr, sizeof(addr));
    list.ExtraTransfers[0] = SPB_TRANSFER_LIST_ENTRY_INIT_SIMPLE(SpbTransferDirectionFromDevice, 0, Buf, Len);
    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&desc, &list, sizeof(list));
    WDF_REQUEST_SEND_OPTIONS_INIT(&opt, WDF_REQUEST_SEND_OPTION_TIMEOUT);
    WDF_REQUEST_SEND_OPTIONS_SET_TIMEOUT(&opt, WDF_REL_TIMEOUT_IN_MS(500));
    return WdfIoTargetSendIoctlSynchronously(Dev->I2c, NULL, IOCTL_SPB_EXECUTE_SEQUENCE, &desc, NULL, &opt, &transferred);
}

static NTSTATUS I2cWriteByte(_In_ GT911_DEV *Dev, _In_ USHORT Reg, _In_ UCHAR Val)
{
    UCHAR buf[3] = { (UCHAR)(Reg >> 8), (UCHAR)(Reg & 0xFFu), Val };
    WDF_MEMORY_DESCRIPTOR desc;
    WDF_REQUEST_SEND_OPTIONS opt;
    ULONG_PTR transferred = 0;

    if (!Dev->I2c) return STATUS_DEVICE_NOT_READY;
    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&desc, buf, sizeof(buf));
    WDF_REQUEST_SEND_OPTIONS_INIT(&opt, WDF_REQUEST_SEND_OPTION_TIMEOUT);
    WDF_REQUEST_SEND_OPTIONS_SET_TIMEOUT(&opt, WDF_REL_TIMEOUT_IN_MS(500));
    return WdfIoTargetSendWriteSynchronously(Dev->I2c, NULL, &desc, NULL, &opt, &transferred);
}

static VOID EnqueueReport(_In_ GT911_DEV *Dev, _In_ const GT911_HID_TOUCH_REPORT *Rep)
{
    WdfSpinLockAcquire(Dev->RingLock);
    if (Dev->RingCount >= GT911_REPORT_RING_SIZE) {
        Dev->RingHead = (Dev->RingHead + 1u) % GT911_REPORT_RING_SIZE;
        Dev->RingCount--;
    }
    ULONG slot = (Dev->RingHead + Dev->RingCount) % GT911_REPORT_RING_SIZE;
    Dev->Ring[slot] = *Rep;
    Dev->RingCount++;
    WdfSpinLockRelease(Dev->RingLock);
    WdfWorkItemEnqueue(Dev->DrainWork);
}

static VOID PollGt911Once(_In_ GT911_DEV *Dev)
{
    UCHAR statusByte = 0;
    UCHAR raw[GT911_MAX_CONTACTS * 8u];
    GT911_HID_TOUCH_REPORT rep;

    WdfWaitLockAcquire(Dev->IoLock, NULL);
    if (!Dev->Online || !Dev->I2c) {
        WdfWaitLockRelease(Dev->IoLock);
        return;
    }

    if (!NT_SUCCESS(I2cReadReg(Dev, GT911_REG_STATUS, &statusByte, 1u))) {
        WdfWaitLockRelease(Dev->IoLock);
        return;
    }

    if ((statusByte & 0x80u) == 0u) {
        WdfWaitLockRelease(Dev->IoLock);
        return;
    }

    UCHAR count = statusByte & 0x0Fu;
    if (count > GT911_MAX_CONTACTS) count = GT911_MAX_CONTACTS;
    RtlZeroMemory(raw, sizeof(raw));
    if (count > 0u && !NT_SUCCESS(I2cReadReg(Dev, GT911_REG_POINTS, raw, (ULONG)count * 8u))) {
        (VOID)I2cWriteByte(Dev, GT911_REG_STATUS, 0u);
        WdfWaitLockRelease(Dev->IoLock);
        return;
    }

    /* Always clear GT911 buffer-ready status so the next scan can proceed. */
    (VOID)I2cWriteByte(Dev, GT911_REG_STATUS, 0u);

    USHORT scanTime = (USHORT)((KeQueryInterruptTime() / 1000u) & 0xFFFFu);
    int emit = Gt911BuildReport(&Dev->TouchState, raw, count, scanTime, &rep);
    WdfWaitLockRelease(Dev->IoLock);

    if (emit) {
        EnqueueReport(Dev, &rep);
    }
}

EVT_WDF_WORKITEM EvtDrainWork;
VOID EvtDrainWork(_In_ WDFWORKITEM Work)
{
    GT911_DEV *dev = Gt911GetCtx((WDFDEVICE)WdfWorkItemGetParentObject(Work));
    for (;;) {
        WDFREQUEST req = NULL;
        GT911_HID_TOUCH_REPORT rep = { 0 };
        BOOLEAN have = FALSE;

        WdfSpinLockAcquire(dev->RingLock);
        if (dev->RingCount > 0u) {
            have = TRUE;
        }
        WdfSpinLockRelease(dev->RingLock);
        if (!have) return;

        if (!NT_SUCCESS(WdfIoQueueRetrieveNextRequest(dev->ReadQueue, &req))) return;

        PVOID outBuf = NULL;
        NTSTATUS st = WdfRequestRetrieveOutputBuffer(req, sizeof(rep), &outBuf, NULL);
        if (NT_SUCCESS(st)) {
            WdfSpinLockAcquire(dev->RingLock);
            if (dev->RingCount > 0u) {
                rep = dev->Ring[dev->RingHead];
                dev->RingHead = (dev->RingHead + 1u) % GT911_REPORT_RING_SIZE;
                dev->RingCount--;
                have = TRUE;
            } else {
                have = FALSE;
            }
            WdfSpinLockRelease(dev->RingLock);

            if (have) {
                RtlCopyMemory(outBuf, &rep, sizeof(rep));
                WdfRequestCompleteWithInformation(req, STATUS_SUCCESS, sizeof(rep));
            } else {
                (VOID)WdfRequestRequeue(req);
                return;
            }
        } else {
            WdfRequestCompleteWithInformation(req, st, 0);
        }
    }
}

EVT_WDF_INTERRUPT_ISR EvtInterruptIsr;
BOOLEAN EvtInterruptIsr(_In_ WDFINTERRUPT Interrupt, _In_ ULONG MessageId)
{
    GT911_DEV *dev = Gt911GetCtx(WdfInterruptGetDevice(Interrupt));
    UNREFERENCED_PARAMETER(MessageId);
    if (!dev->Online) return FALSE;
    dev->IrqSeen = TRUE;
    PollGt911Once(dev);
    return TRUE;
}

EVT_WDF_TIMER EvtPollTimer;
VOID EvtPollTimer(_In_ WDFTIMER Timer)
{
    GT911_DEV *dev = Gt911GetCtx(WdfTimerGetParentObject(Timer));
    if (!dev->Online) return;
    /* Poll continuously if IRQ never fired, or as a safety net while contacts are active. */
    if (!dev->IrqSeen || dev->TouchState.PrevCount > 0u) {
        PollGt911Once(dev);
    }
    if (dev->Online) {
        WdfTimerStart(Timer, WDF_REL_TIMEOUT_IN_MS(GT911_POLL_MS));
    }
}

static NTSTATUS CopyOut(_In_ WDFREQUEST Request, _In_reads_bytes_(Size) const VOID *Src, _In_ SIZE_T Size)
{
    PVOID dst = NULL;
    NTSTATUS st = WdfRequestRetrieveOutputBuffer(Request, Size, &dst, NULL);
    if (NT_SUCCESS(st)) {
        RtlCopyMemory(dst, Src, Size);
        WdfRequestSetInformation(Request, Size);
    }
    return st;
}

static NTSTATUS HandleGetFeature(_In_ WDFREQUEST Request)
{
    PIRP irp = WdfRequestWdmGetIrp(Request);
    PHID_XFER_PACKET pkt = (PHID_XFER_PACKET)irp->UserBuffer;
    if (!pkt || !pkt->reportBuffer) return STATUS_INVALID_PARAMETER;

    if (pkt->reportId == GT911_REPORT_ID_MAXCNT) {
        if (pkt->reportBufferLen < 2u) return STATUS_BUFFER_TOO_SMALL;
        pkt->reportBuffer[0] = GT911_REPORT_ID_MAXCNT;
        pkt->reportBuffer[1] = GT911_MAX_CONTACTS;
        WdfRequestSetInformation(Request, 2u);
        return STATUS_SUCCESS;
    }
    if (pkt->reportId == GT911_REPORT_ID_THQA) {
        if (pkt->reportBufferLen < 1u + sizeof(Gt911ThqaBlob)) return STATUS_BUFFER_TOO_SMALL;
        pkt->reportBuffer[0] = GT911_REPORT_ID_THQA;
        RtlCopyMemory(pkt->reportBuffer + 1, Gt911ThqaBlob, sizeof(Gt911ThqaBlob));
        WdfRequestSetInformation(Request, 1u + sizeof(Gt911ThqaBlob));
        return STATUS_SUCCESS;
    }
    return STATUS_INVALID_DEVICE_REQUEST;
}

EVT_WDF_IO_QUEUE_IO_INTERNAL_DEVICE_CONTROL EvtInternalIoctl;
VOID EvtInternalIoctl(
    _In_ WDFQUEUE Queue,
    _In_ WDFREQUEST Request,
    _In_ size_t OutputLen,
    _In_ size_t InputLen,
    _In_ ULONG Code)
{
    GT911_DEV *dev = Gt911GetCtx(WdfIoQueueGetDevice(Queue));
    HID_DEVICE_ATTRIBUTES attr = { 0 };
    NTSTATUS st = STATUS_NOT_SUPPORTED;
    UNREFERENCED_PARAMETER(OutputLen);
    UNREFERENCED_PARAMETER(InputLen);

    switch (Code) {
    case IOCTL_HID_GET_DEVICE_DESCRIPTOR:
        st = CopyOut(Request, &dev->HidDesc, sizeof(dev->HidDesc));
        break;
    case IOCTL_HID_GET_REPORT_DESCRIPTOR:
        st = CopyOut(Request, dev->ReportDesc, sizeof(dev->ReportDesc));
        break;
    case IOCTL_HID_GET_DEVICE_ATTRIBUTES:
        attr.Size = sizeof(attr);
        attr.VendorID = 0x27C6u;  /* Goodix */
        attr.ProductID = 0x0911u; /* GT911 */
        attr.VersionNumber = 0x0100u;
        st = CopyOut(Request, &attr, sizeof(attr));
        break;
    case IOCTL_HID_GET_FEATURE:
        st = HandleGetFeature(Request);
        break;
    case IOCTL_HID_READ_REPORT:
        st = WdfRequestForwardToIoQueue(Request, dev->ReadQueue);
        if (NT_SUCCESS(st)) {
            WdfWorkItemEnqueue(dev->DrainWork);
            return;
        }
        break;
    case IOCTL_HID_ACTIVATE_DEVICE:
    case IOCTL_HID_DEACTIVATE_DEVICE:
        st = STATUS_SUCCESS;
        break;
    default:
        break;
    }
    WdfRequestComplete(Request, st);
}

static VOID ReadDsdConfig(_In_ WDFDEVICE Device, _Inout_ GT911_DEV *Dev)
{
    SUNXI_DSD dsd = NULL;
    SUNXI_ARG arg = NULL;
    ULONGLONG v = 0;

    Dev->MaxX = 800u;
    Dev->MaxY = 1280u;
    if (!NT_SUCCESS(SunxiEvaluateDsd(WdfDeviceWdmGetPhysicalDevice(Device), &dsd))) return;
    if (NT_SUCCESS(SunxiProperty(dsd, "touchscreen-size-x", &arg)) && NT_SUCCESS(SunxiInteger(arg, &v)) && v >= 64 && v <= 16384) {
        Dev->MaxX = (ULONG)v;
    }
    if (NT_SUCCESS(SunxiProperty(dsd, "touchscreen-size-y", &arg)) && NT_SUCCESS(SunxiInteger(arg, &v)) && v >= 64 && v <= 16384) {
        Dev->MaxY = (ULONG)v;
    }
    ExFreePool(dsd);
}

EVT_WDF_DEVICE_PREPARE_HARDWARE EvtPrepareHardware;
NTSTATUS EvtPrepareHardware(_In_ WDFDEVICE Device, _In_ WDFCMRESLIST Raw, _In_ WDFCMRESLIST Translated)
{
    GT911_DEV *dev = Gt911GetCtx(Device);
    ULONG count = WdfCmResourceListGetCount(Translated);
    PCM_PARTIAL_RESOURCE_DESCRIPTOR resetRes = NULL;
    UNREFERENCED_PARAMETER(Raw);

    ReadDsdConfig(Device, dev);

    for (ULONG i = 0; i < count; ++i) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR r = WdfCmResourceListGetDescriptor(Translated, i);
        if (!r || r->Type != CmResourceTypeConnection) continue;
        if (r->u.Connection.Class == CM_RESOURCE_CONNECTION_CLASS_SERIAL &&
            r->u.Connection.Type == CM_RESOURCE_CONNECTION_TYPE_SERIAL_I2C &&
            !dev->I2c) {
            NTSTATUS st = OpenConnectionTarget(Device, r, GENERIC_READ | GENERIC_WRITE, &dev->I2c);
            if (!NT_SUCCESS(st)) return st;
        } else if (r->u.Connection.Class == CM_RESOURCE_CONNECTION_CLASS_GPIO &&
                   r->u.Connection.Type == CM_RESOURCE_CONNECTION_TYPE_GPIO_IO &&
                   !resetRes) {
            resetRes = r;
        }
    }

    if (!dev->I2c) return STATUS_DEVICE_CONFIGURATION_ERROR;

    /* Probe GT911 Product ID first without disturbing PD19 (already strapped HIGH by firmware). */
    UCHAR pid[6] = { 0 };
    UCHAR cfg[4] = { 0 };
    NTSTATUS st = I2cReadReg(dev, GT911_REG_PRODUCT_ID, pid, sizeof(pid));
    if (!NT_SUCCESS(st) && resetRes) {
        if (NT_SUCCESS(OpenConnectionTarget(Device, resetRes, GENERIC_WRITE, &dev->ResetGpio))) {
            (VOID)WriteGpioPin(dev->ResetGpio, 1u);
            DelayMs(60u);
        }
        for (ULONG attempt = 0u; attempt < 3u; ++attempt) {
            st = I2cReadReg(dev, GT911_REG_PRODUCT_ID, pid, sizeof(pid));
            if (NT_SUCCESS(st)) break;
            DelayMs(50u);
        }
    }
    if (!NT_SUCCESS(st)) {
        TraceLoggingWrite(SunxiTrace, "Gt911ProbeFailed", TraceLoggingNTStatus(st, "Status"));
        CloseTarget(&dev->I2c);
        CloseTarget(&dev->ResetGpio);
        return st;
    }
    SunxiLogBinding("goodix,gt911", 1);
    if (NT_SUCCESS(I2cReadReg(dev, GT911_REG_X_MAX_LO, cfg, sizeof(cfg)))) {
        USHORT rx = (USHORT)cfg[0] | ((USHORT)cfg[1] << 8);
        USHORT ry = (USHORT)cfg[2] | ((USHORT)cfg[3] << 8);
        if (rx >= 64u && rx <= 16384u && ry >= 64u && ry <= 16384u) {
            dev->MaxX = rx;
            dev->MaxY = ry;
        }
    }

    dev->TouchState.MaxX = (uint16_t)dev->MaxX;
    dev->TouchState.MaxY = (uint16_t)dev->MaxY;
    dev->TouchState.PrevCount = 0u;

    RtlCopyMemory(dev->ReportDesc, Gt911ReportDescriptorTemplate, sizeof(dev->ReportDesc));
    Gt911PatchDescriptorBounds(dev->ReportDesc, sizeof(dev->ReportDesc), dev->TouchState.MaxX, dev->TouchState.MaxY);

    dev->HidDesc.bLength = sizeof(HID_DESCRIPTOR);
    dev->HidDesc.bDescriptorType = HID_HID_DESCRIPTOR_TYPE;
    dev->HidDesc.bcdHID = 0x0111u;
    dev->HidDesc.bCountry = 0u;
    dev->HidDesc.bNumDescriptors = 1u;
    dev->HidDesc.DescriptorList[0].bReportType = HID_REPORT_DESCRIPTOR_TYPE;
    dev->HidDesc.DescriptorList[0].wReportLength = (USHORT)sizeof(dev->ReportDesc);

    (VOID)I2cWriteByte(dev, GT911_REG_STATUS, 0u);
    return STATUS_SUCCESS;
}

EVT_WDF_DEVICE_RELEASE_HARDWARE EvtReleaseHardware;
NTSTATUS EvtReleaseHardware(_In_ WDFDEVICE Device, _In_ WDFCMRESLIST Translated)
{
    GT911_DEV *dev = Gt911GetCtx(Device);
    UNREFERENCED_PARAMETER(Translated);
    CloseTarget(&dev->I2c);
    CloseTarget(&dev->ResetGpio);
    return STATUS_SUCCESS;
}

EVT_WDF_DEVICE_D0_ENTRY EvtD0Entry;
NTSTATUS EvtD0Entry(_In_ WDFDEVICE Device, _In_ WDF_POWER_DEVICE_STATE Prev)
{
    GT911_DEV *dev = Gt911GetCtx(Device);
    UNREFERENCED_PARAMETER(Prev);
    WdfWaitLockAcquire(dev->IoLock, NULL);
    dev->TouchState.PrevCount = 0u;
    dev->IrqSeen = FALSE;
    dev->Online = TRUE;
    (VOID)I2cWriteByte(dev, GT911_REG_STATUS, 0u);
    WdfWaitLockRelease(dev->IoLock);
    WdfTimerStart(dev->PollTimer, WDF_REL_TIMEOUT_IN_MS(GT911_POLL_MS));
    return STATUS_SUCCESS;
}

EVT_WDF_DEVICE_D0_EXIT EvtD0Exit;
NTSTATUS EvtD0Exit(_In_ WDFDEVICE Device, _In_ WDF_POWER_DEVICE_STATE Next)
{
    GT911_DEV *dev = Gt911GetCtx(Device);
    UNREFERENCED_PARAMETER(Next);
    WdfTimerStop(dev->PollTimer, TRUE);
    WdfWaitLockAcquire(dev->IoLock, NULL);
    dev->Online = FALSE;
    WdfWaitLockRelease(dev->IoLock);
    WdfWorkItemFlush(dev->DrainWork);
    return STATUS_SUCCESS;
}

EVT_WDF_DRIVER_DEVICE_ADD EvtDeviceAdd;
NTSTATUS EvtDeviceAdd(_In_ WDFDRIVER Driver, _Inout_ PWDFDEVICE_INIT Init)
{
    WDFDEVICE dev;
    WDF_OBJECT_ATTRIBUTES attr;
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_IO_QUEUE_CONFIG qcfg;
    WDF_WORKITEM_CONFIG wcfg;
    WDF_TIMER_CONFIG tcfg;
    WDF_INTERRUPT_CONFIG icfg;
    WDFINTERRUPT irq;
    GT911_DEV *ctx;
    NTSTATUS st;
    UNREFERENCED_PARAMETER(Driver);

    WdfFdoInitSetFilter(Init);
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = EvtPrepareHardware;
    pnp.EvtDeviceReleaseHardware = EvtReleaseHardware;
    pnp.EvtDeviceD0Entry = EvtD0Entry;
    pnp.EvtDeviceD0Exit = EvtD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(Init, &pnp);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, GT911_DEV);
    st = WdfDeviceCreate(&Init, &attr, &dev);
    if (!NT_SUCCESS(st)) return st;
    ctx = Gt911GetCtx(dev);

    WDF_OBJECT_ATTRIBUTES_INIT(&attr);
    attr.ParentObject = dev;
    st = WdfSpinLockCreate(&attr, &ctx->RingLock);
    if (!NT_SUCCESS(st)) return st;
    st = WdfWaitLockCreate(&attr, &ctx->IoLock);
    if (!NT_SUCCESS(st)) return st;

    WDF_INTERRUPT_CONFIG_INIT(&icfg, EvtInterruptIsr, NULL);
    icfg.PassiveHandling = TRUE;
    st = WdfInterruptCreate(dev, &icfg, WDF_NO_OBJECT_ATTRIBUTES, &irq);
    if (!NT_SUCCESS(st)) return st;

    WDF_WORKITEM_CONFIG_INIT(&wcfg, EvtDrainWork);
    wcfg.AutomaticSerialization = FALSE;
    st = WdfWorkItemCreate(&wcfg, &attr, &ctx->DrainWork);
    if (!NT_SUCCESS(st)) return st;

    WDF_TIMER_CONFIG_INIT(&tcfg, EvtPollTimer);
    tcfg.AutomaticSerialization = FALSE;
    WDF_OBJECT_ATTRIBUTES_INIT(&attr);
    attr.ParentObject = dev;
    attr.ExecutionLevel = WdfExecutionLevelPassive;
    st = WdfTimerCreate(&tcfg, &attr, &ctx->PollTimer);
    if (!NT_SUCCESS(st)) {
        TraceLoggingWrite(SunxiTrace, "Gt911TimerFail", TraceLoggingNTStatus(st, "Status"));
        return st;
    }

    WDF_IO_QUEUE_CONFIG_INIT(&qcfg, WdfIoQueueDispatchManual);
    qcfg.PowerManaged = WdfFalse;
    st = WdfIoQueueCreate(dev, &qcfg, WDF_NO_OBJECT_ATTRIBUTES, &ctx->ReadQueue);
    if (!NT_SUCCESS(st)) return st;

    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&qcfg, WdfIoQueueDispatchParallel);
    qcfg.EvtIoInternalDeviceControl = EvtInternalIoctl;
    return WdfIoQueueCreate(dev, &qcfg, WDF_NO_OBJECT_ATTRIBUTES, WDF_NO_HANDLE);
}

EVT_WDF_DRIVER_UNLOAD EvtDriverUnload;
VOID EvtDriverUnload(_In_ WDFDRIVER Driver)
{
    UNREFERENCED_PARAMETER(Driver);
    SunxiLogUnregister();
}

DRIVER_INITIALIZE DriverEntry;
NTSTATUS DriverEntry(_In_ PDRIVER_OBJECT DriverObject, _In_ PUNICODE_STRING RegistryPath)
{
    WDF_DRIVER_CONFIG cfg;
    NTSTATUS st = SunxiLogRegister();
    if (!NT_SUCCESS(st)) return st;
    WDF_DRIVER_CONFIG_INIT(&cfg, EvtDeviceAdd);
    cfg.EvtDriverUnload = EvtDriverUnload;
    st = WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &cfg, WDF_NO_HANDLE);
    if (!NT_SUCCESS(st)) SunxiLogUnregister();
    return st;
}

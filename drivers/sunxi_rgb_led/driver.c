/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <ntddk.h>
#include <initguid.h>
#include <wdf.h>
#include "../../lib/sunxi_common/sunxi_common.h"
#include "ledc_core.h"

/* {B621D101-6210-4E12-8B21-557200000621} */
DEFINE_GUID(GUID_DEVINTERFACE_SUNXI_LEDC,
    0xb621d101, 0x6210, 0x4e12, 0x8b, 0x21, 0x55, 0x72, 0x00, 0x00, 0x06, 0x21);

#define FILE_DEVICE_SUNXI_LEDC       0x8029u
#define IOCTL_SUNXI_LEDC_SET_PIXELS  CTL_CODE(FILE_DEVICE_SUNXI_LEDC, 0x800, METHOD_BUFFERED, FILE_WRITE_ACCESS)
#define IOCTL_SUNXI_LEDC_CONFIG      CTL_CODE(FILE_DEVICE_SUNXI_LEDC, 0x801, METHOD_BUFFERED, FILE_WRITE_ACCESS)
#define IOCTL_SUNXI_LEDC_QUERY       CTL_CODE(FILE_DEVICE_SUNXI_LEDC, 0x802, METHOD_BUFFERED, FILE_READ_ACCESS)

typedef struct _SUNXI_LEDC_CONFIG_REQ {
    ULONG ColorOrder; /* LEDC_COLOR_ORDER (default LedcGrb) */
    ULONG Brightness; /* 0..255 (255 = full scale) */
} SUNXI_LEDC_CONFIG_REQ;

typedef struct _SUNXI_LEDC_QUERY_OUT {
    ULONG ColorOrder;
    ULONG Brightness;
    ULONG MaxPixels;
    ULONG FramesCompleted;
    ULONG FifoErrors;
} SUNXI_LEDC_QUERY_OUT;

/* Allwinner LEDC register offsets */
#define LEDC_CTRL                    0x00u
#define LEDC_T01_TIMING_CTRL         0x04u
#define LEDC_DATA_FINISH_CNT         0x08u
#define LEDC_RESET_TIMING_CTRL       0x0Cu
#define LEDC_WAIT_TIME0_CTRL         0x10u
#define LEDC_DATA                    0x14u
#define LEDC_DMA_CTRL                0x18u
#define LEDC_INT_CTRL                0x1Cu
#define LEDC_INT_STS                 0x20u
#define LEDC_WAIT_TIME1_CTRL         0x28u

#define LEDC_FIFO_DEPTH              32u
#define LEDC_FIFO_HALF               16u
#define LEDC_INT_TRANS_FINISH        (1u << 0)
#define LEDC_INT_FIFO_CPUREQ         (1u << 1)
#define LEDC_INT_WAITDATA_TIMEOUT    (1u << 3)
#define LEDC_INT_FIFO_OVERFLOW       (1u << 4)
#define LEDC_INT_ALL                 (LEDC_INT_TRANS_FINISH | LEDC_INT_FIFO_CPUREQ | LEDC_INT_WAITDATA_TIMEOUT | LEDC_INT_FIFO_OVERFLOW)

typedef struct _LEDC_DEVICE {
    WDFDEVICE Device;
    WDFINTERRUPT Interrupt;
    PUCHAR Regs;
    SIZE_T RegBytes;
    KMUTEX Lock;
    KEVENT DoneEvent;
    LEDC_ORDER ColorOrder;
    UCHAR Brightness;
    ULONG WordsBuf[LEDC_MAX_PIXELS];
    LEDC_PIXEL ScaledBuf[LEDC_MAX_PIXELS];
    volatile ULONG TxCount;
    volatile ULONG TxSent;
    volatile LONG LastIrqSts;
    volatile LONG FramesCompleted;
    volatile LONG FifoErrors;
} LEDC_DEVICE;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(LEDC_DEVICE, LedcDev)

static ULONG LedcRead32(LEDC_DEVICE *d, ULONG off)
{
    if (!d || !d->Regs || off + 4u > d->RegBytes) return 0u;
    return READ_REGISTER_ULONG((volatile ULONG *)(d->Regs + off));
}

static VOID LedcWrite32(LEDC_DEVICE *d, ULONG off, ULONG val)
{
    if (!d || !d->Regs || off + 4u > d->RegBytes) return;
    WRITE_REGISTER_ULONG((volatile ULONG *)(d->Regs + off), val);
}

static EVT_WDF_INTERRUPT_ISR LedcIsr;
static EVT_WDF_INTERRUPT_DPC LedcDpc;

static BOOLEAN LedcIsr(_In_ WDFINTERRUPT Interrupt, _In_ ULONG MessageID)
{
    UNREFERENCED_PARAMETER(MessageID);
    LEDC_DEVICE *d = LedcDev(WdfInterruptGetDevice(Interrupt));
    if (!d || !d->Regs) return FALSE;
    ULONG sts = LedcRead32(d, LEDC_INT_STS) & LEDC_INT_ALL;
    if (sts == 0u) return FALSE;

    /* Refill up to LEDC_FIFO_HALF words directly on FIFO CPU request IRQ (>32 LED strips!) */
    if (sts & LEDC_INT_FIFO_CPUREQ) {
        ULONG remaining = (d->TxSent < d->TxCount) ? (d->TxCount - d->TxSent) : 0u;
        ULONG chunk = (remaining > LEDC_FIFO_HALF) ? LEDC_FIFO_HALF : remaining;
        for (ULONG i = 0u; i < chunk; ++i) {
            LedcWrite32(d, LEDC_DATA, d->WordsBuf[d->TxSent++]);
        }
        if (d->TxSent >= d->TxCount) {
            /* All words pushed; mask CPUREQ and wait for TRANS_FINISH */
            ULONG ic = LedcRead32(d, LEDC_INT_CTRL);
            LedcWrite32(d, LEDC_INT_CTRL, ic & ~LEDC_INT_FIFO_CPUREQ);
        }
    }

    LedcWrite32(d, LEDC_INT_STS, sts);

    if (sts & (LEDC_INT_TRANS_FINISH | LEDC_INT_WAITDATA_TIMEOUT | LEDC_INT_FIFO_OVERFLOW)) {
        InterlockedOr(&d->LastIrqSts, (LONG)sts);
        WdfInterruptQueueDpcForIsr(Interrupt);
    }
    return TRUE;
}

static VOID LedcDpc(_In_ WDFINTERRUPT Interrupt, _In_ WDFOBJECT AssociatedObject)
{
    UNREFERENCED_PARAMETER(Interrupt);
    LEDC_DEVICE *d = LedcDev(AssociatedObject);
    if (d) KeSetEvent(&d->DoneEvent, IO_NO_INCREMENT, FALSE);
}

static EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL LedcIoControl;

static VOID LedcIoControl(
    _In_ WDFQUEUE Queue,
    _In_ WDFREQUEST Request,
    _In_ size_t OutputBufferLength,
    _In_ size_t InputBufferLength,
    _In_ ULONG IoControlCode)
{
    UNREFERENCED_PARAMETER(OutputBufferLength);
    LEDC_DEVICE *d = LedcDev(WdfIoQueueGetDevice(Queue));
    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    SIZE_T info = 0u;

    if (!d || !d->Regs) {
        WdfRequestComplete(Request, STATUS_DEVICE_NOT_READY);
        return;
    }

    if (IoControlCode == IOCTL_SUNXI_LEDC_QUERY) {
        SUNXI_LEDC_QUERY_OUT *out = NULL;
        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out), (PVOID *)&out, NULL);
        if (NT_SUCCESS(status)) {
            out->ColorOrder = (ULONG)d->ColorOrder;
            out->Brightness = (ULONG)d->Brightness;
            out->MaxPixels = LEDC_MAX_PIXELS;
            out->FramesCompleted = (ULONG)InterlockedCompareExchange(&d->FramesCompleted, 0, 0);
            out->FifoErrors = (ULONG)InterlockedCompareExchange(&d->FifoErrors, 0, 0);
            info = sizeof(*out);
        }
    } else if (IoControlCode == IOCTL_SUNXI_LEDC_CONFIG) {
        SUNXI_LEDC_CONFIG_REQ *cfg = NULL;
        status = WdfRequestRetrieveInputBuffer(Request, sizeof(*cfg), (PVOID *)&cfg, NULL);
        if (NT_SUCCESS(status)) {
            if (cfg->ColorOrder > LedcBgr || cfg->Brightness > 255u) {
                status = STATUS_INVALID_PARAMETER;
            } else {
                KeWaitForSingleObject(&d->Lock, Executive, KernelMode, FALSE, NULL);
                d->ColorOrder = (LEDC_ORDER)cfg->ColorOrder;
                d->Brightness = (UCHAR)cfg->Brightness;
                KeReleaseMutex(&d->Lock, FALSE);
                status = STATUS_SUCCESS;
            }
        }
    } else if (IoControlCode == IOCTL_SUNXI_LEDC_SET_PIXELS) {
        SIZE_T count = InputBufferLength / sizeof(LEDC_PIXEL);
        if (count == 0u || count > LEDC_MAX_PIXELS) {
            WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
            return;
        }
        LEDC_PIXEL *pixels = NULL;
        status = WdfRequestRetrieveInputBuffer(Request, count * sizeof(LEDC_PIXEL), (PVOID *)&pixels, NULL);
        if (!NT_SUCCESS(status)) {
            WdfRequestComplete(Request, status);
            return;
        }

        KeWaitForSingleObject(&d->Lock, Executive, KernelMode, FALSE, NULL);
        LEDC_PROFILE prof;
        RtlZeroMemory(&prof, sizeof(prof));
        prof.PixelCount = (uint32_t)count;
        prof.Order = d->ColorOrder;
        prof.ClockHz.Minimum = 24000000u; prof.ClockHz.Nominal = 24000000u; prof.ClockHz.Maximum = 24000000u;
        prof.ZeroHighNs.Minimum = 220u; prof.ZeroHighNs.Nominal = 350u; prof.ZeroHighNs.Maximum = 450u;
        prof.ZeroLowNs.Minimum  = 700u; prof.ZeroLowNs.Nominal  = 850u; prof.ZeroLowNs.Maximum  = 1000u;
        prof.OneHighNs.Minimum  = 580u; prof.OneHighNs.Nominal  = 750u; prof.OneHighNs.Maximum  = 1000u;
        prof.OneLowNs.Minimum   = 220u; prof.OneLowNs.Nominal   = 450u; prof.OneLowNs.Maximum   = 600u;
        prof.ZeroCellNs.Minimum = 1000u; prof.ZeroCellNs.Nominal = 1200u; prof.ZeroCellNs.Maximum = 1500u;
        prof.OneCellNs.Minimum  = 1000u; prof.OneCellNs.Nominal  = 1200u; prof.OneCellNs.Maximum  = 1500u;
        prof.ResetNs.Minimum    = 50000u; prof.ResetNs.Nominal   = 84000u; prof.ResetNs.Maximum  = 300000u;
        prof.HostGuardNs = 1000000ULL;

        LEDC_FRAME_PLAN plan;
        if (LedcBuildPlan(&prof, &plan) != LedcOk) {
            KeReleaseMutex(&d->Lock, FALSE);
            WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
            return;
        }

        /* Apply global brightness scaling */
        const LEDC_PIXEL *srcPixels = pixels;
        if (d->Brightness < 255u) {
            for (SIZE_T i = 0; i < count; ++i) {
                d->ScaledBuf[i].Red   = (uint8_t)(((ULONG)pixels[i].Red   * d->Brightness) / 255u);
                d->ScaledBuf[i].Green = (uint8_t)(((ULONG)pixels[i].Green * d->Brightness) / 255u);
                d->ScaledBuf[i].Blue  = (uint8_t)(((ULONG)pixels[i].Blue  * d->Brightness) / 255u);
            }
            srcPixels = d->ScaledBuf;
        }

        if (LedcEncodeFrame(&plan, srcPixels, count, (uint32_t *)d->WordsBuf, LEDC_MAX_PIXELS) != LedcOk) {
            KeReleaseMutex(&d->Lock, FALSE);
            WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
            return;
        }

        LedcWrite32(d, LEDC_CTRL, 0x02u); /* soft reset */
        LedcWrite32(d, LEDC_T01_TIMING_CTRL,
            ((plan.OneHighTicks & 0x3Fu) << 21) | ((plan.OneLowTicks & 0x1Fu) << 16) |
            ((plan.ZeroHighTicks & 0x1Fu) << 6) | (plan.ZeroLowTicks & 0x3Fu));
        LedcWrite32(d, LEDC_RESET_TIMING_CTRL, ((plan.ResetTicks & 0x1FFFu) << 16) | ((ULONG)count & 0x3FFu));
        LedcWrite32(d, LEDC_WAIT_TIME0_CTRL, (1u << 8) | 0xFFu);
        LedcWrite32(d, LEDC_DMA_CTRL, (LEDC_FIFO_HALF & 0x1Fu)); /* FIFO threshold=16, CPU PIO mode */
        LedcWrite32(d, LEDC_INT_STS, LEDC_INT_ALL);

        /* Prime at most 32 words (hardware FIFO depth); ISR refills remaining words via CPUREQ */
        ULONG initial = ((ULONG)count > LEDC_FIFO_DEPTH) ? LEDC_FIFO_DEPTH : (ULONG)count;
        d->TxCount = (ULONG)count;
        d->TxSent = initial;
        InterlockedExchange(&d->LastIrqSts, 0);
        KeClearEvent(&d->DoneEvent);

        ULONG intMask = LEDC_INT_TRANS_FINISH | LEDC_INT_WAITDATA_TIMEOUT | LEDC_INT_FIFO_OVERFLOW;
        if ((ULONG)count > LEDC_FIFO_DEPTH) {
            intMask |= LEDC_INT_FIFO_CPUREQ;
        }
        LedcWrite32(d, LEDC_INT_CTRL, intMask);
        LedcWrite32(d, LEDC_CTRL, ((ULONG)count << 16) | 0x01u);

        for (ULONG i = 0u; i < initial; ++i) {
            LedcWrite32(d, LEDC_DATA, d->WordsBuf[i]);
        }

        LARGE_INTEGER to;
        to.QuadPart = -10000LL * 300LL;
        NTSTATUS wst = KeWaitForSingleObject(&d->DoneEvent, Executive, KernelMode, FALSE, &to);
        LedcWrite32(d, LEDC_INT_CTRL, 0u);
        ULONG sts = (ULONG)InterlockedCompareExchange(&d->LastIrqSts, 0, 0);
        if (wst == STATUS_TIMEOUT) {
            InterlockedIncrement(&d->FifoErrors);
            LedcWrite32(d, LEDC_CTRL, 0x02u);
            status = STATUS_IO_TIMEOUT;
        } else if (sts & (LEDC_INT_WAITDATA_TIMEOUT | LEDC_INT_FIFO_OVERFLOW)) {
            InterlockedIncrement(&d->FifoErrors);
            LedcWrite32(d, LEDC_CTRL, 0x02u);
            status = STATUS_IO_DEVICE_ERROR;
        } else {
            InterlockedIncrement(&d->FramesCompleted);
            status = STATUS_SUCCESS;
        }
        KeReleaseMutex(&d->Lock, FALSE);
    }

    WdfRequestCompleteWithInformation(Request, status, info);
}

static EVT_WDF_DEVICE_PREPARE_HARDWARE LedcPrepare;
static EVT_WDF_DEVICE_RELEASE_HARDWARE LedcRelease;
static EVT_WDF_DEVICE_D0_EXIT LedcD0Exit;

static NTSTATUS LedcPrepare(_In_ WDFDEVICE Device, _In_ WDFCMRESLIST Raw, _In_ WDFCMRESLIST Translated)
{
    UNREFERENCED_PARAMETER(Raw);
    LEDC_DEVICE *d = LedcDev(Device);
    PCM_PARTIAL_RESOURCE_DESCRIPTOR mem = SunxiResource(Translated, CmResourceTypeMemory, 0, 0);
    if (!mem || mem->u.Memory.Length < 0x30u) return STATUS_DEVICE_CONFIGURATION_ERROR;
    d->Regs = (PUCHAR)MmMapIoSpaceEx(mem->u.Memory.Start, mem->u.Memory.Length, PAGE_READWRITE | PAGE_NOCACHE);
    if (!d->Regs) return STATUS_INSUFFICIENT_RESOURCES;
    d->RegBytes = mem->u.Memory.Length;
    LedcWrite32(d, LEDC_INT_CTRL, 0u);
    LedcWrite32(d, LEDC_CTRL, 0u);
    return STATUS_SUCCESS;
}

static NTSTATUS LedcD0Exit(_In_ WDFDEVICE Device, _In_ WDF_POWER_DEVICE_STATE Target)
{
    UNREFERENCED_PARAMETER(Target);
    LEDC_DEVICE *d = LedcDev(Device);
    if (d->Regs) {
        LedcWrite32(d, LEDC_INT_CTRL, 0u);
        LedcWrite32(d, LEDC_CTRL, 0u);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS LedcRelease(_In_ WDFDEVICE Device, _In_ WDFCMRESLIST Translated)
{
    UNREFERENCED_PARAMETER(Translated);
    LEDC_DEVICE *d = LedcDev(Device);
    if (d->Regs) {
        LedcWrite32(d, LEDC_INT_CTRL, 0u);
        LedcWrite32(d, LEDC_CTRL, 0u);
        MmUnmapIoSpace(d->Regs, d->RegBytes);
        d->Regs = NULL;
    }
    return STATUS_SUCCESS;
}

static EVT_WDF_DRIVER_DEVICE_ADD LedcAdd;
static EVT_WDF_DRIVER_UNLOAD LedcUnload;

static NTSTATUS LedcAdd(_In_ WDFDRIVER Driver, _Inout_ PWDFDEVICE_INIT Init)
{
    UNREFERENCED_PARAMETER(Driver);
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = LedcPrepare;
    pnp.EvtDeviceReleaseHardware = LedcRelease;
    pnp.EvtDeviceD0Exit = LedcD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(Init, &pnp);

    WDF_OBJECT_ATTRIBUTES attr;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, LEDC_DEVICE);
    WDFDEVICE device = NULL;
    NTSTATUS status = WdfDeviceCreate(&Init, &attr, &device);
    if (!NT_SUCCESS(status)) return status;

    LEDC_DEVICE *d = LedcDev(device);
    RtlZeroMemory(d, sizeof(*d));
    d->Device = device;
    d->ColorOrder = LedcGrb;
    d->Brightness = 255u;
    KeInitializeMutex(&d->Lock, 0);
    KeInitializeEvent(&d->DoneEvent, SynchronizationEvent, FALSE);

    WDF_INTERRUPT_CONFIG icfg;
    WDF_INTERRUPT_CONFIG_INIT(&icfg, LedcIsr, LedcDpc);
    status = WdfInterruptCreate(device, &icfg, WDF_NO_OBJECT_ATTRIBUTES, &d->Interrupt);
    if (!NT_SUCCESS(status)) return status;

    WDF_IO_QUEUE_CONFIG qcfg;
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&qcfg, WdfIoQueueDispatchSequential);
    qcfg.EvtIoDeviceControl = LedcIoControl;
    status = WdfIoQueueCreate(device, &qcfg, WDF_NO_OBJECT_ATTRIBUTES, WDF_NO_HANDLE);
    if (!NT_SUCCESS(status)) return status;

    return WdfDeviceCreateDeviceInterface(device, &GUID_DEVINTERFACE_SUNXI_LEDC, NULL);
}

static VOID LedcUnload(_In_ WDFDRIVER Driver) { UNREFERENCED_PARAMETER(Driver); SunxiLogUnregister(); }

DRIVER_INITIALIZE DriverEntry;
NTSTATUS DriverEntry(_In_ PDRIVER_OBJECT DriverObject, _In_ PUNICODE_STRING RegistryPath)
{
    NTSTATUS status = SunxiLogRegister();
    if (!NT_SUCCESS(status)) return status;
    WDF_DRIVER_CONFIG cfg;
    WDF_DRIVER_CONFIG_INIT(&cfg, LedcAdd);
    cfg.EvtDriverUnload = LedcUnload;
    status = WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &cfg, WDF_NO_HANDLE);
    if (!NT_SUCCESS(status)) SunxiLogUnregister();
    return status;
}

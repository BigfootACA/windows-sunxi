/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <ntddk.h>
#include <wdf.h>
#include <initguid.h>
#include "../../lib/sunxi_common/sunxi_common.h"
#include "sunxi_gpadc.h"

typedef struct { PUCHAR Base; } GP_IO;
#define GP_READ(io,reg) READ_REGISTER_ULONG((PULONG)((io)->Base + (reg)))
#define GP_WRITE(io,reg,v) WRITE_REGISTER_ULONG((PULONG)((io)->Base + (reg)),(v))
#include "gpadc_hw.h"

typedef struct {
    GP_IO Io;
    GP_TRANSACTION State;
    SUNXI_GPADC_CAPS Caps;
    WDFINTERRUPT Interrupt;
    KEVENT ReadyEvent;
    BOOLEAN Online;
} GP_DEVICE;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(GP_DEVICE,GpDevice)

DRIVER_INITIALIZE DriverEntry;
static EVT_WDF_DRIVER_DEVICE_ADD GpAdd;
static EVT_WDF_DEVICE_PREPARE_HARDWARE GpPrepare;
static EVT_WDF_DEVICE_RELEASE_HARDWARE GpRelease;
static EVT_WDF_INTERRUPT_ENABLE GpEnable;
static EVT_WDF_INTERRUPT_DISABLE GpDisable;
static EVT_WDF_INTERRUPT_ISR GpIsr;
static EVT_WDF_INTERRUPT_DPC GpDpc;
static EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL GpControl;

static NTSTATUS ReadProperty(SUNXI_DSD dsd, PCSTR name, ULONG *out)
{
    SUNXI_ARG arg;
    ULONGLONG value;
    NTSTATUS status = SunxiProperty(dsd,name,&arg);
    if (!NT_SUCCESS(status)) return status;
    status = SunxiInteger(arg,&value);
    if (!NT_SUCCESS(status)) return status;
    if (value > MAXULONG) return STATUS_ACPI_INVALID_DATA;
    *out = (ULONG)value;
    return STATUS_SUCCESS;
}

static NTSTATUS ParseConfig(SUNXI_DSD dsd, SUNXI_GPADC_CAPS *caps)
{
    static const SUNXI_VARIANT variants[] = {{"allwinner,sunxi-gpadc-v101",NULL}};
    const SUNXI_VARIANT *match;
    NTSTATUS s = SunxiCheckInterface(dsd);
    if (NT_SUCCESS(s)) s = SunxiMatchCompatible(dsd,variants,RTL_NUMBER_OF(variants),&match);
    if (NT_SUCCESS(s)) s = ReadProperty(dsd,"sunxi,channel-count",&caps->ChannelCount);
    if (NT_SUCCESS(s)) s = ReadProperty(dsd,"sunxi,channel-mask",&caps->ChannelMask);
    if (NT_SUCCESS(s)) s = ReadProperty(dsd,"clock-frequency",&caps->ClockHz);
    if (NT_SUCCESS(s)) s = ReadProperty(dsd,"sunxi,vref-microvolt",&caps->ReferenceMicrovolts);
    if (!NT_SUCCESS(s)) return s;
    if (!GpValidParameters(caps->ChannelCount,caps->ChannelMask,caps->ClockHz,caps->ReferenceMicrovolts))
        return STATUS_ACPI_INVALID_DATA;
    caps->ResolutionBits = 12;
    caps->Version = SUNXI_GPADC_VERSION;
    return STATUS_SUCCESS;
}

static NTSTATUS GpPrepare(WDFDEVICE device, WDFCMRESLIST raw, WDFCMRESLIST resources)
{
    UNREFERENCED_PARAMETER(raw);
    GP_DEVICE *d = GpDevice(device);
    PCM_PARTIAL_RESOURCE_DESCRIPTOR mem = SunxiResource(resources,CmResourceTypeMemory,0,0);
    PCM_PARTIAL_RESOURCE_DESCRIPTOR irq = SunxiResource(resources,CmResourceTypeInterrupt,0,0);
    if (!mem || mem->u.Memory.Length != 0x400 || mem->u.Memory.Start.LowPart % 4 ||
        (mem->Flags & CM_RESOURCE_MEMORY_READ_ONLY) || !irq ||
        (irq->Flags & (CM_RESOURCE_INTERRUPT_LATCHED | CM_RESOURCE_INTERRUPT_MESSAGE)) ||
        irq->ShareDisposition == CmResourceShareShared ||
        SunxiResource(resources,CmResourceTypeMemory,0,1) ||
        SunxiResource(resources,CmResourceTypeInterrupt,0,1))
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    SUNXI_DSD dsd = NULL;
    NTSTATUS s = SunxiEvaluateDsd(WdfDeviceWdmGetPhysicalDevice(device),&dsd);
    if (!NT_SUCCESS(s)) return s;
    s = ParseConfig(dsd,&d->Caps);
    ExFreePool(dsd);
    if (!NT_SUCCESS(s)) return s;
    d->State.Mask = d->Caps.ChannelMask;
    d->Io.Base = (PUCHAR)MmMapIoSpaceEx(mem->u.Memory.Start,mem->u.Memory.Length,
                                       PAGE_READWRITE | PAGE_NOCACHE);
    return d->Io.Base ? STATUS_SUCCESS : STATUS_INSUFFICIENT_RESOURCES;
}

static NTSTATUS GpRelease(WDFDEVICE device, WDFCMRESLIST resources)
{
    UNREFERENCED_PARAMETER(resources);
    GP_DEVICE *d = GpDevice(device);
    if (d->Io.Base) {
        MmUnmapIoSpace(d->Io.Base,0x400);
        d->Io.Base = NULL;
    }
    return STATUS_SUCCESS;
}

// KMDF calls enable and disable under the interrupt lock for each D0 cycle.
// The shared oscillator and thermal registers belong to firmware.
static NTSTATUS GpEnable(WDFINTERRUPT interrupt, WDFDEVICE device)
{
    UNREFERENCED_PARAMETER(interrupt);
    GP_DEVICE *d = GpDevice(device);
    if (!d->Io.Base || !GpInitialize(&d->Io,&d->State)) return STATUS_DEVICE_HARDWARE_ERROR;
    d->Online = TRUE;
    return STATUS_SUCCESS;
}

static NTSTATUS GpDisable(WDFINTERRUPT interrupt, WDFDEVICE device)
{
    UNREFERENCED_PARAMETER(interrupt);
    GP_DEVICE *d = GpDevice(device);
    if (d->Online) GpQuiesce(&d->Io,&d->State);
    d->Online = FALSE;
    return STATUS_SUCCESS;
}

static BOOLEAN GpIsr(WDFINTERRUPT interrupt, ULONG message)
{
    UNREFERENCED_PARAMETER(message);
    GP_DEVICE *d = GpDevice(WdfInterruptGetDevice(interrupt));
    if (!d->Online) return FALSE;
    int result = GpInterrupt(&d->Io,&d->State);
    if (result == 2) (void)WdfInterruptQueueDpcForIsr(interrupt);
    return result != 0;
}

static VOID GpDpc(WDFINTERRUPT interrupt, WDFOBJECT associated)
{
    UNREFERENCED_PARAMETER(associated);
    GP_DEVICE *d = GpDevice(WdfInterruptGetDevice(interrupt));
    KeSetEvent(&d->ReadyEvent,IO_NO_INCREMENT,FALSE);
}

// A power-managed sequential queue owns the request until completion.
// A DPC can arrive late after a timeout. Only the lock-protected Ready
// flag can authorize a sample, never an event left by another conversion.
static NTSTATUS ReadChannel(GP_DEVICE *d, WDFREQUEST request, ULONG channel,
                            SUNXI_GPADC_SAMPLE *out)
{
    if (channel >= d->Caps.ChannelCount || !(d->Caps.ChannelMask & (1u << channel)))
        return STATUS_INVALID_PARAMETER;
    KeClearEvent(&d->ReadyEvent);
    WdfInterruptAcquireLock(d->Interrupt);
    const BOOLEAN started = d->Online && GpStart(&d->Io,&d->State,channel);
    WdfInterruptReleaseLock(d->Interrupt);
    if (!started) return STATUS_DEVICE_NOT_READY;

    const ULONGLONG deadline = KeQueryInterruptTime() + 1000000ull; // 100 ms
    for (;;) {
        BOOLEAN cancelled = WdfRequestIsCanceled(request);
        const ULONGLONG now = KeQueryInterruptTime();
        WdfInterruptAcquireLock(d->Interrupt);
        if (!d->Online || cancelled || now >= deadline) {
            NTSTATUS s = cancelled ? STATUS_CANCELLED :
                d->Online ? STATUS_IO_TIMEOUT : STATUS_DEVICE_NOT_READY;
            if (d->Online) GpQuiesce(&d->Io,&d->State);
            WdfInterruptReleaseLock(d->Interrupt);
            return s;
        }
        if (GpFinish(&d->Io,&d->State)) {
            unsigned raw = d->State.Raw;
            WdfInterruptReleaseLock(d->Interrupt);
            if (raw > GP_RAW_MAX) return STATUS_DEVICE_DATA_ERROR;
            out->Version = SUNXI_GPADC_VERSION;
            out->Channel = channel;
            out->Raw = raw;
            out->Microvolts = GpMicrovolts(raw);
            return STATUS_SUCCESS;
        }
        const ULONGLONG interval = d->State.Ready ? 10000ull : 100000ull;
        WdfInterruptReleaseLock(d->Interrupt);
        LARGE_INTEGER timeout;
        ULONGLONG left = deadline-now;
        timeout.QuadPart = -(LONGLONG)(left < interval ? left : interval);
        (void)KeWaitForSingleObject(&d->ReadyEvent,Executive,KernelMode,FALSE,&timeout);
    }
}

static VOID GpControl(WDFQUEUE queue, WDFREQUEST request, size_t outputLength,
                      size_t inputLength, ULONG code)
{
    UNREFERENCED_PARAMETER(outputLength);
    GP_DEVICE *d = GpDevice(WdfIoQueueGetDevice(queue));
    NTSTATUS s = STATUS_INVALID_DEVICE_REQUEST;
    ULONG_PTR bytes = 0;
    if (code == IOCTL_SUNXI_GPADC_QUERY) {
        SUNXI_GPADC_CAPS *out;
        s = WdfRequestRetrieveOutputBuffer(request,sizeof(*out),(PVOID *)&out,NULL);
        if (NT_SUCCESS(s)) {
            *out = d->Caps;
            bytes = sizeof(*out);
        }
    } else if (code == IOCTL_SUNXI_GPADC_READ) {
        SUNXI_GPADC_READ *in;
        SUNXI_GPADC_SAMPLE *out;
        s = WdfRequestRetrieveInputBuffer(request,sizeof(*in),(PVOID *)&in,NULL);
        if (NT_SUCCESS(s) && inputLength != sizeof(*in)) s = STATUS_INVALID_PARAMETER;
        if (NT_SUCCESS(s) && in->Version != SUNXI_GPADC_VERSION) s = STATUS_REVISION_MISMATCH;
        if (NT_SUCCESS(s)) {
            ULONG channel = in->Channel;
            s = WdfRequestRetrieveOutputBuffer(request,sizeof(*out),(PVOID *)&out,NULL);
            if (NT_SUCCESS(s)) s = ReadChannel(d,request,channel,out);
            if (NT_SUCCESS(s)) bytes = sizeof(*out);
        }
    }
    WdfRequestCompleteWithInformation(request,s,bytes);
}

static NTSTATUS GpAdd(WDFDRIVER driver, PWDFDEVICE_INIT init)
{
    UNREFERENCED_PARAMETER(driver);
    WDFDEVICE device;
    WDF_OBJECT_ATTRIBUTES attrs;
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_INTERRUPT_CONFIG irq;
    WDF_IO_QUEUE_CONFIG queue;
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = GpPrepare;
    pnp.EvtDeviceReleaseHardware = GpRelease;
    WdfDeviceInitSetPnpPowerEventCallbacks(init,&pnp);
    WdfDeviceInitSetDeviceType(init,FILE_DEVICE_UNKNOWN);
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attrs,GP_DEVICE);
    NTSTATUS s = WdfDeviceCreate(&init,&attrs,&device);
    if (!NT_SUCCESS(s)) return s;
    GP_DEVICE *d = GpDevice(device);
    KeInitializeEvent(&d->ReadyEvent,SynchronizationEvent,FALSE);
    WDF_INTERRUPT_CONFIG_INIT(&irq,GpIsr,GpDpc);
    irq.EvtInterruptEnable = GpEnable;
    irq.EvtInterruptDisable = GpDisable;
    s = WdfInterruptCreate(device,&irq,WDF_NO_OBJECT_ATTRIBUTES,&d->Interrupt);
    if (!NT_SUCCESS(s)) return s;
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&queue,WdfIoQueueDispatchSequential);
    queue.PowerManaged = WdfTrue;
    queue.EvtIoDeviceControl = GpControl;
    WDF_OBJECT_ATTRIBUTES_INIT(&attrs);
    attrs.ExecutionLevel = WdfExecutionLevelPassive;
    s = WdfIoQueueCreate(device,&queue,&attrs,WDF_NO_HANDLE);
    if (!NT_SUCCESS(s)) return s;
    return WdfDeviceCreateDeviceInterface(device,&GUID_DEVINTERFACE_SUNXI_GPADC,NULL);
}

NTSTATUS DriverEntry(PDRIVER_OBJECT object, PUNICODE_STRING path)
{
    WDF_DRIVER_CONFIG cfg;
    WDF_DRIVER_CONFIG_INIT(&cfg,GpAdd);
    return WdfDriverCreate(object,path,WDF_NO_OBJECT_ATTRIBUTES,&cfg,WDF_NO_HANDLE);
}

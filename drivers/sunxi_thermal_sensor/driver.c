/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "../../lib/sunxi_common/sunxi_common.h"
#include <poclass.h>
#include <initguid.h>
#include "sunxi_ths_interface.h"

#define CHANNELS 5u
#define READY 0x1fu
#define SAMPLE_MS 50
#define MAX_AGE_100NS (250ull * 10000)

/*
 * One binary, two roles chosen by the hardware ID:
 *  - RADXA510 (\_SB.THS0) owns the THS block: it calibrates and samples all
 *    five channels and answers IOCTL_THERMAL_READ_TEMPERATURE with the hottest
 *    (the aggregate zone \_TZ.TZHS), and IOCTL_SUNXI_THS_READ_CHANNELS with
 *    every channel for the channel devices.
 *  - RADXA512 (\_SB.THS0.SENn, firmware PcdSunxiThsChannels) is one physical
 *    channel n (sunxi,ths-channel): it touches no hardware, reads the owner's
 *    latest sample through the interface GUID_SUNXI_THS_CHANNELS and answers
 *    IOCTL_THERMAL_READ_TEMPERATURE for its own zone (GPU, NPU, DDR, ...).
 */
typedef enum { RoleOwner, RoleChannel } ROLE;

typedef struct {
    ROLE Role;
    SUNXI_MMIO Mmio;
    ULONG Trim[CHANNELS];
    WDFQUEUE Pending, Spare;
    ULONGLONG NextTick, Entered;
    WDFTIMER Timer;
    WDFWAITLOCK Lock;
    BOOLEAN Online;
    ULONGLONG LastSample;
    ULONG Temperature;          /* tenths of kelvin: the hottest (owner) or this channel */
    ULONG Channel[CHANNELS];    /* owner: every channel, tenths of kelvin */
    ULONG Index;                /* channel role: which channel */
    WDFIOTARGET Owner;          /* channel role: the RADXA510 device */
} SENSOR;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(SENSOR, Sensor)
typedef struct { ULONG Low, High; ULONGLONG Deadline; } WAIT_CONTEXT;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(WAIT_CONTEXT, WaitContext)

static LONG MilliC(ULONG code)
{
    return code > 1769 ? (2822 - (LONG)code) * 62 : (2835 - (LONG)code) * 59;
}

static ULONG DeciKelvin(LONG milliC)
{
    return (ULONG)((milliC + 273150 + 50) / 100);
}

static NTSTATUS ReadFactoryData(WDFDEVICE device)
{
    static const SUNXI_VARIANT variants[] = {{"allwinner,sun60iw2p1-ths", NULL}};
    SUNXI_DSD dsd = NULL;
    SUNXI_ARG words = NULL, item = NULL;
    const SUNXI_VARIANT *match;
    ULONG raw[3] = {0}, ft, codes[CHANNELS];
    NTSTATUS status = SunxiEvaluateDsd(WdfDeviceWdmGetPhysicalDevice(device), &dsd);
    if (!NT_SUCCESS(status)) return status;
    status = SunxiCheckInterface(dsd);
    if (NT_SUCCESS(status)) status = SunxiMatchCompatible(dsd, variants, RTL_NUMBER_OF(variants), &match);
    if (NT_SUCCESS(status)) status = SunxiProperty(dsd, "sunxi,ths-calibration", &words);
    for (ULONG i = 0; NT_SUCCESS(status) && i < 3; ++i) {
        ULONGLONG value = 0;
        status = SunxiElement(words, i, &item);
        if (NT_SUCCESS(status)) status = SunxiInteger(item, &value);
        if (value > MAXULONG) status = STATUS_ACPI_INVALID_DATA;
        raw[i] = (ULONG)value;
    }
    if (NT_SUCCESS(status) && SunxiElement(words, 3, &item) != STATUS_NO_MORE_ENTRIES)
        status = STATUS_ACPI_INVALID_DATA;
    ExFreePool(dsd);
    if (!NT_SUCCESS(status)) return status;
    ft = raw[0] & 0xfff;
    if (!ft || ft == 0xfff) return STATUS_DEVICE_DATA_ERROR;
    codes[0] = raw[0] >> 12;
    codes[1] = (raw[0] >> 24) | (raw[1] << 8);
    codes[2] = raw[1] >> 4;
    codes[3] = raw[1] >> 16;
    codes[4] = (raw[1] >> 28) | (raw[2] << 4);
    for (ULONG i = 0; i < CHANNELS; ++i) {
        ULONG code = codes[i] & 0xfff;
        LONG trim = 0x800 - ((LONG)ft * 100 - MilliC(code)) / -62;
        if (!code || code == 0xfff || trim < 0 || trim > 0xfff) return STATUS_DEVICE_DATA_ERROR;
        Sensor(device)->Trim[i] = (ULONG)trim;
    }
    return STATUS_SUCCESS;
}

/* Channel role: compatible, interface 1 and the channel number from _DSD. */
static NTSTATUS ReadChannelData(WDFDEVICE device)
{
    static const SUNXI_VARIANT variants[] = {{"allwinner,sun60iw2p1-ths-channel", NULL}};
    SUNXI_DSD dsd = NULL;
    SUNXI_ARG item = NULL;
    const SUNXI_VARIANT *match;
    ULONGLONG value = 0;
    NTSTATUS status = SunxiEvaluateDsd(WdfDeviceWdmGetPhysicalDevice(device), &dsd);
    if (!NT_SUCCESS(status)) return status;
    status = SunxiCheckInterface(dsd);
    if (NT_SUCCESS(status)) status = SunxiMatchCompatible(dsd, variants, RTL_NUMBER_OF(variants), &match);
    if (NT_SUCCESS(status)) status = SunxiProperty(dsd, "sunxi,ths-channel", &item);
    if (NT_SUCCESS(status)) status = SunxiInteger(item, &value);
    ExFreePool(dsd);
    if (!NT_SUCCESS(status)) return status;
    if (value >= CHANNELS) return STATUS_ACPI_INVALID_DATA;
    Sensor(device)->Index = (ULONG)value;
    return STATUS_SUCCESS;
}

/*
 * Channel role: open the owner. There is one THS block, so exactly one
 * GUID_SUNXI_THS_CHANNELS interface may be present; anything else is a
 * configuration error rather than a guess.
 */
static NTSTATUS OpenOwner(WDFDEVICE device)
{
    SENSOR *s = Sensor(device);
    PZZWSTR list = NULL;
    NTSTATUS status = IoGetDeviceInterfaces(&GUID_SUNXI_THS_CHANNELS, NULL, 0, &list);
    if (!NT_SUCCESS(status)) return status;
    if (!list || !*list) { if (list) ExFreePool(list); return STATUS_DEVICE_NOT_READY; }
    if (list[wcslen(list) + 1]) { ExFreePool(list); return STATUS_DEVICE_CONFIGURATION_ERROR; }
    UNICODE_STRING name;
    RtlInitUnicodeString(&name, list);
    WDF_OBJECT_ATTRIBUTES a;
    WDF_OBJECT_ATTRIBUTES_INIT(&a);
    a.ParentObject = device;
    status = WdfIoTargetCreate(device, &a, &s->Owner);
    if (NT_SUCCESS(status)) {
        WDF_IO_TARGET_OPEN_PARAMS open;
        WDF_IO_TARGET_OPEN_PARAMS_INIT_OPEN_BY_NAME(&open, &name, FILE_READ_DATA);
        status = WdfIoTargetOpen(s->Owner, &open);
        if (!NT_SUCCESS(status)) { WdfObjectDelete(s->Owner); s->Owner = NULL; }
    }
    ExFreePool(list);
    return status;
}

EVT_WDF_DEVICE_PREPARE_HARDWARE Prepare;
NTSTATUS Prepare(WDFDEVICE device, WDFCMRESLIST raw, WDFCMRESLIST resources)
{
    SENSOR *s = Sensor(device);
    const ULONG apertureSize = 0x500;
    const USHORT unsupportedAccess = CM_RESOURCE_MEMORY_READ_ONLY | CM_RESOURCE_MEMORY_WRITE_ONLY;
    PCM_PARTIAL_RESOURCE_DESCRIPTOR busMemory, mem;

    if (s->Role == RoleChannel) {
        /* RADXA512 v1 has no resources. */
        if (WdfCmResourceListGetCount(raw) != 0 || WdfCmResourceListGetCount(resources) != 0)
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        NTSTATUS status = ReadChannelData(device);
        return NT_SUCCESS(status) ? OpenOwner(device) : status;
    }

    /* RADXA510 v1 assigns only the A733 THS0 aperture. Map its translated address. */
    if (WdfCmResourceListGetCount(raw) != 1 || WdfCmResourceListGetCount(resources) != 1)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    busMemory = WdfCmResourceListGetDescriptor(raw, 0);
    mem = WdfCmResourceListGetDescriptor(resources, 0);
    if (!busMemory || !mem || busMemory->Type != CmResourceTypeMemory || mem->Type != CmResourceTypeMemory ||
        busMemory->u.Memory.Start.QuadPart != 0x02522000 ||
        busMemory->u.Memory.Length != apertureSize || mem->u.Memory.Length != apertureSize ||
        (busMemory->Flags & unsupportedAccess) || (mem->Flags & unsupportedAccess) ||
        mem->u.Memory.Start.QuadPart <= 0 || (mem->u.Memory.Start.QuadPart & (sizeof(ULONG) - 1)))
        return STATUS_DEVICE_CONFIGURATION_ERROR;

    NTSTATUS status = ReadFactoryData(device);
    if (!NT_SUCCESS(status)) return status;
    s->Mmio.Length = mem->u.Memory.Length;
    s->Mmio.Base = MmMapIoSpaceEx(mem->u.Memory.Start, s->Mmio.Length, PAGE_READWRITE | PAGE_NOCACHE);
    return s->Mmio.Base ? STATUS_SUCCESS : STATUS_INSUFFICIENT_RESOURCES;
}
EVT_WDF_DEVICE_RELEASE_HARDWARE Release;
NTSTATUS Release(WDFDEVICE device, WDFCMRESLIST resources)
{
    SENSOR *s = Sensor(device);
    UNREFERENCED_PARAMETER(resources);
    if (s->Mmio.Base) MmUnmapIoSpace(s->Mmio.Base, s->Mmio.Length);
    s->Mmio.Base = NULL;
    if (s->Owner) { WdfIoTargetClose(s->Owner); WdfObjectDelete(s->Owner); s->Owner = NULL; }
    return STATUS_SUCCESS;
}

EVT_WDF_DEVICE_D0_ENTRY Enter;
NTSTATUS Enter(WDFDEVICE device, WDF_POWER_DEVICE_STATE previous)
{
    SENSOR *s = Sensor(device);
    UNREFERENCED_PARAMETER(previous);
    if (s->Role == RoleOwner) {
        for (ULONG i = 0; i < CHANNELS; ++i) {
            ULONG shift = (i & 1) * 16;
            SunxiModify32(&s->Mmio, 0xa0 + (i / 2) * 4, 0xfffu << shift, s->Trim[i] << shift);
        }
        SunxiWrite32(&s->Mmio, 0, (479u << 16) | 47);
        SunxiModify32(&s->Mmio, 0x30, 7, 5);
        SunxiModify32(&s->Mmio, 0x08, 0xfffff000, 28u << 12);
        SunxiModify32(&s->Mmio, 4, READY, READY);
        SunxiWrite32(&s->Mmio, 0x20, READY); // Discard pre-handoff/resume ready bits.
    }
    WdfWaitLockAcquire(s->Lock, NULL);
    s->LastSample = 0;
    s->Online = TRUE;
    s->Entered = KeQueryInterruptTime();
    s->NextTick = s->Entered + SAMPLE_MS * 10000;
    WdfIoQueueStart(s->Pending);
    WdfIoQueueStart(s->Spare);
    WdfTimerStart(s->Timer, WDF_REL_TIMEOUT_IN_MS(SAMPLE_MS));
    WdfWaitLockRelease(s->Lock);
    return STATUS_SUCCESS;
}

EVT_WDF_DEVICE_D0_EXIT Leave;
NTSTATUS Leave(WDFDEVICE device, WDF_POWER_DEVICE_STATE next)
{
    SENSOR *s = Sensor(device);
    UNREFERENCED_PARAMETER(next);
    WdfWaitLockAcquire(s->Lock, NULL);
    s->Online = FALSE;
    s->LastSample = 0;
    WdfWaitLockRelease(s->Lock);
    WdfTimerStop(s->Timer, TRUE);
    WdfIoQueuePurgeSynchronously(s->Pending);
    WdfIoQueuePurgeSynchronously(s->Spare);
    return STATUS_SUCCESS;
}

/* Owner: one complete five-channel sample, or nothing (no stale or partial data). */
static VOID RefreshOwner(SENSOR *s, ULONGLONG now)
{
    ULONG flags = 0, code = 0, sample[CHANNELS];
    LONG hottest = MINLONG;
    SunxiRead32(&s->Mmio, 0x20, &flags);
    if ((flags & READY) != READY) return;
    for (ULONG i = 0; i < CHANNELS; ++i) {
        SunxiRead32(&s->Mmio, 0xc0 + i * 4, &code);
        if (code == 0 || code >= 0xfff) {
            s->LastSample = 0;
            SunxiWrite32(&s->Mmio, 0x20, READY);
            return;
        }
        LONG t = MilliC(code);
        sample[i] = DeciKelvin(t);
        if (t > hottest) hottest = t;
    }
    SunxiWrite32(&s->Mmio, 0x20, READY);
    RtlCopyMemory(s->Channel, sample, sizeof(sample));
    s->Temperature = DeciKelvin(hottest);
    s->LastSample = now;
}

/*
 * Channel: the owner's latest sample. Called at PASSIVE_LEVEL with the
 * channel's lock held; the owner answers from its own lock, so there is no
 * lock-order cycle (owner never calls a channel).
 */
static VOID RefreshChannel(SENSOR *s, ULONGLONG now)
{
    SUNXI_THS_CHANNELS out;
    WDF_MEMORY_DESCRIPTOR desc;
    WDF_REQUEST_SEND_OPTIONS options;
    ULONG_PTR bytes = 0;
    if (!s->Owner) return;
    RtlZeroMemory(&out, sizeof(out));
    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&desc, &out, sizeof(out));
    WDF_REQUEST_SEND_OPTIONS_INIT(&options, WDF_REQUEST_SEND_OPTION_TIMEOUT);
    WDF_REQUEST_SEND_OPTIONS_SET_TIMEOUT(&options, WDF_REL_TIMEOUT_IN_MS(100));
    NTSTATUS status = WdfIoTargetSendInternalIoctlSynchronously(s->Owner, NULL, IOCTL_SUNXI_THS_READ_CHANNELS,
                                                               NULL, &desc, &options, &bytes);
    if (!NT_SUCCESS(status) || bytes != sizeof(out) || out.Version != SUNXI_THS_CHANNELS_VERSION ||
        out.Count != CHANNELS || !out.SampleTime || out.SampleTime > now || now - out.SampleTime > MAX_AGE_100NS) {
        s->LastSample = 0;
        return;
    }
    s->Temperature = out.DeciKelvin[s->Index];
    s->LastSample = out.SampleTime;
}

static VOID Refresh(SENSOR *s, ULONGLONG now)
{
    if (s->Role == RoleOwner) RefreshOwner(s, now);
    else RefreshChannel(s, now);
}

static VOID Service(SENSOR *s, WDFREQUEST request, ULONGLONG now)
{
    WAIT_CONTEXT *w = WaitContext(request);
    BOOLEAN fresh = s->LastSample && now - s->LastSample <= MAX_AGE_100NS;
    if (fresh && (now >= w->Deadline || s->Temperature < w->Low || s->Temperature > w->High)) {
        ULONG *out;
        NTSTATUS status = WdfRequestRetrieveOutputBuffer(request, sizeof(*out), (PVOID *)&out, NULL);
        if (NT_SUCCESS(status)) *out = s->Temperature;
        WdfRequestCompleteWithInformation(request, status, NT_SUCCESS(status) ? sizeof(*out) : 0);
    } else if (!fresh && (now >= w->Deadline || now - (s->LastSample ? s->LastSample : s->Entered) > MAX_AGE_100NS)) {
        WdfRequestComplete(request, STATUS_DEVICE_NOT_READY);
    } else {
        if (w->Deadline < s->NextTick) {
            s->NextTick = w->Deadline;
            WdfTimerStart(s->Timer, -(LONGLONG)(w->Deadline - now));
        }
        NTSTATUS status = WdfRequestForwardToIoQueue(request, s->Pending);
        if (!NT_SUCCESS(status)) WdfRequestComplete(request, status);
    }
}

EVT_WDF_TIMER SampleTimer;
VOID SampleTimer(WDFTIMER timer)
{
    SENSOR *s = Sensor((WDFDEVICE)WdfTimerGetParentObject(timer));
    WdfWaitLockAcquire(s->Lock, NULL);
    if (s->Online) {
        ULONG count;
        ULONGLONG now = KeQueryInterruptTime();
        Refresh(s, now);
        WDFQUEUE previous = s->Pending;
        s->Pending = s->Spare;
        s->Spare = previous;
        s->NextTick = now + SAMPLE_MS * 10000;
        WdfTimerStart(timer, WDF_REL_TIMEOUT_IN_MS(SAMPLE_MS));
        WdfIoQueueGetState(previous, &count, NULL);
        for (ULONG i = 0; i < count; ++i) {
            WDFREQUEST req;
            if (!NT_SUCCESS(WdfIoQueueRetrieveNextRequest(previous, &req))) break;
            Service(s, req, now);
        }

    }
    WdfWaitLockRelease(s->Lock);
}

/* Owner only: the latest complete sample of every channel. */
static VOID ReadChannels(SENSOR *s, WDFREQUEST request)
{
    SUNXI_THS_CHANNELS *out;
    NTSTATUS status = WdfRequestRetrieveOutputBuffer(request, sizeof(*out), (PVOID *)&out, NULL);
    if (!NT_SUCCESS(status)) { WdfRequestComplete(request, status); return; }
    WdfWaitLockAcquire(s->Lock, NULL);
    ULONGLONG now = KeQueryInterruptTime();
    if (s->Online) Refresh(s, now);
    if (!s->Online || !s->LastSample || now - s->LastSample > MAX_AGE_100NS) {
        WdfWaitLockRelease(s->Lock);
        WdfRequestComplete(request, STATUS_DEVICE_NOT_READY);
        return;
    }
    RtlZeroMemory(out, sizeof(*out));
    out->Version = SUNXI_THS_CHANNELS_VERSION;
    out->Count = CHANNELS;
    out->SampleTime = s->LastSample;
    RtlCopyMemory(out->DeciKelvin, s->Channel, sizeof(s->Channel));
    WdfWaitLockRelease(s->Lock);
    WdfRequestCompleteWithInformation(request, STATUS_SUCCESS, sizeof(*out));
}

EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL Control;
VOID Control(WDFQUEUE queue, WDFREQUEST request, size_t outSize, size_t inSize, ULONG ioctl)
{
    SENSOR *s = Sensor(WdfIoQueueGetDevice(queue));
    THERMAL_WAIT_READ *input;
    if (ioctl == IOCTL_SUNXI_THS_READ_CHANNELS && s->Role == RoleOwner) {
        /* Kernel callers only: the internal queue handler is the same function. */
        if (WdfRequestGetRequestorMode(request) != KernelMode) { WdfRequestComplete(request, STATUS_ACCESS_DENIED); return; }
        ReadChannels(s, request);
        return;
    }
    if (ioctl != IOCTL_THERMAL_READ_TEMPERATURE) { WdfRequestComplete(request, STATUS_NOT_SUPPORTED); return; }
    if (outSize < sizeof(ULONG) || inSize < sizeof(*input)) { WdfRequestComplete(request, STATUS_BUFFER_TOO_SMALL); return; }
    NTSTATUS status = WdfRequestRetrieveInputBuffer(request, sizeof(*input), (PVOID *)&input, NULL);
    if (!NT_SUCCESS(status)) { WdfRequestComplete(request, status); return; }
    ULONGLONG now = KeQueryInterruptTime();
    WAIT_CONTEXT *w = WaitContext(request);
    w->Low = input->LowTemperature;
    w->High = input->HighTemperature;
    w->Deadline = (ULONG)input->Timeout == MAXULONG ? MAXULONGLONG : now + (ULONG)input->Timeout * 10000ull;
    WdfWaitLockAcquire(s->Lock, NULL);
    if (s->Online) {
        now = KeQueryInterruptTime();
        Refresh(s, now);
        Service(s, request, now);

    } else WdfRequestComplete(request, STATUS_DEVICE_NOT_READY);
    WdfWaitLockRelease(s->Lock);
}

/* RADXA512 selects the channel role; anything else (RADXA510) is the owner. */
static ROLE RoleOf(PWDFDEVICE_INIT init)
{
    WCHAR ids[128];
    ULONG length = 0;
    RtlZeroMemory(ids, sizeof(ids));
    NTSTATUS status = WdfFdoInitQueryProperty(init, DevicePropertyHardwareID, sizeof(ids) - sizeof(WCHAR), ids, &length);
    if (!NT_SUCCESS(status)) return RoleOwner;
    for (PCWSTR id = ids; *id && (ULONG_PTR)((PCUCHAR)id - (PCUCHAR)ids) < sizeof(ids); id += wcslen(id) + 1)
        if (wcsstr(id, L"RADXA512")) return RoleChannel;
    return RoleOwner;
}

EVT_WDF_DRIVER_DEVICE_ADD Add;
NTSTATUS Add(WDFDRIVER driver, PWDFDEVICE_INIT init)
{
    WDF_DEVICE_PNP_CAPABILITIES caps;
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_OBJECT_ATTRIBUTES a;
    WDF_IO_QUEUE_CONFIG q;
    WDF_TIMER_CONFIG timer;
    WDFDEVICE dev;
    UNREFERENCED_PARAMETER(driver);
    ROLE role = RoleOf(init);
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&a, WAIT_CONTEXT);
    WdfDeviceInitSetRequestAttributes(init, &a);
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = Prepare;
    pnp.EvtDeviceReleaseHardware = Release;
    pnp.EvtDeviceD0Entry = Enter;
    pnp.EvtDeviceD0Exit = Leave;
    WdfDeviceInitSetPnpPowerEventCallbacks(init, &pnp);
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&a, SENSOR);
    a.ExecutionLevel = WdfExecutionLevelPassive;
    NTSTATUS status = WdfDeviceCreate(&init, &a, &dev);
    if (!NT_SUCCESS(status)) return status;
    WDF_DEVICE_PNP_CAPABILITIES_INIT(&caps);
    caps.SurpriseRemovalOK = WdfTrue;
    WdfDeviceSetPnpCapabilities(dev, &caps);
    SENSOR *s = Sensor(dev);
    s->Role = role;
    if (role == RoleOwner) {
        /* Enabled by WDF while started; the channel devices open it. */
        status = WdfDeviceCreateDeviceInterface(dev, &GUID_SUNXI_THS_CHANNELS, NULL);
        if (!NT_SUCCESS(status)) return status;
    }
    WDF_OBJECT_ATTRIBUTES_INIT(&a);
    a.ParentObject = dev;
    status = WdfWaitLockCreate(&a, &s->Lock);
    if (!NT_SUCCESS(status)) return status;
    WDF_TIMER_CONFIG_INIT(&timer, SampleTimer);
    timer.AutomaticSerialization = FALSE;
    a.ExecutionLevel = WdfExecutionLevelPassive;
    status = WdfTimerCreate(&timer, &a, &s->Timer);
    if (!NT_SUCCESS(status)) return status;
    WDF_IO_QUEUE_CONFIG_INIT(&q, WdfIoQueueDispatchManual);
    q.PowerManaged = WdfFalse;
    status = WdfIoQueueCreate(dev, &q, WDF_NO_OBJECT_ATTRIBUTES, &s->Pending);
    if (!NT_SUCCESS(status)) return status;
    status = WdfIoQueueCreate(dev, &q, WDF_NO_OBJECT_ATTRIBUTES, &s->Spare);
    if (!NT_SUCCESS(status)) return status;
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&q, WdfIoQueueDispatchParallel);
    q.EvtIoDeviceControl = Control;
    q.EvtIoInternalDeviceControl = Control;
    q.PowerManaged = WdfFalse;
    return WdfIoQueueCreate(dev, &q, WDF_NO_OBJECT_ATTRIBUTES, NULL);
}
DRIVER_INITIALIZE DriverEntry;
NTSTATUS DriverEntry(PDRIVER_OBJECT object, PUNICODE_STRING path)
{
    WDF_DRIVER_CONFIG config;
    WDF_DRIVER_CONFIG_INIT(&config, Add);
    return WdfDriverCreate(object, path, WDF_NO_OBJECT_ATTRIBUTES, &config, WDF_NO_HANDLE);
}

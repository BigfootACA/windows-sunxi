/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "battery_provider.h"

static const GUID BatteryProviderGuid = SUNXI_BATTERY_PROVIDER_GUID;

typedef struct {
    PDEVICE_OBJECT Pdo;
    PDEVICE_OBJECT Lower;
    PDEVICE_OBJECT Parent;
    IO_REMOVE_LOCK RemoveLock;
    EX_RUNDOWN_REF Access;
    KMUTEX SampleLock;
    SUNXI_BATTERY_PROVIDER Provider;
    PVOID Subscription;
    PVOID volatile ClassData;
    ULONGLONG LastSample;
    ULONGLONG Generation;
    ULONG Tag;
    ULONG LastTag;
    BOOLEAN AccessDrained;
} BATTERY_CONTEXT;

static NTSTATUS Complete(PIRP irp, NTSTATUS status)
{
    irp->IoStatus.Status = status;
    irp->IoStatus.Information = 0;
    IoCompleteRequest(irp, IO_NO_INCREMENT);
    return status;
}

// Access protects the provider's lifetime. SampleLock serializes snapshot
// validation and the last confirmed pack identity, independent of class I/O.
static NTSTATUS EnterSample(BATTERY_CONTEXT *battery)
{
    if (KeGetCurrentIrql() != PASSIVE_LEVEL ||
        !ExAcquireRundownProtection(&battery->Access))
        return STATUS_DEVICE_NOT_READY;
    KeWaitForSingleObject(&battery->SampleLock, Executive, KernelMode, FALSE, NULL);
    return STATUS_SUCCESS;
}

static void LeaveSample(BATTERY_CONTEXT *battery)
{
    KeReleaseMutex(&battery->SampleLock, FALSE);
    ExReleaseRundownProtection(&battery->Access);
}

static NTSTATUS ReadSample(BATTERY_CONTEXT *battery, SUNXI_BATTERY_REPORT *report,
    BOOLEAN *onLine)
{
    SUNXI_BATTERY_TELEMETRY sample = {0};
    NTSTATUS status = battery->Provider.Read(battery->Provider.Header.Context, &sample);
    if (!NT_SUCCESS(status))
        return status;

    const ULONGLONG now = KeQueryInterruptTime();
    if (!sample.SampleTime100ns || sample.SampleTime100ns > now ||
        sample.SampleTime100ns < battery->LastSample ||
        now - sample.SampleTime100ns > battery->Provider.MaxSampleAge100ns)
        return STATUS_DEVICE_NOT_READY;
    const ULONGLONG generation = sample.PackGeneration;
    const SUNXI_BATTERY_SAMPLE_RESULT result = SunxiBatteryValidateAndConvert(
        &sample, generation, now, battery->Provider.MaxSampleAge100ns, report);
    switch (result) {
    case SunxiBatterySampleUnknown:
    case SunxiBatterySampleStale:
        return STATUS_DEVICE_NOT_READY;
    case SunxiBatterySampleAbsent:
        battery->LastSample = sample.SampleTime100ns;
        battery->Tag = BATTERY_TAG_INVALID;
        return STATUS_NO_SUCH_DEVICE;
    case SunxiBatterySampleOk:
        break;
    default:
        return STATUS_DEVICE_PROTOCOL_ERROR;
    }

    if (generation < battery->Generation ||
        (!battery->Tag && generation == battery->Generation))
        return STATUS_DEVICE_NOT_READY;
    if (generation != battery->Generation) {
        if (battery->LastTag == MAXULONG) {
            battery->Tag = BATTERY_TAG_INVALID;
            return STATUS_INTEGER_OVERFLOW;
        }
        battery->Generation = generation;
        battery->Tag = ++battery->LastTag;
    }
    battery->LastSample = sample.SampleTime100ns;
    *onLine = (sample.Valid & SUNXI_BATTERY_VALID_INPUT) != 0 && sample.InputPresent == 1;
    return STATUS_SUCCESS;
}

static NTSTATUS QueryTag(PVOID context, PULONG tag)
{
    BATTERY_CONTEXT *battery = context;
    SUNXI_BATTERY_REPORT report;
    BOOLEAN onLine;
    *tag = BATTERY_TAG_INVALID;
    NTSTATUS status = EnterSample(battery);
    if (!NT_SUCCESS(status))
        return status;
    status = ReadSample(battery, &report, &onLine);
    if (NT_SUCCESS(status))
        *tag = battery->Tag;
    LeaveSample(battery);
    return status;
}

static NTSTATUS QueryStatus(PVOID context, ULONG tag, PBATTERY_STATUS state)
{
    BATTERY_CONTEXT *battery = context;
    SUNXI_BATTERY_REPORT report;
    BOOLEAN onLine;
    if (!tag)
        return STATUS_NO_SUCH_DEVICE;
    NTSTATUS status = EnterSample(battery);
    if (!NT_SUCCESS(status))
        return status;
    status = ReadSample(battery, &report, &onLine);
    if (NT_SUCCESS(status)) {
        if (tag != battery->Tag) {
            status = STATUS_NO_SUCH_DEVICE;
        } else {
            state->PowerState = onLine ? BATTERY_POWER_ON_LINE : 0;
            if (report.PowerState & SUNXI_BATTERY_POWER_CHARGING)
                state->PowerState |= BATTERY_CHARGING;
            if (report.PowerState & SUNXI_BATTERY_POWER_DISCHARGING)
                state->PowerState |= BATTERY_DISCHARGING;
            state->Capacity = report.RemainingMilliwattHours;
            state->Voltage = report.VoltageMillivolts;
            state->Rate = report.RateMilliwatts;
        }
    }
    LeaveSample(battery);
    return status;
}

static NTSTATUS QueryInfo(PVOID context, ULONG tag, BATTERY_QUERY_INFORMATION_LEVEL level,
    LONG rate, PVOID buffer, ULONG length, PULONG returned)
{
    BATTERY_CONTEXT *battery = context;
    SUNXI_BATTERY_REPORT report;
    BATTERY_INFORMATION info = {0};
    BOOLEAN onLine;

    UNREFERENCED_PARAMETER(rate);
    *returned = 0;
    if (!tag)
        return STATUS_NO_SUCH_DEVICE;
    if (level != BatteryInformation)
        return STATUS_INVALID_DEVICE_REQUEST;
    if (!buffer || length < sizeof(info))
        return STATUS_BUFFER_TOO_SMALL;

    NTSTATUS status = EnterSample(battery);
    if (!NT_SUCCESS(status))
        return status;
    status = ReadSample(battery, &report, &onLine);
    if (NT_SUCCESS(status) && tag != battery->Tag)
        status = STATUS_NO_SUCH_DEVICE;
    if (NT_SUCCESS(status)) {
        status = battery->Provider.DescribePack(battery->Provider.Header.Context,
            battery->Generation, &info);
        if (NT_SUCCESS(status)) {
            if ((info.Capabilities & BATTERY_CAPACITY_RELATIVE) != 0) {
                status = STATUS_DEVICE_PROTOCOL_ERROR;
            } else {
                info.Capabilities &= BATTERY_SYSTEM_BATTERY | BATTERY_IS_SHORT_TERM;
                info.FullChargedCapacity = report.FullChargedMilliwattHours;
                RtlCopyMemory(buffer, &info, sizeof(info));
                *returned = sizeof(info);
            }
        }
    }
    LeaveSample(battery);
    return status;
}

static NTSTATUS SetInfo(PVOID context, ULONG tag, BATTERY_SET_INFORMATION_LEVEL level, PVOID buffer)
{
    UNREFERENCED_PARAMETER(context);
    UNREFERENCED_PARAMETER(tag);
    UNREFERENCED_PARAMETER(level);
    UNREFERENCED_PARAMETER(buffer);
    return STATUS_NOT_SUPPORTED;
}

static NTSTATUS SetNotify(PVOID context, ULONG tag, PBATTERY_NOTIFY notify)
{
    UNREFERENCED_PARAMETER(context);
    UNREFERENCED_PARAMETER(tag);
    UNREFERENCED_PARAMETER(notify);
    // The supplier reports unconditional changes. We do not arm thresholds.
    return STATUS_NOT_SUPPORTED;
}

static NTSTATUS DisableNotify(PVOID context)
{
    UNREFERENCED_PARAMETER(context);
    return STATUS_NOT_SUPPORTED;
}

static VOID ProviderChanged(PVOID context)
{
    BATTERY_CONTEXT *battery = context;
    if (KeGetCurrentIrql() == PASSIVE_LEVEL &&
        ExAcquireRundownProtection(&battery->Access)) {
        PVOID classData = InterlockedCompareExchangePointer(&battery->ClassData, NULL, NULL);
        if (classData)
            BatteryClassStatusNotify(classData);
        ExReleaseRundownProtection(&battery->Access);
    }
}

static IO_COMPLETION_ROUTINE QueryCompleted;
static NTSTATUS QueryCompleted(PDEVICE_OBJECT target, PIRP irp, PVOID event)
{
    UNREFERENCED_PARAMETER(target);
    UNREFERENCED_PARAMETER(irp);
    if (event)
        KeSetEvent(event, IO_NO_INCREMENT, FALSE);
    return STATUS_MORE_PROCESSING_REQUIRED;
}

static NTSTATUS QueryProvider(PDEVICE_OBJECT pdo, PDEVICE_OBJECT parent,
    SUNXI_BATTERY_PROVIDER *provider)
{
    PDEVICE_OBJECT target = IoGetAttachedDeviceReference(parent);
    PIRP irp = IoAllocateIrp(target->StackSize, FALSE);
    NTSTATUS status = STATUS_INSUFFICIENT_RESOURCES;
    if (irp) {
        KEVENT done;
        PIO_STACK_LOCATION stack = IoGetNextIrpStackLocation(irp);
        KeInitializeEvent(&done, NotificationEvent, FALSE);
        stack->MajorFunction = IRP_MJ_PNP;
        stack->MinorFunction = IRP_MN_QUERY_INTERFACE;
        stack->Parameters.QueryInterface.InterfaceType = &BatteryProviderGuid;
        stack->Parameters.QueryInterface.Size = sizeof(*provider);
        stack->Parameters.QueryInterface.Version = SUNXI_BATTERY_PROVIDER_VERSION;
        stack->Parameters.QueryInterface.Interface = &provider->Header;
        stack->Parameters.QueryInterface.InterfaceSpecificData = pdo;
        irp->IoStatus.Status = STATUS_NOT_SUPPORTED;
        IoSetCompletionRoutine(irp, QueryCompleted, &done, TRUE, TRUE, TRUE);
        status = IoCallDriver(target, irp);
        if (status == STATUS_PENDING)
            KeWaitForSingleObject(&done, Executive, KernelMode, FALSE, NULL);
        status = irp->IoStatus.Status;
        IoFreeIrp(irp);
    }
    ObDereferenceObject(target);
    return status;
}

static BOOLEAN ValidProvider(const SUNXI_BATTERY_PROVIDER *provider, PDEVICE_OBJECT parent)
{
    return provider->Header.Size == sizeof(*provider) &&
        provider->Header.Version == SUNXI_BATTERY_PROVIDER_VERSION &&
        provider->ParentPdo == parent && provider->Header.Context &&
        provider->Header.InterfaceReference && provider->Header.InterfaceDereference &&
        provider->MaxSampleAge100ns && provider->Read && provider->DescribePack &&
        provider->Unsubscribe;
}

static void StopBattery(BATTERY_CONTEXT *battery)
{
    if (!battery->Parent)
        return;
    ExWaitForRundownProtectionRelease(&battery->Access);
    battery->AccessDrained = TRUE;
    if (battery->Subscription) {
        battery->Provider.Unsubscribe(battery->Provider.Header.Context, battery->Subscription);
        battery->Subscription = NULL;
    }
    PVOID classData = InterlockedExchangePointer(&battery->ClassData, NULL);
    if (classData)
        BatteryClassUnload(classData);
    battery->Provider.Header.InterfaceDereference(battery->Provider.Header.Context);
    ObDereferenceObject(battery->Parent);
    battery->Parent = NULL;
    RtlZeroMemory(&battery->Provider, sizeof(battery->Provider));
    battery->Tag = BATTERY_TAG_INVALID;
    battery->Generation = 0;
    battery->LastSample = 0;
}

static NTSTATUS StartBattery(BATTERY_CONTEXT *battery, SUNXI_BATTERY_RESOLVE_PARENT resolve)
{
    PDEVICE_OBJECT parent = NULL;
    SUNXI_BATTERY_PROVIDER provider = {0};
    BATTERY_MINIPORT_INFO info = {0};
    PVOID classData = NULL;
    if (battery->Parent)
        return STATUS_SUCCESS;

    NTSTATUS status = resolve(battery->Pdo, &parent);
    if (!NT_SUCCESS(status))
        return status;
    if (!parent)
        return STATUS_DEVICE_NOT_READY;
    if (parent == battery->Pdo) {
        ObDereferenceObject(parent);
        return STATUS_DEVICE_NOT_READY;
    }

    status = QueryProvider(battery->Pdo, parent, &provider);
    if (!NT_SUCCESS(status)) {
        ObDereferenceObject(parent);
        return status;
    }
    if (!ValidProvider(&provider, parent) || !provider.Subscribe) {
        if (provider.Header.InterfaceDereference)
            provider.Header.InterfaceDereference(provider.Header.Context);
        ObDereferenceObject(parent);
        return STATUS_DEVICE_NOT_READY;
    }

    battery->Parent = parent;
    battery->Provider = provider;
    if (battery->AccessDrained) {
        ExReInitializeRundownProtection(&battery->Access);
        battery->AccessDrained = FALSE;
    }

    status = provider.Subscribe(provider.Header.Context, ProviderChanged, battery,
        &battery->Subscription);
    if (NT_SUCCESS(status) && !battery->Subscription)
        status = STATUS_DEVICE_PROTOCOL_ERROR;
    if (NT_SUCCESS(status)) {
        info.MajorVersion = BATTERY_CLASS_MAJOR_VERSION;
        info.MinorVersion = BATTERY_CLASS_MINOR_VERSION;
        info.Context = battery;
        info.Pdo = battery->Pdo;
        info.QueryTag = QueryTag;
        info.QueryInformation = QueryInfo;
        info.QueryStatus = QueryStatus;
        info.SetInformation = SetInfo;
        info.SetStatusNotify = SetNotify;
        info.DisableStatusNotify = DisableNotify;
        status = BatteryClassInitializeDevice(&info, &classData);
    }
    if (NT_SUCCESS(status) && classData) {
        InterlockedExchangePointer(&battery->ClassData, classData);
        return STATUS_SUCCESS;
    }
    StopBattery(battery);
    return NT_SUCCESS(status) ? STATUS_DEVICE_PROTOCOL_ERROR : status;
}

static NTSTATUS ResolveExactParent(PDEVICE_OBJECT battery, PDEVICE_OBJECT *parent)
{
    UNREFERENCED_PARAMETER(battery);
    *parent = NULL;
    // No battery child or AXP515 provider is established for the target board.
    return STATUS_DEVICE_NOT_READY;
}

static IO_COMPLETION_ROUTINE ReleaseIrp;
static NTSTATUS ReleaseIrp(PDEVICE_OBJECT device, PIRP irp, PVOID context)
{
    BATTERY_CONTEXT *battery = context;
    UNREFERENCED_PARAMETER(device);
    if (!battery)
        return STATUS_CONTINUE_COMPLETION;
    if (irp->PendingReturned)
        IoMarkIrpPending(irp);
    IoReleaseRemoveLock(&battery->RemoveLock, irp);
    return STATUS_CONTINUE_COMPLETION;
}

static NTSTATUS ForwardLocked(BATTERY_CONTEXT *battery, PIRP irp)
{
    IoCopyCurrentIrpStackLocationToNext(irp);
    IoSetCompletionRoutine(irp, ReleaseIrp, battery, TRUE, TRUE, TRUE);
    if (IoGetCurrentIrpStackLocation(irp)->MajorFunction == IRP_MJ_POWER)
        return PoCallDriver(battery->Lower, irp);
    return IoCallDriver(battery->Lower, irp);
}

_Dispatch_type_(IRP_MJ_CREATE)
_Dispatch_type_(IRP_MJ_CLEANUP)
_Dispatch_type_(IRP_MJ_CLOSE)
_Dispatch_type_(IRP_MJ_POWER)
_Dispatch_type_(IRP_MJ_SYSTEM_CONTROL)
static DRIVER_DISPATCH PassThrough;
static NTSTATUS PassThrough(PDEVICE_OBJECT device, PIRP irp)
{
    BATTERY_CONTEXT *battery = device->DeviceExtension;
    NTSTATUS status = IoAcquireRemoveLock(&battery->RemoveLock, irp);
    if (!NT_SUCCESS(status))
        return Complete(irp, status);
    return ForwardLocked(battery, irp);
}

static NTSTATUS CheckBatteryIoctl(ULONG code, ULONG length, PVOID buffer)
{
    if (code == IOCTL_BATTERY_SET_INFORMATION)
        return STATUS_NOT_SUPPORTED;
    if (!buffer)
        return STATUS_BUFFER_TOO_SMALL;
    if (code == IOCTL_BATTERY_QUERY_TAG) {
        if (length < sizeof(ULONG))
            return STATUS_BUFFER_TOO_SMALL;
        return *(PULONG)buffer == 0 ? STATUS_SUCCESS : STATUS_NOT_SUPPORTED;
    }
    if (code == IOCTL_BATTERY_QUERY_STATUS) {
        if (length < sizeof(BATTERY_WAIT_STATUS))
            return STATUS_BUFFER_TOO_SMALL;
        return ((PBATTERY_WAIT_STATUS)buffer)->Timeout == 0 ? STATUS_SUCCESS : STATUS_NOT_SUPPORTED;
    }
    return length >= sizeof(BATTERY_QUERY_INFORMATION) ? STATUS_SUCCESS : STATUS_BUFFER_TOO_SMALL;
}

_Dispatch_type_(IRP_MJ_DEVICE_CONTROL)
static DRIVER_DISPATCH DeviceControl;
static NTSTATUS DeviceControl(PDEVICE_OBJECT device, PIRP irp)
{
    BATTERY_CONTEXT *battery = device->DeviceExtension;
    PIO_STACK_LOCATION stack = IoGetCurrentIrpStackLocation(irp);
    ULONG code = stack->Parameters.DeviceIoControl.IoControlCode;
    NTSTATUS status = IoAcquireRemoveLock(&battery->RemoveLock, irp);
    if (!NT_SUCCESS(status))
        return Complete(irp, status);
    if (code != IOCTL_BATTERY_QUERY_TAG && code != IOCTL_BATTERY_QUERY_STATUS &&
        code != IOCTL_BATTERY_QUERY_INFORMATION && code != IOCTL_BATTERY_SET_INFORMATION)
        return ForwardLocked(battery, irp);

    status = CheckBatteryIoctl(code, stack->Parameters.DeviceIoControl.InputBufferLength,
        irp->AssociatedIrp.SystemBuffer);
    if (NT_SUCCESS(status)) {
        status = STATUS_DEVICE_NOT_READY;
        if (KeGetCurrentIrql() == PASSIVE_LEVEL && ExAcquireRundownProtection(&battery->Access)) {
            PVOID classData = InterlockedCompareExchangePointer(&battery->ClassData, NULL, NULL);
            if (classData) {
                status = BatteryClassIoctl(classData, irp);
                ExReleaseRundownProtection(&battery->Access);
                IoReleaseRemoveLock(&battery->RemoveLock, irp);
                // BatteryClass owns every IRP it accepts, including errors.
                return status == STATUS_NOT_SUPPORTED ? Complete(irp, status) : status;
            }
            ExReleaseRundownProtection(&battery->Access);
        }
    }
    IoReleaseRemoveLock(&battery->RemoveLock, irp);
    return Complete(irp, status);
}

_Dispatch_type_(IRP_MJ_PNP)
static DRIVER_DISPATCH Pnp;
static NTSTATUS Pnp(PDEVICE_OBJECT device, PIRP irp)
{
    BATTERY_CONTEXT *battery = device->DeviceExtension;
    UCHAR minor = IoGetCurrentIrpStackLocation(irp)->MinorFunction;
    NTSTATUS status = IoAcquireRemoveLock(&battery->RemoveLock, irp);
    if (!NT_SUCCESS(status))
        return Complete(irp, status);

    switch (minor) {
    case IRP_MN_START_DEVICE:
        status = IoForwardIrpSynchronously(battery->Lower, irp) ?
            irp->IoStatus.Status : STATUS_UNSUCCESSFUL;
        if (NT_SUCCESS(status))
            status = StartBattery(battery, ResolveExactParent);
        IoReleaseRemoveLock(&battery->RemoveLock, irp);
        return Complete(irp, status);

    case IRP_MN_STOP_DEVICE:
    case IRP_MN_SURPRISE_REMOVAL:
        StopBattery(battery);
        return ForwardLocked(battery, irp);

    case IRP_MN_REMOVE_DEVICE: {
        PDEVICE_OBJECT lower = battery->Lower;
        StopBattery(battery);
        IoReleaseRemoveLockAndWait(&battery->RemoveLock, irp);
        IoSkipCurrentIrpStackLocation(irp);
        status = IoCallDriver(lower, irp);
        IoDetachDevice(lower);
        IoDeleteDevice(device);
        return status;
    }
    default:
        return ForwardLocked(battery, irp);
    }
}

static DRIVER_ADD_DEVICE Add;
static NTSTATUS Add(PDRIVER_OBJECT driver, PDEVICE_OBJECT pdo)
{
    PDEVICE_OBJECT device;
    NTSTATUS status = IoCreateDevice(driver, sizeof(BATTERY_CONTEXT), NULL,
        FILE_DEVICE_BATTERY, FILE_DEVICE_SECURE_OPEN, FALSE, &device);
    if (!NT_SUCCESS(status))
        return status;

    BATTERY_CONTEXT *battery = device->DeviceExtension;
    RtlZeroMemory(battery, sizeof(*battery));
    battery->Pdo = pdo;
    IoInitializeRemoveLock(&battery->RemoveLock, 'baXS', 0, 0);
    ExInitializeRundownProtection(&battery->Access);
    KeInitializeMutex(&battery->SampleLock, 0);
    status = IoAttachDeviceToDeviceStackSafe(device, pdo, &battery->Lower);
    if (!NT_SUCCESS(status)) {
        IoDeleteDevice(device);
        return status;
    }

    device->Flags |= battery->Lower->Flags & (DO_POWER_PAGABLE | DO_POWER_INRUSH);
    device->Flags &= ~DO_DEVICE_INITIALIZING;
    return STATUS_SUCCESS;
}

static DRIVER_UNLOAD Unload;
static VOID Unload(PDRIVER_OBJECT driver)
{
    UNREFERENCED_PARAMETER(driver);
}

DRIVER_INITIALIZE DriverEntry;
NTSTATUS DriverEntry(PDRIVER_OBJECT driver, PUNICODE_STRING path)
{
    UNREFERENCED_PARAMETER(path);
    driver->DriverExtension->AddDevice = Add;
    driver->DriverUnload = Unload;
    driver->MajorFunction[IRP_MJ_CREATE] = PassThrough;
    driver->MajorFunction[IRP_MJ_CLEANUP] = PassThrough;
    driver->MajorFunction[IRP_MJ_CLOSE] = PassThrough;
    driver->MajorFunction[IRP_MJ_POWER] = PassThrough;
    driver->MajorFunction[IRP_MJ_SYSTEM_CONTROL] = PassThrough;
    driver->MajorFunction[IRP_MJ_DEVICE_CONTROL] = DeviceControl;
    driver->MajorFunction[IRP_MJ_PNP] = Pnp;
    return STATUS_SUCCESS;
}

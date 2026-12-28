/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "battery_provider.h"
#include "battery_state.h"

C_ASSERT(SUNXI_BATTERY_WIN_POWER_ON_LINE == BATTERY_POWER_ON_LINE);
C_ASSERT(SUNXI_BATTERY_WIN_DISCHARGING == BATTERY_DISCHARGING);
C_ASSERT(SUNXI_BATTERY_WIN_CHARGING == BATTERY_CHARGING);
C_ASSERT(SUNXI_BATTERY_WIN_CRITICAL == BATTERY_CRITICAL);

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
    volatile LONG DevicePowerState;
    SUNXI_BATTERY_STATE State;
    BOOLEAN AccessDrained;
} BATTERY_CONTEXT;

static NTSTATUS Complete(PIRP irp, NTSTATUS status)
{
    irp->IoStatus.Status = status;
    irp->IoStatus.Information = 0;
    IoCompleteRequest(irp, IO_NO_INCREMENT);
    return status;
}

static NTSTATUS MapStateStatus(SUNXI_BATTERY_STATUS result, int32_t providerStatus)
{
    switch (result) {
    case SunxiBatteryStatusOk:
        return STATUS_SUCCESS;
    case SunxiBatteryStatusProviderError:
        return (NTSTATUS)providerStatus;
    case SunxiBatteryStatusUnknown:
    case SunxiBatteryStatusNotReady:
        return STATUS_DEVICE_NOT_READY;
    case SunxiBatteryStatusNoSuchDevice:
        return STATUS_NO_SUCH_DEVICE;
    case SunxiBatteryStatusOverflow:
        return STATUS_INTEGER_OVERFLOW;
    default:
        return STATUS_DEVICE_PROTOCOL_ERROR;
    }
}

static BOOLEAN IsPoweredOn(BATTERY_CONTEXT *battery)
{
    return InterlockedCompareExchange(&battery->DevicePowerState,
        PowerDeviceD0, PowerDeviceD0) == PowerDeviceD0;
}

// Access protects the provider's lifetime. SampleLock serializes snapshot
// validation, the last confirmed pack identity, and D3 draining.
static NTSTATUS EnterSample(BATTERY_CONTEXT *battery)
{
    if (!battery || KeGetCurrentIrql() != PASSIVE_LEVEL || !IsPoweredOn(battery) ||
        !ExAcquireRundownProtection(&battery->Access))
        return STATUS_DEVICE_NOT_READY;
    KeWaitForSingleObject(&battery->SampleLock, Executive, KernelMode, FALSE, NULL);
    if (!IsPoweredOn(battery)) {
        SunxiBatteryStateSetPower(&battery->State, 0);
        KeReleaseMutex(&battery->SampleLock, FALSE);
        ExReleaseRundownProtection(&battery->Access);
        return STATUS_DEVICE_NOT_READY;
    }
    SunxiBatteryStateSetPower(&battery->State, 1);
    return STATUS_SUCCESS;
}

static void LeaveSample(BATTERY_CONTEXT *battery)
{
    KeReleaseMutex(&battery->SampleLock, FALSE);
    ExReleaseRundownProtection(&battery->Access);
}

static VOID NotifyClass(BATTERY_CONTEXT *battery)
{
    if (!battery || KeGetCurrentIrql() > DISPATCH_LEVEL)
        return;
    if (ExAcquireRundownProtection(&battery->Access)) {
        PVOID classData = InterlockedCompareExchangePointer(&battery->ClassData, NULL, NULL);
        if (classData)
            BatteryClassStatusNotify(classData);
        ExReleaseRundownProtection(&battery->Access);
    }
}

static int32_t ProviderReadAdapter(void *context, SUNXI_BATTERY_TELEMETRY *sample)
{
    BATTERY_CONTEXT *battery = context;
    return (int32_t)battery->Provider.Read(battery->Provider.Header.Context, sample);
}

static NTSTATUS QueryTag(PVOID context, PULONG tag)
{
    BATTERY_CONTEXT *battery = context;
    uint32_t outTag = BATTERY_TAG_INVALID;
    int32_t providerStatus = 0;

    if (!context || !tag)
        return STATUS_INVALID_PARAMETER;
    *tag = BATTERY_TAG_INVALID;
    NTSTATUS status = EnterSample(battery);
    if (!NT_SUCCESS(status))
        return status;
    SUNXI_BATTERY_STATUS result = SunxiBatteryStateQueryTag(
        &battery->State, ProviderReadAdapter, battery,
        KeQueryInterruptTime(), battery->Provider.MaxSampleAge100ns,
        &outTag, &providerStatus);
    status = MapStateStatus(result, providerStatus);
    if (NT_SUCCESS(status))
        *tag = outTag;
    LeaveSample(battery);
    return status;
}

static NTSTATUS QueryStatus(PVOID context, ULONG tag, PBATTERY_STATUS state)
{
    BATTERY_CONTEXT *battery = context;
    SUNXI_BATTERY_QUERY_STATUS_OUT out = {0};
    int32_t providerStatus = 0;

    if (!context || !state)
        return STATUS_INVALID_PARAMETER;
    if (!tag)
        return STATUS_NO_SUCH_DEVICE;
    NTSTATUS status = EnterSample(battery);
    if (!NT_SUCCESS(status))
        return status;
    SUNXI_BATTERY_STATUS result = SunxiBatteryStateQueryStatus(
        &battery->State, tag, ProviderReadAdapter, battery,
        KeQueryInterruptTime(), battery->Provider.MaxSampleAge100ns,
        &out, &providerStatus);
    status = MapStateStatus(result, providerStatus);
    if (NT_SUCCESS(status)) {
        state->PowerState = out.PowerState;
        state->Capacity = out.Capacity;
        state->Voltage = out.Voltage;
        state->Rate = out.Rate;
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
    int32_t providerStatus = 0;
    ULONG required;

    if (!context || !returned)
        return STATUS_INVALID_PARAMETER;
    *returned = 0;
    if (!tag)
        return STATUS_NO_SUCH_DEVICE;
    switch (level) {
    case BatteryInformation:
        required = sizeof(info);
        break;
    case BatteryEstimatedTime:
    case BatteryTemperature:
        required = sizeof(ULONG);
        break;
    default:
        return STATUS_INVALID_DEVICE_REQUEST;
    }
    if (!buffer || length < required)
        return STATUS_BUFFER_TOO_SMALL;

    NTSTATUS status = EnterSample(battery);
    if (!NT_SUCCESS(status))
        return status;
    SUNXI_BATTERY_STATUS result = SunxiBatteryStateQuerySampleForTag(
        &battery->State, tag, ProviderReadAdapter, battery,
        KeQueryInterruptTime(), battery->Provider.MaxSampleAge100ns,
        &report, &providerStatus);
    status = MapStateStatus(result, providerStatus);
    if (NT_SUCCESS(status)) {
        if (level == BatteryInformation) {
            status = battery->Provider.DescribePack(battery->Provider.Header.Context,
                battery->State.Generation, &info);
            if (NT_SUCCESS(status)) {
                uint32_t caps = info.Capabilities;
                uint32_t full = info.FullChargedCapacity;
                SUNXI_BATTERY_STATUS merge = SunxiBatteryStateMergePackInfo(
                    info.Capabilities,
                    BATTERY_SYSTEM_BATTERY | BATTERY_IS_SHORT_TERM,
                    BATTERY_CAPACITY_RELATIVE,
                    report.FullChargedMilliwattHours,
                    &caps, &full);
                if (merge != SunxiBatteryStatusOk) {
                    status = MapStateStatus(merge, 0);
                } else {
                    info.Capabilities = caps;
                    info.FullChargedCapacity = full;
                    RtlCopyMemory(buffer, &info, sizeof(info));
                    *returned = sizeof(info);
                }
            }
        } else if (level == BatteryEstimatedTime) {
            ULONG estimated = SunxiBatteryEstimateTimeSeconds(&report, rate);
            RtlCopyMemory(buffer, &estimated, sizeof(estimated));
            *returned = sizeof(estimated);
        } else {
            if (report.TemperatureDeciKelvin == SUNXI_BATTERY_UNKNOWN_U32) {
                status = STATUS_INVALID_DEVICE_REQUEST;
            } else {
                ULONG temperature = report.TemperatureDeciKelvin;
                RtlCopyMemory(buffer, &temperature, sizeof(temperature));
                *returned = sizeof(temperature);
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
    return STATUS_INVALID_DEVICE_REQUEST;
}

static NTSTATUS SetNotify(PVOID context, ULONG tag, PBATTERY_NOTIFY notify)
{
    BATTERY_CONTEXT *battery = context;

    if (!context || !notify)
        return STATUS_INVALID_PARAMETER;
    if (!tag)
        return STATUS_NO_SUCH_DEVICE;
    NTSTATUS status = EnterSample(battery);
    if (!NT_SUCCESS(status))
        return status;
    // ProviderChanged notifies battc unconditionally; battc re-evaluates thresholds.
    status = MapStateStatus(SunxiBatteryStateValidateTag(&battery->State, tag), 0);
    LeaveSample(battery);
    return status;
}

static NTSTATUS DisableNotify(PVOID context)
{
    if (!context)
        return STATUS_INVALID_PARAMETER;
    return STATUS_SUCCESS;
}

static VOID ProviderChanged(PVOID context)
{
    NotifyClass((BATTERY_CONTEXT *)context);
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
        provider->Subscribe && provider->Unsubscribe;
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
    SunxiBatteryStateReset(&battery->State);
}

static NTSTATUS StartBattery(BATTERY_CONTEXT *battery, SUNXI_BATTERY_RESOLVE_PARENT resolve)
{
    PDEVICE_OBJECT parent = NULL;
    SUNXI_BATTERY_PROVIDER provider = {0};
    BATTERY_MINIPORT_INFO info = {0};
    PVOID subscription = NULL;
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
    if (!ValidProvider(&provider, parent)) {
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
        &subscription);
    if (NT_SUCCESS(status)) {
        if (!subscription)
            status = STATUS_DEVICE_PROTOCOL_ERROR;
        else
            battery->Subscription = subscription;
    }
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
        BatteryClassStatusNotify(classData);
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

static IO_COMPLETION_ROUTINE PowerUpCompleted;
static NTSTATUS PowerUpCompleted(PDEVICE_OBJECT device, PIRP irp, PVOID context)
{
    BATTERY_CONTEXT *battery = context;
    if (irp->PendingReturned)
        IoMarkIrpPending(irp);
    if (battery) {
        if (NT_SUCCESS(irp->IoStatus.Status)) {
            POWER_STATE state;
            state.DeviceState = PowerDeviceD0;
            InterlockedExchange(&battery->DevicePowerState, PowerDeviceD0);
            PoSetPowerState(device, DevicePowerState, state);
            NotifyClass(battery);
        }
        IoReleaseRemoveLock(&battery->RemoveLock, irp);
    }
    return STATUS_CONTINUE_COMPLETION;
}

_Dispatch_type_(IRP_MJ_POWER)
static DRIVER_DISPATCH Power;
static NTSTATUS Power(PDEVICE_OBJECT device, PIRP irp)
{
    BATTERY_CONTEXT *battery = device->DeviceExtension;
    PIO_STACK_LOCATION stack = IoGetCurrentIrpStackLocation(irp);
    NTSTATUS status = IoAcquireRemoveLock(&battery->RemoveLock, irp);
    if (!NT_SUCCESS(status)) {
        PoStartNextPowerIrp(irp);
        return Complete(irp, status);
    }
    if (stack->MinorFunction == IRP_MN_SET_POWER &&
        stack->Parameters.Power.Type == DevicePowerState) {
        DEVICE_POWER_STATE target = stack->Parameters.Power.State.DeviceState;
        if (target == PowerDeviceD0) {
            PoStartNextPowerIrp(irp);
            IoCopyCurrentIrpStackLocationToNext(irp);
            IoSetCompletionRoutine(irp, PowerUpCompleted, battery, TRUE, TRUE, TRUE);
            return PoCallDriver(battery->Lower, irp);
        }
        InterlockedExchange(&battery->DevicePowerState, (LONG)target);
        if (KeGetCurrentIrql() == PASSIVE_LEVEL) {
            // Drain any in-flight provider Read holding SampleLock before D3.
            KeWaitForSingleObject(&battery->SampleLock, Executive, KernelMode, FALSE, NULL);
            SunxiBatteryStateSetPower(&battery->State, 0);
            KeReleaseMutex(&battery->SampleLock, FALSE);
        }
        PoSetPowerState(device, DevicePowerState, stack->Parameters.Power.State);
    }
    PoStartNextPowerIrp(irp);
    return ForwardLocked(battery, irp);
}

_Dispatch_type_(IRP_MJ_CREATE)
_Dispatch_type_(IRP_MJ_CLEANUP)
_Dispatch_type_(IRP_MJ_CLOSE)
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

    status = STATUS_DEVICE_NOT_READY;
    if (KeGetCurrentIrql() == PASSIVE_LEVEL && IsPoweredOn(battery) &&
        ExAcquireRundownProtection(&battery->Access)) {
        PVOID classData = InterlockedCompareExchangePointer(&battery->ClassData, NULL, NULL);
        if (classData) {
            // Only the 4 standard IOCTL_BATTERY_* codes reach here, so
            // BatteryClassIoctl always owns and completes (or pends) the IRP.
            status = BatteryClassIoctl(classData, irp);
            ExReleaseRundownProtection(&battery->Access);
            IoReleaseRemoveLock(&battery->RemoveLock, irp);
            return status;
        }
        ExReleaseRundownProtection(&battery->Access);
    }
    Complete(irp, status);
    IoReleaseRemoveLock(&battery->RemoveLock, irp);
    return status;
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
        if (NT_SUCCESS(status)) {
            InterlockedExchange(&battery->DevicePowerState, PowerDeviceD0);
            SunxiBatteryStateSetPower(&battery->State, 1);
            status = StartBattery(battery, ResolveExactParent);
        }
        Complete(irp, status);
        IoReleaseRemoveLock(&battery->RemoveLock, irp);
        return status;

    case IRP_MN_QUERY_STOP_DEVICE:
    case IRP_MN_CANCEL_STOP_DEVICE:
    case IRP_MN_QUERY_REMOVE_DEVICE:
    case IRP_MN_CANCEL_REMOVE_DEVICE:
        irp->IoStatus.Status = STATUS_SUCCESS;
        return ForwardLocked(battery, irp);

    case IRP_MN_STOP_DEVICE:
    case IRP_MN_SURPRISE_REMOVAL:
        StopBattery(battery);
        irp->IoStatus.Status = STATUS_SUCCESS;
        return ForwardLocked(battery, irp);

    case IRP_MN_REMOVE_DEVICE: {
        PDEVICE_OBJECT lower = battery->Lower;
        StopBattery(battery);
        IoReleaseRemoveLockAndWait(&battery->RemoveLock, irp);
        irp->IoStatus.Status = STATUS_SUCCESS;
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
    battery->DevicePowerState = PowerDeviceD0;
    SunxiBatteryStateInit(&battery->State);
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
    driver->MajorFunction[IRP_MJ_POWER] = Power;
    driver->MajorFunction[IRP_MJ_SYSTEM_CONTROL] = PassThrough;
    driver->MajorFunction[IRP_MJ_DEVICE_CONTROL] = DeviceControl;
    driver->MajorFunction[IRP_MJ_PNP] = Pnp;
    return STATUS_SUCCESS;
}

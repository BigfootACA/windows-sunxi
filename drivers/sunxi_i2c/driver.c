/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <ntddk.h>
#include <reshub.h>
#include "twi.h"

// ACPI I2cSerialBus descriptor payload (ACPI 6.x, section 6.4.3.8.2).
#pragma pack(push, 1)
typedef struct {
    PNP_SERIAL_BUS_DESCRIPTOR Header;
    ULONG ConnectionSpeed;
    USHORT SlaveAddress;
} TWI_CONNECTION_DESCRIPTOR;
#pragma pack(pop)

#define TWI_CONNECTION_TYPE_I2C 1
#define TWI_CONNECTION_10_BIT 1
#define TWI_MAX_TRANSFERS 32
#define TWI_MAX_BYTES 4096
#define TWI_MAX_DELAY_US 100000
#define TWI_REQUEST_LIMIT_100NS 20000000ULL

static const TWI_VARIANT TwiV101 = { 400000, 0x204 };
static const SUNXI_VARIANT TwiVariants[] = {
    { "allwinner,sunxi-twi-v101", &TwiV101 }
};

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_UNLOAD TwiDriverUnload;
EVT_WDF_DRIVER_DEVICE_ADD TwiDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE TwiPrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE TwiReleaseHardware;
EVT_WDF_DEVICE_D0_ENTRY TwiD0Entry;
EVT_WDF_DEVICE_D0_EXIT_PRE_INTERRUPTS_DISABLED TwiD0Exit;
EVT_WDF_WORKITEM TwiWorkItem;
EVT_SPB_TARGET_CONNECT TwiTargetConnect;
EVT_SPB_CONTROLLER_READ TwiOnRead;
EVT_SPB_CONTROLLER_WRITE TwiOnWrite;
EVT_SPB_CONTROLLER_SEQUENCE TwiOnSequence;

static NTSTATUS
TwiReadRuntimeIdle(_In_ SUNXI_DSD Dsd, _Out_ PBOOLEAN Enabled)
{
    SUNXI_ARG arg;
    ULONGLONG value;
    NTSTATUS status = SunxiProperty(Dsd, "sunxi,runtime-idle", &arg);

    *Enabled = FALSE;
    if (status == STATUS_NOT_FOUND) {
        return STATUS_SUCCESS;
    }
    if (!NT_SUCCESS(status)) {
        return status;
    }
    status = SunxiInteger(arg, &value);
    if (!NT_SUCCESS(status)) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    *Enabled = (value == 1);
    return STATUS_SUCCESS;
}

static NTSTATUS
TwiAssignIdlePolicy(_In_ WDFDEVICE Device, _In_ BOOLEAN Enabled)
{
    WDF_DEVICE_POWER_POLICY_IDLE_SETTINGS idle;
    WDF_DEVICE_POWER_POLICY_IDLE_SETTINGS_INIT(&idle, IdleCannotWakeFromS0);
    idle.Enabled = Enabled ? WdfTrue : WdfFalse;
    if (Enabled) {
        idle.IdleTimeoutType = SystemManagedIdleTimeoutWithHint;
        idle.IdleTimeout = 2000UL;
    }
    idle.UserControlOfIdleSettings = IdleDoNotAllowUserControl;
    return WdfDeviceAssignS0IdleSettings(Device, &idle);
}

NTSTATUS
DriverEntry(_In_ PDRIVER_OBJECT DriverObject, _In_ PUNICODE_STRING RegistryPath)
{
    WDF_DRIVER_CONFIG config;
    NTSTATUS status = SunxiLogRegister();
    if (!NT_SUCCESS(status)) {
        return status;
    }
    WDF_DRIVER_CONFIG_INIT(&config, TwiDeviceAdd);
    config.EvtDriverUnload = TwiDriverUnload;
    status = WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES,
        &config, WDF_NO_HANDLE);
    if (!NT_SUCCESS(status)) {
        SunxiLogUnregister();
    }
    return status;
}

VOID
TwiDriverUnload(_In_ WDFDRIVER Driver)
{
    UNREFERENCED_PARAMETER(Driver);
    SunxiLogUnregister();
}

NTSTATUS
TwiDeviceAdd(_In_ WDFDRIVER Driver, _Inout_ PWDFDEVICE_INIT DeviceInit)
{
    WDFDEVICE device;
    WDF_OBJECT_ATTRIBUTES attributes;
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_INTERRUPT_CONFIG interrupt;
    WDF_WORKITEM_CONFIG workItem;
    SPB_CONTROLLER_CONFIG spb;
    TWI_DEVICE *twi;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(Driver);
    status = SpbDeviceInitConfig(DeviceInit);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = TwiPrepareHardware;
    pnp.EvtDeviceReleaseHardware = TwiReleaseHardware;
    pnp.EvtDeviceD0Entry = TwiD0Entry;
    pnp.EvtDeviceD0ExitPreInterruptsDisabled = TwiD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnp);
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, TWI_DEVICE);
    status = WdfDeviceCreate(&DeviceInit, &attributes, &device);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    twi = TwiGetDevice(device);
    KeInitializeEvent(&twi->InterruptEvent, SynchronizationEvent, FALSE);

    WDF_INTERRUPT_CONFIG_INIT(&interrupt, TwiInterrupt, NULL);
    interrupt.PassiveHandling = TRUE;
    status = WdfInterruptCreate(device, &interrupt, WDF_NO_OBJECT_ATTRIBUTES, &twi->Interrupt);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    WDF_WORKITEM_CONFIG_INIT(&workItem, TwiWorkItem);
    workItem.AutomaticSerialization = FALSE;
    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = device;
    status = WdfWorkItemCreate(&workItem, &attributes, &twi->WorkItem);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    SPB_CONTROLLER_CONFIG_INIT(&spb);
    spb.PowerManaged = WdfTrue;
    spb.EvtSpbTargetConnect = TwiTargetConnect;
    spb.EvtSpbIoRead = TwiOnRead;
    spb.EvtSpbIoWrite = TwiOnWrite;
    spb.EvtSpbIoSequence = TwiOnSequence;
    status = SpbDeviceInitialize(device, &spb);
    if (NT_SUCCESS(status)) {
        WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, TWI_TARGET);
        SpbControllerSetTargetAttributes(device, &attributes);
    }
    return status;
}

NTSTATUS
TwiPrepareHardware(_In_ WDFDEVICE Device, _In_ WDFCMRESLIST Raw, _In_ WDFCMRESLIST Translated)
{
    TWI_DEVICE *twi = TwiGetDevice(Device);
    PCM_PARTIAL_RESOURCE_DESCRIPTOR memory = SunxiResource(Translated, CmResourceTypeMemory, 0, 0);
    PCM_PARTIAL_RESOURCE_DESCRIPTOR interrupt =
        SunxiResource(Translated, CmResourceTypeInterrupt, 0, 0);
    SUNXI_DSD dsd = NULL;
    SUNXI_ARG clockArg = NULL;
    BOOLEAN runtimeIdleEnabled = FALSE;
    const SUNXI_VARIANT *match = NULL;
    ULONGLONG clockHz = 0;
    ULONGLONG inputHz = 0;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(Raw);
    if (memory == NULL || (memory->u.Memory.Start.QuadPart & 3) != 0 ||
        interrupt == NULL || (interrupt->Flags & CM_RESOURCE_INTERRUPT_LATCHED) != 0) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    status = SunxiEvaluateDsd(WdfDeviceWdmGetPhysicalDevice(Device), &dsd);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    status = SunxiCheckInterface(dsd);
    if (NT_SUCCESS(status)) {
        status = TwiReadRuntimeIdle(dsd, &runtimeIdleEnabled);
    }
    if (NT_SUCCESS(status)) {
        status = SunxiMatchCompatible(dsd, TwiVariants, RTL_NUMBER_OF(TwiVariants), &match);
    }
    if (NT_SUCCESS(status)) {
        status = SunxiProperty(dsd, "clock-frequency", &clockArg);
    }
    if (NT_SUCCESS(status)) {
        status = SunxiInteger(clockArg, &clockHz);
    }
    if (NT_SUCCESS(status)) {
        status = SunxiProperty(dsd, "sunxi,input-clock-hz", &clockArg);
    }
    if (NT_SUCCESS(status)) status = SunxiInteger(clockArg, &inputHz);
    if (NT_SUCCESS(status)) {
        twi->Variant = match->Data;
        if (!inputHz || inputHz > MAXULONG || clockHz < 100000 || clockHz > twi->Variant->MaxBusHz ||
            memory->u.Memory.Length < twi->Variant->RegisterLength) {
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
        } else {
            twi->NominalBusHz = (ULONG)clockHz;
            twi->InputClockHz = (ULONG)inputHz;
            status = TwiCalculateCcr(twi->InputClockHz, twi->NominalBusHz, &twi->NominalCcr);
            SunxiLogBinding(match->Compatible, 1);
        }
    }
    ExFreePool(dsd);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    // _DSD is only available after the device starts. Make the first idle
    // policy assignment here so an opt-in instance can select system-managed
    // timeout without changing IdleTimeoutType after its initial assignment.
    status = TwiAssignIdlePolicy(Device, runtimeIdleEnabled);
    if (!NT_SUCCESS(status) && status != STATUS_POWER_STATE_INVALID) {
        return status;
    }

    twi->Registers.Base = MmMapIoSpaceEx(memory->u.Memory.Start, memory->u.Memory.Length,
        PAGE_READWRITE | PAGE_NOCACHE);
    if (twi->Registers.Base == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    twi->Registers.Length = memory->u.Memory.Length;
    twi->FirmwareCaptured = FALSE;
    return STATUS_SUCCESS;
}

NTSTATUS
TwiReleaseHardware(_In_ WDFDEVICE Device, _In_ WDFCMRESLIST Translated)
{
    TWI_DEVICE *twi = TwiGetDevice(Device);
    UNREFERENCED_PARAMETER(Translated);
    if (twi->Registers.Base != NULL) {
        MmUnmapIoSpace(twi->Registers.Base, twi->Registers.Length);
        twi->Registers.Base = NULL;
        twi->Registers.Length = 0;
    }
    return STATUS_SUCCESS;
}

NTSTATUS
TwiD0Entry(_In_ WDFDEVICE Device, _In_ WDF_POWER_DEVICE_STATE Previous)
{
    TWI_DEVICE *twi = TwiGetDevice(Device);
    NTSTATUS status;
    UNREFERENCED_PARAMETER(Previous);
    status = TwiEnable(twi, !twi->FirmwareCaptured);
    if (NT_SUCCESS(status)) {
        twi->FirmwareCaptured = TRUE;
    }
    return status;
}

NTSTATUS
TwiD0Exit(_In_ WDFDEVICE Device, _In_ WDF_POWER_DEVICE_STATE TargetState)
{
    TWI_DEVICE *twi = TwiGetDevice(Device);
    UNREFERENCED_PARAMETER(TargetState);
    WdfWorkItemFlush(twi->WorkItem);
    TwiDisable(twi);
    return STATUS_SUCCESS;
}

NTSTATUS
TwiTargetConnect(_In_ WDFDEVICE Device, _In_ SPBTARGET Target)
{
    const TWI_DEVICE *twi = TwiGetDevice(Device);
    TWI_TARGET *target = TwiGetTarget(Target);
    SPB_CONNECTION_PARAMETERS parameters;
    const RH_QUERY_CONNECTION_PROPERTIES_OUTPUT_BUFFER *connection;
    TWI_CONNECTION_DESCRIPTOR descriptor;

    SPB_CONNECTION_PARAMETERS_INIT(&parameters);
    SpbTargetGetConnectionParameters(Target, &parameters);
    connection = parameters.ConnectionParameters;
    if (connection == NULL || connection->PropertiesLength < sizeof(descriptor)) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    RtlCopyMemory(&descriptor, connection->ConnectionProperties, sizeof(descriptor));
    if (descriptor.Header.SerialBusType != TWI_CONNECTION_TYPE_I2C ||
        descriptor.Header.TypeDataLength < sizeof(descriptor.ConnectionSpeed) +
            sizeof(descriptor.SlaveAddress) ||
        (descriptor.Header.TypeSpecificFlags & TWI_CONNECTION_10_BIT) != 0 ||
        descriptor.SlaveAddress > 0x7f ||
        descriptor.ConnectionSpeed < 100000) {
        return STATUS_NOT_SUPPORTED;
    }
    target->Address = descriptor.SlaveAddress;
    target->BusHz = min(descriptor.ConnectionSpeed, twi->NominalBusHz);
    return STATUS_SUCCESS;
}

static
VOID
TwiSubmit(_In_ WDFDEVICE Device, _In_ SPBTARGET Target, _In_ SPBREQUEST Request, ULONG Count)
{
    TWI_DEVICE *twi = TwiGetDevice(Device);
    SPB_REQUEST_PARAMETERS parameters;
    SPB_REQUEST_PARAMETERS_INIT(&parameters);
    SpbRequestGetParameters(Request, &parameters);
    if (parameters.Position != SpbRequestSequencePositionSingle) {
        SpbRequestComplete(Request, STATUS_NOT_SUPPORTED);
        return;
    }
    if (Count == 0 || Count > TWI_MAX_TRANSFERS) {
        SpbRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return;
    }

    // Only one request is dispatched by the sequential SpbCx controller queue.
    twi->Request = Request;
    twi->Target = *TwiGetTarget(Target);
    twi->TransferCount = Count;
    WdfWorkItemEnqueue(twi->WorkItem);
}

VOID
TwiOnRead(_In_ WDFDEVICE Device, _In_ SPBTARGET Target, _In_ SPBREQUEST Request, _In_ size_t Length)
{
    UNREFERENCED_PARAMETER(Length);
    TwiSubmit(Device, Target, Request, 1);
}

VOID
TwiOnWrite(_In_ WDFDEVICE Device, _In_ SPBTARGET Target, _In_ SPBREQUEST Request, _In_ size_t Length)
{
    UNREFERENCED_PARAMETER(Length);
    TwiSubmit(Device, Target, Request, 1);
}

VOID
TwiOnSequence(_In_ WDFDEVICE Device, _In_ SPBTARGET Target, _In_ SPBREQUEST Request,
    _In_ ULONG TransferCount)
{
    TwiSubmit(Device, Target, Request, TransferCount);
}

static
NTSTATUS
TwiValidateRequest(_In_ SPBREQUEST Request, ULONG Count)
{
    SIZE_T total = 0;
    for (ULONG index = 0; index < Count; ++index) {
        SPB_TRANSFER_DESCRIPTOR transfer;
        PMDL mdl;
        SIZE_T remaining;
        SPB_TRANSFER_DESCRIPTOR_INIT(&transfer);
        SpbRequestGetTransferParameters(Request, index, &transfer, &mdl);
        if ((transfer.Direction != SpbTransferDirectionFromDevice &&
             transfer.Direction != SpbTransferDirectionToDevice) ||
            transfer.TransferLength == 0 || transfer.TransferLength > TWI_MAX_BYTES - total ||
            transfer.DelayInUs > TWI_MAX_DELAY_US) {
            return STATUS_INVALID_PARAMETER;
        }
        total += transfer.TransferLength;
        remaining = transfer.TransferLength;
        while (mdl != NULL && remaining != 0) {
            remaining -= min(remaining, MmGetMdlByteCount(mdl));
            mdl = mdl->Next;
        }
        if (remaining != 0) {
            return STATUS_INVALID_BUFFER_SIZE;
        }
    }
    return WdfRequestIsCanceled((WDFREQUEST)Request) ? STATUS_CANCELLED : STATUS_SUCCESS;
}

_IRQL_requires_(PASSIVE_LEVEL)
static
NTSTATUS
TwiTransfer(_In_ TWI_DEVICE *Twi, _In_ SPBREQUEST Request, USHORT Address, ULONG Index,
    ULONGLONG Deadline, _Inout_ SIZE_T *Information, _Inout_ BOOLEAN *Started)
{
    SPB_TRANSFER_DESCRIPTOR transfer;
    PMDL mdl;
    SIZE_T remaining;
    BOOLEAN read;
    NTSTATUS status;

    SPB_TRANSFER_DESCRIPTOR_INIT(&transfer);
    SpbRequestGetTransferParameters(Request, Index, &transfer, &mdl);
    if (transfer.DelayInUs > 50) {
        LARGE_INTEGER delay;
        delay.QuadPart = -(LONGLONG)transfer.DelayInUs * 10;
        KeDelayExecutionThread(KernelMode, FALSE, &delay);
    } else if (transfer.DelayInUs != 0) {
        KeStallExecutionProcessor(transfer.DelayInUs);
    }
    if (WdfRequestIsCanceled((WDFREQUEST)Request)) {
        return STATUS_CANCELLED;
    }
    if (KeQueryInterruptTime() >= Deadline) {
        return STATUS_IO_TIMEOUT;
    }
    read = transfer.Direction == SpbTransferDirectionFromDevice;
    *Started = TRUE;
    status = TwiBegin(Twi, Request, Address, read, Index != 0, Deadline);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    remaining = transfer.TransferLength;
    for (; mdl != NULL && remaining != 0; mdl = mdl->Next) {
        SIZE_T count = min(remaining, MmGetMdlByteCount(mdl));
        PUCHAR bytes;
        if (count == 0) {
            continue;
        }
        bytes = MmGetSystemAddressForMdlSafe(mdl, NormalPagePriority | MdlMappingNoExecute);
        if (bytes == NULL) {
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        for (SIZE_T i = 0; i < count; ++i) {
            if (read) {
                UCHAR value;
                status = TwiReadByte(Twi, Request, &value, remaining == 1, Deadline);
                if (NT_SUCCESS(status)) {
                    bytes[i] = value;
                }
            } else {
                status = TwiWriteByte(Twi, Request, bytes[i], Deadline);
            }
            if (!NT_SUCCESS(status)) {
                return status;
            }
            --remaining;
            ++*Information;
        }
    }
    return STATUS_SUCCESS;
}

VOID
TwiWorkItem(_In_ WDFWORKITEM WorkItem)
{
    TWI_DEVICE *twi = TwiGetDevice(WdfWorkItemGetParentObject(WorkItem));
    SPBREQUEST request = twi->Request;
    ULONG count = twi->TransferCount;
    TWI_TARGET target = twi->Target;
    SIZE_T information = 0;
    BOOLEAN started = FALSE;
    ULONGLONG deadline = KeQueryInterruptTime() + TWI_REQUEST_LIMIT_100NS;
    NTSTATUS status = TwiValidateRequest(request, count);

    if (NT_SUCCESS(status)) {
        status = TwiEnsureIdle(twi);
    }
    if (NT_SUCCESS(status)) {
        status = TwiSetSpeed(twi, target.BusHz);
    }
    for (ULONG index = 0; index < count && NT_SUCCESS(status); ++index) {
        status = TwiTransfer(twi, request, target.Address, index, deadline, &information, &started);
    }
    if (started) {
        status = TwiFinish(twi, status);
    }
    if (!NT_SUCCESS(status)) {
        TraceLoggingWrite(SunxiTrace, "I2cTransferFailed",
            TraceLoggingUInt16(target.Address, "TargetAddress"),
            TraceLoggingUInt32(count, "TransferCount"), TraceLoggingNTStatus(status, "Status"));
    }
    WdfRequestSetInformation((WDFREQUEST)request, information);
    SpbRequestComplete(request, status);
}

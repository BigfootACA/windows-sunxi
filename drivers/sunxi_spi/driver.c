/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <ntddk.h>
#include <reshub.h>
#include "spi.h"

#pragma pack(push, 1)
typedef struct {
    PNP_SERIAL_BUS_DESCRIPTOR Header;
    ULONG Speed;
    UCHAR Bits, Phase, Polarity;
    USHORT Select;
} SPI_DESCRIPTOR;
#pragma pack(pop)
static const SUNXI_VARIANT SpiVariants[] = {
    {"allwinner,sunxi-spi-v1.3", NULL}, {"allwinner,sunxi-spi-v1.4", NULL}
};
#define SPI_MAX_BYTES 65536
#define SPI_MAX_TRANSFERS 32
#define SPI_MAX_DELAY_US 0
DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_UNLOAD SpiDriverUnload;
EVT_WDF_DRIVER_DEVICE_ADD SpiDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE SpiPrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE SpiReleaseHardware;
EVT_WDF_DEVICE_D0_ENTRY SpiD0Entry;
EVT_WDF_DEVICE_D0_EXIT_PRE_INTERRUPTS_DISABLED SpiD0Exit;
EVT_WDF_WORKITEM SpiWorkItem;
EVT_SPB_TARGET_CONNECT SpiTargetConnect;
EVT_SPB_CONTROLLER_READ SpiOnRead;
EVT_SPB_CONTROLLER_WRITE SpiOnWrite;
EVT_SPB_CONTROLLER_SEQUENCE SpiOnSequence;
EVT_SPB_CONTROLLER_OTHER SpiOnOther;
EVT_WDF_IO_IN_CALLER_CONTEXT SpiCapture;

NTSTATUS
DriverEntry(_In_ PDRIVER_OBJECT DriverObject, _In_ PUNICODE_STRING RegistryPath)
{
    WDF_DRIVER_CONFIG config;
    NTSTATUS status = SunxiLogRegister();
    if (!NT_SUCCESS(status)) {
        return status;
    }
    WDF_DRIVER_CONFIG_INIT(&config, SpiDeviceAdd);
    config.EvtDriverUnload = SpiDriverUnload;
    status = WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES,
        &config, WDF_NO_HANDLE);
    if (!NT_SUCCESS(status)) {
        SunxiLogUnregister();
    }
    return status;
}

VOID
SpiDriverUnload(_In_ WDFDRIVER Driver)
{
    UNREFERENCED_PARAMETER(Driver);
    SunxiLogUnregister();
}

NTSTATUS
SpiDeviceAdd(_In_ WDFDRIVER Driver, _Inout_ PWDFDEVICE_INIT DeviceInit)
{
    WDFDEVICE device;
    WDF_OBJECT_ATTRIBUTES attributes;
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_INTERRUPT_CONFIG interrupt;
    WDF_WORKITEM_CONFIG workItem;
    WDF_DEVICE_POWER_POLICY_IDLE_SETTINGS idle;
    SPB_CONTROLLER_CONFIG spb;
    SPI_DEVICE *spi;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(Driver);
    status = SpbDeviceInitConfig(DeviceInit);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = SpiPrepareHardware;
    pnp.EvtDeviceReleaseHardware = SpiReleaseHardware;
    pnp.EvtDeviceD0Entry = SpiD0Entry;
    pnp.EvtDeviceD0ExitPreInterruptsDisabled = SpiD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnp);
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, SPI_DEVICE);
    status = WdfDeviceCreate(&DeviceInit, &attributes, &device);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    spi = SpiGetDevice(device);
    KeInitializeEvent(&spi->InterruptEvent, SynchronizationEvent, FALSE);

    WDF_DEVICE_POWER_POLICY_IDLE_SETTINGS_INIT(&idle, IdleCannotWakeFromS0);
    idle.Enabled = WdfFalse;
    idle.UserControlOfIdleSettings = IdleDoNotAllowUserControl;
    status = WdfDeviceAssignS0IdleSettings(device, &idle);
    if (!NT_SUCCESS(status) && status != STATUS_POWER_STATE_INVALID) {
        return status;
    }

    WDF_INTERRUPT_CONFIG_INIT(&interrupt, SpiInterrupt, NULL);
    interrupt.PassiveHandling = TRUE;
    status = WdfInterruptCreate(device, &interrupt, WDF_NO_OBJECT_ATTRIBUTES, &spi->Interrupt);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    WDF_WORKITEM_CONFIG_INIT(&workItem, SpiWorkItem);
    workItem.AutomaticSerialization = FALSE;
    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = device;
    status = WdfWorkItemCreate(&workItem, &attributes, &spi->WorkItem);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    SPB_CONTROLLER_CONFIG_INIT(&spb);
    spb.PowerManaged = WdfTrue;
    spb.EvtSpbTargetConnect = SpiTargetConnect;
    spb.EvtSpbIoRead = SpiOnRead;
    spb.EvtSpbIoWrite = SpiOnWrite;
    spb.EvtSpbIoSequence = SpiOnSequence;
    status = SpbDeviceInitialize(device, &spb);
    if (NT_SUCCESS(status)) {
        WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, SPI_TARGET);
        SpbControllerSetTargetAttributes(device, &attributes);
        SpbControllerSetIoOtherCallback(device, SpiOnOther, SpiCapture);
    }
    return status;
}

NTSTATUS
SpiPrepareHardware(_In_ WDFDEVICE Device, _In_ WDFCMRESLIST Raw, _In_ WDFCMRESLIST Translated)
{
    SPI_DEVICE *spi = SpiGetDevice(Device);
    PCM_PARTIAL_RESOURCE_DESCRIPTOR memory = SunxiResource(Translated, CmResourceTypeMemory, 0, 0);
    PCM_PARTIAL_RESOURCE_DESCRIPTOR interrupt =
        SunxiResource(Translated, CmResourceTypeInterrupt, 0, 0);
    SUNXI_DSD dsd = NULL;
    SUNXI_ARG clockArg = NULL;
    const SUNXI_VARIANT *match = NULL;
    ULONGLONG clockHz = 0;
    ULONGLONG csMask = 0;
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
        status = SunxiMatchCompatible(dsd, SpiVariants, RTL_NUMBER_OF(SpiVariants), &match);
    }
    if (NT_SUCCESS(status)) {
        status = SunxiProperty(dsd, "sunxi,spi-clock-hz", &clockArg);
    }
    if (NT_SUCCESS(status)) {
        status = SunxiInteger(clockArg, &clockHz);
    }
    if (NT_SUCCESS(status)) {
        status = SunxiProperty(dsd, "sunxi,spi-cs-mask", &clockArg);
    }
    if (NT_SUCCESS(status)) status = SunxiInteger(clockArg, &csMask);
    if (NT_SUCCESS(status) && (clockHz < SPI_MIN_CLOCK || clockHz > SPI_MAX_CLOCK ||
        !csMask || csMask > 15 || memory->u.Memory.Length != 0x1000 ||
        WdfCmResourceListGetCount(Translated) != 2)) status = STATUS_DEVICE_CONFIGURATION_ERROR;
    if (NT_SUCCESS(status)) { spi->Clock = (ULONG)clockHz; spi->Mask = (ULONG)csMask; }
    ExFreePool(dsd);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    spi->Registers.Base = MmMapIoSpaceEx(memory->u.Memory.Start, memory->u.Memory.Length,
        PAGE_READWRITE | PAGE_NOCACHE);
    if (spi->Registers.Base == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    spi->Registers.Length = memory->u.Memory.Length;
    return STATUS_SUCCESS;
}

NTSTATUS
SpiReleaseHardware(_In_ WDFDEVICE Device, _In_ WDFCMRESLIST Translated)
{
    SPI_DEVICE *spi = SpiGetDevice(Device);
    UNREFERENCED_PARAMETER(Translated);
    InterlockedExchange(&spi->Online, 0);
    WdfWorkItemFlush(spi->WorkItem);
    if (spi->Registers.Base != NULL) {
        MmUnmapIoSpace(spi->Registers.Base, spi->Registers.Length);
        spi->Registers.Base = NULL;
        spi->Registers.Length = 0;
    }
    return STATUS_SUCCESS;
}

NTSTATUS
SpiD0Entry(_In_ WDFDEVICE Device, _In_ WDF_POWER_DEVICE_STATE Previous)
{
    SPI_DEVICE *spi = SpiGetDevice(Device);
    NTSTATUS status;
    UNREFERENCED_PARAMETER(Previous);
    status = SpiPower(spi, TRUE);
    return status;
}
NTSTATUS
SpiD0Exit(_In_ WDFDEVICE Device, _In_ WDF_POWER_DEVICE_STATE TargetState)
{
    SPI_DEVICE *spi = SpiGetDevice(Device);
    UNREFERENCED_PARAMETER(TargetState);
    InterlockedExchange(&spi->Online, 0);
    WdfWorkItemFlush(spi->WorkItem);
    return SpiPower(spi, FALSE);
}

NTSTATUS
SpiTargetConnect(_In_ WDFDEVICE Device, _In_ SPBTARGET Target)
{
    const SPI_DEVICE *spi = SpiGetDevice(Device);
    SPI_TARGET *target = SpiGetTarget(Target);
    SPB_CONNECTION_PARAMETERS parameters;
    const RH_QUERY_CONNECTION_PROPERTIES_OUTPUT_BUFFER *connection;
    SPI_DESCRIPTOR descriptor;

    SPB_CONNECTION_PARAMETERS_INIT(&parameters);
    SpbTargetGetConnectionParameters(Target, &parameters);
    connection = parameters.ConnectionParameters;
    if (connection == NULL || connection->PropertiesLength < sizeof(descriptor)) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    RtlCopyMemory(&descriptor, connection->ConnectionProperties, sizeof(descriptor));
    if (descriptor.Header.SerialBusType != 2 || descriptor.Header.TypeDataLength < 9 ||
        descriptor.Header.TypeDataLength > connection->PropertiesLength - sizeof(descriptor.Header) ||
        (descriptor.Header.GeneralFlags & 1) || (descriptor.Header.TypeSpecificFlags & ~2u))
        return STATUS_NOT_SUPPORTED;
    return SpiConfigureTarget(spi, target, descriptor.Speed, descriptor.Bits, descriptor.Phase,
                              descriptor.Polarity, descriptor.Select,
                              (descriptor.Header.TypeSpecificFlags & 2u) != 0);
}

/* SpbCx treats FULL_DUPLEX as a custom IOCTL. Capture the transfer list
 * before leaving the caller's address space, then use the serialized queue. */
VOID SpiCapture(_In_ WDFDEVICE Device, _In_ WDFREQUEST Request)
{
    WDF_REQUEST_PARAMETERS params;
    NTSTATUS status = STATUS_NOT_SUPPORTED;
    WDF_REQUEST_PARAMETERS_INIT(&params);
    WdfRequestGetParameters(Request, &params);
    if ((params.Type == WdfRequestTypeDeviceControl || params.Type == WdfRequestTypeDeviceControlInternal) &&
        params.Parameters.DeviceIoControl.IoControlCode == IOCTL_SPB_FULL_DUPLEX) {
        status = SpbRequestCaptureIoOtherTransferList((SPBREQUEST)Request);
        if (NT_SUCCESS(status)) status = WdfDeviceEnqueueRequest(Device, Request);
    }
    if (!NT_SUCCESS(status)) WdfRequestComplete(Request, status);
}

static
VOID
SpiSubmit(_In_ WDFDEVICE Device, _In_ SPBTARGET Target, _In_ SPBREQUEST Request, ULONG Count, BOOLEAN Duplex)
{
    SPI_DEVICE *spi = SpiGetDevice(Device);
    SPB_REQUEST_PARAMETERS parameters;
    SPB_REQUEST_PARAMETERS_INIT(&parameters);
    SpbRequestGetParameters(Request, &parameters);
    if (!InterlockedCompareExchange(&spi->Online, 0, 0)) {
        SpbRequestComplete(Request, STATUS_DEVICE_NOT_READY);
        return;
    }
    if (parameters.Position != SpbRequestSequencePositionSingle) {
        SpbRequestComplete(Request, STATUS_NOT_SUPPORTED);
        return;
    }
    if (!Count || Count > SPI_MAX_TRANSFERS || (Duplex && parameters.SequenceTransferCount != 2u)) {
        SpbRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return;
    }

    // Only one request is dispatched by the sequential SpbCx controller queue.
    spi->Request = Request;
    spi->Target = *SpiGetTarget(Target);
    spi->Duplex = Duplex;
    spi->TransferCount = Count;
    WdfWorkItemEnqueue(spi->WorkItem);
}

VOID
SpiOnRead(_In_ WDFDEVICE Device, _In_ SPBTARGET Target, _In_ SPBREQUEST Request, _In_ size_t Length)
{
    UNREFERENCED_PARAMETER(Length);
    SpiSubmit(Device, Target, Request, 1, FALSE);
}

VOID
SpiOnWrite(_In_ WDFDEVICE Device, _In_ SPBTARGET Target, _In_ SPBREQUEST Request, _In_ size_t Length)
{
    UNREFERENCED_PARAMETER(Length);
    SpiSubmit(Device, Target, Request, 1, FALSE);
}

VOID
SpiOnSequence(_In_ WDFDEVICE Device, _In_ SPBTARGET Target, _In_ SPBREQUEST Request,
    _In_ ULONG TransferCount)
{
    SpiSubmit(Device, Target, Request, TransferCount, FALSE);
}

VOID
SpiOnOther(_In_ WDFDEVICE Device, _In_ SPBTARGET Target, _In_ SPBREQUEST Request,
           _In_ size_t OutputBufferLength, _In_ size_t InputBufferLength, _In_ ULONG IoControlCode)
{
    UNREFERENCED_PARAMETER(OutputBufferLength);
    UNREFERENCED_PARAMETER(InputBufferLength);
    if (IoControlCode != IOCTL_SPB_FULL_DUPLEX) {
        SpbRequestComplete(Request, STATUS_NOT_SUPPORTED);
        return;
    }
    SpiSubmit(Device, Target, Request, 2, TRUE);
}

NTSTATUS
SpiValidateRequest(_In_ SPBREQUEST Request, ULONG Count, BOOLEAN Duplex)
{
    SIZE_T total = 0;
    if (!Count || Count > SPI_MAX_TRANSFERS || (Duplex && Count != 2)) return STATUS_INVALID_PARAMETER;
    for (ULONG index = 0; index < Count; ++index) {
        SPB_TRANSFER_DESCRIPTOR transfer;
        PMDL mdl;
        SIZE_T remaining;
        SPB_TRANSFER_DESCRIPTOR_INIT(&transfer);
        SpbRequestGetTransferParameters(Request, index, &transfer, &mdl);
        if (Duplex && transfer.Direction != (index ? SpbTransferDirectionFromDevice : SpbTransferDirectionToDevice))
            return STATUS_INVALID_PARAMETER;
        if ((transfer.Direction != SpbTransferDirectionFromDevice &&
             transfer.Direction != SpbTransferDirectionToDevice) ||
            transfer.TransferLength == 0 || transfer.TransferLength > SPI_MAX_BYTES - (Duplex ? 0u : total) ||
            transfer.DelayInUs > SPI_MAX_DELAY_US) {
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

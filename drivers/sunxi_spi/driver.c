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
    if (NT_SUCCESS(status)) status = SunxiInteger(clockArg, &inputHz);
    if (NT_SUCCESS(status) && (clockHz < 187500 || clockHz > 150000000 ||
        !inputHz || inputHz > 15 || memory->u.Memory.Length != 0x1000 ||
        WdfCmResourceListGetCount(Translated) != 2)) status = STATUS_DEVICE_CONFIGURATION_ERROR;
    if (NT_SUCCESS(status)) { spi->Clock = (ULONG)clockHz; spi->Mask = (ULONG)inputHz; }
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
    WdfWorkItemFlush(spi->WorkItem);
    SpiPower(spi, FALSE);
    return STATUS_SUCCESS;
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
        (descriptor.Header.GeneralFlags & 1) || (descriptor.Header.TypeSpecificFlags & ~2u) ||
        descriptor.Speed != spi->Clock || descriptor.Bits != 8 || descriptor.Phase > 1 ||
        descriptor.Polarity > 1 || descriptor.Select > 3 || !(spi->Mask & (1u << descriptor.Select)))
        return STATUS_NOT_SUPPORTED;
    target->Tcr = (descriptor.Select << 4) | 0x40 | descriptor.Phase | (descriptor.Polarity << 1);
    target->High = !!(descriptor.Header.TypeSpecificFlags & 2);
    if (!target->High) target->Tcr |= 4;
    return STATUS_SUCCESS;
}
static
VOID
SpiSubmit(_In_ WDFDEVICE Device, _In_ SPBTARGET Target, _In_ SPBREQUEST Request, ULONG Count)
{
    SPI_DEVICE *spi = SpiGetDevice(Device);
    SPB_REQUEST_PARAMETERS parameters;
    SPB_REQUEST_PARAMETERS_INIT(&parameters);
    SpbRequestGetParameters(Request, &parameters);
    if (parameters.Position != SpbRequestSequencePositionSingle) {
        SpbRequestComplete(Request, STATUS_NOT_SUPPORTED);
        return;
    }
    if (Count == 0 || Count > SPI_MAX_TRANSFERS) {
        SpbRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return;
    }

    // Only one request is dispatched by the sequential SpbCx controller queue.
    spi->Request = Request;
    spi->Target = *SpiGetTarget(Target);
    spi->TransferCount = Count;
    WdfWorkItemEnqueue(spi->WorkItem);
}

VOID
SpiOnRead(_In_ WDFDEVICE Device, _In_ SPBTARGET Target, _In_ SPBREQUEST Request, _In_ size_t Length)
{
    UNREFERENCED_PARAMETER(Length);
    SpiSubmit(Device, Target, Request, 1);
}

VOID
SpiOnWrite(_In_ WDFDEVICE Device, _In_ SPBTARGET Target, _In_ SPBREQUEST Request, _In_ size_t Length)
{
    UNREFERENCED_PARAMETER(Length);
    SpiSubmit(Device, Target, Request, 1);
}

VOID
SpiOnSequence(_In_ WDFDEVICE Device, _In_ SPBTARGET Target, _In_ SPBREQUEST Request,
    _In_ ULONG TransferCount)
{
    SpiSubmit(Device, Target, Request, TransferCount);
}

NTSTATUS
SpiValidateRequest(_In_ SPBREQUEST Request, ULONG Count)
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
            transfer.TransferLength == 0 || transfer.TransferLength > SPI_MAX_BYTES - total ||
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

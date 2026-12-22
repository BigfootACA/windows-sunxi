/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "aic_usb_transport.h"
typedef struct { AIC_USB Bus; ULONG Identity; BOOLEAN Attempted; } BOOT_CONTEXT;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(BOOT_CONTEXT,BootContext)
NTSTATUS AicBootLoad(WDFDEVICE device,AIC_USB *bus,ULONG identity,BOOLEAN *attempted);
DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD BootAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE BootPrepare;
EVT_WDF_DEVICE_RELEASE_HARDWARE BootRelease;
EVT_WDF_DEVICE_D0_ENTRY BootEnter;

NTSTATUS BootPrepare(WDFDEVICE device,WDFCMRESLIST raw,WDFCMRESLIST translated)
{
    UNREFERENCED_PARAMETER(raw);
    UNREFERENCED_PARAMETER(translated);
    return AicUsbOpen(device,0x8d80,&BootContext(device)->Bus);
}
NTSTATUS BootRelease(WDFDEVICE device,WDFCMRESLIST translated)
{
    UNREFERENCED_PARAMETER(translated);
    AicUsbClose(&BootContext(device)->Bus);
    return STATUS_SUCCESS;
}
NTSTATUS BootEnter(WDFDEVICE device,WDF_POWER_DEVICE_STATE previous)
{
    BOOT_CONTEXT *context = BootContext(device);
    ULONG address = 0x40500000, received = 0, consumed = 0, echoed = 0;
    AIC_EVENT event = {0};
    UCHAR *buffer;
    NTSTATUS status;
    UNREFERENCED_PARAMETER(previous);
    buffer = ExAllocatePool2(POOL_FLAG_NON_PAGED,4096,'bUiA');
    if (!buffer) return STATUS_INSUFFICIENT_RESOURCES;
    if (context->Attempted) { ExFreePool(buffer); return STATUS_DEVICE_NOT_READY; }
    context->Identity = 0;
    status = AicUsbCommand(&context->Bus,0x400,1,&address,sizeof(address));
    if (NT_SUCCESS(status)) status = AicUsbRead(&context->Bus,TRUE,buffer,4096,&received);
    if (NT_SUCCESS(status)) status = AicParseEvent(buffer,received,&event,&consumed);
    if (NT_SUCCESS(status)) {
        if (event.Id != 0x401 || event.Length != 8 || event.Destination != 100 || event.Source != 1)
            status = STATUS_DEVICE_PROTOCOL_ERROR;
        else {
            RtlCopyMemory(&echoed,event.Payload,4);
            if (echoed != address) status = STATUS_DEVICE_PROTOCOL_ERROR;
            else RtlCopyMemory(&context->Identity,event.Payload + 4,4);
        }
    }
    ExFreePool(buffer);
    if (NT_SUCCESS(status)) {
        DbgPrintEx(DPFLTR_IHVNETWORK_ID,DPFLTR_INFO_LEVEL,
            "aic8800_usb_boot: ROM identity %08lx; firmware activation requires a verified board profile\n",
            context->Identity);
        status = AicBootLoad(device,&context->Bus,context->Identity,&context->Attempted);
    }
    return status;
}
NTSTATUS BootAdd(WDFDRIVER driver,PWDFDEVICE_INIT init)
{
    WDFDEVICE device;
    WDF_OBJECT_ATTRIBUTES attr;
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    UNREFERENCED_PARAMETER(driver);
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = BootPrepare;
    pnp.EvtDeviceReleaseHardware = BootRelease;
    pnp.EvtDeviceD0Entry = BootEnter;
    WdfDeviceInitSetPnpPowerEventCallbacks(init,&pnp);
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr,BOOT_CONTEXT);
    attr.ExecutionLevel = WdfExecutionLevelPassive;
    return WdfDeviceCreate(&init,&attr,&device);
}
NTSTATUS DriverEntry(PDRIVER_OBJECT driver,PUNICODE_STRING path)
{
    WDF_DRIVER_CONFIG config;
    WDF_DRIVER_CONFIG_INIT(&config,BootAdd);
    return WdfDriverCreate(driver,path,WDF_NO_OBJECT_ATTRIBUTES,&config,WDF_NO_HANDLE);
}

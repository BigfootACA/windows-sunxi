/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "aic_usb_transport.h"
#include "chip/aic_chip.h"
#include <usb.h>

VOID AicUsbClose(AIC_USB *bus)
{
    if (bus->Usb) WdfObjectDelete(bus->Usb);
    RtlZeroMemory(bus,sizeof(*bus));
}
// Wi-Fi is the third interface of the AIC8800D80, behind Bluetooth, and is taken
// to be that on the others too. The parts without Bluetooth have only one.
static BOOLEAN RightInterface(const aic_device_id *id, UCHAR number)
{
    switch (id->product) {
    case 0x88dd: case 0x8870: case 0x8d47: case 0x8d4a: case 0x8d99:
        return number == 0;
    default:
        return number == 2;
    }
}
NTSTATUS AicUsbOpen(WDFDEVICE device, USHORT stage, AIC_USB *bus)
{
    WDF_USB_DEVICE_CREATE_CONFIG create;
    WDF_USB_DEVICE_SELECT_CONFIG_PARAMS select;
    USB_DEVICE_DESCRIPTOR dd;
    USB_INTERFACE_DESCRIPTOR iface;
    WDFUSBINTERFACE intf;
    const aic_device_id *id = NULL;
    NTSTATUS status;
    UCHAR count, i;
    if (!bus || stage > AIC_USB_WIFI) return STATUS_INVALID_PARAMETER;
    RtlZeroMemory(bus,sizeof(*bus));
    WDF_USB_DEVICE_CREATE_CONFIG_INIT(&create, USBD_CLIENT_CONTRACT_VERSION_602);
    status = WdfUsbTargetDeviceCreateWithParameters(device,&create,WDF_NO_OBJECT_ATTRIBUTES,&bus->Usb);
    if (!NT_SUCCESS(status)) return status;
    WdfUsbTargetDeviceGetDeviceDescriptor(bus->Usb,&dd);
    if (stage == AIC_USB_WIFI) {
        id = aic_device_find(AIC_BUS_USB,dd.idVendor,dd.idProduct);
        if (!id || id->stage == AIC_STAGE_BOOT) goto unsupported;
    }
    if (WdfUsbTargetDeviceGetNumInterfaces(bus->Usb) != 1) goto unsupported;
    intf = WdfUsbTargetDeviceGetInterface(bus->Usb,0);
    WdfUsbInterfaceGetDescriptor(intf,0,&iface);
    if (iface.bInterfaceClass != 0xff || iface.bInterfaceSubClass != 0xff ||
        iface.bInterfaceProtocol != 0xff || (id && !RightInterface(id,iface.bInterfaceNumber)))
        goto unsupported;
    WDF_USB_DEVICE_SELECT_CONFIG_PARAMS_INIT_SINGLE_INTERFACE(&select);
    status = WdfUsbTargetDeviceSelectConfig(bus->Usb,WDF_NO_OBJECT_ATTRIBUTES,&select);
    if (!NT_SUCCESS(status)) goto fail;
    count = WdfUsbInterfaceGetNumConfiguredPipes(intf);
    for (i = 0; i < count; i++) {
        WDF_USB_PIPE_INFORMATION info;
        WDFUSBPIPE pipe;
        WDFUSBPIPE *data, *message;
        WDF_USB_PIPE_INFORMATION_INIT(&info);
        pipe = WdfUsbInterfaceGetConfiguredPipe(intf,i,&info);
        if (info.PipeType != WdfUsbPipeTypeBulk) continue;
        if (WdfUsbTargetPipeIsInEndpoint(pipe)) {
            data = &bus->DataIn;
            message = &bus->MessageIn;
        } else {
            data = &bus->DataOut;
            message = &bus->MessageOut;
        }
        if (!*data) *data = pipe;
        else if (!id) continue; // the loader uses the first pair only
        // This firmware sends everything through the first one.
        else if (message == &bus->MessageIn && !aic_chip_get(id->chip)->usb_message_in) continue;
        else if (!*message) *message = pipe;
        else goto unsupported;
    }
    if (!bus->DataIn || !bus->DataOut) goto unsupported;
    bus->Vendor = dd.idVendor;
    bus->Product = dd.idProduct;
    bus->SuperSpeed = dd.bcdUSB >= 0x0300;
    return STATUS_SUCCESS;
unsupported:
    status = STATUS_NOT_SUPPORTED;
fail:
    AicUsbClose(bus);
    return status;
}
NTSTATUS AicUsbRead(AIC_USB *bus, BOOLEAN message, UCHAR *buffer, ULONG capacity, ULONG *received)
{
    WDF_MEMORY_DESCRIPTOR mem;
    WDF_REQUEST_SEND_OPTIONS options;
    WDFUSBPIPE pipe;
    if (!bus || !received || !buffer || !capacity || capacity > 65536) return STATUS_INVALID_PARAMETER;
    *received = 0;
    pipe = message && bus->MessageIn ? bus->MessageIn : bus->DataIn;
    if (!pipe) return STATUS_DEVICE_NOT_READY;
    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&mem,buffer,capacity);
    WDF_REQUEST_SEND_OPTIONS_INIT(&options,WDF_REQUEST_SEND_OPTION_TIMEOUT);
    options.Timeout = WDF_REL_TIMEOUT_IN_MS(1500);
    return WdfUsbTargetPipeReadSynchronously(pipe,NULL,&options,&mem,received);
}
NTSTATUS AicUsbWrite(AIC_USB *bus, BOOLEAN message, const UCHAR *buffer, ULONG length)
{
    WDF_MEMORY_DESCRIPTOR mem;
    WDF_REQUEST_SEND_OPTIONS options;
    WDFUSBPIPE pipe;
    ULONG written = 0;
    NTSTATUS status;
    if (!bus || !buffer || !length || length > 65536) return STATUS_INVALID_PARAMETER;
    pipe = message && bus->MessageOut ? bus->MessageOut : bus->DataOut;
    if (!pipe) return STATUS_DEVICE_NOT_READY;
    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&mem,(PVOID)buffer,length);
    WDF_REQUEST_SEND_OPTIONS_INIT(&options,WDF_REQUEST_SEND_OPTION_TIMEOUT);
    options.Timeout = WDF_REL_TIMEOUT_IN_MS(1500);
    status = WdfUsbTargetPipeWriteSynchronously(pipe,NULL,&options,&mem,&written);
    return NT_SUCCESS(status) && written != length ? STATUS_DEVICE_DATA_ERROR : status;
}

/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "aic_usb_transport.h"
#include <usb.h>

VOID AicUsbClose(AIC_USB *bus)
{
    if (bus->Usb) WdfObjectDelete(bus->Usb);
    RtlZeroMemory(bus,sizeof(*bus));
}
NTSTATUS AicUsbOpen(WDFDEVICE device, USHORT product, AIC_USB *bus)
{
    WDF_USB_DEVICE_CREATE_CONFIG create;
    WDF_USB_DEVICE_SELECT_CONFIG_PARAMS select;
    USB_DEVICE_DESCRIPTOR dd;
    USB_INTERFACE_DESCRIPTOR iface;
    WDFUSBINTERFACE intf;
    NTSTATUS status;
    UCHAR count, i;
    if (!bus || (product != 0x8d80 && product != 0x8d81)) return STATUS_INVALID_PARAMETER;
    RtlZeroMemory(bus,sizeof(*bus));
    WDF_USB_DEVICE_CREATE_CONFIG_INIT(&create, USBD_CLIENT_CONTRACT_VERSION_602);
    status = WdfUsbTargetDeviceCreateWithParameters(device,&create,WDF_NO_OBJECT_ATTRIBUTES,&bus->Usb);
    if (!NT_SUCCESS(status)) return status;
    WdfUsbTargetDeviceGetDeviceDescriptor(bus->Usb,&dd);
    if (dd.idVendor != 0xa69c || dd.idProduct != product ||
        WdfUsbTargetDeviceGetNumInterfaces(bus->Usb) != 1) goto unsupported;
    intf = WdfUsbTargetDeviceGetInterface(bus->Usb,0);
    WdfUsbInterfaceGetDescriptor(intf,0,&iface);
    if (iface.bInterfaceClass != 0xff || iface.bInterfaceSubClass != 0xff ||
        iface.bInterfaceProtocol != 0xff || iface.bInterfaceNumber != 2)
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
        else if (!*message) *message = pipe;
        else goto unsupported;
    }
    if (!bus->DataIn || !bus->DataOut) goto unsupported;
    // The D80 bootstrap ROM uses its first bulk pair even with spare endpoints.
    if (product == 0x8d80) { bus->MessageIn = NULL; bus->MessageOut = NULL; }
    bus->Product = product;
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

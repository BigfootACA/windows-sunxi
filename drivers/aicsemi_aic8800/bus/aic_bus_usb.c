/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "aic_bus.h"

static NTSTATUS UsbStart(PVOID Stream) { return AicStreamStart(Stream); }
static VOID UsbStop(PVOID Stream) { AicStreamStop(Stream); }
static VOID UsbDelete(PVOID Stream) { AicStreamDelete(Stream); }
static NTSTATUS UsbSend(PVOID Stream, BOOLEAN Message, const UCHAR *Data, ULONG Length)
{
    return AicStreamSend(Stream, Message, Data, Length);
}
static PVOID UsbTake(PVOID Stream, BOOLEAN Message, UCHAR **Data, ULONG *Capacity)
{
    return AicStreamTake(Stream, Message, Data, Capacity);
}
static NTSTATUS UsbSubmit(PVOID Send, ULONG Length, PVOID Context)
{
    return AicStreamSubmit(Send, Length, Context);
}
static VOID UsbGive(PVOID Send) { AicStreamGive(Send); }
static VOID UsbHealth(PVOID Stream, BOOLEAN Message, AIC_PIPE_HEALTH *Health)
{
    AicStreamHealth(Stream, Message, Health);
}

static const AIC_BUS_OPERATIONS UsbOperations = {
    UsbStart, UsbStop, UsbDelete, UsbSend, UsbTake, UsbSubmit, UsbGive, UsbHealth
};

NTSTATUS AicBusCreateUsb(WDFDEVICE Device, AIC_USB *Bus, aic_tx_bus Layout, const AIC_STREAM_EVENTS *Events, PVOID Owner, AIC_BUS_LINK *Link)
{
    AIC_STREAM *stream;
    NTSTATUS status;

    RtlZeroMemory(Link, sizeof(*Link));
    status = AicStreamCreate(Device, Bus, Events, Owner, &stream);
    if (!NT_SUCCESS(status))
        return status;
    Link->Operations = &UsbOperations;
    Link->Stream = stream;
    Link->Layout = Layout;
    Link->DataSplit = AIC_SPLIT_USB_DATA;
    Link->MessageSplit = AIC_SPLIT_USB_MESSAGE;
    Link->DataSends = AIC_STREAM_DATA_SENDS;
    return STATUS_SUCCESS;
}

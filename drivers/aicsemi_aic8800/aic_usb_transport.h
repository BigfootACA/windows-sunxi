/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include <ntddk.h>
#include <wdf.h>
#include <usb.h>
#include <usbdlib.h>
#include <wdfusb.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef struct {
    WDFUSBDEVICE Usb;
    WDFUSBPIPE DataIn, DataOut, MessageIn, MessageOut;
    USHORT Product;
} AIC_USB;
typedef struct {
    USHORT Id, Destination, Source, Length;
    const UCHAR *Payload;
} AIC_EVENT;
// PrepareHardware/ReleaseHardware. Owner quiesces all D0 requests before Close.
// ExpectedProduct is 0x8d80 (loader) or 0x8d81 (operational function).
NTSTATUS AicUsbOpen(WDFDEVICE Device, USHORT ExpectedProduct, AIC_USB *Bus);
VOID AicUsbClose(AIC_USB *Bus);
// PASSIVE_LEVEL, bounded synchronous bulk I/O, buffers are caller-owned.
// Message selects the dedicated pipe when present, otherwise the data pipe.
// A shared IN pipe must have one reader which demultiplexes messages and data.
NTSTATUS AicUsbRead(AIC_USB *Bus, BOOLEAN Message, UCHAR *Buffer, ULONG Capacity, ULONG *Received);
NTSTATUS AicUsbWrite(AIC_USB *Bus, BOOLEAN Message, const UCHAR *Buffer, ULONG Length);
NTSTATUS AicUsbCommand(AIC_USB *Bus, USHORT Id, USHORT Destination, const VOID *Payload, USHORT Length);
// Single E2A frame, borrowed payload valid while Buffer is retained.
// Consumed includes alignment padding when present. Non-command frames return STATUS_NOT_SUPPORTED.
NTSTATUS AicParseEvent(const UCHAR *Buffer, ULONG Available, AIC_EVENT *Event, ULONG *Consumed);
#ifdef __cplusplus
}
#endif

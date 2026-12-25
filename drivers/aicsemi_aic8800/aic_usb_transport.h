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
    USHORT Vendor, Product;
    BOOLEAN SuperSpeed;
} AIC_USB;
typedef struct {
    USHORT Id, Destination, Source, Length;
    const UCHAR *Payload;
} AIC_EVENT;
// PrepareHardware/ReleaseHardware. Owner quiesces all D0 requests before Close.
// AIC_USB_WIFI: the Wi-Fi function of a device in chip/aic_chip.h that is past
// its boot ROM. AIC_USB_BOOT: a device that still waits for its firmware: any
// vendor, product and interface number, which the caller checks with the device
// descriptor of Bus->Usb before it sends anything; only the first bulk pair is
// opened.
enum { AIC_USB_BOOT = 0, AIC_USB_WIFI = 1 };
NTSTATUS AicUsbOpen(WDFDEVICE Device, USHORT Stage, AIC_USB *Bus);
VOID AicUsbClose(AIC_USB *Bus);
// PASSIVE_LEVEL, bounded synchronous bulk I/O, buffers are caller-owned.
// Message selects the dedicated pipe when present, otherwise the data pipe.
// A shared IN pipe must have one reader which demultiplexes messages and data.
NTSTATUS AicUsbRead(AIC_USB *Bus, BOOLEAN Message, UCHAR *Buffer, ULONG Capacity, ULONG *Received);
NTSTATUS AicUsbWrite(AIC_USB *Bus, BOOLEAN Message, const UCHAR *Buffer, ULONG Length);
NTSTATUS AicUsbCommand(AIC_USB *Bus, USHORT Id, USHORT Destination, const VOID *Payload, USHORT Length);
// The same frame in caller memory; 0 when it does not fit.
ULONG AicBuildCommand(UCHAR *Frame, ULONG Capacity, USHORT Id, USHORT Destination, const VOID *Payload, USHORT Length);

// Standing receives and queued sends, for the operational function. Do not use
// AicUsbRead, AicUsbWrite or AicUsbCommand on the same bus while it runs.
typedef struct AIC_STREAM AIC_STREAM;
typedef struct AIC_SEND AIC_SEND;
enum { AIC_STREAM_DATA_SENDS = 32 }; // data frames in flight at most
typedef struct {
    // One transfer. At most DISPATCH_LEVEL; one call at a time per pipe, in bus
    // order. Data is valid during the call.
    VOID (*Received)(PVOID Owner, BOOLEAN Message, const UCHAR *Data, ULONG Length);
    // A transfer has failed: at most once per start, at most DISPATCH_LEVEL.
    // Nothing is received or sent any more; call AicStreamStop.
    VOID (*Failed)(PVOID Owner, NTSTATUS Status);
    // May be NULL. Once for every submitted frame, also when Stop cancels it.
    // At most DISPATCH_LEVEL, possibly before Submit has returned, and its
    // buffer is free again.
    VOID (*Sent)(PVOID Owner, PVOID Context, NTSTATUS Status);
} AIC_STREAM_EVENTS;
// PASSIVE_LEVEL. Stop cancels everything and returns when no request and no
// callback is left; it may be called twice, but not from a callback. Bus stays
// open until after Delete.
NTSTATUS AicStreamCreate(WDFDEVICE Device, AIC_USB *Bus, const AIC_STREAM_EVENTS *Events, PVOID Owner, AIC_STREAM **Stream);
NTSTATUS AicStreamStart(AIC_STREAM *Stream);
VOID AicStreamStop(AIC_STREAM *Stream);
VOID AicStreamDelete(AIC_STREAM *Stream);
// Copies the frame and returns at once; the copy is wiped after the transfer.
// A frame that fills its last packet is followed by a zero-length packet.
// One sender per pipe at a time, at most DISPATCH_LEVEL. STATUS_DEVICE_BUSY:
// all buffers of this kind are in use.
NTSTATUS AicStreamSend(AIC_STREAM *Stream, BOOLEAN Message, const UCHAR *Data, ULONG Length);
// The same without the copy: fill the buffer, then either Submit or Give, soon,
// since Stop waits for it. NULL: no buffer free, or the stream has stopped.
// Submit always consumes the buffer; Sent follows only when it succeeds. The
// caller holds no lock that Sent takes.
AIC_SEND *AicStreamTake(AIC_STREAM *Stream, BOOLEAN Message, UCHAR **Data, ULONG *Capacity);
NTSTATUS AicStreamSubmit(AIC_SEND *Send, ULONG Length, PVOID Context);
VOID AicStreamGive(AIC_SEND *Send);
// Cancels the receives of one pipe and sends them again; transfers that end on
// their own meanwhile are delivered. The rest of the stream goes on. For a pipe
// that has fallen silent: the result tells a lost completion from a device that
// had nothing to say. PASSIVE_LEVEL, not together with Start or Stop. A failure
// is reported by Failed as well.
typedef struct {
    ULONG Completed;  // ended with data after all
    ULONG Cancelled;
    ULONG Bytes;      // that had arrived for the cancelled ones; they are lost
    ULONG Unreported; // cancelled ones for which the controller gave no number
} AIC_RECEIVE_RESTART;
NTSTATUS AicStreamRestartReceive(AIC_STREAM *Stream, BOOLEAN Message, AIC_RECEIVE_RESTART *Result);
// Tells a silent device from a controller that has stopped working: with sends
// that stay in flight, or no receive posted, the device has had no chance.
typedef struct {
    ULONG Receives;    // in flight
    ULONG Received;    // transfers completed since Create
    ULONG ReceivedAge; // ms since the last one, or since Start
    ULONG Sends;       // in flight
    ULONG SendAge;     // ms, the oldest of them
} AIC_PIPE_HEALTH;
VOID AicStreamHealth(AIC_STREAM *Stream, BOOLEAN Message, AIC_PIPE_HEALTH *Health);

// Single E2A frame, borrowed payload valid while Buffer is retained.
// Consumed includes alignment padding when present. Non-command frames return STATUS_NOT_SUPPORTED.
NTSTATUS AicParseEvent(const UCHAR *Buffer, ULONG Available, AIC_EVENT *Event, ULONG *Consumed);
#ifdef __cplusplus
}
#endif

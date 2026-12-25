/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Standing receives and queued sends on an open AIC8800 function.
 *
 * Every receive buffer has a fixed place in a ring. The controller completes
 * the transfers of a pipe in order, but the completion routines may overlap on
 * different processors, so a buffer is submitted again and handed on only when
 * all buffers before it are done. The pipe has one memory more than requests:
 * it takes the place of the one that is handed on, so the request does not wait
 * for the owner.
 *
 * Outstanding counts the requests in flight, the completion routines still
 * running, and one for the running stream itself. Submit keeps a send from
 * reaching a target that Stop has already stopped: it would be parked there
 * and never complete.
 */
#include "aic_usb_transport.h"

enum {
    // A data transfer carries up to 20 KiB of aggregated frames, and the
    // controller works on one transfer per pipe at a time.
    AIC_DATA_BUFFERS = 20,
    AIC_DATA_SIZE = 20480,
    // Longer than the longest message, so a message is never split.
    AIC_MESSAGE_BUFFERS = 8,
    AIC_MESSAGE_SIZE = 8192,
    AIC_MESSAGE_SENDS = 8,
    AIC_MESSAGE_SEND_SIZE = 4096,
    // One data frame each; AIC_TX_FRAME_MAX in core/aic_data.h.
    AIC_DATA_SEND_SIZE = 1536,
    AIC_SENDS = AIC_MESSAGE_SENDS + AIC_STREAM_DATA_SENDS
};
typedef struct AIC_RECEIVE_PIPE AIC_RECEIVE_PIPE;
typedef struct {
    AIC_RECEIVE_PIPE *Pipe;
    WDFREQUEST Request;
    WDFMEMORY Memory;
    UCHAR *Buffer;
    ULONG Length;
    NTSTATUS Status;
    BOOLEAN Done;
} AIC_RECEIVE_BUFFER;
struct AIC_RECEIVE_PIPE {
    AIC_STREAM *Stream;
    WDFUSBPIPE Handle;
    BOOLEAN Message;
    BOOLEAN Draining;
    ULONG Transfers;
    ULONGLONG LastAt;     // the last one, or the start
    volatile LONG Posted; // requests in flight
    ULONG Count, Next, Size;
    WDFMEMORY Spare;
    UCHAR *SpareBuffer;
    // RestartReceive: the pipe is being emptied. Held is set under the lock.
    BOOLEAN Held;
    EX_RUNDOWN_REF Submit;
    KEVENT Quiet;
    volatile LONG Outstanding; // as in the stream
    AIC_RECEIVE_RESTART Restart;
    AIC_RECEIVE_BUFFER Buffers[AIC_DATA_BUFFERS];
};
struct AIC_SEND {
    AIC_STREAM *Stream;
    WDFUSBPIPE Pipe;
    BOOLEAN Message;
    WDFREQUEST Request, Terminator;
    WDFMEMORY Memory;
    UCHAR *Buffer;
    ULONG Size, Written;
    PVOID Context;
    volatile LONG References, Status;
    ULONGLONG SentAt; // 0: not submitted yet
    BOOLEAN Busy;
};
struct AIC_STREAM {
    WDFOBJECT Root;
    AIC_USB *Bus;
    AIC_STREAM_EVENTS Events;
    PVOID Owner;
    KSPIN_LOCK Lock;
    // Keeps a frame and its terminator together; Lock may be taken within.
    KSPIN_LOCK SendLock;
    EX_RUNDOWN_REF Submit;
    KEVENT Idle;
    volatile LONG Outstanding;
    volatile LONG Running, Broken;
    BOOLEAN Started;
    ULONG PipeCount;
    AIC_RECEIVE_PIPE Pipes[2];
    AIC_SEND Sends[AIC_SENDS];
};
C_ASSERT(AIC_MESSAGE_BUFFERS <= AIC_DATA_BUFFERS);

static VOID Leave(AIC_STREAM *s)
{
    if (!InterlockedDecrement(&s->Outstanding)) KeSetEvent(&s->Idle,IO_NO_INCREMENT,FALSE);
}
// Reported once per start, and not at all for requests that Stop cancels.
static VOID Break(AIC_STREAM *s, NTSTATUS status)
{
    if (!InterlockedCompareExchange(&s->Running,0,0)) return;
    if (!InterlockedExchange(&s->Broken,1)) s->Events.Failed(s->Owner,status);
}
static NTSTATUS Send(AIC_STREAM *s, WDFUSBPIPE pipe, WDFREQUEST request)
{
    NTSTATUS status = STATUS_DEVICE_NOT_CONNECTED;
    if (!ExAcquireRundownProtection(&s->Submit)) return status;
    InterlockedIncrement(&s->Outstanding);
    if (!WdfRequestSend(request,WdfUsbTargetPipeGetIoTarget(pipe),WDF_NO_SEND_OPTIONS)) {
        status = WdfRequestGetStatus(request);
        if (NT_SUCCESS(status)) status = STATUS_DEVICE_NOT_CONNECTED;
        Leave(s);
    } else {
        status = STATUS_SUCCESS;
    }
    ExReleaseRundownProtection(&s->Submit);
    return status;
}

/* ---- receive ---- */

static EVT_WDF_REQUEST_COMPLETION_ROUTINE ReceiveDone;

static VOID LeavePipe(AIC_RECEIVE_PIPE *p)
{
    if (!InterlockedDecrement(&p->Outstanding)) KeSetEvent(&p->Quiet,IO_NO_INCREMENT,FALSE);
}
// STATUS_CANCELLED: the pipe is being emptied, and nothing has been sent.
static NTSTATUS Receive(AIC_RECEIVE_BUFFER *b)
{
    AIC_RECEIVE_PIPE *p = b->Pipe;
    WDF_REQUEST_REUSE_PARAMS reuse;
    NTSTATUS status;
    if (!ExAcquireRundownProtection(&p->Submit)) return STATUS_CANCELLED;
    WDF_REQUEST_REUSE_PARAMS_INIT(&reuse,WDF_REQUEST_REUSE_NO_FLAGS,STATUS_SUCCESS);
    status = WdfRequestReuse(b->Request,&reuse);
    if (NT_SUCCESS(status))
        status = WdfUsbTargetPipeFormatRequestForRead(p->Handle,b->Request,b->Memory,NULL);
    if (NT_SUCCESS(status)) {
        WdfRequestSetCompletionRoutine(b->Request,ReceiveDone,b);
        InterlockedIncrement(&p->Outstanding);
        InterlockedIncrement(&p->Posted);
        status = Send(p->Stream,p->Handle,b->Request);
        if (!NT_SUCCESS(status)) {
            InterlockedDecrement(&p->Posted);
            LeavePipe(p);
        }
    }
    ExReleaseRundownProtection(&p->Submit);
    return status;
}
static VOID Drain(AIC_RECEIVE_PIPE *p)
{
    AIC_STREAM *s = p->Stream;
    KIRQL irql;
    KeAcquireSpinLock(&s->Lock,&irql);
    if (p->Draining) {
        KeReleaseSpinLock(&s->Lock,irql);
        return;
    }
    p->Draining = TRUE;
    while (p->Buffers[p->Next].Done) {
        AIC_RECEIVE_BUFFER *b = &p->Buffers[p->Next];
        // Not to be read again after the request has been sent.
        const ULONG length = b->Length;
        const BOOLEAN held = p->Held;
        NTSTATUS status = b->Status;
        b->Done = FALSE;
        p->Next = (p->Next + 1) % p->Count;
        KeReleaseSpinLock(&s->Lock,irql);
        if (InterlockedCompareExchange(&s->Running,0,0)) {
            if (NT_SUCCESS(status) && !InterlockedCompareExchange(&s->Broken,0,0)) {
                // A zero-length packet only ends a transfer.
                const UCHAR *data = length ? b->Buffer : NULL;
                if (length) {
                    WDFMEMORY memory = b->Memory;
                    UCHAR *buffer = b->Buffer;
                    b->Memory = p->Spare;
                    b->Buffer = p->SpareBuffer;
                    p->Spare = memory;
                    p->SpareBuffer = buffer;
                }
                status = held ? STATUS_CANCELLED : Receive(b);
                if (length) s->Events.Received(s->Owner,p->Message,data,length);
            }
            // RestartReceive sends these again.
            if (status == STATUS_CANCELLED) {
                KeAcquireSpinLock(&s->Lock,&irql);
                if (p->Held) status = STATUS_SUCCESS;
                KeReleaseSpinLock(&s->Lock,irql);
            }
            if (!NT_SUCCESS(status)) Break(s,status);
        }
        KeAcquireSpinLock(&s->Lock,&irql);
    }
    p->Draining = FALSE;
    KeReleaseSpinLock(&s->Lock,irql);
}
static VOID ReceiveDone(WDFREQUEST request, WDFIOTARGET target,
    PWDF_REQUEST_COMPLETION_PARAMS params, WDFCONTEXT context)
{
    AIC_RECEIVE_BUFFER *b = context;
    AIC_RECEIVE_PIPE *p = b->Pipe;
    AIC_STREAM *s = p->Stream;
    const NTSTATUS status = params->IoStatus.Status;
    const ULONG length = (ULONG)params->Parameters.Usb.Completion->Parameters.PipeRead.Length;
    KIRQL irql;
    UNREFERENCED_PARAMETER(request);
    UNREFERENCED_PARAMETER(target);
    InterlockedDecrement(&p->Posted);
    KeAcquireSpinLock(&s->Lock,&irql);
    b->Status = status;
    b->Length = NT_SUCCESS(status) ? length : 0;
    if (NT_SUCCESS(status)) {
        p->Transfers++;
        p->LastAt = KeQueryInterruptTime();
        if (p->Held) p->Restart.Completed++;
    } else if (p->Held && status == STATUS_CANCELLED) {
        p->Restart.Cancelled++;
        // A controller that does not fill in the length leaves the full one.
        if (length < p->Size) p->Restart.Bytes += length;
        else p->Restart.Unreported++;
    }
    b->Done = TRUE;
    KeReleaseSpinLock(&s->Lock,irql);
    Drain(p);
    LeavePipe(p);
    Leave(s);
}
// Sends the receives of an idle pipe. Completions wait until all of them are
// in the queue, or the first one could be submitted again ahead of the others.
static NTSTATUS Post(AIC_RECEIVE_PIPE *p)
{
    AIC_STREAM *s = p->Stream;
    NTSTATUS status = STATUS_SUCCESS;
    KIRQL irql;
    ULONG i, first;
    KeAcquireSpinLock(&s->Lock,&irql);
    p->Draining = TRUE;
    p->Held = FALSE;
    first = p->Next;
    for (i = 0; i < p->Count; i++) p->Buffers[i].Done = FALSE;
    KeReleaseSpinLock(&s->Lock,irql);
    for (i = 0; i < p->Count && NT_SUCCESS(status); i++)
        status = Receive(&p->Buffers[(first + i) % p->Count]);
    KeAcquireSpinLock(&s->Lock,&irql);
    p->Draining = FALSE;
    KeReleaseSpinLock(&s->Lock,irql);
    Drain(p);
    return status;
}
NTSTATUS AicStreamRestartReceive(AIC_STREAM *s, BOOLEAN message, AIC_RECEIVE_RESTART *result)
{
    AIC_RECEIVE_PIPE *p = &s->Pipes[message && s->PipeCount > 1 ? 1 : 0];
    WDFIOTARGET target = WdfUsbTargetPipeGetIoTarget(p->Handle);
    NTSTATUS status;
    KIRQL irql;
    RtlZeroMemory(result,sizeof(*result));
    if (!s->Started || InterlockedCompareExchange(&s->Broken,0,0)) return STATUS_DEVICE_NOT_CONNECTED;
    KeAcquireSpinLock(&s->Lock,&irql);
    p->Held = TRUE;
    RtlZeroMemory(&p->Restart,sizeof(p->Restart));
    KeReleaseSpinLock(&s->Lock,irql);
    ExWaitForRundownProtectionRelease(&p->Submit);
    KeClearEvent(&p->Quiet);
    WdfIoTargetStop(target,WdfIoTargetCancelSentIo);
    LeavePipe(p);
    KeWaitForSingleObject(&p->Quiet,Executive,KernelMode,FALSE,NULL);
    p->Outstanding = 1;
    ExReInitializeRundownProtection(&p->Submit);
    *result = p->Restart;
    status = WdfIoTargetStart(target);
    if (NT_SUCCESS(status)) status = Post(p);
    if (!NT_SUCCESS(status)) Break(s,status);
    return status;
}

/* ---- send ---- */

static VOID FreeSend(AIC_SEND *b)
{
    AIC_STREAM *s = b->Stream;
    KIRQL irql;
    // The frame may have carried a key.
    RtlSecureZeroMemory(b->Buffer,b->Written);
    KeAcquireSpinLock(&s->Lock,&irql);
    b->Busy = FALSE;
    KeReleaseSpinLock(&s->Lock,irql);
}
static VOID FinishSend(AIC_SEND *b, NTSTATUS status)
{
    AIC_STREAM *s = b->Stream;
    PVOID context = b->Context;
    if (!NT_SUCCESS(status)) InterlockedCompareExchange(&b->Status,status,STATUS_SUCCESS);
    if (InterlockedDecrement(&b->References)) return;
    status = b->Status;
    // The buffer is free again before anybody hears of it.
    FreeSend(b);
    if (s->Events.Sent) s->Events.Sent(s->Owner,context,status);
}
static EVT_WDF_REQUEST_COMPLETION_ROUTINE SendDone;
static VOID SendDone(WDFREQUEST request, WDFIOTARGET target,
    PWDF_REQUEST_COMPLETION_PARAMS params, WDFCONTEXT context)
{
    AIC_SEND *b = context;
    AIC_STREAM *s = b->Stream;
    UNREFERENCED_PARAMETER(request);
    UNREFERENCED_PARAMETER(target);
    if (!NT_SUCCESS(params->IoStatus.Status)) Break(s,params->IoStatus.Status);
    FinishSend(b,params->IoStatus.Status);
    Leave(s);
}
static NTSTATUS SubmitSend(AIC_SEND *b, WDFREQUEST request, ULONG length)
{
    WDF_REQUEST_REUSE_PARAMS reuse;
    WDFMEMORY_OFFSET range;
    NTSTATUS status;
    WDF_REQUEST_REUSE_PARAMS_INIT(&reuse,WDF_REQUEST_REUSE_NO_FLAGS,STATUS_SUCCESS);
    status = WdfRequestReuse(request,&reuse);
    range.BufferOffset = 0;
    range.BufferLength = length;
    if (NT_SUCCESS(status))
        status = WdfUsbTargetPipeFormatRequestForWrite(b->Pipe,request,
            length ? b->Memory : NULL,length ? &range : NULL);
    if (!NT_SUCCESS(status)) return status;
    WdfRequestSetCompletionRoutine(request,SendDone,b);
    return Send(b->Stream,b->Pipe,request);
}
AIC_SEND *AicStreamTake(AIC_STREAM *s, BOOLEAN message, UCHAR **data, ULONG *capacity)
{
    AIC_SEND *b = NULL;
    KIRQL irql;
    ULONG i;
    if (!InterlockedCompareExchange(&s->Running,0,0) || InterlockedCompareExchange(&s->Broken,0,0))
        return NULL;
    // Keeps Stop waiting until the buffer is submitted or given back.
    if (!ExAcquireRundownProtection(&s->Submit)) return NULL;
    KeAcquireSpinLock(&s->Lock,&irql);
    for (i = 0; i < AIC_SENDS && !b; i++) {
        if (s->Sends[i].Message == !!message && !s->Sends[i].Busy) {
            b = &s->Sends[i];
            b->Busy = TRUE;
            b->SentAt = 0;
        }
    }
    KeReleaseSpinLock(&s->Lock,irql);
    if (!b) {
        ExReleaseRundownProtection(&s->Submit);
        return NULL;
    }
    b->Written = b->Size;
    *data = b->Buffer;
    *capacity = b->Size;
    return b;
}
VOID AicStreamGive(AIC_SEND *b)
{
    AIC_STREAM *s = b->Stream;
    FreeSend(b);
    ExReleaseRundownProtection(&s->Submit);
}
NTSTATUS AicStreamSubmit(AIC_SEND *b, ULONG length, PVOID context)
{
    AIC_STREAM *s = b->Stream;
    WDF_USB_PIPE_INFORMATION info;
    BOOLEAN terminate;
    NTSTATUS status, end = STATUS_SUCCESS;
    KIRQL irql;
    if (!length || length > b->Size) {
        AicStreamGive(b);
        return STATUS_INVALID_PARAMETER;
    }
    WDF_USB_PIPE_INFORMATION_INIT(&info);
    WdfUsbTargetPipeGetInformation(b->Pipe,&info);
    // The device sees the end of a frame only by a short packet.
    terminate = info.MaximumPacketSize && !(length % info.MaximumPacketSize);
    b->References = terminate ? 2 : 1;
    b->Status = STATUS_SUCCESS;
    b->Context = context;
    b->Written = length;
    KeAcquireSpinLock(&s->Lock,&irql);
    b->SentAt = KeQueryInterruptTime();
    KeReleaseSpinLock(&s->Lock,irql);
    // Another processor's frame in between would become part of this one.
    KeAcquireSpinLock(&s->SendLock,&irql);
    status = SubmitSend(b,b->Request,length);
    if (NT_SUCCESS(status) && terminate) end = SubmitSend(b,b->Terminator,0);
    KeReleaseSpinLock(&s->SendLock,irql);
    if (!NT_SUCCESS(status)) {
        AicStreamGive(b);
        return status;
    }
    if (!NT_SUCCESS(end)) {
        // The frame itself is on its way, but the device will not see its end.
        Break(s,end);
        FinishSend(b,end);
    }
    ExReleaseRundownProtection(&s->Submit);
    return STATUS_SUCCESS;
}
NTSTATUS AicStreamSend(AIC_STREAM *s, BOOLEAN message, const UCHAR *data, ULONG length)
{
    UCHAR *buffer;
    ULONG capacity;
    AIC_SEND *b;
    if (!data || !length || length > (ULONG)(message ? AIC_MESSAGE_SEND_SIZE : AIC_DATA_SEND_SIZE))
        return STATUS_INVALID_PARAMETER;
    b = AicStreamTake(s,message,&buffer,&capacity);
    if (!b) return InterlockedCompareExchange(&s->Running,0,0) &&
        !InterlockedCompareExchange(&s->Broken,0,0) ? STATUS_DEVICE_BUSY : STATUS_DEVICE_NOT_CONNECTED;
    RtlCopyMemory(buffer,data,length);
    return AicStreamSubmit(b,length,NULL);
}

/* ---- health ---- */

static ULONG Age(ULONGLONG now, ULONGLONG at)
{
    return now > at ? (ULONG)((now - at) / 10000) : 0;
}
VOID AicStreamHealth(AIC_STREAM *s, BOOLEAN message, AIC_PIPE_HEALTH *health)
{
    const ULONGLONG now = KeQueryInterruptTime();
    AIC_RECEIVE_PIPE *p = &s->Pipes[message && s->PipeCount > 1 ? 1 : 0];
    KIRQL irql;
    ULONG i;
    RtlZeroMemory(health,sizeof(*health));
    KeAcquireSpinLock(&s->Lock,&irql);
    health->Receives = (ULONG)InterlockedCompareExchange(&p->Posted,0,0);
    health->Received = p->Transfers;
    health->ReceivedAge = Age(now,p->LastAt);
    for (i = 0; i < AIC_SENDS; i++) {
        const AIC_SEND *b = &s->Sends[i];
        if (b->Message != !!message || !b->Busy || !b->SentAt) continue;
        health->Sends++;
        if (Age(now,b->SentAt) > health->SendAge) health->SendAge = Age(now,b->SentAt);
    }
    KeReleaseSpinLock(&s->Lock,irql);
}

/* ---- life cycle ---- */

static NTSTATUS CreateRequest(AIC_STREAM *s, WDFUSBPIPE pipe, WDFREQUEST *request)
{
    WDF_OBJECT_ATTRIBUTES a;
    WDF_OBJECT_ATTRIBUTES_INIT(&a);
    a.ParentObject = s->Root;
    return WdfRequestCreate(&a,WdfUsbTargetPipeGetIoTarget(pipe),request);
}
static NTSTATUS CreateBuffer(AIC_STREAM *s, ULONG size, WDFMEMORY *memory, UCHAR **buffer)
{
    WDF_OBJECT_ATTRIBUTES a;
    WDF_OBJECT_ATTRIBUTES_INIT(&a);
    a.ParentObject = s->Root;
    return WdfMemoryCreate(&a,NonPagedPoolNx,'sUiA',size,memory,(PVOID *)buffer);
}
static NTSTATUS CreatePipe(AIC_STREAM *s, WDFUSBPIPE handle, BOOLEAN message)
{
    AIC_RECEIVE_PIPE *p = &s->Pipes[s->PipeCount++];
    NTSTATUS status = STATUS_SUCCESS;
    ULONG i;
    p->Stream = s;
    p->Handle = handle;
    p->Message = message;
    p->Count = message ? AIC_MESSAGE_BUFFERS : AIC_DATA_BUFFERS;
    p->Size = message ? AIC_MESSAGE_SIZE : AIC_DATA_SIZE;
    p->Outstanding = 1;
    ExInitializeRundownProtection(&p->Submit);
    KeInitializeEvent(&p->Quiet,NotificationEvent,FALSE);
    status = CreateBuffer(s,p->Size,&p->Spare,&p->SpareBuffer);
    for (i = 0; i < p->Count && NT_SUCCESS(status); i++) {
        AIC_RECEIVE_BUFFER *b = &p->Buffers[i];
        b->Pipe = p;
        status = CreateBuffer(s,p->Size,&b->Memory,&b->Buffer);
        if (NT_SUCCESS(status)) status = CreateRequest(s,handle,&b->Request);
    }
    return status;
}
NTSTATUS AicStreamCreate(WDFDEVICE device, AIC_USB *bus, const AIC_STREAM_EVENTS *events,
    PVOID owner, AIC_STREAM **stream)
{
    WDF_OBJECT_ATTRIBUTES a;
    AIC_STREAM *s;
    NTSTATUS status;
    ULONG i;
    *stream = NULL;
    if (!bus->DataIn || !bus->DataOut) return STATUS_DEVICE_NOT_READY;
    s = ExAllocatePool2(POOL_FLAG_NON_PAGED,sizeof(*s),'sUiA');
    if (!s) return STATUS_INSUFFICIENT_RESOURCES;
    s->Bus = bus;
    s->Events = *events;
    s->Owner = owner;
    KeInitializeSpinLock(&s->Lock);
    KeInitializeSpinLock(&s->SendLock);
    KeInitializeEvent(&s->Idle,NotificationEvent,TRUE);
    ExInitializeRundownProtection(&s->Submit);
    WDF_OBJECT_ATTRIBUTES_INIT(&a);
    a.ParentObject = device;
    status = WdfObjectCreate(&a,&s->Root);
    if (NT_SUCCESS(status)) status = CreatePipe(s,bus->DataIn,FALSE);
    if (NT_SUCCESS(status) && bus->MessageIn) status = CreatePipe(s,bus->MessageIn,TRUE);
    for (i = 0; i < AIC_SENDS && NT_SUCCESS(status); i++) {
        AIC_SEND *b = &s->Sends[i];
        b->Stream = s;
        b->Message = i < AIC_MESSAGE_SENDS;
        b->Pipe = b->Message && bus->MessageOut ? bus->MessageOut : bus->DataOut;
        b->Size = b->Message ? AIC_MESSAGE_SEND_SIZE : AIC_DATA_SEND_SIZE;
        status = CreateBuffer(s,b->Size,&b->Memory,&b->Buffer);
        if (NT_SUCCESS(status)) status = CreateRequest(s,b->Pipe,&b->Request);
        if (NT_SUCCESS(status)) status = CreateRequest(s,b->Pipe,&b->Terminator);
    }
    if (!NT_SUCCESS(status)) {
        AicStreamDelete(s);
        return status;
    }
    *stream = s;
    return STATUS_SUCCESS;
}
static ULONG Targets(AIC_STREAM *s, WDFIOTARGET targets[4])
{
    WDFUSBPIPE pipes[4];
    ULONG i, n = 0;
    pipes[0] = s->Bus->DataIn;
    pipes[1] = s->Bus->MessageIn;
    pipes[2] = s->Bus->DataOut;
    pipes[3] = s->Bus->MessageOut;
    for (i = 0; i < 4; i++)
        if (pipes[i]) targets[n++] = WdfUsbTargetPipeGetIoTarget(pipes[i]);
    return n;
}
NTSTATUS AicStreamStart(AIC_STREAM *s)
{
    WDFIOTARGET targets[4];
    NTSTATUS status = STATUS_SUCCESS;
    ULONG count, i;
    if (s->Started) return STATUS_INVALID_DEVICE_STATE;
    count = Targets(s,targets);
    for (i = 0; i < count && NT_SUCCESS(status); i++) status = WdfIoTargetStart(targets[i]);
    if (!NT_SUCCESS(status)) return status;
    ExReInitializeRundownProtection(&s->Submit);
    KeClearEvent(&s->Idle);
    s->Outstanding = 1;
    s->Broken = 0;
    s->Started = TRUE;
    for (i = 0; i < s->PipeCount; i++) {
        s->Pipes[i].Next = 0;
        s->Pipes[i].LastAt = KeQueryInterruptTime();
    }
    InterlockedExchange(&s->Running,1);
    for (i = 0; i < s->PipeCount && NT_SUCCESS(status); i++) status = Post(&s->Pipes[i]);
    if (!NT_SUCCESS(status)) AicStreamStop(s);
    return status;
}
VOID AicStreamStop(AIC_STREAM *s)
{
    WDFIOTARGET targets[4];
    ULONG count, i;
    if (!s->Started) return;
    s->Started = FALSE;
    InterlockedExchange(&s->Running,0);
    ExWaitForRundownProtectionRelease(&s->Submit);
    count = Targets(s,targets);
    for (i = 0; i < count; i++) WdfIoTargetStop(targets[i],WdfIoTargetCancelSentIo);
    Leave(s);
    KeWaitForSingleObject(&s->Idle,Executive,KernelMode,FALSE,NULL);
}
VOID AicStreamDelete(AIC_STREAM *s)
{
    AicStreamStop(s);
    if (s->Root) WdfObjectDelete(s->Root);
    ExFreePool(s);
}

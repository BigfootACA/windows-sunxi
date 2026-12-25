/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "session.h"
#include "data.h"
#include "trace.h"

static VOID Malformed(AIC_SESSION *s,ULONG length)
{
    InterlockedIncrement(&s->Malformed);
    AicTraceStep("malformed frame",STATUS_DEVICE_DATA_ERROR,length);
}
static VOID Queue(AIC_SESSION *s,const AIC_EVENT *e)
{
    KIRQL irql;
    auto m=(AIC_MESSAGE *)ExAllocatePool2(POOL_FLAG_NON_PAGED,
        FIELD_OFFSET(AIC_MESSAGE,Payload)+e->Length,'mciA');
    if(!m) {
        InterlockedIncrement(&s->Dropped);
        return;
    }
    m->Id=e->Id;
    m->Length=e->Length;
    if(e->Length)RtlCopyMemory(m->Payload,e->Payload,e->Length);
    KeAcquireSpinLock(&s->Lock,&irql);
    if(s->Queued<AIC_SESSION_MESSAGES) {
        InsertTailList(&s->Messages,&m->Link);
        ++s->Queued;
        m=nullptr;
    }
    KeReleaseSpinLock(&s->Lock,irql);
    if(m) {
        InterlockedIncrement(&s->Dropped);
        ExFreePool(m);
    }
    KeSetEvent(s->Wake,IO_NO_INCREMENT,FALSE);
}
// A malformed frame is counted and dropped. When its length is wrong, the
// start of the next one is unknown and the rest of the transfer goes too.
static VOID Received(PVOID owner,BOOLEAN message,const UCHAR *data,ULONG length)
{
    auto s=(AIC_SESSION *)owner;
    aic_split split;
    aic_split_frame f;
    int more;
    // One of them is why the device has woken the system: also a kind that nobody else logs.
    if(InterlockedCompareExchange(&s->Awoke,0,0)>0 && InterlockedDecrement(&s->Awoke)>=0)
        AicTraceStandby(message?"first message transfer":"first data transfer",STATUS_SUCCESS,length,length>2?data[2]:0);
    aic_split_init(&split,message?s->Link.MessageSplit:s->Link.DataSplit,data,length);
    if(!message)AicDataTransferStart(s->Data);
    while((more=aic_split_next(&split,&f))>0) {
        if(f.type==AIC_FRAME_DATA) {
            AicDataFrame(s->Data,f.data,(ULONG)f.length);
        } else if(f.type==0x11) {
            AIC_EVENT e={};
            ULONG used=0;
            // The bus header is the four bytes in front of a message body.
            if(NT_SUCCESS(AicParseEvent(f.data-4,(ULONG)f.length+4,&e,&used)))Queue(s,&e);
            else Malformed(s,(ULONG)f.length+4);
        } else if(f.type==AIC_FRAME_CONFIRM) {
            AicDataConfirm(s->Data,f.data,(ULONG)f.length);
        }
    }
    if(more<0)Malformed(s,length);
    if(!message)AicDataTransferEnd(s->Data);
}
static VOID Sent(PVOID owner,PVOID context,NTSTATUS status)
{
    UNREFERENCED_PARAMETER(owner);
    // Commands have no context: their end is the reply.
    if(context)AicDataSent((AIC_FLIGHT *)context,status);
}
static VOID Failed(PVOID owner,NTSTATUS status)
{
    auto s=(AIC_SESSION *)owner;
    KIRQL irql;
    KeAcquireSpinLock(&s->Lock,&irql);
    s->Failed=TRUE;
    s->Status=status;
    KeReleaseSpinLock(&s->Lock,irql);
    KeSetEvent(s->Wake,IO_NO_INCREMENT,FALSE);
}
NTSTATUS AicSessionOpen(AIC_SESSION *s,AIC_CREATE_LINK *create,PVOID context,PRKEVENT wake,AIC_DATA *data,UCHAR stations)
{
    const AIC_STREAM_EVENTS events={Received,Failed,Sent};
    RtlZeroMemory(s,sizeof(*s));
    s->Wake=wake;
    s->Data=data;
    KeInitializeSpinLock(&s->Lock);
    InitializeListHead(&s->Messages);
    const NTSTATUS status=create(context,&events,s,&s->Link);
    return NT_SUCCESS(status)?AicDataOpen(data,&s->Link,stations):status;
}
NTSTATUS AicSessionStart(AIC_SESSION *s)
{
    s->Failed=FALSE;
    return s->Link.Operations->Start(s->Link.Stream);
}
VOID AicSessionPause(AIC_SESSION *s)
{
    s->Link.Operations->Stop(s->Link.Stream);
}
VOID AicSessionStop(AIC_SESSION *s)
{
    if(!s->Link.Stream)return;
    s->Link.Operations->Stop(s->Link.Stream);
    while(auto m=AicSessionNext(s))ExFreePool(m);
    s->Failed=FALSE;
}
VOID AicSessionClose(AIC_SESSION *s)
{
    if(!s->Link.Stream)return;
    AicSessionStop(s);
    AicDataLinksDown(s->Data);
    s->Link.Operations->Delete(s->Link.Stream);
    s->Link.Stream=nullptr;
    AicDataClose(s->Data);
}
NTSTATUS AicSessionSend(AIC_SESSION *s,USHORT id,const UCHAR *payload,USHORT length)
{
    UCHAR frame[1024];
    // The task that handles a message is part of its identifier.
    const ULONG size=AicBuildCommand(frame,sizeof(frame),id,(USHORT)(id>>10),payload,length);
    if(!size)return STATUS_INVALID_PARAMETER;
    const NTSTATUS status=s->Link.Operations->Send(s->Link.Stream,TRUE,frame,size);
    // The payload may hold a key.
    RtlSecureZeroMemory(frame,sizeof(frame));
    return status;
}
VOID AicSessionHealth(AIC_SESSION *s,BOOLEAN message,AIC_PIPE_HEALTH *health)
{
    s->Link.Operations->Health(s->Link.Stream,message,health);
}
AIC_MESSAGE *AicSessionNext(AIC_SESSION *s)
{
    AIC_MESSAGE *m=nullptr;
    KIRQL irql;
    KeAcquireSpinLock(&s->Lock,&irql);
    if(!IsListEmpty(&s->Messages)) {
        m=CONTAINING_RECORD(RemoveHeadList(&s->Messages),AIC_MESSAGE,Link);
        --s->Queued;
    }
    KeReleaseSpinLock(&s->Lock,irql);
    return m;
}
BOOLEAN AicSessionTakeFailure(AIC_SESSION *s,NTSTATUS *status)
{
    KIRQL irql;
    KeAcquireSpinLock(&s->Lock,&irql);
    const BOOLEAN failed=s->Failed;
    *status=s->Status;
    s->Failed=FALSE;
    KeReleaseSpinLock(&s->Lock,irql);
    return failed;
}

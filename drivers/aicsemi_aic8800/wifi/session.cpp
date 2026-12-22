/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <ntifs.h>
#include "session.h"

static VOID FailSessionLocked(AIC_SESSION *s,NTSTATUS reason)
{
    InterlockedExchange(&s->Closing,1);
    if(s->Pending) {
        s->Pending=FALSE;
        s->Result=reason;
        KeSetEvent(&s->ReplyEvent,IO_NO_INCREMENT,FALSE);
    }
}
static VOID FailSession(AIC_SESSION *s,NTSTATUS reason)
{
    KIRQL irql;
    KeAcquireSpinLock(&s->ReplyLock,&irql);
    FailSessionLocked(s,reason);
    KeReleaseSpinLock(&s->ReplyLock,irql);
}
static NTSTATUS Receive(AIC_SESSION *s,const UCHAR *p,ULONG n)
{
    while(n) {
        if(n<4)return STATUS_INVALID_BUFFER_SIZE;
        ULONG body=p[0]|((ULONG)p[1]<<8),span=4+body;
        UCHAR type=p[2]&0x7f;
        if(span>n)return STATUS_INVALID_BUFFER_SIZE;
        ULONG used=span==n?span:(span+3)&~3u;
        if(used>n)return STATUS_INVALID_BUFFER_SIZE;
        BOOLEAN matched=FALSE;
        if(type==0x11) {
            AIC_EVENT e={};
            NTSTATUS st=AicParseEvent(p,n,&e,&used);
            if(!NT_SUCCESS(st))return st;
            KIRQL irql;
            KeAcquireSpinLock(&s->ReplyLock,&irql);
            if(s->Pending && e.Id==s->Expected && e.Source==s->Source && e.Destination==100) {
                matched=TRUE;
                s->Result=e.Length>s->Capacity?STATUS_BUFFER_TOO_SMALL:STATUS_SUCCESS;
                if(NT_SUCCESS(s->Result) && e.Length)RtlCopyMemory(s->Output,e.Payload,e.Length);
                s->Length=e.Length;
                s->Pending=FALSE;
                KeSetEvent(&s->ReplyEvent,IO_NO_INCREMENT,FALSE);
            }
            KeReleaseSpinLock(&s->ReplyLock,irql);
        }
        if(!matched && s->Frame)s->Frame(s->Owner,type,p,span);
        n-=used;p+=used;
    }
    return STATUS_SUCCESS;
}
static VOID Reader(PVOID argument)
{
    auto reader=(AIC_READER *)argument;
    auto s=reader->Session;
    UCHAR *buffer=(UCHAR *)ExAllocatePool2(POOL_FLAG_NON_PAGED,65536,'rciA');
    NTSTATUS status=buffer?STATUS_SUCCESS:STATUS_INSUFFICIENT_RESOURCES;
    while(NT_SUCCESS(status) && !InterlockedCompareExchange(&s->Closing,0,0)) {
        ULONG got=0;
        status=AicUsbRead(s->Bus,reader->Message,buffer,65536,&got);
        if(status==STATUS_IO_TIMEOUT || status==STATUS_TIMEOUT) {status=STATUS_SUCCESS;continue;}
        if(NT_SUCCESS(status))status=got?Receive(s,buffer,got):STATUS_DEVICE_PROTOCOL_ERROR;
    }
    if(!NT_SUCCESS(status))FailSession(s,status);
    if(buffer)ExFreePool(buffer);
    PsTerminateSystemThread(STATUS_SUCCESS);
}
NTSTATUS AicSessionStart(AIC_SESSION *s,AIC_USB *bus,PVOID owner,AIC_FRAME_HANDLER frame)
{
    RtlZeroMemory(s,sizeof(*s));
    s->Bus=bus;s->Owner=owner;s->Frame=frame;
    KeInitializeMutex(&s->SubmitLock,0);
    KeInitializeSpinLock(&s->ReplyLock);
    KeInitializeEvent(&s->ReplyEvent,NotificationEvent,FALSE);
    ExInitializeRundownProtection(&s->Users);
    OBJECT_ATTRIBUTES a;
    InitializeObjectAttributes(&a,nullptr,OBJ_KERNEL_HANDLE,nullptr,nullptr);
    ULONG count=bus->MessageIn?2:1;
    for(ULONG i=0;i<count;++i) {
        auto r=&s->Readers[i];
        r->Session=s;r->Message=(i!=0);
        NTSTATUS st=PsCreateSystemThread(&r->Thread,SYNCHRONIZE,&a,nullptr,nullptr,Reader,r);
        if(!NT_SUCCESS(st)){AicSessionStop(s);return st;}
    }
    return STATUS_SUCCESS;
}
VOID AicSessionStop(AIC_SESSION *s)
{
    FailSession(s,STATUS_DEVICE_NOT_CONNECTED);
    for(auto &reader:s->Readers) {
        if(reader.Thread) {
            ZwWaitForSingleObject(reader.Thread,FALSE,nullptr);
            ZwClose(reader.Thread);
            reader.Thread=nullptr;
        }
    }
    ExWaitForRundownProtectionRelease(&s->Users);
}
NTSTATUS AicExchange(AIC_SESSION *s,USHORT request,USHORT task,const VOID *payload,USHORT bytes,
    USHORT confirm,UCHAR *reply,ULONG capacity,ULONG *length)
{
    KIRQL irql;
    if(!length || (capacity && !reply))return STATUS_INVALID_PARAMETER;
    *length=0;
    if(!ExAcquireRundownProtection(&s->Users))return STATUS_DEVICE_NOT_CONNECTED;
    KeWaitForSingleObject(&s->SubmitLock,Executive,KernelMode,FALSE,nullptr);
    NTSTATUS st=STATUS_DEVICE_NOT_CONNECTED;
    KeAcquireSpinLock(&s->ReplyLock,&irql);
    if(!s->Closing) {
        KeClearEvent(&s->ReplyEvent);
        s->Expected=confirm;s->Source=task;s->Length=0;
        s->Output=reply;s->Capacity=capacity;s->Pending=TRUE;
        st=STATUS_SUCCESS;
    }
    KeReleaseSpinLock(&s->ReplyLock,irql);
    if(NT_SUCCESS(st)) {
        st=AicUsbCommand(s->Bus,request,task,payload,bytes);
        const BOOLEAN sent=NT_SUCCESS(st);
        if(sent) {
            LARGE_INTEGER timeout;timeout.QuadPart=-30000000;
            st=KeWaitForSingleObject(&s->ReplyEvent,Executive,KernelMode,FALSE,&timeout);
            if(st==STATUS_TIMEOUT)st=STATUS_IO_TIMEOUT;
        }
        KeAcquireSpinLock(&s->ReplyLock,&irql);
        if(!sent) {
            FailSessionLocked(s,st);
        } else {
            // A reply or reader failure can resolve the command while the wait expires.
            // An unresolved timeout closes the session before another request can start.
            if(s->Pending && !NT_SUCCESS(st))FailSessionLocked(s,st);
            st=s->Result;
            *length=s->Length;
        }
        s->Pending=FALSE;
        s->Output=nullptr;
        s->Capacity=0;
        KeReleaseSpinLock(&s->ReplyLock,irql);
    }
    KeReleaseMutex(&s->SubmitLock,FALSE);
    ExReleaseRundownProtection(&s->Users);
    return st;
}

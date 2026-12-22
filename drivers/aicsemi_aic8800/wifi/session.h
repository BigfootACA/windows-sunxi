/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include "../aic_usb_transport.h"
typedef VOID (*AIC_FRAME_HANDLER)(PVOID owner, UCHAR type,const UCHAR *data,ULONG length);
struct AIC_SESSION;
struct AIC_READER { AIC_SESSION *Session; BOOLEAN Message; HANDLE Thread; };
struct AIC_SESSION {
    AIC_USB *Bus;
    PVOID Owner;
    AIC_FRAME_HANDLER Frame;
    AIC_READER Readers[2];
    KMUTEX SubmitLock;
    KSPIN_LOCK ReplyLock;
    KEVENT ReplyEvent;
    EX_RUNDOWN_REF Users;
    volatile LONG Closing;
    BOOLEAN Pending;
    USHORT Expected;
    USHORT Source;
    PUCHAR Output;
    ULONG Capacity,Length;
    NTSTATUS Result;
};
NTSTATUS AicSessionStart(AIC_SESSION *s,AIC_USB *bus,PVOID owner,AIC_FRAME_HANDLER frame);
VOID AicSessionStop(AIC_SESSION *s);
// On STATUS_BUFFER_TOO_SMALL, *length is the required reply payload size.
NTSTATUS AicExchange(AIC_SESSION *s,USHORT request,USHORT task,const VOID *payload,USHORT bytes,
    USHORT confirm,UCHAR *reply,ULONG capacity,ULONG *length);

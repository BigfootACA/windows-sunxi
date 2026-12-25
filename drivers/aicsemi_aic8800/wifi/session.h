/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include "../bus/aic_bus.h"
/*
 * Between the bus and the driver: splits transfers into frames, hands data to the
 * data path (data.h) and queues messages for the engine thread. Everything else
 * here is called by that thread.
 */
struct AIC_MESSAGE {
    LIST_ENTRY Link;
    USHORT Id;
    USHORT Length;
    UCHAR Payload[ANYSIZE_ARRAY];
};
struct AIC_DATA;
struct AIC_SESSION {
    AIC_BUS_LINK Link; // Stream is nullptr while it is closed
    PRKEVENT Wake;
    AIC_DATA *Data; // takes the frames and the confirmations
    KSPIN_LOCK Lock;
    LIST_ENTRY Messages;
    ULONG Queued;
    BOOLEAN Failed;
    NTSTATUS Status;
    volatile LONG Malformed; // frames or transfers that make no sense
    volatile LONG Dropped;   // messages without memory or beyond the limit
    volatile LONG Awoke;     // so many of the next transfers go to the log
};
enum { AIC_SESSION_MESSAGES = 512 };
// create makes the stream of whatever bus there is. stations: how many the
// firmware can have, AIC_REMOTE_STA*.
typedef NTSTATUS AIC_CREATE_LINK(PVOID context,const AIC_STREAM_EVENTS *events,PVOID owner,AIC_BUS_LINK *link);
NTSTATUS AicSessionOpen(AIC_SESSION *s,AIC_CREATE_LINK *create,PVOID context,PRKEVENT wake,AIC_DATA *data,UCHAR stations);
VOID AicSessionHealth(AIC_SESSION *s,BOOLEAN message,AIC_PIPE_HEALTH *health);
NTSTATUS AicSessionStart(AIC_SESSION *s);
// Until the next start; what has been received stays in the queue.
VOID AicSessionPause(AIC_SESSION *s);
// Leaves no callback running and an empty queue.
VOID AicSessionStop(AIC_SESSION *s);
VOID AicSessionClose(AIC_SESSION *s);
NTSTATUS AicSessionSend(AIC_SESSION *s,USHORT id,const UCHAR *payload,USHORT length);
// The oldest message, to be freed with ExFreePool, or nullptr.
AIC_MESSAGE *AicSessionNext(AIC_SESSION *s);
// TRUE once per start, after the bus has failed.
BOOLEAN AicSessionTakeFailure(AIC_SESSION *s,NTSTATUS *status);

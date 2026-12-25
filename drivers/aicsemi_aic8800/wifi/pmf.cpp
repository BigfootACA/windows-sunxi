/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Protected management frames: the part that is not the firmware's.
 *
 * The chip encrypts, decrypts and checks the frames once it has the keys
 * (security.cpp). It leaves SA Query to the host:
 *  - a request of the AP gets a response, or the AP takes us for gone;
 *  - an unprotected farewell with the reason that the AP does not know us may
 *    be true, after the AP has restarted, or forged. We ask the AP; only if
 *    nothing protected comes back within a second, the link has ended.
 * The times are those of the 802.11 standard's defaults, and at most one
 * query runs in ten seconds.
 *
 * Engine thread only.
 */
#include "wifi.h"

enum {
    AIC_QUERY_REQUEST = 0,
    AIC_QUERY_RESPONSE = 1,
    AIC_QUERY_SIZE = 4, // category, action, transaction ID
    AIC_QUERY_RETRY_MS = 201,
    AIC_QUERY_LIMIT_MS = 1000,
    AIC_QUERY_CALM_MS = 10000,
    AIC_REASON_NOT_AUTHENTICATED = 6,
    AIC_REASON_NOT_ASSOCIATED = 7
};

static BOOLEAN Protected(const AIC_LINK &l) { return l.Up && !l.Lost && l.Mfp && l.HasKey[0]; }
static BOOLEAN Send(AIC_PORT *port,UCHAR action,USHORT id)
{
    const UCHAR body[AIC_QUERY_SIZE]={AIC_ACTION_SA_QUERY,action,(UCHAR)id,(UCHAR)(id>>8)};
    return AicDataSendManagement(&port->Path,port->Identity.vif,AIC_FRAME_ACTION,body,sizeof(body));
}
static VOID Ask(AIC_PORT *port)
{
    AIC_SA_QUERY &q=port->Link.Query;
    // They need not be secret: only a protected response counts.
    const USHORT id=port->QueryId++;
    q.Ids[q.Count++%AIC_SA_QUERY::MaxIds]=id;
    q.At=AicMilliseconds()+AIC_QUERY_RETRY_MS;
    if(!Send(port,AIC_QUERY_REQUEST,id))AicTraceFailure("SA Query not sent",0,q.Count);
}
static VOID Response(AIC_PORT *port,USHORT id)
{
    AIC_SA_QUERY &q=port->Link.Query;
    if(!q.Deadline)return;
    for(ULONG i=0;i<min(q.Count,(ULONG)AIC_SA_QUERY::MaxIds);++i) {
        if(q.Ids[i]!=id)continue;
        AicTraceStep("SA Query answered: the farewell was not the AP's",STATUS_SUCCESS,q.Count);
        q.At=q.Deadline=0;
        return;
    }
}
static VOID Farewell(AIC_PORT *port,const AIC_MANAGEMENT *frame)
{
    AIC_SA_QUERY &q=port->Link.Query;
    const ULONGLONG now=AicMilliseconds();
    if(frame->Protected || frame->Length<2 || q.Deadline || now<q.CalmUntil)return;
    const USHORT reason=(USHORT)(frame->Body[0]|frame->Body[1]<<8);
    if(reason!=AIC_REASON_NOT_AUTHENTICATED && reason!=AIC_REASON_NOT_ASSOCIATED)return;
    AicTraceStep("unprotected farewell: SA Query",STATUS_SUCCESS,reason);
    q.Count=0;
    q.Reason=reason;
    q.Deadline=now+AIC_QUERY_LIMIT_MS;
    q.CalmUntil=now+AIC_QUERY_CALM_MS;
    Ask(port);
}
VOID AicManagementFrame(AIC_PORT *port,const AIC_MANAGEMENT *frame)
{
    if(frame->Type==AIC_FRAME_AUTHENTICATION) {
        AicSaeFrame(port,frame);
        return;
    }
    if(!Protected(port->Link))return;
    if(frame->Type!=AIC_FRAME_ACTION) {
        Farewell(port,frame);
        return;
    }
    if(!frame->Protected || frame->Length<AIC_QUERY_SIZE)return;
    const USHORT id=(USHORT)(frame->Body[2]|frame->Body[3]<<8);
    if(frame->Body[1]==AIC_QUERY_REQUEST) {
        const BOOLEAN sent=Send(port,AIC_QUERY_RESPONSE,id);
        AicTraceStep("SA Query of the AP",sent?STATUS_SUCCESS:STATUS_UNSUCCESSFUL,0);
    } else if(frame->Body[1]==AIC_QUERY_RESPONSE) {
        Response(port,id);
    }
}
VOID AicWatchQuery(AIC_PORT *port)
{
    AIC_SA_QUERY &q=port->Link.Query;
    if(!q.Deadline || !Protected(port->Link))return;
    const ULONGLONG now=AicMilliseconds();
    if(now>=q.Deadline) {
        AicTraceStep("SA Query without an answer: the link has ended",STATUS_SUCCESS,q.Count);
        q.At=q.Deadline=0;
        q.Failed=TRUE;
        AicEndLink(port,q.Reason);
    } else if(now>=q.At) {
        Ask(port);
    }
}

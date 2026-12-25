/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "data.h"
#include "trace.h"
#include "../core/aic_sta.h"

enum {
    AIC_TX_HEAD = 40, // enough for every 802.11 header with LLC/SNAP
    // Free transfers: the last two are for key messages; ordinary frames stop
    // below 4 and go on above 16.
    AIC_SEND_RESERVE = 2,
    AIC_SEND_LOW = 4,
    AIC_SEND_HIGH = 16,
    AIC_LLC_SIZE = 8,
    AIC_TCP = 6,
    AIC_ACK_MOST = 10, // so many become one at most
    AIC_ACK_HOLD_US = 20000,
    AIC_WORTH_TELLING = 100, // frames in a second
    AIC_KEPT_MOST = 64,      // events about frames that do not leave at once
    AIC_STRAYS_MOST = 256    // events about confirmations that nobody waits for
};
C_ASSERT((int)AIC_TX_FRAME_MAX==1536); // the stream's data buffers

static VOID SendHeld(AIC_PATH *p);
static VOID ArmAcks(AIC_PATH *p);
static VOID Gather(UCHAR *out,const AIC_PIECE *pieces,ULONG offset,ULONG length);
static VOID Refuse(AIC_PATH *p,int result);

// Exact, unlike the interrupt time, which moves with the clock tick.
static ULONGLONG Microseconds()
{
    ULONG64 counter;
    return KeQueryInterruptTimePrecise(&counter)/10;
}
// Milliseconds for core/aic_rx, all of them from this one clock.
static ULONG Now() { return (ULONG)(Microseconds()/1000); }

/* ---- receive ---- */

static BOOLEAN Same(const UCHAR *a,const UCHAR *b) { return RtlCompareMemory(a,b,6)==6; }
// Whose frame this is, by its addresses; nullptr: nobody's.
static AIC_PATH *Addressed(AIC_DATA *d,const UCHAR *frame)
{
    for(ULONG i=0;i<d->PathCount;++i) {
        AIC_PATH *p=d->Paths[i];
        if(p->Group) {
            if(Same(frame+4,p->Local))return p;
            continue;
        }
        if((p->Linked || p->Expecting) && Same(frame+10,p->Expected) && ((frame[4]&1) || Same(frame+4,p->Local)))
            return p;
    }
    return nullptr;
}
static BOOLEAN AnyLinked(const AIC_DATA *d)
{
    for(ULONG i=0;i<d->PathCount;++i)
        if(d->Paths[i]->Linked)return TRUE;
    return FALSE;
}
// Which of them have something for the system. With the lock held.
static ULONG Ready(const AIC_DATA *d)
{
    ULONG ready=0;
    for(ULONG i=0;i<d->PathCount;++i)
        if(d->Paths[i]->ReadyCount)ready|=1u<<i;
    return ready;
}
// Without the lock.
static VOID Kick(AIC_DATA *d,ULONG paths,BOOLEAN transmit)
{
    for(ULONG i=0;i<d->PathCount;++i)
        if(paths&1u<<i)d->Kick(d->Paths[i]->Owner,transmit);
}
static BOOLEAN Wanted(const AIC_PATH *p,const aic_rx_mgmt *m)
{
    // To us, from the AP of this connection or attempt.
    if(!Same(m->header+4,p->Local) || !Same(m->header+10,p->Expected))return FALSE;
    switch(m->header[0]>>4) {
    case AIC_FRAME_AUTHENTICATION: return !p->Linked && p->Expecting;
    case AIC_FRAME_DISASSOCIATION:
    case AIC_FRAME_DEAUTHENTICATION: return p->Linked;
    case AIC_FRAME_ACTION: return p->Linked && m->body_length && m->body[0]==AIC_ACTION_SA_QUERY;
    default: return FALSE;
    }
}
static VOID Store(AIC_DATA *d,AIC_DEVICE_RING *q,const aic_rx_mgmt *m,ULONG most)
{
    const ULONG length=24+(ULONG)m->body_length;
    if(q->Count>=most || length>AIC_DEVICE_SIZE) {
        ++q->Lost;
        return;
    }
    auto &out=q->Frames[(q->Head+q->Count++)%AIC_DEVICE_FRAMES];
    out.Frequency=m->frequency;
    out.Length=length;
    RtlCopyMemory(out.Bytes,m->header,24);
    RtlCopyMemory(out.Bytes+24,m->body,m->body_length);
    KeSetEvent(d->Wake,IO_NO_INCREMENT,FALSE);
}
// With the lock held as well.
static BOOLEAN TakeStored(AIC_DEVICE_RING *q,AIC_DEVICE_FRAME *frame)
{
    if(!q->Count)return FALSE;
    *frame=q->Frames[q->Head];
    q->Head=(q->Head+1)%AIC_DEVICE_FRAMES;
    --q->Count;
    return TRUE;
}
// A frame for the Wi-Fi Direct device: an action frame to it, or a search for the
// name that all of these devices have.
static VOID ForDevice(AIC_DATA *d,const aic_rx_mgmt *m)
{
    static const UCHAR name[]={0,7,'D','I','R','E','C','T','-'};
    const BOOLEAN ours=Same(m->header+4,d->Device.Local);
    const BOOLEAN probe=m->header[0]==0x40 && (ours || (m->header[4]&1)) && m->body_length>=sizeof(name) &&
        RtlCompareMemory(m->body,name,sizeof(name))==sizeof(name);
    if(d->Device.On && (probe || (ours && m->header[0]==0xd0)))
        Store(d,&d->Device.Frames,m,probe?(ULONG)AIC_DEVICE_PROBES:(ULONG)AIC_DEVICE_FRAMES);
}
// All of them for a group of ours; of those to everybody, the searches.
static VOID ForGroup(AIC_DATA *d,AIC_PATH *p,const aic_rx_mgmt *m)
{
    const BOOLEAN probe=m->header[0]==0x40;
    if(Same(m->header+4,p->Local) || (probe && (m->header[4]&1)))
        Store(d,&p->Group->Frames,m,probe?(ULONG)AIC_DEVICE_PROBES:(ULONG)AIC_DEVICE_FRAMES);
}
// Called by aic_rx with the lock held.
static void Manage(void *context,const aic_rx_mgmt *m)
{
    auto d=(AIC_DATA *)context;
    AIC_PATH *p=Addressed(d,m->header);
    if(m->header[0]==0x40)++d->Device.Probes;
    if(!p)ForDevice(d,m);
    for(ULONG i=0;i<d->PathCount;++i)
        if(d->Paths[i]->Group)ForGroup(d,d->Paths[i],m);
    if(!p || p->Group || !Wanted(p,m))return;
    if(p->ManagementCount==AIC_MANAGEMENT_FRAMES || m->body_length>AIC_MANAGEMENT_SIZE) {
        ++p->Count.Overrun;
        return;
    }
    auto &out=p->Management[(p->ManagementHead+p->ManagementCount++)%AIC_MANAGEMENT_FRAMES];
    out.Type=(AIC_FRAME_TYPE)(m->header[0]>>4);
    out.Protected=m->cipher!=AIC_CIPHER_NONE;
    out.Length=(ULONG)m->body_length;
    RtlCopyMemory(out.Body,m->body,m->body_length);
    KeSetEvent(d->Wake,IO_NO_INCREMENT,FALSE);
}
static AIC_CLIENT *ClientAt(AIC_PATH *p,UCHAR station)
{
    for(auto &c:p->Group->Clients)
        if(c.Used && c.Route.station==station)return &c;
    return nullptr;
}
// A destination: a client, or everybody.
static AIC_CLIENT *ClientOf(AIC_PATH *p,const UCHAR *mac)
{
    AIC_CLIENT *clients=p->Group->Clients;
    if(mac[0]&1)return clients->Used?clients:nullptr;
    for(ULONG i=1;i<AIC_CLIENTS;++i)
        if(clients[i].Used && Same(clients[i].Mac,mac))return &clients[i];
    return nullptr;
}
// Lock held. The engine counts it and sends it when the client can listen.
static VOID Keep(AIC_PATH *p,AIC_CLIENT *c,const AIC_PIECE *pieces,ULONG length,UCHAR priority,ULONG question=0)
{
    AIC_GROUP_DATA *g=p->Group;
    auto h=(AIC_HELD *)ExAllocatePool2(POOL_FLAG_NON_PAGED,sizeof(AIC_HELD)+length,'hciA');
    if(!h) {
        ++g->Dropped;
        Refuse(p,AIC_TX_NO_SPACE);
        return;
    }
    h->Next=nullptr;
    h->Length=length;
    h->Priority=priority;
    h->Counted=FALSE;
    h->Question=question;
    Gather(h->Bytes,pieces,0,length);
    (c->Last?c->Last->Next:c->First)=h;
    c->Last=h;
    ++c->Count;
    ++g->Held;
    g->HeldMost=max(g->HeldMost,g->Held);
    KeSetEvent(p->Data->Wake,IO_NO_INCREMENT,FALSE);
}
static BOOLEAN StoreFull(const AIC_PATH *p,const AIC_CLIENT *c)
{
    return c->Count>=AIC_HELD_FRAMES || p->Group->Held>=AIC_HELD_ALL;
}
// Lock held. The system must not see a loss that is none: a queue of one client waits
// for it. A queue for all may not, or one that dozes would stop the others; it only
// waits while the frames of one that is awake again leave, and drops what is too much.
// TRUE: it waits.
static BOOLEAN HoldBack(AIC_PATH *p,AIC_CLIENT *c,BOOLEAN own,ULONG *full)
{
    if(!full || !(own?c->Count>=AIC_HELD_OWN:StoreFull(p,c) && !c->Dozing && c->Count))return FALSE;
    c->Waiting=min(c->Count,(ULONG)(own?AIC_HELD_OWN:AIC_HELD_FRAMES))/2+1;
    *full=(ULONG)(c-p->Group->Clients)+1;
    ++p->Group->HeldBack;
    return TRUE;
}
// Clients hear each other only through us. TRUE: it was for one of them, not for
// the system.
static BOOLEAN Relay(AIC_PATH *p,const aic_rx_msdu *m)
{
    const UCHAR *source=m->header+10,*destination=m->header+16;
    AIC_CLIENT *to=ClientOf(p,destination);
    if(!to)return FALSE;
    if(to->Route.port_open) {
        UCHAR header[AIC_RX_HEADER]={0x08,0x02}; // from the access point
        RtlCopyMemory(header+4,destination,6);
        RtlCopyMemory(header+10,p->Local,6);
        RtlCopyMemory(header+16,source,6);
        const AIC_PIECE pieces[]={{header,sizeof(header)},{m->payload,(ULONG)m->payload_length}};
        if(StoreFull(p,to))++p->Group->Dropped;
        else Keep(p,to,pieces,sizeof(header)+(ULONG)m->payload_length,m->tid);
    }
    return !(destination[0]&1);
}
// Called by aic_rx with the lock held.
static void Deliver(void *context,const aic_rx_msdu *m)
{
    auto d=(AIC_DATA *)context;
    const size_t length=AIC_RX_HEADER+m->payload_length;
    AIC_PATH *p=nullptr;
    for(ULONG i=0;i<d->PathCount;++i) {
        AIC_PATH *q=d->Paths[i];
        if(q->Linked && (q->Group?ClientAt(q,m->station)!=nullptr:q->Route.station==m->station))p=q;
    }
    if(!p || (p->Group && Relay(p,m)))return;
    if(m->ethertype==AIC_ETHERTYPE_EAPOL && m->payload_length>AIC_LLC_SIZE)
        AicTraceEapol("in",aic_eapol_message(m->payload+AIC_LLC_SIZE,m->payload_length-AIC_LLC_SIZE),
            (ULONG)m->payload_length-AIC_LLC_SIZE,m->cipher!=AIC_CIPHER_NONE);
    if(d->Woken) {
        const AIC_WOKEN_VALUES v={--d->Woken,m->ethertype,(ULONG)m->payload_length,(BOOLEAN)(m->header[4]&1),
            (BOOLEAN)aic_has_magic(m->payload,m->payload_length,d->Own)};
        AicTraceWoken(&v);
        if(v.Magic)KeSetEvent(&d->Magic,IO_NO_INCREMENT,FALSE);
    }
    if(p->ReadyCount==AIC_READY_FRAMES || length>AIC_READY_SIZE) {
        ++p->Count.Overrun;
        return;
    }
    if(m->payload_length>AIC_LLC_SIZE)
        aic_ack_received(&p->Acks,m->payload+AIC_LLC_SIZE,(ULONG)m->payload_length-AIC_LLC_SIZE,m->ethertype);
    auto &slot=p->Ready[(p->ReadyHead+p->ReadyCount)%AIC_READY_FRAMES];
    RtlCopyMemory(slot.Bytes,m->header,AIC_RX_HEADER);
    RtlCopyMemory(slot.Bytes+AIC_RX_HEADER,m->payload,m->payload_length);
    slot.Length=(ULONG)length;
    ++p->ReadyCount;
    ++p->Count.Received;
    p->Count.ReceivedBytes+=m->payload_length;
}
// Gives up what has waited too long and sets the timer for the rest.
static VOID Poll(AIC_DATA *d)
{
    const uint32_t wait=aic_rx_poll(&d->Receive,Now());
    if(wait==AIC_RX_IDLE)return;
    const ULONGLONG at=KeQueryInterruptTime()+(ULONGLONG)wait*10000;
    // Timers run on the clock tick, so this one may end a little too early; then
    // it only looks again.
    if(d->TimerArmed && d->TimerAt<=at)return;
    LARGE_INTEGER due;
    due.QuadPart=-(LONGLONG)max(wait,1u)*10000;
    d->TimerArmed=TRUE;
    d->TimerAt=at;
    KeSetTimer(&d->Timer,due,&d->TimerDpc);
}
static KDEFERRED_ROUTINE Expired;
static VOID Expired(PKDPC dpc,PVOID context,PVOID a,PVOID b)
{
    auto d=(AIC_DATA *)context;
    KIRQL irql;
    UNREFERENCED_PARAMETER(dpc);
    UNREFERENCED_PARAMETER(a);
    UNREFERENCED_PARAMETER(b);
    KeAcquireSpinLock(&d->Lock,&irql);
    d->TimerArmed=FALSE;
    // The end of the transfer looks itself.
    if(!d->Transferring && AnyLinked(d))Poll(d);
    const ULONG ready=Ready(d);
    KeReleaseSpinLock(&d->Lock,irql);
    Kick(d,ready,FALSE);
}
// Keeps a frame from the AP to us for the moment the peer is known.
static BOOLEAN Hold(AIC_PATH *p,const UCHAR *data,ULONG length)
{
    const UCHAR *frame=data+AIC_RX_DESCRIPTOR;
    if(!p->Expecting || p->EarlyCount==AIC_EARLY_FRAMES || length>AIC_EARLY_SIZE ||
        length<AIC_RX_DESCRIPTOR+24 || !Same(frame+4,p->Local) || !Same(frame+10,p->Expected))
        return FALSE;
    auto &early=p->Early[p->EarlyCount++];
    RtlCopyMemory(early.Bytes,data,length);
    early.Length=length;
    return TRUE;
}
// Reads a public action frame in the clear, for the log. With the lock held.
static BOOLEAN ReadAction(AIC_DATA *d,const UCHAR *data,ULONG length,AIC_ACTION_VALUES *v)
{
    static const UCHAR direct[]={0x50,0x6f,0x9a,9};
    const UCHAR *frame=data+AIC_RX_DESCRIPTOR;
    aic_rx_info info;
    if(length<AIC_RX_DESCRIPTOR+26 || frame[0]!=0xd0 || (frame[1]&0x40))return FALSE;
    const ULONG at=frame[1]&0x80?28:24,left=length-AIC_RX_DESCRIPTOR;
    // 9 is the kind that is protected otherwise.
    if(left<at+2 || (frame[at]!=4 && frame[at]!=9))return FALSE;
    RtlZeroMemory(v,sizeof(*v));
    // Also when the descriptor makes no sense.
    aic_rx_get_info(data,length,&info);
    v->Frequency=info.frequency;
    v->Status=info.status;
    v->Rssi=info.rssi;
    v->Flags=data[48];
    v->Length=left;
    v->Category=frame[at];
    v->Action=frame[at+1];
    v->Retry=(frame[1]&8)!=0;
    v->Subtype=-1;
    if(v->Action==9 && left>=at+8 && RtlCompareMemory(frame+at+2,direct,sizeof(direct))==sizeof(direct)) {
        v->Subtype=frame[at+6];
        v->Token=frame[at+7];
    }
    v->To=frame[4]&1?"everybody":Same(frame+4,d->Device.Local)?"device":"others";
    for(ULONG i=0;i<d->PathCount;++i)
        if(Same(frame+4,d->Paths[i]->Local))v->To=d->Paths[i]->Group?"group":"station";
    return TRUE;
}
VOID AicDataFrame(AIC_DATA *d,const UCHAR *data,ULONG length)
{
    const UCHAR *frame=data+AIC_RX_DESCRIPTOR;
    // The frames of an authentication come before there is a link.
    const BOOLEAN management=length>=AIC_RX_DESCRIPTOR+24 && !(frame[0]&0x0c);
    // Data for us alone; group frames have a rate of their own.
    const BOOLEAN ours=length>=AIC_RX_DESCRIPTOR+24 && (frame[0]&0x4c)==0x08 && !(frame[4]&1);
    int agreed=0;
    AIC_ACTION_VALUES heard;
    KIRQL irql;
    KeAcquireSpinLock(&d->Lock,&irql);
    const BOOLEAN action=ReadAction(d,data,length,&heard);
    heard.Result=-1;
    // What belongs to nobody counts for the station.
    AIC_PATH *p=length>=AIC_RX_DESCRIPTOR+24?Addressed(d,frame):nullptr;
    if(AIC_CLIENT *from=p && p->Group?ClientOf(p,frame+10):nullptr) {
        from->HeardAt=Microseconds();
        from->HeardKind=(USHORT)(frame[0]|frame[1]<<8);
    }
    if(!p)p=d->Paths[0];
    if(p->Linked && ours) {
        if(!d->TransferAt)d->TransferAt=Microseconds();
        p->Meter.in_flight=d->Flow.outstanding;
        agreed=aic_meter_frame(&p->Meter,data,length,d->TransferAt);
        RtlCopyMemory(p->Vector,data+AIC_RECEIVE_VECTOR_OFFSET,AIC_RECEIVE_VECTOR);
        p->Vectored=TRUE;
        // The descriptor: the number within an A-MPDU, and bit 5 of the flags for
        // a frame that has to be put in order.
        const ULONG row=data[3]&0x3f;
        ++p->Count.Unicast;
        if(data[48]&0x20)++p->Count.Agreed;
        if(row) {
            ++p->Count.Aggregated;
            p->Count.LongestRow=max(p->Count.LongestRow,row);
        }
    }
    if(p->Linked || (management && d->Memory)) {
        const auto result=aic_rx_frame(&d->Receive,data,length,Now());
        heard.Result=result;
        if(result==AIC_RX_UNKNOWN_PEER && p->Group && ours && !p->Group->Straying) {
            p->Group->Straying=TRUE;
            RtlCopyMemory(p->Group->Stray,frame+10,6);
            KeSetEvent(d->Wake,IO_NO_INCREMENT,FALSE);
        }
    } else if(!Hold(p,data,length)) {
        ++p->Count.Unlinked;
    }
    KeReleaseSpinLock(&d->Lock,irql);
    if(action)AicTraceAction(&heard);
    if(agreed)AicTraceStation(AIC_STA_LOG_INFO,"receive agreement",(ULONG)agreed-1,(ULONG)(frame[22]|frame[23]<<8)>>4);
}
VOID AicDataTransferStart(AIC_DATA *d)
{
    KIRQL irql;
    KeAcquireSpinLock(&d->Lock,&irql);
    d->Transferring=TRUE;
    KeReleaseSpinLock(&d->Lock,irql);
}
// us from the event to at; negative: it came later.
static LONG Since(ULONGLONG at,ULONGLONG event)
{
    const LONGLONG us=(LONGLONG)(at-event);
    if(!event || us>AIC_NEVER)return AIC_NEVER;
    return us<-AIC_NEVER?-AIC_NEVER:(LONG)us;
}
VOID AicDataRadioMoved(AIC_DATA *d,BOOLEAN before)
{
    KIRQL irql;
    KeAcquireSpinLock(&d->Lock,&irql);
    d->MovedAt[before?1:0]=Microseconds();
    KeReleaseSpinLock(&d->Lock,irql);
}
VOID AicDataTransferEnd(AIC_DATA *d)
{
    aic_meter_values second[AIC_PATHS];
    aic_rx_order order={}; // of all of them together
    aic_meter_change change[AIC_PATHS];
    LONG moved[AIC_PATHS][2]={};
    ULONG measured=0,merging=0,changed=0;
    KIRQL irql;
    KeAcquireSpinLock(&d->Lock,&irql);
    for(ULONG i=0;i<d->PathCount;++i) {
        AIC_PATH *p=d->Paths[i];
        if(p->Linked && aic_meter_transfer(&p->Meter,Microseconds(),&second[i]) &&
            second[i].frames>=AIC_WORTH_TELLING)measured|=1u<<i;
        if(p->Linked && aic_meter_take_change(&p->Meter,&change[i])) {
            changed|=1u<<i;
            for(ULONG k=0;k<2;++k)moved[i][k]=Since(change[i].at,d->MovedAt[k]);
        }
        if(p->AckTimer)merging|=1u<<i;
    }
    if(AnyLinked(d))Poll(d);
    if(measured) {
        order=d->Receive.order;
        d->Receive.order={};
    }
    d->Transferring=FALSE;
    d->TransferAt=0;
    const ULONG ready=Ready(d);
    KeReleaseSpinLock(&d->Lock,irql);
    Kick(d,ready,FALSE);
    for(ULONG i=0;i<d->PathCount;++i) {
        // Under load this comes far more often than any timer could.
        if(merging&1u<<i)SendHeld(d->Paths[i]);
        if(measured&1u<<i)AicTraceReceive(&second[i],&order);
        if(changed&1u<<i)AicTraceRowChange(i,&change[i],moved[i]);
    }
}
ULONG AicDataFetch(AIC_PATH *p,UCHAR *buffer,ULONG capacity)
{
    AIC_DATA *d=p->Data;
    ULONG length=0;
    KIRQL irql;
    KeAcquireSpinLock(&d->Lock,&irql);
    while(p->ReadyCount && !length) {
        const auto &slot=p->Ready[p->ReadyHead];
        if(slot.Length<=capacity) {
            length=slot.Length;
            RtlCopyMemory(buffer,slot.Bytes,length);
        } else {
            ++p->Count.Overrun;
        }
        p->ReadyHead=(p->ReadyHead+1)%AIC_READY_FRAMES;
        --p->ReadyCount;
    }
    KeReleaseSpinLock(&d->Lock,irql);
    return length;
}
BOOLEAN AicDataTakeManagement(AIC_PATH *p,AIC_MANAGEMENT *frame)
{
    AIC_DATA *d=p->Data;
    KIRQL irql;
    KeAcquireSpinLock(&d->Lock,&irql);
    const BOOLEAN found=p->ManagementCount!=0;
    if(found) {
        *frame=p->Management[p->ManagementHead];
        p->ManagementHead=(p->ManagementHead+1)%AIC_MANAGEMENT_FRAMES;
        --p->ManagementCount;
    }
    KeReleaseSpinLock(&d->Lock,irql);
    return found;
}
VOID AicDataSetDevice(AIC_DATA *d,const UCHAR *address)
{
    KIRQL irql;
    KeAcquireSpinLock(&d->Lock,&irql);
    d->Device.On=address!=nullptr;
    d->Device.Frames.Count=0;
    if(address)RtlCopyMemory(d->Device.Local,address,6);
    KeReleaseSpinLock(&d->Lock,irql);
}
VOID AicDataHeard(AIC_DATA *d,ULONG *probes,ULONG *lost)
{
    KIRQL irql;
    KeAcquireSpinLock(&d->Lock,&irql);
    *probes=d->Device.Probes;
    *lost=d->Device.Frames.Lost;
    KeReleaseSpinLock(&d->Lock,irql);
}
BOOLEAN AicDataTakeFrame(AIC_DATA *d,AIC_DEVICE_FRAME *frame)
{
    KIRQL irql;
    KeAcquireSpinLock(&d->Lock,&irql);
    const BOOLEAN found=TakeStored(&d->Device.Frames,frame);
    KeReleaseSpinLock(&d->Lock,irql);
    return found;
}
BOOLEAN AicDataPending(AIC_PATH *p)
{
    AIC_DATA *d=p->Data;
    KIRQL irql;
    KeAcquireSpinLock(&d->Lock,&irql);
    const BOOLEAN ready=p->ReadyCount!=0;
    KeReleaseSpinLock(&d->Lock,irql);
    return ready;
}
VOID AicDataFlush(AIC_PATH *p)
{
    AIC_DATA *d=p->Data;
    KIRQL irql;
    KeAcquireSpinLock(&d->Lock,&irql);
    p->ReadyCount=0;
    KeReleaseSpinLock(&d->Lock,irql);
}

/* ---- transmit ---- */

static VOID Gather(UCHAR *out,const AIC_PIECE *pieces,ULONG offset,ULONG length)
{
    for(;length;++pieces) {
        if(offset>=pieces->Length) {
            offset-=pieces->Length;
            continue;
        }
        const ULONG n=min(pieces->Length-offset,length);
        RtlCopyMemory(out,pieces->Data+offset,n);
        out+=n;
        length-=n;
        offset=0;
    }
}
static VOID Forget(AIC_DATA *d,AIC_EAPOL *e)
{
    if(e->State==AIC_EAPOL::Sending)aic_confirm_close(&d->Confirms,e->HostId);
    e->State=AIC_EAPOL::Free;
}
static AIC_EAPOL *Claim(AIC_DATA *d,AIC_PATH *p,AIC_EAPOL *e)
{
    Forget(d,e);
    e->Path=p;
    e->Number=++d->EapolNumber;
    e->Acknowledged=e->Management=e->Answer=e->Question=e->Done=FALSE;
    e->Token=0;
    return e;
}
// A free entry, or the oldest: its confirmation has probably been lost.
static AIC_EAPOL *NextEapol(AIC_PATH *p)
{
    AIC_DATA *d=p->Data;
    AIC_EAPOL *found=&d->Eapol[0];
    for(auto &e:d->Eapol) {
        if(e.State==AIC_EAPOL::Free) {
            found=&e;
            break;
        }
        if((LONG)(e.Number-found->Number)<0)found=&e;
    }
    return Claim(d,p,found);
}
// For a probe response. Nobody knows whether the firmware reports its end, so it
// only takes a free place or that of another one. nullptr: it goes without.
static AIC_EAPOL *NextAnswer(AIC_DATA *d)
{
    AIC_EAPOL *room=nullptr,*oldest=nullptr;
    ULONG used=0;
    for(auto &e:d->Eapol) {
        if(e.State==AIC_EAPOL::Free) {
            room=&e;
        } else if(e.Answer) {
            ++used;
            if(!oldest || (LONG)(e.Number-oldest->Number)<0)oldest=&e;
        }
    }
    if(!room || used>=AIC_ANSWER_SLOTS)room=oldest;
    if(!room)return nullptr;
    Claim(d,nullptr,room);
    room->Answer=TRUE;
    return room;
}
// Only a free place: questions must not push out a key message. nullptr: none.
static AIC_EAPOL *PlaceForQuestion(AIC_DATA *d)
{
    AIC_EAPOL *room=nullptr;
    ULONG used=0;
    for(auto &e:d->Eapol) {
        if(e.State==AIC_EAPOL::Free)room=&e;
        else used+=e.Question;
    }
    return used<AIC_QUESTION_SLOTS?room:nullptr;
}
// Those to one client. Lock held.
static VOID ForgetQuestions(AIC_PATH *p,UCHAR station)
{
    for(auto &e:p->Data->Eapol)
        if(e.State!=AIC_EAPOL::Free && e.Question && e.Path==p && (UCHAR)e.Token==station)Forget(p->Data,&e);
}
static VOID Refuse(AIC_PATH *p,int why)
{
    ++p->Count.SendRefused;
    p->Count.LastRefusal=why;
}
// All of these with the lock held.
static BOOLEAN TakeFlow(AIC_PATH *p,BOOLEAN urgent)
{
    AIC_DATA *d=p->Data;
    auto &v=p->Sends;
    const BOOLEAN stopped=d->Flow.stopped!=0;
    if(!aic_flow_take(&d->Flow,urgent))return FALSE;
    ++v.FlowCount;
    v.FlowSum+=d->Flow.outstanding;
    v.FlowMost=max(v.FlowMost,(ULONG)d->Flow.outstanding);
    if(!stopped && d->Flow.stopped)++v.FlowStops;
    return TRUE;
}
// TRUE: the queues may go on.
static BOOLEAN GiveFlow(AIC_DATA *d)
{
    if(!aic_flow_give(&d->Flow))return FALSE;
    for(ULONG i=0;i<d->PathCount;++i)ArmAcks(d->Paths[i]);
    return TRUE;
}
// One is free for everybody who has a place in Flow.
static AIC_FLIGHT *TakeFlight(AIC_PATH *p)
{
    AIC_DATA *d=p->Data;
    AIC_FLIGHT *found=&d->Flights[0];
    for(auto &f:d->Flights) {
        if(!f.At) {
            found=&f;
            break;
        }
    }
    found->Path=p;
    found->Authentication=FALSE;
    found->Key=0;
    found->At=Microseconds();
    return found;
}
static BOOLEAN Room(const AIC_PATH *p) { return !p->Paused && !p->Data->Flow.stopped; }
// TCP without data. The packet may be longer than its first bytes, but not such
// a one.
static BOOLEAN PureAck(const UCHAR *ip,ULONG length,USHORT ethertype)
{
    ULONG header,total;
    if(ethertype==0x0800 && length>=20 && ip[9]==AIC_TCP) {
        header=(ULONG)(ip[0]&15)*4;
        total=(ULONG)(ip[2]<<8|ip[3]);
    } else if(ethertype==0x86dd && length>=40 && ip[6]==AIC_TCP) {
        header=40;
        total=40+(ULONG)(ip[4]<<8|ip[5]);
    } else {
        return FALSE;
    }
    // ACK, and none of SYN, FIN and RST.
    return length>=header+20 && total==header+(ULONG)(ip[header+12]>>4)*4 && (ip[header+13]&0x17)==0x10;
}
static PVOID Take(AIC_DATA *d,UCHAR **out,ULONG *capacity)
{
    return d->Link->Operations->Take(d->Link->Stream,FALSE,out,capacity);
}
// The last part, without the lock.
static NTSTATUS Depart(AIC_DATA *d,PVOID send,UCHAR *out,const aic_tx_plan *plan,const AIC_PIECE *pieces,AIC_FLIGHT *flight)
{
    Gather(out+plan->prefix_length,pieces,plan->payload_offset,plan->payload_length);
    RtlZeroMemory(out+plan->prefix_length+plan->payload_length,plan->padding);
    const NTSTATUS status=d->Link->Operations->Submit(send,plan->total,flight);
    // Nobody else reports a transfer that has not begun.
    if(!NT_SUCCESS(status))AicDataSent(flight,status);
    return status;
}
static VOID Count(AIC_PATH *p,ULONG bytes)
{
    ++p->Count.Sent;
    p->Count.SentBytes+=bytes;
    ++p->Sends.Sent;
    p->Sends.Bytes+=bytes;
}
// Says what became of a frame that does not leave at once. Lock held.
static VOID TellKept(AIC_PATH *p,PCSTR what,int why,const aic_tx_msdu *msdu,ULONG length)
{
    AIC_KEPT_VALUES v={};
    // Key messages always.
    if(p->KeptTold>=AIC_KEPT_MOST && msdu->ethertype!=AIC_ETHERTYPE_EAPOL)return;
    ++p->KeptTold;
    v.Path=p==p->Data->Paths[0]?0:1;
    v.Why=why;
    v.EtherType=msdu->ethertype;
    v.Length=length;
    v.Linked=p->Linked;
    v.ToAll=msdu->group!=0;
    for(ULONG i=1;p->Group && i<AIC_CLIENTS;++i)v.Clients+=p->Group->Clients[i].Used;
    AicTraceKept(what,&v);
}
// The system hands over a frame for a group: whatever becomes of it, the log has
// been told. pieces nullptr: one that cannot be sent.
VOID AicDataTellEntry(AIC_PATH *p,const AIC_PIECE *pieces,ULONG count,BOOLEAN ignored,ULONG queue)
{
    AIC_DATA *d=p->Data;
    AIC_ENTRY_VALUES v={};
    UCHAR head[AIC_TX_HEAD]={};
    aic_tx_msdu msdu={};
    BOOLEAN tell;
    KIRQL irql;
    v.Queue=queue;
    v.Fragments=count;
    v.Ignored=ignored;
    for(ULONG i=0;pieces && i<count;++i)v.Length+=pieces[i].Length;
    const ULONG first=min(v.Length,(ULONG)sizeof(head));
    if(first)Gather(head,pieces,0,first);
    v.Parsed=aic_tx_parse(head,first,v.Length,(head[1]&3)==2,&msdu);
    v.EtherType=msdu.ethertype;
    v.ToAll=msdu.group!=0;
    KeAcquireSpinLock(&d->Lock,&irql);
    if(v.Parsed==AIC_TX_OK) {
        const AIC_CLIENT *c=p->Group?ClientOf(p,msdu.destination):nullptr;
        v.Known=c!=nullptr;
        v.Dozing=c && c->Dozing;
    }
    v.Linked=p->Linked;
    // Key messages always.
    tell=p->EntryTold<AIC_KEPT_MOST || v.EtherType==AIC_ETHERTYPE_EAPOL;
    if(tell)++p->EntryTold;
    KeReleaseSpinLock(&d->Lock,irql);
    if(tell)AicTraceEntry(&v);
}
// held: one that has waited in a group of ours, and how it goes out.
// question: the token of AicDataAsk or AicDataChooseKey, 0 otherwise.
static BOOLEAN Send(AIC_PATH *p,const AIC_PIECE *pieces,ULONG count,UCHAR priority,const aic_tx_route *held,BOOLEAN own,ULONG *full,
    ULONG question=0)
{
    AIC_DATA *d=p->Data;
    const aic_tx_layout *layout=d->Layout;
    // The whole frame when it may be an acknowledgement.
    UCHAR head[AIC_ACK_FRAME]={};
    aic_tx_msdu msdu={};
    aic_tx_plan plan={};
    ULONG length=0,number=0,capacity=0;
    PVOID send=nullptr;
    AIC_FLIGHT *flight=nullptr;
    AIC_KEY_FRAME_VALUES way={};
    UCHAR *out=nullptr;
    BOOLEAN taken=TRUE,kick=FALSE,offered=FALSE;
    KIRQL irql;

    for(ULONG i=0;i<count;++i)length+=pieces[i].Length;
    const ULONG first=length<=sizeof(head)?length:(ULONG)AIC_TX_HEAD;
    Gather(head,pieces,0,first);
    const BOOLEAN downwards=(head[1]&3)==2; // from an access point
    int result=aic_tx_parse(head,first,length,downwards,&msdu);
    if(msdu.tid==AIC_TID_NONE)msdu.tid=priority&7;
    const BOOLEAN urgent=result==AIC_TX_OK && aic_tx_wants_confirm(layout,&msdu);
    const BOOLEAN pure=result==AIC_TX_OK && first==length &&
        PureAck(head+msdu.payload_offset,length-msdu.payload_offset,msdu.ethertype);

    KeAcquireSpinLock(&d->Lock,&irql);
    AIC_CLIENT *client=nullptr;
    if(result==AIC_TX_OK && !p->Linked)result=AIC_TX_NO_STATION;
    if(result==AIC_TX_OK && downwards!=(p->Group!=nullptr))result=AIC_TX_BAD_DIRECTION;
    if(result==AIC_TX_OK && p->Group && !held) {
        client=ClientOf(p,msdu.destination);
        if(!client)result=AIC_TX_NO_STATION;
    }
    const aic_tx_route *route=held?held:client?&client->Route:&p->Route;
    if(result==AIC_TX_OK && !route->port_open && !urgent)result=AIC_TX_PORT_CLOSED;
    if(result==AIC_TX_OK && client && (client->Dozing || client->First)) {
        // Key messages always find a place.
        if(!urgent && HoldBack(p,client,own,full)) {
            KeReleaseSpinLock(&d->Lock,irql);
            return FALSE;
        }
        if(!urgent && !own && StoreFull(p,client)) {
            ++p->Group->Dropped;
            Refuse(p,AIC_TX_NO_SPACE);
        } else {
            Keep(p,client,pieces,length,msdu.tid,question);
        }
        if(urgent)TellKept(p,"held",0,&msdu,length);
        KeReleaseSpinLock(&d->Lock,irql);
        return TRUE;
    }
    if(result==AIC_TX_OK) {
        // One that finds no room comes again and must not be seen twice.
        offered=p->AckTimer && !p->Group && first==length && !urgent && Room(p);
        if(offered && aic_ack_offer(&p->Acks,head,length,msdu.payload_offset,msdu.ethertype,msdu.tid,
            (ULONG)Microseconds())) {
            ++p->Sends.PureAcks;
            ArmAcks(p);
            KeReleaseSpinLock(&d->Lock,irql);
            return TRUE;
        }
        // A held one has seen that there is room.
        if((p->Paused && !urgent && !held) || !TakeFlow(p,urgent || held || question)) {
            taken=FALSE;
        } else {
            // A transfer that is done has freed its buffer before it is counted
            // in Flow, so a buffer is only missing when the bus has stopped.
            send=Take(d,&out,&capacity);
            if(!send)result=AIC_TX_NO_SPACE;
        }
    }
    if(send) {
        AIC_EAPOL *e=nullptr;
        ULONG host=0;
        if(urgent) {
            e=NextEapol(p);
            e->Management=question!=0;
            e->Token=question;
            host=aic_confirm_open(&d->Confirms,e);
        }
        // Without a place it goes out all the same, only its end is not told.
        AIC_EAPOL *q=question && !urgent?PlaceForQuestion(d):nullptr;
        if(q) {
            Claim(d,p,q);
            q->Management=q->Question=TRUE;
            q->Token=question;
            q->Length=0;
            q->State=AIC_EAPOL::Sending;
            q->HostId=host=aic_confirm_open(&d->Confirms,q);
        }
        result=aic_tx_prepare(layout,&msdu,route,host,out,capacity,&plan);
        if(result==AIC_TX_OK && plan.total>capacity)result=AIC_TX_NO_SPACE;
        if(q && result!=AIC_TX_OK)Forget(d,q);
        if(e) {
            e->HostId=host;
            e->State=AIC_EAPOL::Sending;
            e->Length=min(msdu.payload_length,(ULONG)AIC_EAPOL_SIZE);
            Gather(e->Bytes,pieces,msdu.payload_offset,e->Length);
            number=(ULONG)aic_eapol_message(e->Bytes,e->Length);
            if(result!=AIC_TX_OK)Forget(d,e);
        }
        if(result==AIC_TX_OK) {
            Count(p,msdu.payload_length);
            if(pure)++p->Sends.PureAcks;
            flight=TakeFlight(p);
            if(urgent) {
                // Read back: this is what the firmware gets.
                const UCHAR *descriptor=out+layout->bus_header;
                flight->Key=way.Host=host;
                way.Path=p==d->Paths[0]?0:1;
                way.Message=(int)number;
                way.Length=msdu.payload_length;
                way.Queue=descriptor[layout->ac];
                way.Tid=descriptor[layout->tid];
                way.Interface=descriptor[layout->vif];
                way.Station=descriptor[layout->station];
                way.Flags=descriptor[layout->flags]|(ULONG)descriptor[layout->flags+1]<<8;
                way.PortOpen=route->port_open!=0;
                way.Outstanding=d->Flow.outstanding;
                way.Limit=d->Flow.limit;
                way.Stopped=d->Flow.stopped!=0;
            }
        } else {
            kick=GiveFlow(d);
        }
    } else if(taken && result==AIC_TX_NO_SPACE) {
        kick=GiveFlow(d);
    }
    if(taken && result!=AIC_TX_OK) {
        Refuse(p,result);
        TellKept(p,"refused",result,&msdu,length);
    } else if(!taken && urgent) {
        TellKept(p,"waits",0,&msdu,length);
    }
    KeReleaseSpinLock(&d->Lock,irql);

    if(send && result!=AIC_TX_OK) {
        d->Link->Operations->Give(send);
    } else if(send) {
        if(urgent)AicTraceEapol("out",(int)number,msdu.payload_length,0);
        // Its end may already be in the log then.
        way.Status=Depart(d,send,out,&plan,pieces,flight);
        if(urgent)AicTraceKeyFrame("submit",&way);
    }
    if(kick)Kick(d,~0u,TRUE);
    // It may have made one due that has the same number.
    if(offered)SendHeld(p);
    return taken;
}
BOOLEAN AicDataSend(AIC_PATH *p,const AIC_PIECE *pieces,ULONG count,UCHAR priority,BOOLEAN own,ULONG *full)
{
    return Send(p,pieces,count,priority,nullptr,own,full);
}
// An EAPOL-Start, which a client has to ignore. What it is good for: ops.choose_key in
// core/aic_ap.h. The client may be leaving, so the group need not know it any more.
BOOLEAN AicDataChooseKey(AIC_PATH *p,UCHAR vif,UCHAR station,const UCHAR *mac,ULONG token)
{
    AIC_DATA *d=p->Data;
    UCHAR frame[36]={0x08,0x02};
    static const UCHAR start[]={0xaa,0xaa,3,0,0,0,AIC_ETHERTYPE_EAPOL>>8,AIC_ETHERTYPE_EAPOL&0xff,2,1,0,0};
    aic_tx_route route={};
    KIRQL irql;
    route.access_point=1;
    route.vif=vif;
    route.station=station;
    KeAcquireSpinLock(&d->Lock,&irql);
    route.station_limit=d->StationLimit;
    RtlCopyMemory(frame+10,p->Local,6);
    RtlCopyMemory(frame+16,p->Local,6);
    KeReleaseSpinLock(&d->Lock,irql);
    RtlCopyMemory(frame+4,mac,6);
    RtlCopyMemory(frame+24,start,sizeof(start));
    const AIC_PIECE piece={frame,sizeof(frame)};
    // Refused or not, the end of it is told, unless it never got a place: the machine
    // does not wait for ever.
    return Send(p,&piece,1,7,&route,TRUE,nullptr,token);
}
BOOLEAN AicDataAsk(AIC_PATH *p,UCHAR station,ULONG token)
{
    AIC_DATA *d=p->Data;
    // Headers and nothing that means anything.
    UCHAR frame[48]={0x08,0x02};
    static const UCHAR snap[]={0xaa,0xaa,3,0,0,0,AIC_ETHERTYPE_QUESTION>>8,AIC_ETHERTYPE_QUESTION&0xff};
    KIRQL irql;
    KeAcquireSpinLock(&d->Lock,&irql);
    const AIC_CLIENT *c=p->Linked && p->Group?ClientAt(p,station):nullptr;
    const BOOLEAN able=c && c->Route.port_open && PlaceForQuestion(d);
    if(able) {
        RtlCopyMemory(frame+4,c->Mac,6);
        RtlCopyMemory(frame+10,p->Local,6);
        RtlCopyMemory(frame+16,p->Local,6);
    }
    KeReleaseSpinLock(&d->Lock,irql);
    if(!able)return FALSE;
    RtlCopyMemory(frame+24,snap,sizeof(snap));
    const AIC_PIECE piece={frame,sizeof(frame)};
    return Send(p,&piece,1,0,nullptr,FALSE,nullptr,token);
}
VOID AicDataAskNoMore(AIC_PATH *p,UCHAR station)
{
    AIC_DATA *d=p->Data;
    KIRQL irql;
    KeAcquireSpinLock(&d->Lock,&irql);
    ForgetQuestions(p,station);
    KeReleaseSpinLock(&d->Lock,irql);
}
BOOLEAN AicDataFull(AIC_PATH *p,ULONG full)
{
    AIC_DATA *d=p->Data;
    KIRQL irql;
    KeAcquireSpinLock(&d->Lock,&irql);
    const BOOLEAN waits=p->Group && full && full<=AIC_CLIENTS && p->Group->Clients[full-1].Waiting;
    KeReleaseSpinLock(&d->Lock,irql);
    return waits;
}

/* ---- acknowledgements that wait for the next one ---- */

// Lock held. Without room they stay; the timer is set again when there is.
static VOID ArmAcks(AIC_PATH *p)
{
    const ULONGLONG now=Microseconds();
    const uint32_t wait=aic_ack_wait(&p->Acks,(ULONG)now);
    if(wait==AIC_ACK_IDLE || !p->AckTimer || !p->Linked || !Room(p))return;
    if(p->AckArmed && p->AckAt<=now+wait)return;
    p->AckArmed=TRUE;
    p->AckAt=now+wait;
    ExSetTimer(p->AckTimer,-(LONGLONG)max(wait,1u)*10,0,nullptr);
}
static EXT_CALLBACK AcksDue;
static VOID AcksDue(PEX_TIMER timer,PVOID context)
{
    auto p=(AIC_PATH *)context;
    AIC_DATA *d=p->Data;
    KIRQL irql;
    UNREFERENCED_PARAMETER(timer);
    KeAcquireSpinLock(&d->Lock,&irql);
    p->AckArmed=FALSE;
    KeReleaseSpinLock(&d->Lock,irql);
    SendHeld(p);
}
// Sends those whose time has come; DISPATCH_LEVEL at most, no lock.
static VOID SendHeld(AIC_PATH *p)
{
    AIC_DATA *d=p->Data;
    const aic_tx_layout *layout=d->Layout;
    for(;;) {
        UCHAR frame[AIC_ACK_FRAME],priority=0;
        aic_tx_msdu msdu={};
        aic_tx_plan plan={};
        PVOID send=nullptr;
        AIC_FLIGHT *flight=nullptr;
        UCHAR *out=nullptr;
        ULONG capacity=0,length=0;
        BOOLEAN kick=FALSE;
        KIRQL irql;
        KeAcquireSpinLock(&d->Lock,&irql);
        if(p->AckTimer && p->Linked && p->Route.port_open && Room(p))
            length=aic_ack_take(&p->Acks,(ULONG)Microseconds(),frame,&priority);
        if(!length || !TakeFlow(p,FALSE)) {
            ArmAcks(p);
            KeReleaseSpinLock(&d->Lock,irql);
            return;
        }
        int result=aic_tx_parse(frame,length,length,0,&msdu);
        msdu.tid=priority;
        if(result==AIC_TX_OK) {
            send=Take(d,&out,&capacity);
            if(!send)result=AIC_TX_NO_SPACE;
        }
        if(send)result=aic_tx_prepare(layout,&msdu,&p->Route,0,out,capacity,&plan);
        if(result==AIC_TX_OK && plan.total>capacity)result=AIC_TX_NO_SPACE;
        if(result==AIC_TX_OK) {
            Count(p,msdu.payload_length);
            flight=TakeFlight(p);
        } else {
            kick=GiveFlow(d);
            Refuse(p,result);
        }
        KeReleaseSpinLock(&d->Lock,irql);
        const AIC_PIECE piece={frame,length};
        if(flight)Depart(d,send,out,&plan,&piece,flight);
        else if(send)d->Link->Operations->Give(send);
        if(kick)Kick(d,~0u,TRUE);
    }
}
VOID AicDataMergeAcks(AIC_PATH *p,ULONG every,ULONG holdUs)
{
    AIC_DATA *d=p->Data;
    if(!d->Memory || p->AckTimer || every<2)return;
    const PEX_TIMER timer=ExAllocateTimer(AcksDue,p,EX_TIMER_HIGH_RESOLUTION);
    KIRQL irql;
    if(!timer)return;
    KeAcquireSpinLock(&d->Lock,&irql);
    aic_ack_init(&p->Acks,min(every,(ULONG)AIC_ACK_MOST),min(holdUs,(ULONG)AIC_ACK_HOLD_US));
    p->AckTimer=timer;
    KeReleaseSpinLock(&d->Lock,irql);
}

/* ---- the end of a transmission, management ---- */

// With the lock held. One number for all stations: it only grows as long as there is a
// key, and is not used again, whatever becomes of the frame. 0: the frame is too long.
static ULONG Shield(AIC_DATA *d,const UCHAR *frame,ULONG length,UCHAR (&out)[AIC_SHIELD_SIZE])
{
    return (ULONG)aic_tx_shield(d->Shielded++,frame,length,out,sizeof(out));
}
BOOLEAN AicDataSendManagement(AIC_PATH *p,UCHAR vif,AIC_FRAME_TYPE type,const UCHAR *body,ULONG length)
{
    AIC_DATA *d=p->Data;
    const aic_tx_layout *layout=d->Layout;
    UCHAR head[AIC_SHIELD_PLAIN]={}, shielded[AIC_SHIELD_SIZE];
    const ULONG header=24;
    ULONG closed=0; // the length of the encrypted frame
    aic_tx_route route={};
    aic_tx_plan plan={};
    ULONG capacity=0,host=0;
    UCHAR *out=nullptr;
    AIC_EAPOL *e=nullptr;
    AIC_FLIGHT *flight=nullptr;
    BOOLEAN kick=FALSE;
    KIRQL irql;

    KeAcquireSpinLock(&d->Lock,&irql);
    const BOOLEAN shield=p->Linked && type!=AIC_FRAME_AUTHENTICATION;
    RtlCopyMemory(head+10,p->Local,6);
    head[0]=(UCHAR)(type<<4);
    route.vif=vif;
    route.station=AIC_STA_NONE;
    route.station_limit=d->StationLimit;
    RtlCopyMemory(head+4,p->Expected,6);
    RtlCopyMemory(head+16,p->Expected,6);
    if(p->Linked)route.station=p->Route.station;
    PVOID send=nullptr;
    int result=AIC_TX_NO_SPACE;
    if(d->Memory && TakeFlow(p,TRUE)) {
        send=Take(d,&out,&capacity);
        if(send) {
            if(aic_tx_mgmt_wants_confirm(layout,head[0])) {
                e=NextEapol(p);
                e->Management=TRUE;
                e->State=AIC_EAPOL::Sending;
                e->HostId=host=aic_confirm_open(&d->Confirms,e);
            }
            if(shield) {
                if(length<=(ULONG)AIC_SHIELD_BODY) {
                    RtlCopyMemory(head+header,body,length);
                    closed=Shield(d,head,header+length,shielded);
                }
                result=closed?aic_tx_prepare_mgmt(layout,shielded,closed,closed,&route,(uint16_t)AIC_TX_SHIELDED,
                    host,out,capacity,&plan):AIC_TX_BAD_LENGTH;
            } else {
                result=aic_tx_prepare_mgmt(layout,head,header,header+length,&route,0,host,out,capacity,&plan);
            }
            if(result==AIC_TX_OK && plan.total>capacity)result=AIC_TX_NO_SPACE;
            if(e && result!=AIC_TX_OK)Forget(d,e);
        }
        if(result!=AIC_TX_OK) {
            kick=GiveFlow(d);
        } else {
            flight=TakeFlight(p);
            if(type==AIC_FRAME_AUTHENTICATION) {
                flight->Authentication=TRUE;
                ++p->Authentications;
            }
        }
    }
    if(result!=AIC_TX_OK)Refuse(p,result);
    KeReleaseSpinLock(&d->Lock,irql);

    if(send && result!=AIC_TX_OK) {
        d->Link->Operations->Give(send);
    } else if(send) {
        const AIC_PIECE pieces[]={{head,header},{body,length}}, whole={shielded,closed};
        Depart(d,send,out,&plan,closed?&whole:pieces,flight);
    }
    if(kick)Kick(d,~0u,TRUE);
    return result==AIC_TX_OK;
}
// from nullptr: the Wi-Fi Direct device, whose frames the first path counts.
static BOOLEAN SendWhole(AIC_DATA *d,AIC_PATH *from,const aic_p2p_frame *frame)
{
    const aic_tx_layout *layout=d->Layout;
    AIC_PATH *p=from?from:d->Paths[0];
    aic_tx_route route={};
    aic_tx_plan plan={};
    ULONG capacity=0,host=0;
    UCHAR *out=nullptr;
    AIC_EAPOL *e=nullptr;
    PVOID send=nullptr;
    AIC_FLIGHT *flight=nullptr;
    BOOLEAN kick=FALSE;
    KIRQL irql;
    int result=AIC_TX_NO_SPACE;
    AIC_PIECE piece={frame->frame,(ULONG)frame->length};
    UCHAR shielded[AIC_SHIELD_SIZE];
    const BOOLEAN shield=frame->robust && !(frame->frame[4]&1) && !Same(frame->frame+4,frame->frame+10);

    route.vif=frame->vif;
    route.station=frame->station;
    KeAcquireSpinLock(&d->Lock,&irql);
    route.station_limit=d->StationLimit;
    if(d->Memory && TakeFlow(p,TRUE)) {
        send=Take(d,&out,&capacity);
        if(send) {
            if(aic_tx_mgmt_wants_confirm(layout,frame->frame[0]))e=NextEapol(p);
            else if(frame->token && frame->frame[0]==0x50)e=NextAnswer(d);
            if(e) {
                e->Path=from;
                e->Management=TRUE;
                e->Token=frame->token;
                e->Length=0;
                e->State=AIC_EAPOL::Sending;
                e->HostId=host=aic_confirm_open(&d->Confirms,e);
            }
            // With this flag the firmware takes the key from another place: see aic_tx_shield.
            ULONG flags=frame->no_cck && !shield?AIC_TXD_MGMT_NO_CCK:0;
            if(shield) {
                flags|=AIC_TX_SHIELDED;
                piece={shielded,Shield(d,frame->frame,(ULONG)frame->length,shielded)};
            } else if(frame->robust) {
                flags|=AIC_TXD_MGMT_ROBUST;
            }
            result=piece.Length?aic_tx_prepare_mgmt(layout,piece.Data,piece.Length,piece.Length,&route,
                (uint16_t)flags,host,out,capacity,&plan):AIC_TX_BAD_LENGTH;
            if(result==AIC_TX_OK && plan.total>capacity)result=AIC_TX_NO_SPACE;
            if(e && result!=AIC_TX_OK)Forget(d,e);
        }
        if(result!=AIC_TX_OK)kick=GiveFlow(d);
        else flight=TakeFlight(p);
    }
    if(result!=AIC_TX_OK)Refuse(p,result);
    KeReleaseSpinLock(&d->Lock,irql);

    if(send && result!=AIC_TX_OK) {
        d->Link->Operations->Give(send);
    } else if(send) {
        Depart(d,send,out,&plan,&piece,flight);
    }
    if(kick)Kick(d,~0u,TRUE);
    return result==AIC_TX_OK;
}
BOOLEAN AicDataSendFrame(AIC_DATA *d,const aic_p2p_frame *frame) { return SendWhole(d,nullptr,frame); }
BOOLEAN AicDataSendGroupFrame(AIC_PATH *p,UCHAR vif,UCHAR station,BOOLEAN noCck,BOOLEAN robust,ULONG token,
    const UCHAR *frame,ULONG length)
{
    aic_p2p_frame out={};
    out.vif=vif;
    out.station=station;
    out.no_cck=noCck;
    out.robust=robust;
    out.token=token;
    out.frame=frame;
    out.length=length;
    return SendWhole(p->Data,p,&out);
}
BOOLEAN AicDataAuthenticationLeft(AIC_PATH *p,BOOLEAN *lost)
{
    AIC_DATA *d=p->Data;
    KIRQL irql;
    KeAcquireSpinLock(&d->Lock,&irql);
    const BOOLEAN left=!p->Authentications;
    *lost=p->AuthenticationLost;
    KeReleaseSpinLock(&d->Lock,irql);
    return left;
}
BOOLEAN AicDataCanSend(AIC_PATH *p)
{
    AIC_DATA *d=p->Data;
    KIRQL irql;
    KeAcquireSpinLock(&d->Lock,&irql);
    // Without a link the frames are taken as well, and dropped.
    const BOOLEAN can=!p->Linked || Room(p);
    KeReleaseSpinLock(&d->Lock,irql);
    return can;
}
VOID AicDataAdvanced(AIC_PATH *p,ULONG packets)
{
    AIC_DATA *d=p->Data;
    KIRQL irql;
    KeAcquireSpinLock(&d->Lock,&irql);
    ++p->Sends.Advances;
    p->Sends.AdvancePackets+=packets;
    KeReleaseSpinLock(&d->Lock,irql);
}
VOID AicDataSent(AIC_FLIGHT *flight,NTSTATUS status)
{
    static const ULONG limits[]={250,500,1000,2000,5000};
    AIC_PATH *p=flight->Path;
    AIC_DATA *d=p->Data;
    KIRQL irql;
    KeAcquireSpinLock(&d->Lock,&irql);
    if(flight->Key) {
        AIC_KEY_FRAME_VALUES way={};
        way.Path=p==d->Paths[0]?0:1;
        way.Host=flight->Key;
        way.Status=status;
        way.Us=(ULONG)(Microseconds()-flight->At);
        AicTraceKeyFrame("usb",&way);
    }
    if(NT_SUCCESS(status)) {
        const ULONG us=(ULONG)(Microseconds()-flight->At);
        ULONG i=0;
        while(i<ARRAYSIZE(limits) && us>=limits[i])++i;
        ++p->Sends.Completed[i];
        p->Sends.CompletedMostUs=max(p->Sends.CompletedMostUs,us);
    } else {
        ++p->Count.SendFailed;
    }
    if(flight->Authentication) {
        p->AuthenticationLost=!NT_SUCCESS(status);
        if(!--p->Authentications)KeSetEvent(d->Wake,IO_NO_INCREMENT,FALSE);
    }
    flight->At=0;
    const BOOLEAN kick=GiveFlow(d);
    for(ULONG i=0;i<d->PathCount;++i) {
        AIC_PATH *q=d->Paths[i];
        if(q->Group && q->Group->Blocked && Room(q))KeSetEvent(d->Wake,IO_NO_INCREMENT,FALSE);
    }
    KeReleaseSpinLock(&d->Lock,irql);
    if(kick)Kick(d,~0u,TRUE);
}
VOID AicDataConfirm(AIC_DATA *d,const UCHAR *body,ULONG length)
{
    aic_tx_confirm confirm;
    KIRQL irql;
    if(!aic_tx_get_confirm(body,length,&confirm))return;
    KeAcquireSpinLock(&d->Lock,&irql);
    auto e=(AIC_EAPOL *)aic_confirm_close(&d->Confirms,confirm.host_id);
    AIC_KEY_FRAME_VALUES way={};
    way.Host=confirm.host_id;
    way.Raw=confirm.status;
    if(!e) {
        // Each of them, unless there is no end to it.
        way.Us=++d->Strays;
        if(d->Strays<=AIC_STRAYS_MOST)AicTraceKeyFrame("stray",&way);
    } else if(!e->Management) {
        way.Path=e->Path==d->Paths[0]?0:1;
        way.Length=e->Length;
        way.Message=aic_eapol_message(e->Bytes,e->Length);
        AicTraceKeyFrame("confirm",&way);
    }
    if(e) {
        // Nobody else waits for the end of a management frame.
        e->State=e->Management && !e->Token?AIC_EAPOL::Free:AIC_EAPOL::Confirmed;
        e->Acknowledged=(confirm.status&AIC_CONFIRM_ACKED)!=0;
        e->Done=(confirm.status&AIC_CONFIRM_DONE)!=0;
        auto &count=(e->Path?e->Path:d->Paths[0])->Count;
        if(!e->Answer)++count.Confirmed;
        if(!e->Answer && !e->Acknowledged)++count.Unacknowledged;
    }
    KeReleaseSpinLock(&d->Lock,irql);
    if(e)KeSetEvent(d->Wake,IO_NO_INCREMENT,FALSE);
}
BOOLEAN AicDataTakeEapol(AIC_DATA *d,AIC_EAPOL *eapol)
{
    AIC_EAPOL *found=nullptr;
    KIRQL irql;
    KeAcquireSpinLock(&d->Lock,&irql);
    for(auto &e:d->Eapol)
        if(e.State==AIC_EAPOL::Confirmed && (!found || (LONG)(e.Number-found->Number)<0))found=&e;
    if(found) {
        *eapol=*found;
        found->State=AIC_EAPOL::Free;
    }
    KeReleaseSpinLock(&d->Lock,irql);
    return found!=nullptr;
}

/* ---- link ---- */

VOID AicDataExpect(AIC_PATH *p,const UCHAR *local,const UCHAR *bssid)
{
    AIC_DATA *d=p->Data;
    KIRQL irql;
    KeAcquireSpinLock(&d->Lock,&irql);
    p->Expecting=bssid!=nullptr;
    p->EarlyCount=p->ManagementCount=0;
    if(bssid) {
        RtlCopyMemory(p->Local,local,6);
        RtlCopyMemory(p->Expected,bssid,6);
    }
    KeReleaseSpinLock(&d->Lock,irql);
}
VOID AicDataLinkUp(AIC_PATH *p,UCHAR vif,const UCHAR *local,const aic_connect_result *link)
{
    AIC_DATA *d=p->Data;
    KIRQL irql;
    KeAcquireSpinLock(&d->Lock,&irql);
    RtlCopyMemory(p->Local,local,6);
    RtlCopyMemory(p->Expected,link->bssid,6);
    p->Route={};
    p->Route.vif=vif;
    p->Route.station=link->station;
    p->Route.station_limit=d->StationLimit;
    p->Route.qos=link->qos;
    p->Route.admission=link->acm;
    p->Paused=FALSE;
    p->Vectored=FALSE;
    aic_meter_reset(&p->Meter);
    aic_ack_reset(&p->Acks);
    p->Acks.seen=p->Acks.dropped=p->Acks.taken=0;
    p->Sends={};
    p->SendsAt=Microseconds();
    p->ReadyCount=0;
    p->Linked=d->Memory && aic_rx_peer_add(&d->Receive,link->station,vif,0,local,link->bssid);
    const ULONG early=p->EarlyCount;
    for(ULONG i=0;p->Linked && i<early;++i)
        aic_rx_frame(&d->Receive,p->Early[i].Bytes,p->Early[i].Length,Now());
    p->EarlyCount=0;
    p->Expecting=FALSE;
    const BOOLEAN linked=p->Linked,ready=p->ReadyCount!=0;
    KeReleaseSpinLock(&d->Lock,irql);
    AicTraceStep("data path",linked?STATUS_SUCCESS:STATUS_DEVICE_NOT_READY,early);
    if(ready)d->Kick(p->Owner,FALSE);
}
// With the lock held.
static VOID Drop(AIC_PATH *p,AIC_CLIENT *c)
{
    while(AIC_HELD *h=c->First) {
        c->First=h->Next;
        --p->Group->Held;
        ExFreePool(h);
    }
    if(c->Used && c!=p->Group->Clients)aic_rx_peer_remove(&p->Data->Receive,c->Route.station);
    *c={};
}
VOID AicDataLinkDown(AIC_PATH *p)
{
    AIC_DATA *d=p->Data;
    KIRQL irql;
    KeAcquireSpinLock(&d->Lock,&irql);
    if(p->Group) {
        for(auto &c:p->Group->Clients)Drop(p,&c);
        p->Group=nullptr;
    } else if(p->Linked) {
        aic_rx_peer_remove(&d->Receive,p->Route.station);
    }
    p->Linked=p->Paused=p->Expecting=FALSE;
    p->EarlyCount=p->ReadyCount=p->ManagementCount=0;
    aic_ack_reset(&p->Acks);
    for(auto &e:d->Eapol)
        if(e.Path==p)Forget(d,&e);
    KeReleaseSpinLock(&d->Lock,irql);
    // What the system still has to send is dropped now.
    d->Kick(p->Owner,TRUE);
}
VOID AicDataLinksDown(AIC_DATA *d)
{
    for(ULONG i=0;i<d->PathCount;++i)AicDataLinkDown(d->Paths[i]);
}
VOID AicDataSetKey(AIC_PATH *p,BOOLEAN pairwise,UCHAR index,UINT64 lastPacket)
{
    AIC_DATA *d=p->Data;
    KIRQL irql;
    KeAcquireSpinLock(&d->Lock,&irql);
    if(p->Linked) {
        aic_rx_set_key(&d->Receive,p->Route.station,pairwise,index,AIC_CIPHER_CCMP128,lastPacket,Now());
        // From now on only frames with this key come through, so there is no
        // need to lose those that arrive before the firmware's port is open.
        if(pairwise)aic_rx_set_port(&d->Receive,p->Route.station,1);
    }
    KeReleaseSpinLock(&d->Lock,irql);
}
VOID AicDataSetPort(AIC_PATH *p,BOOLEAN open)
{
    AIC_DATA *d=p->Data;
    KIRQL irql;
    KeAcquireSpinLock(&d->Lock,&irql);
    if(p->Linked) {
        p->Route.port_open=open;
        aic_rx_set_port(&d->Receive,p->Route.station,open);
    }
    KeReleaseSpinLock(&d->Lock,irql);
}
VOID AicDataPause(AIC_PATH *p,BOOLEAN paused)
{
    AIC_DATA *d=p->Data;
    KIRQL irql;
    KeAcquireSpinLock(&d->Lock,&irql);
    p->Paused=paused;
    ArmAcks(p);
    KeReleaseSpinLock(&d->Lock,irql);
    if(!paused)d->Kick(p->Owner,TRUE);
}
VOID AicDataRead(AIC_PATH *p,AIC_DATA_COUNTERS *count,ULONG reasons[AIC_RX_REASONS])
{
    AIC_DATA *d=p->Data;
    KIRQL irql;
    KeAcquireSpinLock(&d->Lock,&irql);
    *count=p->Count;
    for(ULONG i=0;i<AIC_RX_REASONS;++i)reasons[i]=d->Receive.count[i];
    KeReleaseSpinLock(&d->Lock,irql);
}
BOOLEAN AicDataFlying(AIC_DATA *d)
{
    KIRQL irql;
    KeAcquireSpinLock(&d->Lock,&irql);
    const BOOLEAN flying=d->Flow.outstanding!=0;
    KeReleaseSpinLock(&d->Lock,irql);
    return flying;
}
VOID AicDataAwoke(AIC_DATA *d,ULONG frames,const UCHAR *own)
{
    KIRQL irql;
    KeAcquireSpinLock(&d->Lock,&irql);
    d->Woken=frames;
    RtlCopyMemory(d->Own,own,sizeof(d->Own));
    KeClearEvent(&d->Magic);
    KeReleaseSpinLock(&d->Lock,irql);
}
BOOLEAN AicDataBusy(AIC_PATH *p)
{
    AIC_DATA *d=p->Data;
    KIRQL irql;
    KeAcquireSpinLock(&d->Lock,&irql);
    // An acknowledgement that has been left out counts as well.
    const BOOLEAN busy=p->Sends.Sent+p->Sends.PureAcks>=AIC_WORTH_TELLING;
    KeReleaseSpinLock(&d->Lock,irql);
    return busy;
}
BOOLEAN AicDataReadHeld(AIC_PATH *p,AIC_HELD_VALUES *values)
{
    AIC_DATA *d=p->Data;
    KIRQL irql;
    KeAcquireSpinLock(&d->Lock,&irql);
    AIC_GROUP_DATA *g=p->Group;
    if(g) {
        *values={g->Held,g->HeldMost,g->Dropped,g->HeldBack};
        g->HeldMost=g->Held;
    }
    KeReleaseSpinLock(&d->Lock,irql);
    return g!=nullptr;
}
BOOLEAN AicDataHeardLast(AIC_PATH *p,UCHAR station,ULONG *ago,USHORT *kind)
{
    AIC_DATA *d=p->Data;
    KIRQL irql;
    KeAcquireSpinLock(&d->Lock,&irql);
    const AIC_CLIENT *c=p->Group?ClientAt(p,station):nullptr;
    if(c) {
        *ago=(ULONG)((Microseconds()-c->HeardAt)/1000);
        *kind=c->HeardKind;
    }
    KeReleaseSpinLock(&d->Lock,irql);
    return c!=nullptr;
}
VOID AicDataReadSends(AIC_PATH *p,AIC_SEND_VALUES *values)
{
    AIC_DATA *d=p->Data;
    KIRQL irql;
    KeAcquireSpinLock(&d->Lock,&irql);
    const ULONGLONG now=Microseconds();
    *values=p->Sends;
    values->Us=(ULONG)(now-p->SendsAt);
    values->AckSeen=p->Acks.seen;
    values->AckDropped=p->Acks.dropped;
    values->AckTaken=p->Acks.taken;
    p->Sends={};
    p->Acks.seen=p->Acks.dropped=p->Acks.taken=0;
    p->SendsAt=now;
    KeReleaseSpinLock(&d->Lock,irql);
}
ULONG AicDataReceiveRate(AIC_PATH *p,aic_station_info *how)
{
    AIC_DATA *d=p->Data;
    UCHAR vector[AIC_RECEIVE_VECTOR];
    KIRQL irql;
    KeAcquireSpinLock(&d->Lock,&irql);
    const BOOLEAN known=p->Linked && p->Vectored;
    if(known)RtlCopyMemory(vector,p->Vector,sizeof(vector));
    KeReleaseSpinLock(&d->Lock,irql);
    return known?aic_get_receive_rate(vector,how)*100:0;
}

/* ---- a group we own ---- */

VOID AicDataGroupUp(AIC_PATH *p,const UCHAR *local)
{
    AIC_DATA *d=p->Data;
    KIRQL irql;
    KeAcquireSpinLock(&d->Lock,&irql);
    if(d->Memory) {
        RtlZeroMemory(&d->Memory->Group,sizeof(d->Memory->Group));
        RtlCopyMemory(p->Local,local,6);
        p->Group=&d->Memory->Group;
        p->Linked=TRUE;
    }
    p->Paused=p->Expecting=p->Vectored=FALSE;
    p->KeptTold=p->EntryTold=0;
    d->Strays=0;
    p->EarlyCount=p->ReadyCount=p->ManagementCount=0;
    aic_meter_reset(&p->Meter);
    aic_ack_reset(&p->Acks);
    p->Sends={};
    p->SendsAt=Microseconds();
    KeReleaseSpinLock(&d->Lock,irql);
}
VOID AicDataAddClient(AIC_PATH *p,UCHAR vif,UCHAR station,const UCHAR *mac,BOOLEAN qos,UCHAR automatic,BOOLEAN dozing)
{
    AIC_DATA *d=p->Data;
    AIC_CLIENT *c=nullptr;
    BOOLEAN on=FALSE;
    KIRQL irql;
    KeAcquireSpinLock(&d->Lock,&irql);
    if(p->Group) {
        c=ClientAt(p,station);
        on=c && c->Waiting;
        if(c)Drop(p,c);
        c=mac?nullptr:p->Group->Clients;
        for(ULONG i=1;mac && !c && i<AIC_CLIENTS;++i)
            if(!p->Group->Clients[i].Used)c=&p->Group->Clients[i];
    }
    if(c && mac && !aic_rx_peer_add(&d->Receive,station,vif,1,p->Local,mac))c=nullptr;
    if(c) {
        c->Used=TRUE;
        c->Dozing=dozing;
        c->Automatic=automatic;
        c->HeardAt=Microseconds();
        if(mac)RtlCopyMemory(c->Mac,mac,6);
        c->Route.access_point=1;
        c->Route.vif=vif;
        c->Route.station=station;
        c->Route.station_limit=d->StationLimit;
        c->Route.qos=qos;
    }
    KeReleaseSpinLock(&d->Lock,irql);
    if(on)d->Kick(p->Owner,TRUE);
}
VOID AicDataRemoveClient(AIC_PATH *p,UCHAR station)
{
    AIC_DATA *d=p->Data;
    KIRQL irql;
    KeAcquireSpinLock(&d->Lock,&irql);
    AIC_CLIENT *c=p->Group?ClientAt(p,station):nullptr;
    const BOOLEAN on=c && c->Waiting;
    if(c) {
        ForgetQuestions(p,station);
        Drop(p,c);
    }
    KeReleaseSpinLock(&d->Lock,irql);
    if(on)d->Kick(p->Owner,TRUE);
}
VOID AicDataClientKey(AIC_PATH *p,UCHAR station)
{
    AIC_DATA *d=p->Data;
    KIRQL irql;
    KeAcquireSpinLock(&d->Lock,&irql);
    if(p->Group && ClientAt(p,station)) {
        aic_rx_set_key(&d->Receive,station,1,0,AIC_CIPHER_CCMP128,0,Now());
        // As for a station: only frames with this key come through from now on.
        aic_rx_set_port(&d->Receive,station,1);
    }
    KeReleaseSpinLock(&d->Lock,irql);
}
VOID AicDataClientPort(AIC_PATH *p,UCHAR station,BOOLEAN open)
{
    AIC_DATA *d=p->Data;
    KIRQL irql;
    KeAcquireSpinLock(&d->Lock,&irql);
    AIC_CLIENT *c=p->Group?ClientAt(p,station):nullptr;
    if(c) {
        c->Route.port_open=open;
        if(c!=p->Group->Clients)aic_rx_set_port(&d->Receive,station,open);
    }
    KeReleaseSpinLock(&d->Lock,irql);
}
VOID AicDataDoze(AIC_PATH *p,UCHAR station,BOOLEAN dozing)
{
    AIC_DATA *d=p->Data;
    BOOLEAN on=FALSE;
    KIRQL irql;
    KeAcquireSpinLock(&d->Lock,&irql);
    AIC_CLIENT *c=p->Group?ClientAt(p,station):nullptr;
    if(c) {
        c->Dozing=dozing;
        // A queue for all does not wait for one that dozes.
        on=dozing && c->Waiting;
        if(on)c->Waiting=0;
        c->Release[0]=c->Release[1]=0;
        // core/aic_ap begins to count again.
        for(AIC_HELD *h=c->First;h;h=h->Next)h->Counted=FALSE;
    }
    KeReleaseSpinLock(&d->Lock,irql);
    if(on)d->Kick(p->Owner,TRUE);
}
VOID AicDataRelease(AIC_PATH *p,UCHAR station,BOOLEAN automatic,ULONG count)
{
    AIC_DATA *d=p->Data;
    KIRQL irql;
    KeAcquireSpinLock(&d->Lock,&irql);
    AIC_CLIENT *c=p->Group?ClientAt(p,station):nullptr;
    if(c)c->Release[automatic?1:0]=count;
    KeReleaseSpinLock(&d->Lock,irql);
}
BOOLEAN AicDataCountHeld(AIC_PATH *p,UCHAR *station,UCHAR *priority)
{
    AIC_DATA *d=p->Data;
    BOOLEAN found=FALSE;
    KIRQL irql;
    KeAcquireSpinLock(&d->Lock,&irql);
    for(ULONG i=0;p->Group && p->Group->Held && !found && i<AIC_CLIENTS;++i) {
        AIC_CLIENT &c=p->Group->Clients[i];
        for(AIC_HELD *h=c.Dozing?c.First:nullptr;h && !found;h=h->Next) {
            if(h->Counted)continue;
            h->Counted=found=TRUE;
            *station=c.Route.station;
            *priority=h->Priority;
        }
    }
    KeReleaseSpinLock(&d->Lock,irql);
    return found;
}
static ULONG Automatic(const AIC_CLIENT *c,UCHAR priority)
{
    // Bits of the QoS info field, in the order of the firmware's queues:
    // background, best effort, video, voice.
    static const UCHAR bits[]={4,8,2,1};
    return c->Automatic&bits[aic_tx_queue(priority)&3]?1:0;
}
// The first frame that may leave, and the one in front of it.
static AIC_HELD *Due(const AIC_CLIENT *c,AIC_HELD **before)
{
    *before=nullptr;
    for(AIC_HELD *h=c->First;h;*before=h,h=h->Next)
        if(!c->Dozing || (h->Counted && c->Release[Automatic(c,h->Priority)]))return h;
    return nullptr;
}
VOID AicDataServe(AIC_PATH *p,USHORT (*take)(PVOID owner,UCHAR station,UCHAR priority))
{
    AIC_DATA *d=p->Data;
    for(;;) {
        AIC_HELD *h=nullptr,*before=nullptr;
        aic_tx_route route={};
        BOOLEAN dozing=FALSE,blocked=FALSE,on=FALSE;
        KIRQL irql;
        KeAcquireSpinLock(&d->Lock,&irql);
        for(ULONG i=0;p->Group && p->Group->Held && !h && !blocked && i<AIC_CLIENTS;++i) {
            AIC_CLIENT *c=&p->Group->Clients[i];
            h=Due(c,&before);
            if(!h)continue;
            if(!Room(p)) {
                h=nullptr;
                blocked=TRUE;
                continue;
            }
            (before?before->Next:c->First)=h->Next;
            if(c->Last==h)c->Last=before;
            --c->Count;
            --p->Group->Held;
            on=c->Waiting && c->Count<c->Waiting;
            if(on)c->Waiting=0;
            dozing=c->Dozing;
            if(dozing)--c->Release[Automatic(c,h->Priority)];
            route=c->Route;
            route.group_delay=dozing && !i;
        }
        if(p->Group)p->Group->Blocked=blocked;
        KeReleaseSpinLock(&d->Lock,irql);
        if(!h)return;
        if(dozing)route.flags=take(p->Owner,route.station,h->Priority);
        const AIC_PIECE piece={h->Bytes,h->Length};
        Send(p,&piece,1,h->Priority,&route,FALSE,nullptr,h->Question);
        if(on)d->Kick(p->Owner,TRUE);
        ExFreePool(h);
    }
}
BOOLEAN AicDataTakeGroupFrame(AIC_PATH *p,AIC_DEVICE_FRAME *frame)
{
    AIC_DATA *d=p->Data;
    KIRQL irql;
    KeAcquireSpinLock(&d->Lock,&irql);
    const BOOLEAN found=p->Group && TakeStored(&p->Group->Frames,frame);
    KeReleaseSpinLock(&d->Lock,irql);
    return found;
}
BOOLEAN AicDataTakeStray(AIC_PATH *p,UCHAR *mac)
{
    AIC_DATA *d=p->Data;
    KIRQL irql;
    KeAcquireSpinLock(&d->Lock,&irql);
    const BOOLEAN found=p->Group && p->Group->Straying;
    if(found) {
        RtlCopyMemory(mac,p->Group->Stray,6);
        p->Group->Straying=FALSE;
    }
    KeReleaseSpinLock(&d->Lock,irql);
    return found;
}

/* ---- life cycle ---- */

VOID AicDataInit(AIC_DATA *d,PRKEVENT wake,VOID (*kick)(PVOID,BOOLEAN))
{
    RtlZeroMemory(d,sizeof(*d));
    d->Wake=wake;
    d->Kick=kick;
    KeInitializeSpinLock(&d->Lock);
    KeInitializeEvent(&d->Magic,NotificationEvent,FALSE);
    KeInitializeTimer(&d->Timer);
    KeInitializeDpc(&d->TimerDpc,Expired,d);
    aic_confirm_init(&d->Confirms);
    d->Shielded=AIC_TX_SHIELD_FIRST;
}
VOID AicDataAddPath(AIC_DATA *d,AIC_PATH *p,PVOID owner)
{
    RtlZeroMemory(p,sizeof(*p));
    p->Data=d;
    p->Owner=owner;
    d->Paths[d->PathCount++]=p;
}
static VOID FreeRings(AIC_DATA *d)
{
    for(ULONG i=0;i<d->PathCount;++i) {
        if(d->Paths[i]->Ready)ExFreePool(d->Paths[i]->Ready);
        d->Paths[i]->Ready=nullptr;
    }
}
NTSTATUS AicDataOpen(AIC_DATA *d,const AIC_BUS_LINK *link,UCHAR stations)
{
    aic_rx_config config={};
    auto m=(AIC_DATA_MEMORY *)ExAllocatePool2(POOL_FLAG_NON_PAGED,sizeof(AIC_DATA_MEMORY),'dciA');
    if(!m)return STATUS_INSUFFICIENT_RESOURCES;
    for(ULONG i=0;i<d->PathCount;++i) {
        AIC_PATH *p=d->Paths[i];
        p->Ready=(AIC_READY *)ExAllocatePool2(POOL_FLAG_NON_PAGED,sizeof(AIC_READY)*AIC_READY_FRAMES,'dciA');
        if(!p->Ready) {
            FreeRings(d);
            ExFreePool(m);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        p->ReadyHead=p->ReadyCount=0;
        RtlZeroMemory(&p->Count,sizeof(p->Count));
    }
    config.peers=m->Peers;
    config.peer_count=ARRAYSIZE(m->Peers);
    config.slots=m->Slots;
    config.slot_count=AIC_REORDER_SLOTS;
    config.buffers=m->Reorder[0];
    config.slot_size=AIC_REORDER_SIZE;
    config.msdu=Deliver;
    config.mgmt=Manage;
    config.context=d;
    if(!aic_rx_init(&d->Receive,&config)) {
        FreeRings(d);
        ExFreePool(m);
        return STATUS_INTERNAL_ERROR;
    }
    aic_flow_init(&d->Flow,min(link->DataSends,(ULONG)AIC_DATA_SENDS),AIC_SEND_RESERVE,AIC_SEND_LOW,AIC_SEND_HIGH,0);
    d->Memory=m;
    d->Link=link;
    d->Layout=aic_tx_layout_get(link->Layout);
    d->StationLimit=stations;
    return STATUS_SUCCESS;
}
VOID AicDataSetStations(AIC_DATA *d,UCHAR stations)
{
    KIRQL irql;
    KeAcquireSpinLock(&d->Lock,&irql);
    d->StationLimit=stations;
    KeReleaseSpinLock(&d->Lock,irql);
}
VOID AicDataClose(AIC_DATA *d)
{
    KIRQL irql;
    if(!d->Memory)return;
    AicDataLinksDown(d);
    KeCancelTimer(&d->Timer);
    for(ULONG i=0;i<d->PathCount;++i) {
        AIC_PATH *p=d->Paths[i];
        // Waits for one that is running; without a link it is not set again.
        if(p->AckTimer)ExDeleteTimer(p->AckTimer,TRUE,TRUE,nullptr);
        p->AckTimer=nullptr;
        p->AckArmed=FALSE;
    }
    KeFlushQueuedDpcs();
    KeAcquireSpinLock(&d->Lock,&irql);
    auto m=d->Memory;
    d->Memory=nullptr;
    d->Link=nullptr;
    d->TimerArmed=FALSE;
    for(ULONG i=0;i<d->PathCount;++i)d->Paths[i]->ReadyCount=0;
    d->Device.On=FALSE;
    KeReleaseSpinLock(&d->Lock,irql);
    FreeRings(d);
    ExFreePool(m);
}

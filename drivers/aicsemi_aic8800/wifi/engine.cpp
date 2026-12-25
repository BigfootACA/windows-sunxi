/* SPDX-License-Identifier: GPL-2.0-or-later */
// The engine thread: firmware messages, timers, orders and WDI requests.
#include "wifi.h"

enum {
    AIC_START_MS = 25000, // all steps together; each has its own limit of 4 s
    AIC_STOP_MS = 5000,
    AIC_SLOW_MS = 1000 // a reply that takes longer is worth a look at the bus
};

ULONGLONG AicMilliseconds()
{
    return KeQueryInterruptTime()/10000;
}
static PCSTR PhaseName(AIC_PHASE phase)
{
    static const PCSTR names[]={"down","starting","up","stopping","dead","suspended"};
    return names[phase];
}
static VOID SetPhase(AIC_WIFI *w,AIC_PHASE phase)
{
    if(w->Phase==phase)return;
    AicTraceState(PhaseName(w->Phase),PhaseName(phase));
    if(phase==AicUp && w->Phase!=AicSuspended)w->Cycle.UpSince=AicMilliseconds();
    w->Phase=phase;
}

/* ---- the bus ---- */

// Without a reply, either the controller has stopped moving transfers, or it
// works and the firmware has nothing to say.
VOID AicLookAtBus(AIC_WIFI *w,PCSTR when)
{
    AIC_PIPE_HEALTH message,data;
    if(!w->Session.Link.Stream)return;
    AicSessionHealth(&w->Session,TRUE,&message);
    AicSessionHealth(&w->Session,FALSE,&data);
    const ULONG age=w->CommandReply?(ULONG)(AicMilliseconds()-w->CommandAt):0;
    PCSTR verdict="running";
    if(!message.Receives || !data.Receives)verdict="no receive posted";
    else if(message.SendAge>=AIC_SLOW_MS || data.SendAge>=AIC_SLOW_MS)verdict="transfer stuck";
    else if(age>=AIC_SLOW_MS)verdict="firmware silent";
    AicTraceBus(when,verdict,w->CommandReply?w->Command:(USHORT)0xffff,age,&message,&data);
}

/* ---- callbacks of the station ---- */

// Of the station's callbacks; the bus belongs to the device.
static AIC_PORT *Owner(void *owner) { return (AIC_PORT *)owner; }

static int BusSend(void *owner,uint16_t id,uint16_t confirm,const uint8_t *payload,size_t length)
{
    auto w=(AIC_WIFI *)owner;
    const NTSTATUS status=AicSessionSend(&w->Session,id,payload,(USHORT)length);
    AicTraceMessage("out",id,(ULONG)length,status,nullptr,0);
    if(confirm) {
        w->Command=id;
        w->CommandReply=confirm;
        w->CommandAt=AicMilliseconds();
        w->CommandSlow=FALSE;
    }
    return NT_SUCCESS(status);
}
static int StationSend(void *owner,uint16_t id,uint16_t confirm,const uint8_t *payload,size_t length)
{
    return aic_share_send(&Owner(owner)->Wifi->Share,Owner(owner)->Number,id,confirm,payload,length);
}
static uint32_t StationNow(void *owner)
{
    UNREFERENCED_PARAMETER(owner);
    return (uint32_t)AicMilliseconds();
}
static void StationTimer(void *owner,uint32_t delay)
{
    auto port=Owner(owner);
    port->TimerArmed=delay!=0;
    port->TimerAt=AicMilliseconds()+delay;
}
static void Started(void *owner,const aic_sta_identity *identity)
{
    Owner(owner)->Identity=*identity;
    Owner(owner)->StationStarted=TRUE;
}
static void Stopped(void *owner) { Owner(owner)->StationStopped=TRUE; }
static void Failed(void *owner,int reason,uint32_t detail)
{
    AicTraceFailure(Owner(owner)->Number==AicClientGroup?"group client":"station",reason,detail);
    if(Owner(owner)->Number==AicClientGroup && reason==AIC_STA_FAIL_START) {
        // The firmware has no room for the interface; everything else goes on.
        Owner(owner)->Wifi->Direct.ClientRefused=TRUE;
        return;
    }
    AicLookAtBus(Owner(owner)->Wifi,"failure");
    static const PCSTR causes[]={"","start refused","command not sent","no reply","firmware panic","bus"};
    AicLost(Owner(owner)->Wifi,reason>0 && reason<(int)ARRAYSIZE(causes)?causes[reason]:"station");
    Owner(owner)->StationFailed=TRUE;
}
static void ScanEntry(void *owner,const aic_scan_result *entry) { AicScanEntry(Owner(owner)->Wifi,entry); }
static void ScanDone(void *owner,int status)
{
    Owner(owner)->Wifi->Scan.Result=status;
    Owner(owner)->Wifi->Scan.Done=TRUE;
}
static void ConnectDone(void *owner,const aic_sta_connect_report *report) { AicConnectDone(Owner(owner),report); }
static void Disconnected(void *owner,uint16_t reason,int local) { AicDisconnected(Owner(owner),reason,local!=0); }
static void ExternalAuth(void *owner,const aic_external_auth *asked) { AicSaeAsked(Owner(owner),asked); }
static void KeyDone(void *owner,uint8_t index,int pairwise,int ok)
{
    AicKeyDone(Owner(owner),index,pairwise!=0,ok!=0);
}
static void PortDone(void *owner,int open,int ok) { AicPortDone(Owner(owner),open!=0,ok!=0); }
static void StationInfo(void *owner,const aic_station_info *info) { AicStationInfo(Owner(owner),info); }
static void LinkEvent(void *owner,const aic_link_event *event) { AicLinkEvent(Owner(owner),event); }
static void StationLog(void *owner,int level,const char *text,uint32_t a,uint32_t b)
{
    UNREFERENCED_PARAMETER(owner);
    AicTraceStation(level,text,a,b);
}
const aic_sta_ops *AicStationOperations()
{
    static aic_sta_ops ops;
    ops.send=StationSend;
    ops.now=StationNow;
    ops.set_timer=StationTimer;
    ops.started=Started;
    ops.stopped=Stopped;
    ops.failed=Failed;
    ops.scan_entry=ScanEntry;
    ops.scan_done=ScanDone;
    ops.connect_done=ConnectDone;
    ops.disconnected=Disconnected;
    ops.external_auth=ExternalAuth;
    ops.key_done=KeyDone;
    ops.port_done=PortDone;
    ops.station_info=StationInfo;
    ops.link_event=LinkEvent;
    ops.log=StationLog;
    return &ops;
}

/* ---- orders ---- */

static VOID FinishOrder(AIC_WIFI *w,NTSTATUS status)
{
    static const PCSTR names[]={"","start","stop","quit","arm","suspend"};
    if(w->Active==AicOrderNone)return;
    AicTraceStep(names[w->Active],status,0);
    // Quit is acknowledged by the end of the thread.
    const BOOLEAN quit=w->Active==AicOrderQuit;
    w->Active=AicOrderNone;
    w->OrderStatus=status;
    if(!quit)KeSetEvent(&w->OrderDone,IO_NO_INCREMENT,FALSE);
}
static VOID StopBus(AIC_WIFI *w)
{
    ULONGLONG received=0;
    AicSessionStop(&w->Session);
    for(auto &port:w->Port) {
        if(!port.Station)continue;
        AIC_DATA_COUNTERS count;
        ULONG reasons[AIC_RX_REASONS];
        port.TimerArmed=FALSE;
        AicDataLinkDown(&port.Path);
        AicDataRead(&port.Path,&count,reasons);
        AicTraceTraffic(&count,reasons);
        received+=count.Received;
    }
    w->CommandReply=0;
    w->Direct.TimerArmed=FALSE;
    AicTraceCounters(w->Messages,(ULONG)received,(ULONG)w->Session.Malformed,
        (ULONG)w->Session.Dropped,w->Port->Station->ignored);
}
// As in the vendor's driver: the old ones have room for fewer stations.
static UCHAR StationLimit(const AIC_WIFI *w)
{
    const UCHAR chip=w->Chip.Id->chip;
    const BOOLEAN old=chip==AIC_CHIP_8800 || (chip==AIC_CHIP_DCDW && w->Chip.Revision<3);
    return old?(UCHAR)AIC_REMOTE_STA_OLD:(UCHAR)AIC_REMOTE_STA;
}
static VOID TraceChip(const AIC_WIFI *w)
{
    AicTraceChip(aic_chip_get(w->Chip.Id->chip)->name,w->Chip.Id,!w->Sdio && w->Bus.SuperSpeed,&w->Chip,
        w->Session.Link.DataSplit,StationLimit(w));
}
// NOT FINISHED: reading a file and its hash belongs to firmware.c, which has no
// function for it yet. Until then no SDIO card gets further than this.
static int SdioImage(void *context,const aic_firmware *firmware,const uint8_t **bytes,uint32_t *size,
    uint8_t sha256[AIC_SHA256_SIZE])
{
    UNREFERENCED_PARAMETER(context);
    UNREFERENCED_PARAMETER(firmware);
    UNREFERENCED_PARAMETER(sha256);
    *bytes=nullptr;
    *size=0;
    return STATUS_NOT_IMPLEMENTED;
}
// On SDIO the firmware is loaded before every start, and only then the chip tells
// its revision. The boot ROM has to be running: after a stop, or a load that
// failed half-way, the chip must lose its power or be reset first.
// NOT FINISHED: nothing in this driver does that, so a second start in the same
// power cycle (after sleep, for example) only works if the platform has cut the
// power in between. Never tried on hardware.
static NTSTATUS LoadCard(AIC_WIFI *w)
{
    auto loader=(aic_loader *)ExAllocatePool2(POOL_FLAG_NON_PAGED,sizeof(aic_loader),'lciA');
    auto config=(aic_sta_config *)ExAllocatePool2(POOL_FLAG_NON_PAGED,sizeof(aic_sta_config),'lciA');
    NTSTATUS status=STATUS_INSUFFICIENT_RESOURCES;
    if(loader && config) {
        status=AicSdioLoad(w->Sdio,SdioImage,w,loader);
        AicTraceStep("SDIO firmware",status,loader->chip_id);
    }
    if(NT_SUCCESS(status)) {
        AIC_PORT *port=w->Port;
        w->Chip.Revision=loader->chip_id;
        w->Chip.HVariant=loader->h_variant!=0;
        AicDataSetStations(&w->Data,StationLimit(w));
        *config=port->Station->config;
        config->h_variant=w->Chip.HVariant;
        if(aic_sta_init(port->Station,AicStationOperations(),port,config,w->Channels,w->ChannelCount)!=AIC_STA_OK)
            status=STATUS_INTERNAL_ERROR;
        TraceChip(w);
    }
    if(config)ExFreePool(config);
    if(loader)ExFreePool(loader);
    return status;
}
static NTSTATUS StartStation(AIC_WIFI *w)
{
    aic_share_init(&w->Share,BusSend,w);
    NTSTATUS status=w->Sdio?LoadCard(w):STATUS_SUCCESS;
    if(NT_SUCCESS(status))status=AicSessionStart(&w->Session);
    if(!NT_SUCCESS(status)) {
        // Turns a card off that has been loaded for nothing.
        if(w->Sdio)AicSessionStop(&w->Session);
        return status;
    }
    SetPhase(w,AicStarting);
    w->Port->StationStarted=w->Port->StationStopped=w->Port->StationFailed=FALSE;
    w->OrderDeadline=AicMilliseconds()+AIC_START_MS;
    if(aic_sta_start(w->Port->Station)!=AIC_STA_OK)w->Port->StationFailed=TRUE;
    return STATUS_SUCCESS;
}
// The station's reset of the MAC ends the others as well, so it is the last.
static VOID StopNext(AIC_WIFI *w)
{
    if(w->StopSent || w->Port->StationFailed || !AicDirectStopped(w))return;
    w->StopSent=TRUE;
    if(aic_sta_stop(w->Port->Station)!=AIC_STA_OK)w->Port->StationFailed=TRUE;
}
// Also good for a station that is starting.
static VOID StopStation(AIC_WIFI *w)
{
    SetPhase(w,AicStopping);
    w->Port->StationStarted=w->Port->StationStopped=w->StopSent=FALSE;
    w->OrderDeadline=AicMilliseconds()+AIC_STOP_MS;
    StopNext(w);
    // An attempt that has not begun yet ends here.
    if(w->Port->Connect.RetryAt)AicEndLink(w->Port,0);
}
VOID AicRestartStation(AIC_WIFI *w)
{
    w->Restarting=TRUE;
    StopStation(w);
}
static VOID TakeOrder(AIC_WIFI *w)
{
    const auto order=(AIC_ORDER)InterlockedExchange(&w->Order,AicOrderNone);
    if(order==AicOrderNone)return;
    w->Active=order;
    if(order==AicOrderQuit)w->Quitting=TRUE;
    if(order==AicOrderArm || order==AicOrderSuspend) {
        AicStandbyOrder(w);
        return;
    }
    if(w->Phase==AicSuspended) {
        w->OrderDeadline=AicMilliseconds()+AIC_STOP_MS;
        if(order==AicOrderStart) {
            if(!AicStandbyResume(w))return;
            SetPhase(w,AicUp);
            FinishOrder(w,STATUS_SUCCESS);
        } else {
            // Without transfers there is no farewell.
            aic_sta_on_bus_error(w->Port->Station);
            w->Port->StationFailed=TRUE;
        }
        return;
    }
    if(order==AicOrderStart) {
        if(w->Restarting)return; // ends with it
        if(w->Phase==AicUp) {
            FinishOrder(w,STATUS_SUCCESS);
            return;
        }
        // Only new firmware helps after a failure.
        const NTSTATUS status=w->Phase==AicDown?StartStation(w):STATUS_DEVICE_HARDWARE_ERROR;
        if(w->Phase==AicDead)w->Cycle.StartFailed=TRUE;
        if(!NT_SUCCESS(status))FinishOrder(w,status);
        return;
    }
    AicRecoveryEnd(w,"interrupted");
    AicCycleOff(w);
    const BOOLEAN stopping=w->Restarting && w->Phase==AicStopping;
    if(w->Phase==AicUp || (w->Restarting && !stopping))StopStation(w);
    else if(!stopping)FinishOrder(w,STATUS_SUCCESS);
    w->Restarting=FALSE;
}

// Whether OrderDeadline counts. Arm and Suspend have limits of their own.
static BOOLEAN Limited(const AIC_WIFI *w)
{
    return w->Restarting || (w->Active!=AicOrderNone && w->Active!=AicOrderArm && w->Active!=AicOrderSuspend);
}
// Acts on what the station has reported since the last call.
static VOID Settle(AIC_WIFI *w)
{
    const BOOLEAN late=Limited(w) && AicMilliseconds()>=w->OrderDeadline;
    if(late) {
        AicTraceFailure("order timeout",w->Active,w->Port->Station->state);
        AicLost(w,"order timeout");
        w->Port->StationFailed=TRUE;
    }
    // None of the others fails alone: it is the firmware that is gone.
    if(w->Direct.Failed || w->Port[1].StationFailed) {
        AicLost(w,"another client of the firmware");
        aic_sta_on_bus_error(w->Port->Station);
        w->Port->StationFailed=TRUE;
    }
    const BOOLEAN failed=w->Port->StationFailed;
    if(failed) {
        AicDirectLost(w);
        AicStandbyLost(w);
    }
    if(w->Standby.Done) {
        w->Standby.Done=FALSE;
        if(w->Active==AicOrderSuspend && NT_SUCCESS(w->Standby.Status))SetPhase(w,AicSuspended);
        FinishOrder(w,w->Standby.Status);
    }
    if(w->Port->StationFailed && AicScanActive(w) && !w->Scan.Done) {
        w->Scan.Result=AIC_STA_SCAN_ABORTED;
        w->Scan.Done=TRUE;
    }
    if(w->Scan.Done)AicFinishScan(w);
    AicSettleOwner(w);
    for(auto &port:w->Port) {
        if(!port.Station)continue;
        AicSettleSae(&port);
        AicSettleLink(&port,failed);
        AicSettleKeys(&port,failed);
    }
    AicSettleDirect(w,failed);
    if(!failed && w->Phase==AicStopping)StopNext(w);
    // One of these steps may be what finds the bus gone.
    if(!failed && (w->Port->StationFailed || w->Port[1].StationFailed || w->Direct.Failed)) {
        Settle(w);
        return;
    }
    if(w->Port->StationFailed) {
        w->Port->StationFailed=w->Port[1].StationFailed=FALSE;
        AicRecoveryEnd(w,w->Restarting?"restart failed":"interrupted");
        w->Restarting=FALSE;
        SetPhase(w,AicDead);
        StopBus(w);
        w->Cycle.StartFailed=w->Active==AicOrderStart;
        if(w->Active==AicOrderStart)FinishOrder(w,STATUS_DEVICE_HARDWARE_ERROR);
        else if(w->Active!=AicOrderNone)FinishOrder(w,STATUS_SUCCESS);
        else AicFirmwareLost(w);
    } else if(w->Port->StationStarted) {
        if(AicDirectReady(w)) {
            w->Port->StationStarted=w->Restarting=FALSE;
            SetPhase(w,AicUp);
            AicDirectBegin(w);
            AicStandbyBegin(w);
            FinishOrder(w,STATUS_SUCCESS);
        } else if(w->Direct.Failed) {
            Settle(w);
            return;
        }
        // Otherwise its answer brings us here again.
    } else if(w->Port->StationStopped) {
        w->Port->StationStopped=FALSE;
        SetPhase(w,AicDown);
        StopBus(w);
        if(!w->Restarting) {
            FinishOrder(w,STATUS_SUCCESS);
        } else if(!NT_SUCCESS(StartStation(w))) {
            w->Port->StationFailed=TRUE;
            Settle(w);
            return;
        }
    }
    if(w->Quiet.Id && AicQuiet(w))AicFinishQuiet(w);
}

/* ---- the thread ---- */

// Whether the message may be for this one. who: the client that waits for it.
static BOOLEAN Concerns(const AIC_WIFI *w,unsigned client,unsigned who,USHORT id)
{
    if(who!=AIC_SHARE_NOBODY)return who==client;
    // Too late for a request of its own that has not even left yet.
    return !w->Share.held[client].used || w->Share.held[client].confirm!=id;
}
static VOID Message(AIC_WIFI *w,const AIC_MESSAGE *m)
{
    // The start-up replies are the first thing to look at when a start fails.
    // The address is nobody's business.
    const BOOLEAN head=(w->Phase==AicStarting && m->Id!=AIC_MM_GET_MAC_ADDR_CFM) || m->Id==AIC_MM_SET_VENDOR_HWCONFIG_CFM;
    ++w->Messages;
    if(m->Id==w->CommandReply) {
        if(AicDropReply(w,m->Id))return;
        w->CommandReply=0;
    }
    if(m->Id==AIC_MM_CHANNEL_SWITCH_IND || m->Id==AIC_MM_CHANNEL_PRE_SWITCH_IND)
        AicDataRadioMoved(&w->Data,m->Id==AIC_MM_CHANNEL_PRE_SWITCH_IND);
    AicTraceMessage("in",m->Id,m->Length,STATUS_SUCCESS,m->Payload,head?min(m->Length,16u):0u);
    // Whoever waits for it, the next request of the others leaves now.
    const unsigned who=aic_share_receive(&w->Share,m->Id);
    if(who==AicClientStandby)AicStandbyReply(w,m);
    // Only the station scans, and only the device visits channels.
    const BOOLEAN stay=m->Id==AIC_MM_REMAIN_ON_CHANNEL_EXP_IND;
    const BOOLEAN scan=m->Id>=AIC_SCANU_START_REQ && m->Id<=AIC_SCANU_CANCEL_CFM;
    // These are about the owner of a group, and no news for a station.
    const BOOLEAN absence=m->Id==AIC_MM_P2P_NOA_UPD_IND || m->Id==AIC_MM_P2P_VIF_PS_CHANGE_IND;
    aic_noa_update update;
    if(m->Id==AIC_MM_P2P_NOA_UPD_IND && aic_get_noa_update(m->Payload,m->Length,&update))AicTraceAbsence(&update);
    aic_ps_change power;
    if(m->Id==AIC_MM_PS_CHANGE_IND && aic_get_ps_change(m->Payload,m->Length,&power)) {
        AicTraceDirect("power state, station",STATUS_SUCCESS,power.station,power.asleep);
    }
    const UCHAR *state=m->Payload;
    if(m->Id==AIC_MM_P2P_VIF_PS_CHANGE_IND && m->Length>=2)
        AicTraceDirect("power state, interface",STATUS_SUCCESS,state[0],state[1]);
    aic_tx_credits credits;
    if(m->Id==AIC_ME_TX_CREDITS_UPDATE_IND && !AicOwnerStopped(w) && aic_get_tx_credits(m->Payload,m->Length,&credits))
        AicTraceDirect("transmit credits, station and priority",STATUS_SUCCESS,credits.station*256u+credits.tid,
            (UCHAR)credits.credits);
    if(!stay && !absence && Concerns(w,AicClientStation,who,m->Id))aic_sta_on_event(w->Port->Station,m->Id,m->Payload,m->Length);
    if(w->Port[1].Station && !scan && !stay && !absence && Concerns(w,AicClientGroup,who,m->Id))
        aic_sta_on_event(w->Port[1].Station,m->Id,m->Payload,m->Length);
    if(w->Direct.Machine && !scan && Concerns(w,AicClientDirect,who,m->Id))
        aic_p2p_on_event(w->Direct.Machine,m->Id,m->Payload,m->Length);
    if(!AicOwnerStopped(w) && !scan && !stay && Concerns(w,AicClientOwner,who,m->Id))
        aic_ap_on_event(w->Owner.Machine,m->Id,m->Payload,m->Length);
    if(w->Share.lost)aic_sta_on_bus_error(w->Port->Station);
}
static WIFIREQUEST NextRequest(AIC_WIFI *w)
{
    WIFIREQUEST request=nullptr;
    KIRQL irql;
    KeAcquireSpinLock(&w->Lock,&irql);
    if(w->RequestCount) {
        request=w->Requests[w->RequestHead];
        w->RequestHead=(w->RequestHead+1)%AIC_WDI_REQUESTS;
        --w->RequestCount;
    }
    KeReleaseSpinLock(&w->Lock,irql);
    return request;
}
static VOID Refuse(WIFIREQUEST request,NTSTATUS status)
{
    UINT input=0,output=0;
    auto header=(const WDI_MESSAGE_HEADER *)WifiRequestGetInOutBuffer(request,&input,&output);
    if(input<sizeof(*header))header=nullptr;
    AicTraceCommand("end",WifiRequestGetMessageId(request),header?header->PortId:0,
        header?header->TransactionId:0,status,0);
    WifiRequestComplete(request,status,header?sizeof(*header):0);
}
// How long nothing is due; nullptr: until something is reported.
static PLARGE_INTEGER Patience(const AIC_WIFI *w,PLARGE_INTEGER timeout)
{
    ULONGLONG at=~0ull;
    if(w->Phase==AicSuspended && w->Active==AicOrderNone)return nullptr;
    if(Limited(w))at=min(at,w->OrderDeadline);
    for(const auto &port:w->Port) {
        if(port.TimerArmed)at=min(at,port.TimerAt);
        if(port.WatchAt)at=min(at,port.WatchAt);
        if(port.ResumeAt)at=min(at,port.ResumeAt);
        if(port.Connect.RetryAt)at=min(at,port.Connect.RetryAt);
        if(port.Sae.At)at=min(at,port.Sae.At);
        if(port.Link.Query.Deadline)at=min(at,min(port.Link.Query.At,port.Link.Query.Deadline));
    }
    if(w->Direct.TimerArmed)at=min(at,w->Direct.TimerAt);
    if(w->Owner.TimerArmed)at=min(at,w->Owner.TimerAt);
    if(w->Owner.ProbesAt)at=min(at,w->Owner.ProbesAt);
    if(w->Owner.FiguresAt)at=min(at,w->Owner.FiguresAt);
    if(w->Owner.CheckAt)at=min(at,w->Owner.CheckAt);
    if(w->Owner.ClearedAt)at=min(at,w->Owner.ClearedAt);
    if(w->Owner.Waiting)at=min(at,w->Owner.AloneUntil);
    if(const ULONGLONG due=AicRecoveryDue(w))at=min(at,due);
    if(const ULONGLONG due=AicCycleDue(w))at=min(at,due);
    if(const ULONGLONG due=AicStandbyDue(w))at=min(at,due);
    if(w->CommandReply && !w->CommandSlow)at=min(at,w->CommandAt+AIC_SLOW_MS);
    if(at==~0ull)return nullptr;
    const ULONGLONG now=AicMilliseconds();
    timeout->QuadPart=at>now?-(LONGLONG)((at-now)*10000):0;
    return timeout;
}
static KSTART_ROUTINE Engine;
static VOID Engine(PVOID context)
{
    auto w=(AIC_WIFI *)context;
    // After Quit, stay until the station has stopped.
    while(!w->Quitting || w->Active!=AicOrderNone) {
        LARGE_INTEGER timeout;
        NTSTATUS status;
        KeWaitForSingleObject(&w->Wake,Executive,KernelMode,FALSE,Patience(w,&timeout));
        TakeOrder(w);
        Settle(w);
        if(w->Phase==AicSuspended) {
            AicStandbyHold(w); // a request may be what has come
            continue;
        }
        while(auto m=AicSessionNext(&w->Session)) {
            Message(w,m);
            ExFreePool(m);
            Settle(w);
        }
        if(AicSessionTakeFailure(&w->Session,&status)) {
            AicTraceFailure("bus",0,(ULONG)status);
            AicLost(w,"bus");
            aic_sta_on_bus_error(w->Port->Station);
            w->Port->StationFailed=TRUE;
            Settle(w);
        }
        for(auto &port:w->Port) {
            if(!port.TimerArmed || AicMilliseconds()<port.TimerAt)continue;
            port.TimerArmed=FALSE;
            aic_sta_on_timeout(port.Station);
            Settle(w);
        }
        if(w->Direct.TimerArmed && AicMilliseconds()>=w->Direct.TimerAt) {
            w->Direct.TimerArmed=FALSE;
            aic_p2p_on_timeout(w->Direct.Machine);
            Settle(w);
        }
        if(w->Owner.TimerArmed && AicMilliseconds()>=w->Owner.TimerAt) {
            w->Owner.TimerArmed=FALSE;
            aic_ap_on_timeout(w->Owner.Machine);
            Settle(w);
        }
        while(AicDataTakeFrame(&w->Data,&w->Direct.Frame)) {
            aic_p2p_on_frame(w->Direct.Machine,w->Direct.Frame.Frequency,w->Direct.Frame.Bytes,w->Direct.Frame.Length);
            Settle(w);
        }
        // Before the requests: a key waits for the message 4 in front of it.
        while(AicDataTakeEapol(&w->Data,&w->Eapol)) {
            if(!w->Eapol.Path) {
                aic_p2p_on_sent(w->Direct.Machine,w->Eapol.Token,w->Eapol.Acknowledged);
                Settle(w);
                continue;
            }
            if(w->Eapol.Question) {
                AicOwnerAnswered(w,w->Eapol.Token,w->Eapol.Done,w->Eapol.Acknowledged);
                Settle(w);
                continue;
            }
            if(w->Eapol.Management) {
                AicOwnerSent(w,w->Eapol.Token,w->Eapol.Acknowledged);
                Settle(w);
                continue;
            }
            AicTraceEapol("sent",aic_eapol_message(w->Eapol.Bytes,w->Eapol.Length),w->Eapol.Length,
                w->Eapol.Acknowledged);
            if(!AicOwnerStopped(w) && w->Eapol.Path==&w->Port[1].Path)continue; // nobody waits
            aic_sta_eapol_sent(((AIC_PORT *)w->Eapol.Path->Owner)->Station,w->Eapol.Bytes,w->Eapol.Length);
            Settle(w);
        }
        AicOwnerFrames(w);
        Settle(w);
        for(auto &port:w->Port) {
            while(port.Station && AicDataTakeManagement(&port.Path,&w->Management)) {
                AicManagementFrame(&port,&w->Management);
                Settle(w);
            }
        }
        if(w->CommandReply && !w->CommandSlow && AicMilliseconds()>=w->CommandAt+AIC_SLOW_MS) {
            w->CommandSlow=TRUE;
            AicLookAtBus(w,"slow reply");
        }
        for(auto &port:w->Port) {
            if(!port.Station)continue;
            AicWatchSae(&port);
            AicWatchQuery(&port);
            Settle(w);
            AicWatchLink(&port);
            Settle(w);
        }
        AicRecover(w);
        AicWatchCycle(w);
        Settle(w);
        while(auto request=w->Active==AicOrderSuspend?nullptr:NextRequest(w)) {
            AicDispatch(w,request);
            Settle(w);
        }
        AicStandbyHold(w);
        // The last: nothing may be sent once the transfers have ended.
        AicStandbyWatch(w);
        Settle(w);
    }
    KIRQL irql;
    KeAcquireSpinLock(&w->Lock,&irql);
    w->Accept=FALSE;
    KeReleaseSpinLock(&w->Lock,irql);
    while(auto request=NextRequest(w))Refuse(request,STATUS_DEVICE_NOT_READY);
    PsTerminateSystemThread(STATUS_SUCCESS);
}
VOID AicSendCommand(WDFDEVICE device,WIFIREQUEST request)
{
    auto w=WifiContext(device);
    NTSTATUS status=STATUS_SUCCESS;
    KIRQL irql;
    KeAcquireSpinLock(&w->Lock,&irql);
    if(!w->Accept) {
        status=STATUS_DEVICE_NOT_READY;
    } else if(w->RequestCount==AIC_WDI_REQUESTS) {
        status=STATUS_INSUFFICIENT_RESOURCES;
    } else {
        w->Requests[(w->RequestHead+w->RequestCount)%AIC_WDI_REQUESTS]=request;
        ++w->RequestCount;
    }
    KeReleaseSpinLock(&w->Lock,irql);
    if(NT_SUCCESS(status))KeSetEvent(&w->Wake,IO_NO_INCREMENT,FALSE);
    else Refuse(request,status);
}
static NTSTATUS CreateLink(PVOID context,const AIC_STREAM_EVENTS *events,PVOID owner,AIC_BUS_LINK *link)
{
    auto w=(AIC_WIFI *)context;
    if(w->Sdio)return AicBusCreateSdio(w->Sdio,events,owner,link);
    const NTSTATUS status=AicBusCreateUsb(w->Device,&w->Bus,AIC_TX_USB,events,owner,link);
    link->DataSplit=aic_chip_usb_split(w->Chip.Id->chip,w->Bus.SuperSpeed);
    return status;
}
NTSTATUS AicOpenSession(AIC_WIFI *w)
{
    const NTSTATUS status=AicSessionOpen(&w->Session,CreateLink,w,&w->Wake,&w->Data,StationLimit(w));
    TraceChip(w);
    return status;
}
// Forgets what an earlier engine has left.
static VOID ResetPort(AIC_PORT *port)
{
    port->TimerArmed=FALSE;
    port->StationStarted=port->StationStopped=port->StationFailed=FALSE;
    RtlZeroMemory(&port->Connect,sizeof(port->Connect));
    RtlZeroMemory(&port->Sae,sizeof(port->Sae));
    port->QueryId=(USHORT)AicMilliseconds();
    RtlZeroMemory(&port->Disconnect,sizeof(port->Disconnect));
    RtlZeroMemory(&port->Link,sizeof(port->Link));
    RtlZeroMemory(port->KeyRequests,sizeof(port->KeyRequests));
    port->WatchAt=port->LookAt=port->ResumeAt=0;
}
NTSTATUS AicEngineCreate(AIC_WIFI *w)
{
    aic_sta_config config;
    OBJECT_ATTRIBUTES attributes;
    HANDLE thread;
    AIC_PORT *port=w->Port;
    if(!port->Station)port->Station=(aic_sta *)ExAllocatePool2(POOL_FLAG_NON_PAGED,sizeof(*port->Station),'sciA');
    if(!port->Station)return STATUS_INSUFFICIENT_RESOURCES;
    w->ChannelCount=aic_channels_world(w->Channels,ARRAYSIZE(w->Channels));
    if(!aic_sta_config_device(&config,w->Chip.Id,w->Chip.HVariant,w->Modes,
        (UCHAR)(w->RadioLimits&AIC_LIMIT_WIDTH?AIC_WIDTH_40:AIC_WIDTH_80)))return STATUS_NOT_SUPPORTED;
    aic_limit_capabilities(&config.capabilities,w->RadioLimits);
    config.coexistence=w->Coexistence;
    if(aic_sta_init(port->Station,AicStationOperations(),port,&config,w->Channels,w->ChannelCount)!=AIC_STA_OK)
        return STATUS_INTERNAL_ERROR;
    w->Phase=AicDown;
    w->Order=AicOrderNone;
    w->Active=AicOrderNone;
    w->Quitting=FALSE;
    w->RadioOn=TRUE;
    RtlZeroMemory(&w->Scan,sizeof(w->Scan));
    RtlZeroMemory(&w->Quiet,sizeof(w->Quiet));
    w->Later.Task.Id=0;
    w->StopSent=FALSE;
    for(auto &each:w->Port)ResetPort(&each);
    w->Restarting=FALSE;
    w->Recovery.Stage=AIC_RECOVERY::Idle;
    w->Recovery.Cause=nullptr;
    w->Cycle.Cause=nullptr;
    w->Recovery.CalmUntil=0;
    w->CommandReply=0;
    aic_bss_reset(&w->Networks);
    InitializeObjectAttributes(&attributes,nullptr,OBJ_KERNEL_HANDLE,nullptr,nullptr);
    NTSTATUS status=PsCreateSystemThread(&thread,SYNCHRONIZE,&attributes,nullptr,nullptr,Engine,w);
    if(!NT_SUCCESS(status))return status;
    status=ObReferenceObjectByHandle(thread,SYNCHRONIZE,*PsThreadType,KernelMode,&w->Thread,nullptr);
    NT_VERIFY(NT_SUCCESS(status)); // our own handle, just created
    ZwClose(thread);
    KIRQL irql;
    KeAcquireSpinLock(&w->Lock,&irql);
    w->Accept=TRUE;
    KeReleaseSpinLock(&w->Lock,irql);
    return STATUS_SUCCESS;
}
NTSTATUS AicEngineOrder(AIC_WIFI *w,AIC_ORDER order)
{
    if(!w->Thread)return order==AicOrderStop || order==AicOrderQuit?STATUS_SUCCESS:STATUS_DEVICE_NOT_READY;
    KeClearEvent(&w->OrderDone);
    InterlockedExchange(&w->Order,order);
    KeSetEvent(&w->Wake,IO_NO_INCREMENT,FALSE);
    KeWaitForSingleObject(order==AicOrderQuit?w->Thread:&w->OrderDone,Executive,KernelMode,FALSE,nullptr);
    if(order==AicOrderQuit) {
        ObDereferenceObject(w->Thread);
        w->Thread=nullptr;
        return STATUS_SUCCESS;
    }
    return w->OrderStatus;
}

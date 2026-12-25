/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Wi-Fi Direct: the device that is found and negotiates (core/aic_p2p), and the
 * interface that joins a group. owner.cpp has the group that is our own.
 *
 * The system decides what is said; the elements around it are written here. The
 * callbacks of the machine only record, and AicSettleDirect concludes.
 */
#include "wifi.h"

enum {
    AIC_LISTEN_FREQUENCY = 2437, // channel 6, one of the three social channels
    AIC_GROUP_CYCLE_MS = 2000, // of the listening beside a group in use
    AIC_DIRECT_PAUSE_MS = 100,   // at least, between the rounds of a search
    AIC_DIRECT_FIND_MS = 5000,   // on the social channels, in all rounds together
    AIC_DIRECT_NO_CHANNEL = 7,   // status: no channel in common
    AIC_DIRECT_CONCURRENT = 0x04, // device capability: also a station
    AIC_DIRECT_OWNER = 0x01       // group capability
};
static const UCHAR wpsType[]={0x00,0x50,0xf2,0x04},directType[]={0x50,0x6f,0x9a,0x09};

/* ---- elements ---- */

static BOOLEAN HasVendor(const UCHAR *e,size_t length,const UCHAR type[4])
{
    while(length>=2 && (size_t)e[1]+2<=length) {
        if(e[0]==221 && e[1]>=4 && RtlCompareMemory(e+2,type,4)==4)return TRUE;
        length-=(size_t)e[1]+2;
        e+=(size_t)e[1]+2;
    }
    return FALSE;
}
BOOLEAN AicSetupElements(const UCHAR *elements,ULONG length) { return HasVendor(elements,length,wpsType); }
BOOLEAN AicDirectWanted(const UCHAR *frame,ULONG length)
{
    return length>AIC_BSS_HEADER+AIC_BSS_FIXED &&
        HasVendor(frame+AIC_BSS_HEADER+AIC_BSS_FIXED,length-AIC_BSS_HEADER-AIC_BSS_FIXED,directType);
}
// Global operating classes. 0: a channel with radar, where no group is looked for.
static UCHAR OperatingClass(UINT16 frequency)
{
    if(frequency<=2472)return 81;
    if(frequency>=5180 && frequency<=5240)return 115;
    if(frequency>=5745 && frequency<=5805)return 124;
    return frequency==5825?125:0;
}
static UINT16 FrequencyOf(UINT32 channel)
{
    return channel<14?(UINT16)(2407+5*channel):channel==14?(UINT16)2484:(UINT16)(5000+5*channel);
}
static VOID PutChannel(aic_p2p_channel *out,UINT16 frequency)
{
    out->country[0]=out->country[1]='X'; // not a country
    out->country[2]=4;                   // the table of global classes
    out->operating_class=OperatingClass(frequency);
    out->number=aic_channel_number(frequency);
}
static VOID FillChannels(AIC_WIFI *w)
{
    AIC_DIRECT &d=w->Direct;
    UCHAR *entry=nullptr;
    aic_p2p_channel c={};
    PutChannel(&c,AIC_LISTEN_FREQUENCY);
    RtlCopyMemory(d.Channels,c.country,3);
    d.ChannelsLength=3;
    for(size_t i=0;i<w->ChannelCount;++i) {
        const aic_channel &channel=w->Channels[i];
        const UCHAR number=OperatingClass(channel.frequency);
        if(!number || channel.flags&AIC_CHANNEL_DISABLED || (channel.band==AIC_BAND_5G && !w->Port->Identity.has_5g) ||
            d.ChannelsLength+3>sizeof(d.Channels))continue;
        if(!entry || entry[0]!=number) {
            entry=d.Channels+d.ChannelsLength;
            entry[0]=number;
            entry[1]=0;
            d.ChannelsLength+=2;
        }
        ++entry[1];
        d.Channels[d.ChannelsLength++]=aic_channel_number(channel.frequency);
    }
}
static BOOLEAN ListsChannel(const UCHAR *list,ULONG length,UCHAR number,UCHAR channel)
{
    for(ULONG at=3;at+2<=length && list[at+1]<=length-at-2;at+=2+(ULONG)list[at+1])
        for(ULONG i=0;list[at]==number && i<list[at+1];++i)
            if(list[at+2+i]==channel)return TRUE;
    return FALSE;
}
// What the other side can do as well. FALSE: nothing.
static BOOLEAN CommonChannels(AIC_DIRECT &d,const aic_p2p_info *peer)
{
    RtlCopyMemory(d.Common,d.Channels,3);
    d.CommonLength=3;
    if(!(peer->present&1u<<AIC_P2P_CHANNEL_LIST)) {
        RtlCopyMemory(d.Common,d.Channels,d.ChannelsLength);
        d.CommonLength=d.ChannelsLength;
        return TRUE;
    }
    for(ULONG at=3;at<d.ChannelsLength;at+=2+(ULONG)d.Channels[at+1]) {
        UCHAR *entry=d.Common+d.CommonLength;
        ULONG n=0;
        for(ULONG i=0;i<d.Channels[at+1];++i) {
            const UCHAR channel=d.Channels[at+2+i];
            if(ListsChannel(peer->channel_list,peer->channel_list_length,d.Channels[at],channel))entry[2+n++]=channel;
        }
        if(!n)continue;
        entry[0]=d.Channels[at];
        entry[1]=(UCHAR)n;
        d.CommonLength+=2+n;
    }
    return d.CommonLength>3;
}
// The group's, as long as the system has said something for it.
static const AIC_ADVERTISED &OfGroup(const AIC_DIRECT &d) { return d.GroupTold?d.Group:d.Own; }
static VOID AboutUs(const AIC_DIRECT &d,const AIC_ADVERTISED &a,aic_p2p_info *i)
{
    i->device_capability=a.DeviceCapability;
    i->group_capability=a.GroupCapability;
    RtlCopyMemory(i->device.address,d.Address,6);
    i->device.config_methods=a.ConfigMethods;
    RtlCopyMemory(i->device.type,a.DeviceType,sizeof(a.DeviceType));
    i->device.name=a.Name;
    i->device.name_length=(uint8_t)a.NameLength;
    i->device.secondary_types=a.SecondaryTypes;
    i->device.secondary_count=(uint8_t)a.SecondaryCount;
    i->present|=1u<<AIC_P2P_CAPABILITY | 1u<<AIC_P2P_DEVICE_INFO;
}
// theirs, and what they lack of ours behind them. 0: no room, or theirs are damaged.
static ULONG Join(UCHAR *out,ULONG capacity,const UCHAR *theirs,ULONG length,const aic_p2p_info *ours)
{
    return (ULONG)aic_p2p_complete(out,capacity,theirs,length,ours);
}
ULONG AicDirectAssociation(AIC_WIFI *w,UCHAR *elements,ULONG length,ULONG capacity)
{
    aic_p2p_info ours={};
    AboutUs(w->Direct,OfGroup(w->Direct),&ours);
    const ULONG all=Join(elements,capacity,elements,length,&ours);
    if(!all)AicTraceDirect("elements of the association left alone",STATUS_INVALID_PARAMETER,length,capacity);
    return all?all:length;
}
ULONG AicDirectGroupElements(AIC_WIFI *w,BOOLEAN probe,UCHAR *out,ULONG capacity)
{
    AIC_DIRECT &d=w->Direct;
    const AIC_ADVERTISED &a=OfGroup(d);
    aic_p2p_info ours={};
    if(probe) {
        AboutUs(d,a,&ours);
    } else {
        ours.device_capability=a.DeviceCapability;
        ours.group_capability=a.GroupCapability;
        RtlCopyMemory(ours.device_id,d.Address,6);
        ours.present=1u<<AIC_P2P_CAPABILITY | 1u<<AIC_P2P_DEVICE_ID;
    }
    ours.group_capability|=AIC_DIRECT_OWNER;
    const ULONG length=Join(out,capacity,probe?a.Wps:a.Beacon,probe?a.WpsLength:a.BeaconLength,&ours);
    if(length)return length;
    AicTraceDirect("elements of the group left out",STATUS_BUFFER_TOO_SMALL,probe?a.WpsLength:a.BeaconLength,probe);
    return Join(out,capacity,nullptr,0,&ours);
}
// What a device that searches gets to see. Without the system's WSC element
// nobody could use the answer, so there is none. Who takes us for the owner of a
// group asks to join it and does not negotiate, so that is said only as long as
// there is one, whatever the system has set last.
VOID AicDirectAdvertise(AIC_WIFI *w)
{
    AIC_DIRECT &d=w->Direct;
    aic_p2p_info ours={};
    ULONG length=0;
    if(!d.Machine)return;
    if(d.Own.WpsLength) {
        AboutUs(d,d.Own,&ours);
        ours.group_capability=(uint8_t)(w->Owner.Live?OfGroup(d).GroupCapability|AIC_DIRECT_OWNER:
            d.Own.GroupCapability&~AIC_DIRECT_OWNER);
        length=Join(d.Answer,sizeof(d.Answer),d.Own.Wps,d.Own.WpsLength,&ours);
    }
    const int result=aic_p2p_set_ies(d.Machine,d.Answer,length);
    AicTraceElements("response",length,length?aic_p2p_look(d.Answer,length):0);
    AicTraceDirect("advertised",result==AIC_P2P_OK?STATUS_SUCCESS:STATUS_INVALID_PARAMETER,length,d.Own.WpsLength);
    AicTraceDirect("group capability, in the answer and as set for the device",STATUS_SUCCESS,
        ours.group_capability,d.Own.GroupCapability);
}
// The system asks for high availability as long as its page for new devices is open, also
// while a group is in use. The radio is then away from the group, whatever its channel, for
// half of the time, and one that sends to us takes that for a bad link. The documentation
// knows of such conflicts and does not say who gives way. With a group in use it is us: we
// are still found, only later. The stay is not shorter, because the radio needs 30 to 50 ms
// of it to get there.
static VOID SetAvailability(AIC_WIFI *w)
{
    AIC_DIRECT &d=w->Direct;
    if(d.Machine->state!=AIC_P2P_READY)return;
    ULONG listen=w->RadioOn && !d.Hushed?d.ListenMs:0,cycle=d.CycleMs;
    if(listen && d.Shared && (ULONGLONG)w->GroupListenMs*cycle<(ULONGLONG)listen*AIC_GROUP_CYCLE_MS) {
        listen=w->GroupListenMs;
        cycle=AIC_GROUP_CYCLE_MS;
    }
    const int result=aic_p2p_set_availability(d.Machine,cycle,listen);
    AicTraceDirect("listening",result==AIC_P2P_OK?STATUS_SUCCESS:STATUS_INVALID_PARAMETER,listen,cycle);
}

/* ---- the machine's callbacks ---- */

static AIC_WIFI *Owner(void *owner) { return (AIC_WIFI *)owner; }
static int MachineSend(void *owner,uint16_t id,uint16_t confirm,const uint8_t *payload,size_t length)
{
    return aic_share_send(&Owner(owner)->Share,AicClientDirect,id,confirm,payload,length);
}
static uint32_t MachineNow(void *owner)
{
    UNREFERENCED_PARAMETER(owner);
    return (uint32_t)AicMilliseconds();
}
static void MachineTimer(void *owner,uint32_t delay)
{
    Owner(owner)->Direct.TimerArmed=delay!=0;
    Owner(owner)->Direct.TimerAt=AicMilliseconds()+delay;
}
static int MachineFrame(void *owner,const aic_p2p_frame *frame) { return AicDataSendFrame(&Owner(owner)->Data,frame); }
// Only so that two devices do not stay in step.
static uint32_t MachineRandom(void *owner)
{
    ULONG &x=Owner(owner)->Direct.Random;
    x^=(ULONG)KeQueryInterruptTime()|1;
    x^=x<<13;
    x^=x>>17;
    x^=x<<5;
    return x;
}
static int MachineSearch(void *owner,const uint16_t *frequencies,size_t count)
{
    return AicScanSearch(Owner(owner),frequencies,(ULONG)count);
}
static void MachineStarted(void *owner,int ok)
{
    Owner(owner)->Direct.Started=TRUE;
    Owner(owner)->Direct.Refused=!ok;
}
static void MachineFailed(void *owner,int reason,uint32_t detail)
{
    AicTraceFailure("Wi-Fi Direct device",reason,detail);
    Owner(owner)->Direct.Failed=TRUE;
}
static void MachineStay(void *owner,const aic_p2p_stay_report *report)
{
    AIC_DIRECT &d=Owner(owner)->Direct;
    ULONG probes,lost;
    AicDataHeard(&Owner(owner)->Data,&probes,&lost);
    AicTraceStay(report,probes-d.ProbesTold,lost-d.LostTold);
    d.ProbesTold=probes;
    d.LostTold=lost;
}
static void MachineSent(void *owner,int result)
{
    Owner(owner)->Direct.Send.Result=result;
    Owner(owner)->Direct.Send.Done=TRUE;
}
static void MachineDiscovered(void *owner,int aborted)
{
    Owner(owner)->Direct.DiscoveryAborted=aborted!=0;
    Owner(owner)->Direct.DiscoveryDone=TRUE;
}
// Traces show the number of a type and of the message below.
C_ASSERT(WDI_P2P_ACTION_FRAME_GO_NEGOTIATION_REQUEST==1 && WDI_P2P_ACTION_FRAME_PROVISION_DISCOVERY_RESPONSE==7);
C_ASSERT(WDI_GET_NEXT_ACTION_FRAME_DIALOG_TOKEN==108);
static BOOLEAN FrameType(UCHAR subtype,WDI_P2P_ACTION_FRAME_TYPE *type)
{
    switch(subtype) {
    case AIC_P2P_GO_REQUEST: *type=WDI_P2P_ACTION_FRAME_GO_NEGOTIATION_REQUEST; return TRUE;
    case AIC_P2P_GO_RESPONSE: *type=WDI_P2P_ACTION_FRAME_GO_NEGOTIATION_RESPONSE; return TRUE;
    case AIC_P2P_GO_CONFIRMATION: *type=WDI_P2P_ACTION_FRAME_GO_NEGOTIATION_CONFIRM; return TRUE;
    case AIC_P2P_INVITATION_REQUEST: *type=WDI_P2P_ACTION_FRAME_INVITATION_REQUEST; return TRUE;
    case AIC_P2P_INVITATION_RESPONSE: *type=WDI_P2P_ACTION_FRAME_INVITATION_RESPONSE; return TRUE;
    case AIC_P2P_PROVISION_REQUEST: *type=WDI_P2P_ACTION_FRAME_PROVISION_DISCOVERY_REQUEST; return TRUE;
    case AIC_P2P_PROVISION_RESPONSE: *type=WDI_P2P_ACTION_FRAME_PROVISION_DISCOVERY_RESPONSE; return TRUE;
    default: return FALSE;
    }
}
static AIC_TASK DevicePort(AIC_WIFI *w) { return {0,w->Direct.PortId,0,0}; }
BOOLEAN AicDirectPortUp(AIC_WIFI *w,USHORT port)
{
    KIRQL irql;
    KeAcquireSpinLock(&w->Lock,&irql);
    const BOOLEAN up=w->Direct.Device && w->Direct.PortId==port;
    KeReleaseSpinLock(&w->Lock,irql);
    return up;
}
static void MachineAction(void *owner,uint16_t frequency,const uint8_t *frame,size_t length)
{
    auto w=Owner(owner);
    AIC_DIRECT &d=w->Direct;
    aic_p2p_info info;
    const uint8_t *elements=nullptr;
    size_t size=0;
    const AIC_TASK port=DevicePort(w);
    if(!aic_p2p_get_action(&info,frame+24,length-24,&elements,&size,d.Scratch,sizeof(d.Scratch))) {
        AicTraceDirect("action frame ignored",STATUS_DEVICE_DATA_ERROR,frequency,(ULONG)length);
        return;
    }
    AicTraceDirect("action frame",STATUS_SUCCESS,frequency,info.subtype);
    WDI_P2P_ACTION_FRAME_TYPE type;
    if(!FrameType(info.subtype,&type) || !AicDirectPortUp(w,port.PortId)) {
        AicTraceDirect("action frame not told",STATUS_SUCCESS,frequency,info.subtype);
        return;
    }
    if(RtlCompareMemory(d.HeardPeer,frame+10,6)!=6)d.PeerChannelsLength=0;
    RtlCopyMemory(d.HeardPeer,frame+10,6);
    d.HeardOn=frequency;
    if(info.present&1u<<AIC_P2P_CHANNEL_LIST) {
        d.PeerChannelsLength=info.channel_list_length<=sizeof(d.PeerChannels)?info.channel_list_length:0;
        RtlCopyMemory(d.PeerChannels,info.channel_list,d.PeerChannelsLength);
    }
    if(info.present&1u<<AIC_P2P_OPERATING_CHANNEL)
        AicTraceDirect("peer's channel for the group, class",STATUS_SUCCESS,info.operating.number,info.operating.operating_class);
    WDI_INDICATION_P2P_ACTION_FRAME_RECEIVED_PARAMETERS p;
    UINT8 *tlv=nullptr;
    ULONG bytes=0;
    // It comes back with the answer, which has to go out on this channel.
    UINT8 context[2]={(UINT8)frequency,(UINT8)(frequency>>8)};
    p.FrameInfo.FrameParams.ActionFrameType=type;
    RtlCopyMemory(p.FrameInfo.FrameParams.PeerDeviceAddress.Address,frame+10,6);
    p.FrameInfo.FrameParams.DialogToken=info.dialog_token;
    p.FrameInfo.FrameIEs.SimpleAssign((UINT8 *)elements,(UINT32)size);
    p.FrameInfo.DeviceContext.SimpleAssign(context,sizeof(context));
    p.FrameInfo.Optional.DeviceContext_IsPresent=1;
    const NDIS_STATUS status=GenerateWdiIndicationP2pActionFrameReceivedFromIhv(&p,0,&w->Tlv,&bytes,&tlv);
    if(status!=NDIS_STATUS_SUCCESS) {
        AicTraceFailure("action frame",0,(ULONG)status);
        return;
    }
    AicIndicate(w,WDI_INDICATION_P2P_ACTION_FRAME_RECEIVED,&port,FALSE,NDIS_STATUS_SUCCESS,tlv,bytes);
    FreeGenerated(tlv);
}
static const aic_p2p_ops *Operations()
{
    static aic_p2p_ops ops;
    ops.send=MachineSend;
    ops.now=MachineNow;
    ops.set_timer=MachineTimer;
    ops.send_frame=MachineFrame;
    ops.random=MachineRandom;
    ops.search=MachineSearch;
    ops.started=MachineStarted;
    ops.failed=MachineFailed;
    ops.sent=MachineSent;
    ops.discovered=MachineDiscovered;
    ops.action=MachineAction;
    ops.stay=MachineStay;
    return &ops;
}

/* ---- start and stop ---- */

NTSTATUS AicDirectCreate(AIC_WIFI *w)
{
    AIC_DIRECT &d=w->Direct;
    AIC_PORT *client=&w->Port[1];
    if(!d.Enabled)return STATUS_SUCCESS;
    if(!d.Machine)d.Machine=(aic_p2p *)ExAllocatePool2(POOL_FLAG_NON_PAGED,sizeof(*d.Machine),'pciA');
    if(!client->Station)client->Station=(aic_sta *)ExAllocatePool2(POOL_FLAG_NON_PAGED,sizeof(*client->Station),'sciA');
    if(!d.Machine || !client->Station)return STATUS_INSUFFICIENT_RESOURCES;
    RtlZeroMemory(client->Station,sizeof(*client->Station)); // stopped
    RtlZeroMemory(d.Machine,sizeof(*d.Machine));
    d.TimerArmed=d.Started=d.Failed=d.Refused=d.Starting=FALSE;
    d.DiscoveryDone=d.Join=d.Owner=d.ClientStopping=d.ClientRefused=FALSE;
    d.Discovery={};
    d.Mode={};
    d.Send={};
    d.ListenMs=d.CycleMs=0;
    d.Hushed=d.Shared=FALSE;
    RtlZeroMemory(&d.Own,sizeof(d.Own));
    d.GroupTold=FALSE;
    d.Own.DeviceCapability=AIC_DIRECT_CONCURRENT;
    InterlockedExchange(&d.AdapterGone,FALSE);
    return AicOwnerCreate(w);
}
VOID AicDirectFree(AIC_WIFI *w)
{
    aic_sta *station=w->Port[1].Station;
    AicOwnerFree(w);
    if(station) {
        // It has held keys.
        RtlSecureZeroMemory(station,sizeof(*station));
        ExFreePool(station);
        w->Port[1].Station=nullptr;
    }
    if(w->Direct.Machine)ExFreePool(w->Direct.Machine);
    w->Direct.Machine=nullptr;
}
BOOLEAN AicDirectUsable(const AIC_WIFI *w) { return w->Direct.Machine && !w->Direct.Refused; }
BOOLEAN AicDirectReady(AIC_WIFI *w)
{
    AIC_DIRECT &d=w->Direct;
    if(!d.Machine || d.Started)return TRUE;
    if(d.Starting)return FALSE;
    auto config=(aic_p2p_config *)ExAllocatePool2(POOL_FLAG_NON_PAGED,sizeof(aic_p2p_config),'pciA');
    d.Starting=TRUE;
    d.Refused=FALSE;
    // Addresses of our own making, which differ from the station's.
    RtlCopyMemory(d.Address,w->Port->Identity.mac,6);
    d.Address[0]^=2;
    AIC_PORT *client=&w->Port[1];
    client->Identity=w->Port->Identity;
    RtlCopyMemory(client->Identity.mac,d.Address,6);
    client->Identity.mac[4]^=0x80;
    int result=AIC_P2P_E_PARAMETER;
    if(config) {
        config->abi=w->Port->Station->config.abi;
        RtlCopyMemory(config->mac,d.Address,6);
        config->listen_frequency=AIC_LISTEN_FREQUENCY;
        RtlCopyMemory(config->channels,w->Channels,sizeof(w->Channels));
        config->channel_count=w->ChannelCount;
        result=aic_p2p_init(d.Machine,Operations(),w,config);
        ExFreePool(config);
    }
    if(result==AIC_P2P_OK)result=aic_p2p_start(d.Machine);
    // Without it there is still the station.
    if(result!=AIC_P2P_OK)d.Started=d.Refused=TRUE;
    return d.Started;
}
// The device has been added, or never will be.
VOID AicDirectBegin(AIC_WIFI *w)
{
    AIC_DIRECT &d=w->Direct;
    if(!d.Machine)return;
    AicTraceDirect("device",d.Refused?STATUS_NOT_SUPPORTED:STATUS_SUCCESS,d.Machine->vif,0);
    if(d.Refused)return;
    FillChannels(w);
    AicDataSetDevice(&w->Data,d.Address);
    AicDirectAdvertise(w);
    SetAvailability(w);
}
static BOOLEAN ClientStopped(const AIC_PORT *client)
{
    return client->Station->state==AIC_STA_STOPPED || client->Station->state==AIC_STA_FAILED;
}
static VOID StopClient(AIC_WIFI *w)
{
    AIC_PORT *client=&w->Port[1];
    if(w->Direct.ClientStopping || ClientStopped(client))return;
    w->Direct.ClientStopping=TRUE;
    // An attempt that has not begun yet ends here.
    if(client->Connect.RetryAt)AicEndLink(client,0);
    aic_sta_stop(client->Station);
}
// Also one that has only been created: it is set up when the station is there.
static BOOLEAN DeviceStopped(const AIC_DIRECT &d)
{
    return d.Machine->state==AIC_P2P_STOPPED || d.Machine->state==AIC_P2P_FAILED;
}
BOOLEAN AicDirectStopped(AIC_WIFI *w)
{
    AIC_DIRECT &d=w->Direct;
    if(!d.Machine)return TRUE;
    // Join stays: after a restart the interface comes back.
    if(w->Scan.Search) {
        // It runs on the interface of the device.
        if(!w->Scan.Done && !w->Scan.Aborted)aic_sta_abort_scan(w->Port->Station);
        w->Scan.Aborted=TRUE;
        return FALSE;
    }
    if(!ClientStopped(&w->Port[1]) || !AicOwnerStopped(w)) {
        StopClient(w);
        AicOwnerStop(w,FALSE);
        return FALSE;
    }
    AicDataSetDevice(&w->Data,nullptr);
    if(!DeviceStopped(d))aic_p2p_stop(d.Machine);
    if(!DeviceStopped(d))return FALSE;
    d.Starting=d.Started=FALSE;
    return TRUE;
}
VOID AicDirectLost(AIC_WIFI *w)
{
    AIC_DIRECT &d=w->Direct;
    if(!d.Machine)return;
    d.Failed=d.Starting=d.Started=FALSE;
    d.Join=d.ClientStopping=FALSE;
    AicDataSetDevice(&w->Data,nullptr);
    if(!ClientStopped(&w->Port[1]))aic_sta_on_bus_error(w->Port[1].Station);
    AicOwnerLost(w);
    if(!DeviceStopped(d))aic_p2p_on_bus_error(d.Machine);
    d.Failed=FALSE;
    d.TimerArmed=FALSE;
}
// The interface for the group is added when it is asked for.
static VOID StartClient(AIC_WIFI *w)
{
    AIC_PORT *client=&w->Port[1];
    auto config=(aic_sta_config *)ExAllocatePool2(POOL_FLAG_NON_PAGED,sizeof(aic_sta_config),'sciA');
    int result=AIC_STA_E_PARAMETER;
    client->StationStarted=client->StationStopped=client->StationFailed=FALSE;
    if(config) {
        *config=w->Port->Station->config;
        config->secondary=config->p2p_client=1;
        config->has_identity=1;
        config->has_5g=w->Port->Identity.has_5g;
        RtlCopyMemory(config->mac,client->Identity.mac,6);
        result=aic_sta_init(client->Station,AicStationOperations(),client,config,w->Channels,w->ChannelCount);
        ExFreePool(config);
    }
    if(result==AIC_STA_OK)result=aic_sta_start(client->Station);
    if(result!=AIC_STA_OK) {
        AicTraceFailure("group interface",result,0);
        w->Direct.ClientRefused=TRUE;
    }
}

/* ---- conclusions ---- */

static VOID FinishMode(AIC_WIFI *w,NDIS_STATUS status)
{
    const AIC_TASK task=w->Direct.Mode;
    w->Direct.Mode.Id=0;
    AicTraceDirect("mode",status,task.PortId,0);
    AicIndicate(w,WDI_INDICATION_CHANGE_OPERATION_MODE_COMPLETE,&task,TRUE,status,nullptr,0);
}
static VOID SettleClient(AIC_WIFI *w)
{
    AIC_DIRECT &d=w->Direct;
    AIC_PORT *client=&w->Port[1];
    if(InterlockedExchange(&d.AdapterGone,FALSE)) {
        d.Join=d.Owner=FALSE;
        d.Mode.Id=0; // nobody is left to be told
        StopClient(w);
        AicOwnerForget(w);
    }
    if(client->StationStarted) {
        client->StationStarted=FALSE;
        client->Identity.vif=client->Station->identity.vif;
        AicTraceDirect("group interface",STATUS_SUCCESS,client->Identity.vif,0);
        if(d.Mode.Id && d.Join)FinishMode(w,NDIS_STATUS_SUCCESS);
    }
    if(client->StationStopped) {
        client->StationStopped=FALSE;
        d.ClientStopping=FALSE;
        AicDataLinkDown(&client->Path);
        AicTraceDirect("group interface gone",STATUS_SUCCESS,client->Identity.vif,0);
    }
    if(d.ClientRefused) {
        d.ClientRefused=d.Join=FALSE;
        if(d.Mode.Id)FinishMode(w,NDIS_STATUS_FAILURE);
    }
    if(w->Phase!=AicUp)return;
    if(d.Join && !d.ClientStopping && ClientStopped(client) && AicOwnerStopped(w)) {
        StartClient(w);
        if(d.ClientRefused) {
            d.ClientRefused=d.Join=FALSE;
            if(d.Mode.Id)FinishMode(w,NDIS_STATUS_FAILURE);
        }
    }
    if(!d.Join && d.Mode.Id && ClientStopped(client) && (d.Owner || AicOwnerStopped(w)))
        FinishMode(w,NDIS_STATUS_SUCCESS);
}
static VOID FinishDiscovery(AIC_WIFI *w,NDIS_STATUS status)
{
    const AIC_TASK task=w->Direct.Discovery;
    w->Direct.Discovery.Id=0;
    w->Direct.DiscoveryDone=FALSE;
    AicTraceDirect("search ended",status,w->Direct.Searches,0);
    AicTraceDirect("searches on the social channels, and on all",status,w->Direct.Machine->discovery.finds,
        w->Direct.Machine->discovery.scans);
    if(task.Id && AicDirectPortUp(w,task.PortId))
        AicIndicate(w,WDI_INDICATION_P2P_DISCOVERY_COMPLETE,&task,TRUE,status,nullptr,0);
}
template<class T,class F>
static VOID IndicateSent(AIC_WIFI *w,USHORT id,F generate,NDIS_STATUS result)
{
    AIC_DIRECT_SEND &s=w->Direct.Send;
    T p;
    UINT8 *tlv=nullptr;
    ULONG length=0;
    auto &r=p.SendActionFrameResult;
    RtlCopyMemory(r.FrameParameters.PeerDeviceAddress.Address,s.Peer,6);
    r.FrameParameters.DialogToken=s.DialogToken;
    r.FrameIEs.SimpleAssign(w->Direct.Body+8,s.Length-8);
    const NDIS_STATUS status=generate(&p,0,&w->Tlv,&length,&tlv);
    if(status!=NDIS_STATUS_SUCCESS)AicTraceFailure("action frame result",0,(ULONG)status);
    AicIndicate(w,id,&s.Task,TRUE,result,tlv,length);
    if(tlv)FreeGenerated(tlv);
}
static VOID FinishSend(AIC_WIFI *w)
{
    AIC_DIRECT_SEND &s=w->Direct.Send;
    const NDIS_STATUS status=s.Result==AIC_P2P_SENT?NDIS_STATUS_SUCCESS:
        s.Result==AIC_P2P_ABORTED?NDIS_STATUS_REQUEST_ABORTED:NDIS_STATUS_FAILURE;
    s.Done=FALSE;
    AicTraceDirect(s.Result==AIC_P2P_SENT?"action frame acknowledged":"action frame not acknowledged",status,
        w->Direct.Body[6],(ULONG)(AicMilliseconds()-s.Started));
    // It may have been aborted meanwhile.
    if(!s.Task.Id || !AicDirectPortUp(w,s.Task.PortId)) {
    } else if(s.Task.Id==WDI_TASK_P2P_SEND_REQUEST_ACTION_FRAME) {
        IndicateSent<WDI_INDICATION_P2P_SEND_REQUEST_ACTION_FRAME_COMPLETE_PARAMETERS>(w,
            WDI_INDICATION_P2P_SEND_REQUEST_ACTION_FRAME_COMPLETE,
            GenerateWdiIndicationP2pSendRequestActionFrameCompleteFromIhv,status);
    } else {
        IndicateSent<WDI_INDICATION_P2P_SEND_RESPONSE_ACTION_FRAME_COMPLETE_PARAMETERS>(w,
            WDI_INDICATION_P2P_SEND_RESPONSE_ACTION_FRAME_COMPLETE,
            GenerateWdiIndicationP2pSendResponseActionFrameCompleteFromIhv,status);
    }
    s.Task.Id=0;
}
VOID AicSettleDirect(AIC_WIFI *w,BOOLEAN failed)
{
    AIC_DIRECT &d=w->Direct;
    if(!d.Machine)return;
    if(d.DiscoveryDone)FinishDiscovery(w,d.DiscoveryAborted?NDIS_STATUS_REQUEST_ABORTED:NDIS_STATUS_SUCCESS);
    if(d.Send.Done)FinishSend(w);
    SettleClient(w);
    if((failed || w->Phase!=AicUp) && d.Mode.Id)FinishMode(w,NDIS_STATUS_FAILURE);
    // A client hears its farewell only on the channel of the group, and the wait for it is
    // hardly longer than one stay.
    const BOOLEAN hush=AicOwnerParts(w) || AicStandbyWanted(w),shared=w->Port[1].Link.Up || AicOwnerServes(w);
    if(hush!=d.Hushed || shared!=d.Shared) {
        // The long stay under way is not waited for.
        if(shared && !d.Shared && d.ListenMs)aic_p2p_set_availability(d.Machine,d.CycleMs,0);
        d.Hushed=hush;
        d.Shared=shared;
        if(d.ListenMs)SetAvailability(w);
    }
}
BOOLEAN AicDirectIdle(const AIC_WIFI *w)
{
    const AIC_DIRECT &d=w->Direct;
    return !d.Discovery.Id && !d.Send.Task.Id && !w->Scan.Search;
}
static VOID AbortDiscovery(AIC_WIFI *w)
{
    aic_p2p_abort_discovery(w->Direct.Machine);
    if(w->Scan.Search && !w->Scan.Done)aic_sta_abort_scan(w->Port->Station);
}
ULONG AicDirectStay(const AIC_WIFI *w)
{
    const aic_p2p *m=w->Direct.Machine;
    return m && (m->stay.state==AIC_STAY_REQUESTED || m->stay.state==AIC_STAY_SWITCHING ||
        m->stay.state==AIC_STAY_ON)?m->stay.duration:0;
}
VOID AicDirectRadio(AIC_WIFI *w)
{
    if(w->Direct.Machine)SetAvailability(w);
}
static VOID AbandonSend(AIC_WIFI *w)
{
    AIC_TASK &task=w->Direct.Send.Task;
    AicIndicate(w,task.Id==WDI_TASK_P2P_SEND_REQUEST_ACTION_FRAME?
        (USHORT)WDI_INDICATION_P2P_SEND_REQUEST_ACTION_FRAME_COMPLETE:
        (USHORT)WDI_INDICATION_P2P_SEND_RESPONSE_ACTION_FRAME_COMPLETE,&task,TRUE,
        NDIS_STATUS_REQUEST_ABORTED,nullptr,0);
    task.Id=0;
}
VOID AicDirectQuiet(AIC_WIFI *w,BOOLEAN reset)
{
    AIC_DIRECT &d=w->Direct;
    if(!d.Machine)return;
    if(reset) {
        d.ListenMs=0;
        SetAvailability(w);
    }
    AbortDiscovery(w);
    // The machine cannot be stopped in the middle of it; the system does not
    // have to wait.
    if(d.Send.Task.Id && !d.Send.Done)AbandonSend(w);
}
BOOLEAN AicDirectAbort(AIC_WIFI *w,ULONG id,UINT32 transaction)
{
    AIC_DIRECT &d=w->Direct;
    if(!d.Machine)return FALSE;
    if(!d.DiscoveryDone && AicSameTask(&d.Discovery,id,transaction)) {
        AbortDiscovery(w);
        return TRUE;
    }
    if(!d.Send.Done && AicSameTask(&d.Send.Task,id,transaction)) {
        AbandonSend(w);
        return TRUE;
    }
    return AicOwnerAbort(w,id,transaction);
}

/* ---- requests ---- */

static VOID Reject(WIFIREQUEST request,const WDI_MESSAGE_HEADER *header,NTSTATUS status)
{
    AicComplete(request,header,status,sizeof(*header));
}
static NTSTATUS MayWork(AIC_WIFI *w,const WDI_MESSAGE_HEADER *header)
{
    if(w->Phase!=AicUp || !AicDirectUsable(w) || !AicDirectPortUp(w,header->PortId))return STATUS_DEVICE_NOT_READY;
    if(!w->RadioOn)return STATUS_INVALID_DEVICE_STATE;
    return w->Quiet.Id?STATUS_DEVICE_BUSY:STATUS_SUCCESS;
}
static BOOLEAN Social(UINT16 frequency) { return frequency==2412 || frequency==2437 || frequency==2462; }
static VOID TakeSearch(AIC_WIFI *w,const WDI_TASK_P2P_DISCOVER_PARAMETERS &p,aic_p2p_discovery *what)
{
    AIC_DIRECT &d=w->Direct;
    const auto type=p.DiscoverMode.DiscoveryType;
    d.FrequencyCount=0;
    if(p.Optional.DiscoveryChannelSettings_IsPresent)
        for(UINT32 i=0;i<p.DiscoveryChannelSettings.ElementCount;++i)
            AicTakeChannels(w,p.DiscoveryChannelSettings.pElements[i].BandChannelList,d.Frequencies,&d.FrequencyCount);
    if(!d.FrequencyCount)
        for(size_t i=0;i<w->ChannelCount;++i) {
            const aic_channel &c=w->Channels[i];
            if(type==WDI_P2P_DISCOVER_TYPE_FIND_ONLY || type==WDI_P2P_DISCOVER_TYPE_SCAN_SOCIAL_CHANNELS?
                !Social(c.frequency):(c.flags&AIC_CHANNEL_DISABLED)!=0)continue;
            d.Frequencies[d.FrequencyCount++]=c.frequency;
        }
    d.SsidCount=0;
    if(p.Optional.SSIDList_IsPresent)
        for(UINT32 i=0;i<p.SSIDList.ElementCount && d.SsidCount<AIC_SCAN_SSID_MAX;++i) {
            const auto &ssid=p.SSIDList.pElements[i];
            if(!ssid.ElementCount || ssid.ElementCount>AIC_SSID_MAX)continue;
            auto &out=d.Ssids[d.SsidCount++];
            out.length=(uint8_t)ssid.ElementCount;
            RtlCopyMemory(out.bytes,ssid.pElements,ssid.ElementCount);
        }
    if(!d.SsidCount) {
        d.SsidCount=1;
        d.Ssids[0].length=7;
        RtlCopyMemory(d.Ssids[0].bytes,"DIRECT-",7);
    }
    aic_p2p_info ours={};
    ours.present=1u<<AIC_P2P_CAPABILITY | 1u<<AIC_P2P_LISTEN_CHANNEL;
    ours.device_capability=d.Own.DeviceCapability;
    PutChannel(&ours.listen,AIC_LISTEN_FREQUENCY);
    const BOOLEAN vendor=p.Optional.VendorIEs_IsPresent;
    d.SearchLength=Join(d.SearchElements,sizeof(d.SearchElements),vendor?p.VendorIEs.pElements:d.Own.Probe,
        vendor?p.VendorIEs.ElementCount:d.Own.ProbeLength,&ours);
    if(!d.SearchLength) {
        AicTraceDirect("elements of the search left out",STATUS_BUFFER_TOO_SMALL,p.VendorIEs.ElementCount,0);
        d.SearchLength=Join(d.SearchElements,sizeof(d.SearchElements),nullptr,0,&ours);
    }
    AicTraceElements("request",d.SearchLength,aic_p2p_look(d.SearchElements,d.SearchLength));
    // On the social channels devices are found, everywhere else only groups.
    const BOOLEAN scan=type!=WDI_P2P_DISCOVER_TYPE_FIND_ONLY;
    const BOOLEAN find=type==WDI_P2P_DISCOVER_TYPE_FIND_ONLY || type==WDI_P2P_DISCOVER_TYPE_AUTO;
    what->frequency_count=scan?d.FrequencyCount:0;
    if(scan)RtlCopyMemory(what->frequencies,d.Frequencies,d.FrequencyCount*sizeof(d.Frequencies[0]));
    what->rounds=p.DiscoverMode.ScanRepeatCount;
    what->pause_ms=min(max(p.DiscoverMode.TimeBetweenScans,(UINT32)AIC_DIRECT_PAUSE_MS),60000u);
    what->find_ms=!find?0:what->rounds?max((UINT32)AIC_DIRECT_FIND_MS/what->rounds,1000u):(UINT32)AIC_DIRECT_FIND_MS;
    what->listen=find;
}
static VOID TaskDiscover(AIC_WIFI *w,WIFIREQUEST request,const WDI_MESSAGE_HEADER *header,UINT length)
{
    AIC_DIRECT &d=w->Direct;
    NTSTATUS status=MayWork(w,header);
    if(NT_SUCCESS(status) && (d.Discovery.Id || d.DiscoveryDone))status=STATUS_DEVICE_BUSY;
    if(!NT_SUCCESS(status)) {
        Reject(request,header,status);
        return;
    }
    auto what=(aic_p2p_discovery *)ExAllocatePool2(POOL_FLAG_NON_PAGED,sizeof(aic_p2p_discovery),'pciA');
    if(!what) {
        Reject(request,header,STATUS_INSUFFICIENT_RESOURCES);
        return;
    }
    WDI_TASK_P2P_DISCOVER_PARAMETERS p;
    status=AicTlvStatus(ParseWdiTaskP2pDiscoverToIhv(length-sizeof(*header),(const UINT8 *)(header+1),&w->Tlv,&p));
    if(NT_SUCCESS(status)) {
        TakeSearch(w,p,what);
        AicTraceDirect("search",STATUS_SUCCESS,p.DiscoverMode.DiscoveryType,d.FrequencyCount);
    }
    CleanupParsedWdiTaskP2pDiscoverToIhv(&p);
    if(NT_SUCCESS(status)) {
        d.Discovery=AicTaskOf(WDI_TASK_P2P_DISCOVER,header);
        d.Searches=0;
        const int result=aic_p2p_discover(d.Machine,what);
        if(result!=AIC_P2P_OK) {
            d.Discovery.Id=0;
            status=result==AIC_P2P_E_BUSY?STATUS_DEVICE_BUSY:STATUS_INVALID_PARAMETER;
        }
    }
    ExFreePool(what);
    AicComplete(request,header,status,sizeof(*header));
}

/* ---- action frames ---- */

static uint8_t Tens(UINT16 milliseconds) { return (uint8_t)min(milliseconds/10u,255u); }
static VOID PutTimeouts(aic_p2p_info *i,UINT16 owner,UINT16 client)
{
    i->go_timeout=Tens(owner);
    i->client_timeout=Tens(client);
    i->present|=1u<<AIC_P2P_CONFIG_TIMEOUT;
}
static VOID PutGroup(aic_p2p_info *i,const WDI_P2P_GROUP_ID &group)
{
    const UINT32 length=min(group.GroupSSID.ElementCount,(UINT32)AIC_SSID_MAX);
    RtlCopyMemory(i->group.address,group.DeviceAddress.Address,6);
    i->group.ssid.length=(uint8_t)length;
    if(length)RtlCopyMemory(i->group.ssid.bytes,group.GroupSSID.pElements,length);
    i->present|=1u<<AIC_P2P_GROUP_ID;
}
static VOID PutChannels(aic_p2p_info *i,const UCHAR *list,ULONG length)
{
    i->channel_list=list;
    i->channel_list_length=(uint16_t)length;
    i->present|=1u<<AIC_P2P_CHANNEL_LIST;
}
static VOID PutOperating(aic_p2p_info *i,const WDI_P2P_CHANNEL &c)
{
    RtlCopyMemory(i->operating.country,c.CountryOrRegionString,3);
    i->operating.operating_class=c.OperatingClass;
    i->operating.number=(uint8_t)c.ChannelNumber;
    i->present|=1u<<AIC_P2P_OPERATING_CHANNEL;
}
// One radio serves the station and the group in turn unless both are on one channel, so
// that is the one to have. The owner of the group chooses among the channels that both
// sides list and need not follow a wish: if the peer has the channel of the station, it
// is the only one we list. FALSE: the peer does not list it, or no group may be there.
static BOOLEAN PutLinkChannel(AIC_WIFI *w,aic_p2p_info *i,const UCHAR *list,ULONG length)
{
    AIC_DIRECT &d=w->Direct;
    const UINT16 frequency=AicOwnerLinkChannel(w);
    if(!frequency || !OperatingClass(frequency))return FALSE;
    aic_p2p_channel c={};
    PutChannel(&c,frequency);
    const BOOLEAN both=ListsChannel(list,length,c.operating_class,c.number);
    AicTraceDirect("channel of the link for the group, in both lists",STATUS_SUCCESS,frequency,both);
    if(!both)return FALSE;
    RtlCopyMemory(d.Common,c.country,3);
    d.Common[3]=c.operating_class;
    d.Common[4]=1;
    d.Common[5]=c.number;
    d.CommonLength=6;
    PutChannels(i,d.Common,d.CommonLength);
    return TRUE;
}
static BOOLEAN MayTransmit(const AIC_WIFI *w,UINT16 frequency)
{
    for(size_t i=0;i<w->ChannelCount;++i)
        if(w->Channels[i].frequency==frequency)return !w->Channels[i].flags;
    return FALSE;
}
// Best where the station is already, if a group may be there.
static VOID PreferredChannel(AIC_WIFI *w,aic_p2p_info *i)
{
    const UINT16 frequency=AicOwnerLinkChannel(w);
    PutChannel(&i->operating,frequency && OperatingClass(frequency)?frequency:(UINT16)AIC_LISTEN_FREQUENCY);
    i->present|=1u<<AIC_P2P_OPERATING_CHANNEL;
}
struct AIC_DIRECT_FRAME {
    UINT16 Frequency;
    const UCHAR *Peer;
    UCHAR DialogToken;
    ULONG Timeout, Dwell;
    aic_p2p_info Info;
    AIC_FRAME_VALUES Seen; // for the log
    PCSTR Why;             // it is refused
};
static NTSTATUS Refuse(AIC_DIRECT_FRAME &f,PCSTR why,NTSTATUS status)
{
    f.Why=why;
    f.Seen.Frequency=f.Frequency;
    return status;
}
static NTSTATUS SendFrame(AIC_WIFI *w,const WDI_MESSAGE_HEADER *header,USHORT id,AIC_DIRECT_FRAME &f,
    const UCHAR *elements,ULONG length)
{
    AIC_DIRECT &d=w->Direct;
    AIC_DIRECT_SEND &s=d.Send;
    f.Info.dialog_token=f.DialogToken;
    f.Seen.Frequency=f.Frequency;
    f.Seen.Attributes=f.Info.present;
    f.Seen.Code=f.Info.status;
    const size_t size=aic_p2p_put_action(d.Body,sizeof(d.Body),&f.Info,elements,length);
    if(!size)return Refuse(f,"attributes missing or too long",STATUS_INVALID_PARAMETER);
    s={};
    s.Task=AicTaskOf(id,header);
    s.Length=(ULONG)size;
    s.DialogToken=f.DialogToken;
    s.Started=AicMilliseconds();
    RtlCopyMemory(s.Peer,f.Peer,6);
    const int result=aic_p2p_send(d.Machine,f.Frequency,f.Peer,d.Body,size,
        min(f.Timeout,60000u),min(f.Dwell,60000u));
    AicTraceDirect("send",result==AIC_P2P_OK?STATUS_SUCCESS:STATUS_UNSUCCESSFUL,f.Frequency,f.Info.subtype);
    if(result==AIC_P2P_OK)return STATUS_SUCCESS;
    s={};
    return Refuse(f,"not taken by the state machine",
        result==AIC_P2P_E_BUSY?STATUS_DEVICE_BUSY:STATUS_INVALID_PARAMETER);
}
static NTSTATUS SendRequest(AIC_WIFI *w,const WDI_MESSAGE_HEADER *header,
    const WDI_TASK_P2P_SEND_REQUEST_ACTION_FRAME_PARAMETERS &p,AIC_DIRECT_FRAME &f)
{
    AIC_DIRECT &d=w->Direct;
    aic_p2p_info &i=f.Info;
    f.Peer=p.RequestParams.PeerDeviceAddress.Address;
    f.DialogToken=p.RequestParams.DialogToken;
    f.Timeout=p.RequestParams.SendTimeout;
    f.Dwell=p.RequestParams.PostACKDwellTime;
    f.Frequency=FrequencyOf(p.DeviceDescriptor.ChannelInfo.ChannelNumber);
    f.Seen.Type=(ULONG)p.RequestParams.RequestFrameType;
    f.Seen.DialogToken=f.DialogToken;
    f.Seen.Elements=p.Optional.VendorIEs_IsPresent?p.VendorIEs.ElementCount:0;
    f.Seen.Parts=(p.Optional.GONegotiationRequestInfo_IsPresent?AIC_FRAME_NEGOTIATION:0) |
        (p.Optional.InvitationRequestInfo_IsPresent?AIC_FRAME_INVITATION:0) |
        (p.Optional.ProvisionDiscoveryRequestInfo_IsPresent?AIC_FRAME_PROVISION:0) |
        (p.Optional.VendorIEs_IsPresent?AIC_FRAME_ELEMENTS:0);
    switch(p.RequestParams.RequestFrameType) {
    case WDI_P2P_ACTION_FRAME_GO_NEGOTIATION_REQUEST: {
        const auto &r=p.GONegotiationRequestInfo.RequestParams;
        if(!p.Optional.GONegotiationRequestInfo_IsPresent)return Refuse(f,"no information",STATUS_INVALID_PARAMETER);
        i.subtype=AIC_P2P_GO_REQUEST;
        AboutUs(d,d.Own,&i);
        i.group_capability=r.GroupCapability;
        i.go_intent=r.GOIntent;
        i.tie_breaker=r.TieBreaker!=0;
        PutTimeouts(&i,r.GOConfigTimeout,r.ClientConfigTimeout);
        PutChannel(&i.listen,AIC_LISTEN_FREQUENCY);
        RtlCopyMemory(i.interface_address,r.IntendedInterfaceAddress.Address,6);
        i.present|=1u<<AIC_P2P_GO_INTENT | 1u<<AIC_P2P_LISTEN_CHANNEL | 1u<<AIC_P2P_INTERFACE_ADDRESS;
        PutChannels(&i,d.Channels,d.ChannelsLength);
        // Its list is known when it has asked us before.
        if(RtlCompareMemory(d.HeardPeer,f.Peer,6)==6)PutLinkChannel(w,&i,d.PeerChannels,d.PeerChannelsLength);
        PreferredChannel(w,&i);
        if(p.GONegotiationRequestInfo.Optional.RemoteListenChannel_IsPresent)
            f.Frequency=FrequencyOf(p.GONegotiationRequestInfo.RemoteListenChannel.ChannelNumber);
        break;
    }
    case WDI_P2P_ACTION_FRAME_INVITATION_REQUEST: {
        const auto &info=p.InvitationRequestInfo;
        if(!p.Optional.InvitationRequestInfo_IsPresent)return Refuse(f,"no information",STATUS_INVALID_PARAMETER);
        i.subtype=AIC_P2P_INVITATION_REQUEST;
        AboutUs(d,d.Own,&i);
        i.present&=~(1u<<AIC_P2P_CAPABILITY); // not in this frame
        i.invitation_flags=info.RequestParams.InvitationFlags;
        i.present|=1u<<AIC_P2P_INVITATION_FLAGS;
        PutTimeouts(&i,info.RequestParams.GOConfigTimeout,info.RequestParams.ClientConfigTimeout);
        PutChannels(&i,d.Channels,d.ChannelsLength);
        PutGroup(&i,info.GroupID);
        if(info.Optional.GroupBSSID_IsPresent) {
            RtlCopyMemory(i.group_bssid,info.GroupBSSID.Address,6);
            i.present|=1u<<AIC_P2P_GROUP_BSSID;
        }
        if(info.Optional.OperatingChannel_IsPresent)PutOperating(&i,info.OperatingChannel);
        break;
    }
    case WDI_P2P_ACTION_FRAME_PROVISION_DISCOVERY_REQUEST: {
        const auto &info=p.ProvisionDiscoveryRequestInfo;
        if(!p.Optional.ProvisionDiscoveryRequestInfo_IsPresent)return Refuse(f,"no information",STATUS_INVALID_PARAMETER);
        // Services are not announced as supported.
        if(info.Optional.ServiceAttributes_IsPresent)return Refuse(f,"services",STATUS_NOT_SUPPORTED);
        i.subtype=AIC_P2P_PROVISION_REQUEST;
        AboutUs(d,d.Own,&i);
        i.group_capability=info.RequestParams.GroupCapability;
        if(info.Optional.GroupID_IsPresent)PutGroup(&i,info.GroupID);
        break;
    }
    default: return Refuse(f,"unknown type",STATUS_INVALID_PARAMETER);
    }
    if(!MayTransmit(w,f.Frequency))return Refuse(f,"channel",STATUS_NOT_SUPPORTED);
    return SendFrame(w,header,WDI_TASK_P2P_SEND_REQUEST_ACTION_FRAME,f,p.VendorIEs.pElements,
        p.Optional.VendorIEs_IsPresent?p.VendorIEs.ElementCount:0);
}
static NTSTATUS SendResponse(AIC_WIFI *w,const WDI_MESSAGE_HEADER *header,
    const WDI_TASK_P2P_SEND_RESPONSE_ACTION_FRAME_PARAMETERS &p,AIC_DIRECT_FRAME &f)
{
    AIC_DIRECT &d=w->Direct;
    aic_p2p_info &i=f.Info;
    aic_p2p_info asked={};
    const auto &before=p.PrecedingFrameInformation;
    f.Peer=p.ResponseParams.PeerDeviceAddress.Address;
    f.DialogToken=p.ResponseParams.DialogToken;
    f.Timeout=p.ResponseParams.SendTimeout;
    f.Dwell=p.ResponseParams.PostACKDwellTime;
    f.Seen.Type=(ULONG)p.ResponseParams.ResponseFrameType;
    f.Seen.DialogToken=f.DialogToken;
    f.Seen.Elements=p.Optional.VendorIEs_IsPresent?p.VendorIEs.ElementCount:0;
    f.Seen.Before=before.FrameIEs.ElementCount;
    f.Seen.Parts=(p.Optional.GONegotiationResponseInfo_IsPresent?AIC_FRAME_NEGOTIATION:0) |
        (p.Optional.GONegotiationConfirmationInfo_IsPresent?AIC_FRAME_CONFIRMATION:0) |
        (p.Optional.InvitationResponseInfo_IsPresent?AIC_FRAME_INVITATION:0) |
        (p.Optional.ProvisionDiscoveryResponseInfo_IsPresent?AIC_FRAME_PROVISION:0) |
        (p.Optional.VendorIEs_IsPresent?AIC_FRAME_ELEMENTS:0) |
        (before.Optional.DeviceContext_IsPresent?AIC_FRAME_CONTEXT:0);
    // To be sent where the request was heard. The system gives that back; if not,
    // it was the last one, or we were listening.
    f.Frequency=before.Optional.DeviceContext_IsPresent && before.DeviceContext.ElementCount>=2?
        (UINT16)(before.DeviceContext.pElements[0]|before.DeviceContext.pElements[1]<<8):
        d.HeardOn && RtlCompareMemory(d.HeardPeer,f.Peer,6)==6?d.HeardOn:(UINT16)AIC_LISTEN_FREQUENCY;
    aic_p2p_get_elements(&asked,before.FrameIEs.pElements,before.FrameIEs.ElementCount,d.Scratch,sizeof(d.Scratch));
    const BOOLEAN common=CommonChannels(d,&asked);
    switch(p.ResponseParams.ResponseFrameType) {
    case WDI_P2P_ACTION_FRAME_GO_NEGOTIATION_RESPONSE: {
        const auto &r=p.GONegotiationResponseInfo.ResponseParams;
        if(!p.Optional.GONegotiationResponseInfo_IsPresent)return Refuse(f,"no information",STATUS_INVALID_PARAMETER);
        i.subtype=AIC_P2P_GO_RESPONSE;
        AboutUs(d,d.Own,&i);
        i.status=r.StatusCode;
        i.group_capability=r.GroupCapability;
        i.go_intent=r.GOIntent;
        i.tie_breaker=r.TieBreaker!=0;
        PutTimeouts(&i,r.GOConfigTimeout,r.ClientConfigTimeout);
        RtlCopyMemory(i.interface_address,r.IntendedInterfaceAddress.Address,6);
        i.present|=1u<<AIC_P2P_STATUS | 1u<<AIC_P2P_GO_INTENT | 1u<<AIC_P2P_INTERFACE_ADDRESS;
        // The group is only named by its owner, who also tells where it will be.
        if(p.GONegotiationResponseInfo.Optional.GroupID_IsPresent) {
            PutGroup(&i,p.GONegotiationResponseInfo.GroupID);
            PreferredChannel(w,&i);
        }
        break;
    }
    case WDI_P2P_ACTION_FRAME_GO_NEGOTIATION_CONFIRM: {
        const auto &info=p.GONegotiationConfirmationInfo;
        if(!p.Optional.GONegotiationConfirmationInfo_IsPresent)return Refuse(f,"no information",STATUS_INVALID_PARAMETER);
        i.subtype=AIC_P2P_GO_CONFIRMATION;
        i.status=info.ConfirmationParams.StatusCode;
        i.device_capability=d.Own.DeviceCapability;
        i.group_capability=info.ConfirmationParams.GroupCapability;
        i.present|=1u<<AIC_P2P_STATUS | 1u<<AIC_P2P_CAPABILITY;
        // The channel of the group is the owner's choice.
        if(info.Optional.GroupID_IsPresent) {
            PreferredChannel(w,&i); // we are
        } else if(asked.present&1u<<AIC_P2P_OPERATING_CHANNEL) {
            i.operating=asked.operating;
            i.present|=1u<<AIC_P2P_OPERATING_CHANNEL;
        }
        if(info.Optional.GroupID_IsPresent)PutGroup(&i,info.GroupID);
        break;
    }
    case WDI_P2P_ACTION_FRAME_INVITATION_RESPONSE: {
        const auto &info=p.InvitationResponseInfo;
        if(!p.Optional.InvitationResponseInfo_IsPresent)return Refuse(f,"no information",STATUS_INVALID_PARAMETER);
        i.subtype=AIC_P2P_INVITATION_RESPONSE;
        i.status=info.ResponseParams.StatusCode;
        i.present|=1u<<AIC_P2P_STATUS;
        PutTimeouts(&i,info.ResponseParams.GOConfigTimeout,info.ResponseParams.ClientConfigTimeout);
        if(info.Optional.GroupBSSID_IsPresent) {
            RtlCopyMemory(i.group_bssid,info.GroupBSSID.Address,6);
            i.present|=1u<<AIC_P2P_GROUP_BSSID;
        }
        if(info.Optional.OperatingChannel_IsPresent)PutOperating(&i,info.OperatingChannel);
        break;
    }
    case WDI_P2P_ACTION_FRAME_PROVISION_DISCOVERY_RESPONSE:
        // The information of the system for this one is about services only, and it is
        // optional. The frame has just the WSC element.
        if(p.Optional.ProvisionDiscoveryResponseInfo_IsPresent &&
            p.ProvisionDiscoveryResponseInfo.Optional.ServiceAttributes_IsPresent)
            return Refuse(f,"services",STATUS_NOT_SUPPORTED);
        i.subtype=AIC_P2P_PROVISION_RESPONSE;
        break;
    default: return Refuse(f,"unknown type",STATUS_INVALID_PARAMETER);
    }
    if(i.subtype!=AIC_P2P_PROVISION_RESPONSE) {
        // The system does not know our list, so it cannot see this.
        if(!common && !i.status)i.status=AIC_DIRECT_NO_CHANNEL;
        // In a confirmation the choice has been made.
        const BOOLEAN open=i.subtype==AIC_P2P_GO_RESPONSE || (i.subtype==AIC_P2P_GO_CONFIRMATION && i.present&1u<<AIC_P2P_GROUP_ID);
        if(open && !i.status && PutLinkChannel(w,&i,asked.channel_list,asked.present&1u<<AIC_P2P_CHANNEL_LIST?asked.channel_list_length:0)) {
        } else if(common)PutChannels(&i,d.Common,d.CommonLength);
        else PutChannels(&i,d.Channels,d.ChannelsLength);
    }
    return SendFrame(w,header,WDI_TASK_P2P_SEND_RESPONSE_ACTION_FRAME,f,p.VendorIEs.pElements,
        p.Optional.VendorIEs_IsPresent?p.VendorIEs.ElementCount:0);
}
// Memory that is there already; the messages are too large for the stack.
struct AIC_PLACE { PVOID Memory; };
inline void *__cdecl operator new(size_t size,AIC_PLACE place) noexcept
{
    UNREFERENCED_PARAMETER(size);
    return place.Memory;
}
template<class P,class PARSE,class CLEANUP,class SEND>
static VOID TaskSend(AIC_WIFI *w,WIFIREQUEST request,const WDI_MESSAGE_HEADER *header,UINT length,
    PARSE parse,CLEANUP cleanup,SEND send)
{
    AIC_FRAME_VALUES seen={};
    PCSTR why="not ready";
    NTSTATUS status=MayWork(w,header);
    seen.Length=length;
    if(NT_SUCCESS(status) && (w->Direct.Send.Task.Id || w->Direct.Send.Done)) {
        why="another one is on its way";
        status=STATUS_DEVICE_BUSY;
    }
    if(NT_SUCCESS(status)) {
        auto p=(P *)ExAllocatePool2(POOL_FLAG_NON_PAGED,sizeof(P),'pciA');
        why="no memory";
        status=STATUS_INSUFFICIENT_RESOURCES;
        if(p) {
            new(AIC_PLACE{p}) P;
            AIC_DIRECT_FRAME f={};
            why="message not understood";
            status=AicTlvStatus(parse(length-sizeof(*header),(const UINT8 *)(header+1),&w->Tlv,p));
            if(NT_SUCCESS(status)) {
                status=send(w,header,*p,f);
                why=NT_SUCCESS(status)?"taken":f.Why;
                f.Seen.Length=length;
                seen=f.Seen;
            }
            cleanup(p);
            p->~P();
            ExFreePool(p);
        }
    }
    AicTraceFrame(why,status,&seen);
    AicComplete(request,header,status,sizeof(*header));
}

/* ---- properties ---- */

static VOID SetListenState(AIC_WIFI *w,WIFIREQUEST request,const WDI_MESSAGE_HEADER *header,UINT length)
{
    AIC_DIRECT &d=w->Direct;
    // Without the radio it is kept for later.
    if(w->Phase!=AicUp || !AicDirectUsable(w)) {
        Reject(request,header,STATUS_DEVICE_NOT_READY);
        return;
    }
    WDI_SET_P2P_LISTEN_STATE_PARAMETERS p;
    const NTSTATUS status=AicTlvStatus(ParseWdiSetP2pListenStateToIhv(length-sizeof(*header),(const UINT8 *)(header+1),&w->Tlv,&p));
    if(NT_SUCCESS(status)) {
        d.CycleMs=p.ListenDuration.CycleDuration;
        d.ListenMs=p.ListenDuration.ListenActiveDuration;
        // Where the system leaves it to us, the station keeps most of the time.
        if(!d.CycleMs || !d.ListenMs || d.ListenMs>d.CycleMs) {
            const BOOLEAN high=p.ListenState==WDI_P2P_LISTEN_STATE_HIGH_AVAILABILITY;
            const BOOLEAN low=p.ListenState==WDI_P2P_LISTEN_STATE_PASSIVE_AVAILABILITY;
            d.CycleMs=high?1000:low?10000:3000;
            d.ListenMs=high?500:300;
        }
        if(p.ListenState==WDI_P2P_LISTEN_STATE_OFF)d.ListenMs=0;
        if(p.Optional.ListenChannel_IsPresent && p.ListenChannel.ChannelNumber &&
            FrequencyOf(p.ListenChannel.ChannelNumber)!=AIC_LISTEN_FREQUENCY)
            AicTraceDirect("another channel to listen on",STATUS_NOT_SUPPORTED,p.ListenChannel.ChannelNumber,0);
        SetAvailability(w);
    }
    CleanupParsedWdiSetP2pListenStateToIhv(&p);
    AicComplete(request,header,status,sizeof(*header));
}
static VOID PutBig(UCHAR *p,UINT16 v,BOOLEAN network)
{
    p[0]=(UCHAR)(network?v:v>>8);
    p[1]=(UCHAR)(network?v>>8:v);
}
static VOID TakeType(UCHAR *out,const WDI_P2P_DEVICE_TYPE &type)
{
    // Whether these numbers are in the order of the element is not documented;
    // no category is above 255.
    const BOOLEAN network=!(type.CategoryID&0xff);
    PutBig(out,type.CategoryID,network);
    RtlCopyMemory(out+2,type.OUI,4);
    PutBig(out+6,type.SubcategoryID,network);
}
template<class L> static ULONG Keep(UCHAR *out,ULONG capacity,const L &elements)
{
    if(elements.ElementCount>capacity) {
        AicTraceDirect("elements left out",STATUS_BUFFER_TOO_SMALL,elements.ElementCount,0);
        return 0;
    }
    if(elements.ElementCount)RtlCopyMemory(out,elements.pElements,elements.ElementCount);
    return elements.ElementCount;
}
static VOID SetAdvertisement(AIC_WIFI *w,WIFIREQUEST request,const WDI_MESSAGE_HEADER *header,UINT length)
{
    AIC_DIRECT &d=w->Direct;
    if(w->Phase!=AicUp || !AicDirectUsable(w)) {
        Reject(request,header,STATUS_DEVICE_NOT_READY);
        return;
    }
    WDI_SET_ADVERTISEMENT_INFORMATION_PARAMETERS p;
    const NTSTATUS status=AicTlvStatus(ParseWdiSetAdvertisementInformationToIhv(length-sizeof(*header),
        (const UINT8 *)(header+1),&w->Tlv,&p));
    if(NT_SUCCESS(status)) {
        const BOOLEAN group=w->Port[1].Station && AicPortUp(&w->Port[1],header->PortId);
        // It comes in parts; what the group has not been given is as for the device.
        if(group && !d.GroupTold) {
            d.Group=d.Own;
            d.GroupTold=TRUE;
        }
        AIC_ADVERTISED &a=group?d.Group:d.Own;
        if(p.Optional.DeviceInformation_IsPresent) {
            const auto &info=p.DeviceInformation;
            a.ConfigMethods=info.DeviceInfoParameters.ConfigurationMethods;
            TakeType(a.DeviceType,info.DeviceInfoParameters.DeviceType);
            a.NameLength=min(info.DeviceName.ElementCount,(UINT32)sizeof(a.Name));
            if(a.NameLength)RtlCopyMemory(a.Name,info.DeviceName.pElements,a.NameLength);
        }
        if(p.Optional.DeviceCapability_IsPresent)
            a.DeviceCapability=p.DeviceCapability.DeviceCapabilityBitmap|AIC_DIRECT_CONCURRENT;
        if(p.Optional.GroupOwnerCapability_IsPresent)a.GroupCapability=p.GroupOwnerCapability.GroupCapabilityBitmap;
        if(p.Optional.SecondaryDeviceTypeList_IsPresent) {
            const auto &list=p.SecondaryDeviceTypeList;
            a.SecondaryCount=min(list.ElementCount,(UINT32)AIC_DIRECT_TYPES);
            for(ULONG i=0;i<a.SecondaryCount;++i)TakeType(a.SecondaryTypes+8*i,list.pElements[i]);
        }
        if(p.Optional.AdditionalIEs_IsPresent) {
            const auto &more=p.AdditionalIEs;
            if(more.Optional.AdditionalProbeResponseIEs_IsPresent)
                a.WpsLength=Keep(a.Wps,sizeof(a.Wps),more.AdditionalProbeResponseIEs);
            if(more.Optional.AdditionalBeaconIEs_IsPresent)
                a.BeaconLength=Keep(a.Beacon,sizeof(a.Beacon),more.AdditionalBeaconIEs);
            if(more.Optional.AdditionalProbeRequestDefaultIEs_IsPresent)
                a.ProbeLength=Keep(a.Probe,sizeof(a.Probe),more.AdditionalProbeRequestDefaultIEs);
        }
        AicTraceDirect(group?"set for the group, its capability and the device's":
            "set for the device, the group capability and its own",STATUS_SUCCESS,a.GroupCapability,a.DeviceCapability);
        AicDirectAdvertise(w);
        AicOwnerElements(w);
    }
    CleanupParsedWdiSetAdvertisementInformationToIhv(&p);
    AicComplete(request,header,status,sizeof(*header));
}
static VOID TaskMode(AIC_WIFI *w,WIFIREQUEST request,const WDI_MESSAGE_HEADER *header,UINT length)
{
    AIC_DIRECT &d=w->Direct;
    AIC_PORT *client=&w->Port[1];
    WDI_TASK_CHANGE_OPERATION_MODE_PARAMETERS p;
    NTSTATUS status=AicTlvStatus(ParseWdiTaskChangeOperationModeToIhv(length-sizeof(*header),
        (const UINT8 *)(header+1),&w->Tlv,&p));
    const ULONG mode=p.OperationMode;
    CleanupParsedWdiTaskChangeOperationModeToIhv(&p);
    const BOOLEAN group=client->Station && AicPortUp(client,header->PortId);
    AicTraceDirect("mode asked for",status,header->PortId,mode);
    if(!NT_SUCCESS(status)) {
    } else if(w->Phase!=AicUp) {
        status=STATUS_DEVICE_NOT_READY;
    } else if(d.Mode.Id) {
        status=STATUS_DEVICE_BUSY;
    } else if(!(group?mode==WDI_OPERATION_MODE_P2P_CLIENT || mode==WDI_OPERATION_MODE_P2P_GO ||
        mode==WDI_OPERATION_MODE_STA:
        AicDirectPortUp(w,header->PortId)?mode==WDI_OPERATION_MODE_P2P_DEVICE:
        mode==WDI_OPERATION_MODE_STA && AicPortUp(w->Port,header->PortId))) {
        status=STATUS_NOT_SUPPORTED;
    }
    const AIC_TASK task=AicTaskOf(WDI_TASK_CHANGE_OPERATION_MODE,header);
    AicComplete(request,header,status,sizeof(*header));
    if(!NT_SUCCESS(status))return;
    // The interface of the group comes and goes with the mode of its port.
    d.Mode=task;
    if(!group || (mode==WDI_OPERATION_MODE_P2P_CLIENT && client->Station->state>=AIC_STA_IDLE &&
        !d.ClientStopping && !ClientStopped(client))) {
        FinishMode(w,NDIS_STATUS_SUCCESS);
        return;
    }
    d.Join=mode==WDI_OPERATION_MODE_P2P_CLIENT;
    d.Owner=mode==WDI_OPERATION_MODE_P2P_GO;
    // The system says everything again for the next group.
    if(AicOwnerStopped(w))d.GroupTold=FALSE;
    // SettleClient does the rest. The owner's interface comes with its group.
    if(!d.Join)StopClient(w);
    if(!d.Owner)AicOwnerStop(w,TRUE);
}
// Asked for before the system sends a request of its own, such as the one for a
// GO negotiation.
static VOID GetDialogToken(AIC_WIFI *w,WIFIREQUEST request)
{
    AIC_DIRECT &d=w->Direct;
    WDI_GET_NEXT_ACTION_FRAME_DIALOG_TOKEN_PARAMETERS p;
    UINT size,capacity;
    auto header=(WDI_MESSAGE_HEADER *)WifiRequestGetInOutBuffer(request,&size,&capacity);
    UINT8 *tlv=nullptr;
    ULONG length=0;
    if(!++d.NextToken)++d.NextToken; // 0 is none
    p.NextDialogToken=d.NextToken;
    NTSTATUS status=AicTlvStatus(GenerateWdiGetNextActionFrameDialogTokenFromIhv(&p,sizeof(*header),&w->Tlv,
        &length,&tlv));
    if(NT_SUCCESS(status) && (length<sizeof(*header) || length>capacity))status=STATUS_BUFFER_TOO_SMALL;
    // The header of the request stays.
    if(NT_SUCCESS(status))RtlCopyMemory(header+1,tlv+sizeof(*header),length-sizeof(*header));
    if(tlv)FreeGenerated(tlv);
    AicTraceDirect("dialog token",status,d.NextToken,0);
    AicComplete(request,header,status,NT_SUCCESS(status)?length:(UINT)sizeof(*header));
}
BOOLEAN AicDirectDispatch(AIC_WIFI *w,USHORT id,WIFIREQUEST request,const WDI_MESSAGE_HEADER *header,UINT length)
{
    if(!w->Direct.Machine)return FALSE;
    switch(id) {
    case WDI_TASK_P2P_DISCOVER:
        TaskDiscover(w,request,header,length);
        return TRUE;
    case WDI_TASK_P2P_SEND_REQUEST_ACTION_FRAME:
        TaskSend<WDI_TASK_P2P_SEND_REQUEST_ACTION_FRAME_PARAMETERS>(w,request,header,length,
            ParseWdiTaskP2pSendRequestActionFrameToIhv,CleanupParsedWdiTaskP2pSendRequestActionFrameToIhv,SendRequest);
        return TRUE;
    case WDI_TASK_P2P_SEND_RESPONSE_ACTION_FRAME:
        TaskSend<WDI_TASK_P2P_SEND_RESPONSE_ACTION_FRAME_PARAMETERS>(w,request,header,length,
            ParseWdiTaskP2pSendResponseActionFrameToIhv,CleanupParsedWdiTaskP2pSendResponseActionFrameToIhv,
            SendResponse);
        return TRUE;
    case WDI_TASK_CHANGE_OPERATION_MODE:
        TaskMode(w,request,header,length);
        return TRUE;
    case WDI_SET_P2P_LISTEN_STATE:
        SetListenState(w,request,header,length);
        return TRUE;
    case WDI_SET_ADVERTISEMENT_INFORMATION:
        SetAdvertisement(w,request,header,length);
        return TRUE;
    case WDI_GET_NEXT_ACTION_FRAME_DIALOG_TOKEN:
        GetDialogToken(w,request);
        return TRUE;
    case WDI_SET_P2P_WPS_ENABLED:
        // Wi-Fi Protected Setup is the system's; its elements come with each task.
        AicComplete(request,header,STATUS_SUCCESS,sizeof(*header));
        return TRUE;
    default:
        return FALSE;
    }
}

/* ---- the group ---- */

VOID AicDirectChannel(AIC_WIFI *w,const AIC_TASK &whom,UINT16 frequency,WDI_P2P_CHANNEL_INDICATE_REASON why)
{
    WDI_INDICATION_P2P_GROUP_OPERATING_CHANNEL_PARAMETERS p;
    aic_p2p_channel channel;
    UINT8 *tlv=nullptr;
    ULONG length=0;
    PutChannel(&channel,frequency);
    RtlCopyMemory(p.Channel.CountryOrRegionString,channel.country,3);
    p.Channel.OperatingClass=channel.operating_class;
    p.Channel.ChannelNumber=channel.number;
    p.APBandInformation.BandID=frequency<5000?WDI_BAND_ID_2400:WDI_BAND_ID_5000;
    p.IndicateReason=why;
    const NDIS_STATUS status=GenerateWdiIndicationP2pGroupOperatingChannelFromIhv(&p,0,&w->Tlv,&length,&tlv);
    AicTraceDirect("channel of the group",status,frequency,why);
    if(status!=NDIS_STATUS_SUCCESS)return;
    AicIndicate(w,WDI_INDICATION_P2P_GROUP_OPERATING_CHANNEL,&whom,FALSE,NDIS_STATUS_SUCCESS,tlv,length);
    FreeGenerated(tlv);
}
VOID AicDirectJoined(AIC_PORT *port)
{
    const AIC_TASK whom={0,port->Link.PortId,0,port->Link.Ihv};
    AicDirectChannel(port->Wifi,whom,port->Link.Frequency,WDI_P2P_CHANNEL_INDICATE_REASON_NEW_CONNECTION);
}

/* ---- WiFiCx ---- */

struct AIC_DEVICE { AIC_WIFI *Wifi; };
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(AIC_DEVICE,DeviceContext)
static EVT_WDF_OBJECT_CONTEXT_CLEANUP DeviceGone;
static VOID DeviceGone(WDFOBJECT object)
{
    AIC_WIFI *w=DeviceContext(object)->Wifi;
    KIRQL irql;
    if(!w)return;
    KeAcquireSpinLock(&w->Lock,&irql);
    if(w->Direct.Device==(WIFIDIRECTDEVICE)object)w->Direct.Device=nullptr;
    KeReleaseSpinLock(&w->Lock,irql);
    AicTraceState("Wi-Fi Direct device","no Wi-Fi Direct device");
}
NTSTATUS AicCreateDirect(WDFDEVICE device,WIFIDIRECT_DEVICE_INIT *init)
{
    auto w=WifiContext(device);
    WDF_OBJECT_ATTRIBUTES attributes;
    WIFIDIRECTDEVICE direct;
    KIRQL irql;
    // Whether the system asks at all, and whether it gets stuck in here, has to
    // be visible.
    NTSTATUS status=!AicDirectUsable(w)?STATUS_NOT_SUPPORTED:w->Phase!=AicUp?STATUS_DEVICE_NOT_READY:STATUS_SUCCESS;
    AicTraceStep("Wi-Fi Direct device asked for",status,w->Phase);
    if(!NT_SUCCESS(status))return status;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes,AIC_DEVICE);
    attributes.EvtCleanupCallback=DeviceGone;
    status=WifiDirectDeviceCreate(init,&attributes,&direct);
    AicTraceStep("Wi-Fi Direct device create",status,0);
    if(NT_SUCCESS(status)) {
        DeviceContext(direct)->Wifi=w;
        status=WifiDirectDeviceInitialize(direct);
    }
    if(NT_SUCCESS(status)) {
        const USHORT port=(USHORT)WifiDirectDeviceGetPortId(direct);
        KeAcquireSpinLock(&w->Lock,&irql);
        w->Direct.Device=direct;
        w->Direct.PortId=port;
        KeReleaseSpinLock(&w->Lock,irql);
    }
    AicTraceStep("Wi-Fi Direct device",status,w->Direct.PortId);
    return status;
}

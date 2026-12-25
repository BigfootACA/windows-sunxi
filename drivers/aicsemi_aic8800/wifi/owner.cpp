/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * The owner of a Wi-Fi Direct group (core/aic_ap), which is also what the
 * mobile hotspot of Windows is. It uses the port and the address of the group's
 * client, so there is one or the other.
 *
 * The system starts and stops it, decides about each association, runs the key
 * handshakes and hands over the keys. What the callbacks have to tell the system
 * waits in News, because some of them run inside a request that has not been
 * answered yet; AicSettleOwner sends it in the order in which it happened.
 */
#include "wifi.h"

enum {
    AIC_OWNER_FREQUENCY = 2437, // where the device listens as well
    AIC_OWNER_MOVE_BEACONS = 5,
    AIC_OWNER_PROBES_MS = 10000,
    AIC_OWNER_FIGURES_MS = 2000,
    // One that does not follow a move gives up after several seconds without beacons, and
    // one that does is long there.
    AIC_OWNER_FOLLOW_MS = 5000,
    AIC_OWNER_ASK_MS = 1000,
    AIC_OWNER_QUESTIONS = 8,
    AIC_OWNER_UNHEARD = 4, // so many of them tell that a client is gone
    AIC_OWNER_COMPARE_MS = 16000, // one reading of the figures for each client, and more
    AIC_OWNER_FIRST_SIGNING = 4, // group keys, by index
    AIC_REFUSED = 1,            // status code: unspecified failure
    AIC_REASON_LEAVING = 3,
    AIC_REASON_INACTIVE = 4,
    AIC_FRAME_HEADER = 24
};

static AIC_WIFI *Owner(void *owner) { return (AIC_WIFI *)owner; }
static AIC_PORT *GroupPort(AIC_WIFI *w) { return &w->Port[1]; }
static BOOLEAN SameMac(const UCHAR *a,const UCHAR *b) { return RtlCompareMemory(a,b,6)==6; }
static AIC_OWNER_CLIENT *Find(AIC_WIFI *w,const UCHAR *mac)
{
    for(auto &c:w->Owner.Clients)
        if(c.Used && SameMac(c.Mac,mac))return &c;
    return nullptr;
}
// The client is gone.
static VOID Clear(AIC_WIFI *w,AIC_OWNER_CLIENT *c)
{
    if(c->Added)AicAdapterPeer(GroupPort(w),c->Mac,FALSE);
    RtlSecureZeroMemory(c,sizeof(*c));
}
static AIC_TASK ToPort(AIC_WIFI *w) { return {0,GroupPort(w)->PortId,0,w->Owner.Ihv}; }
// Written by the threads that send.
static ULONG Counted(volatile LONG *n) { return (ULONG)InterlockedCompareExchange(n,0,0); }
static VOID TellQueues(AIC_WIFI *w,PCSTR when)
{
    auto &q=GroupPort(w)->Queues;
    AicTraceQueues(when,Counted(&q.Advances),Counted(&q.Packets),Counted(&q.Skipped));
}

/* ---- what the system is told ---- */

// Takes over tlv.
static VOID Tell(AIC_WIFI *w,USHORT id,const AIC_TASK &whom,BOOLEAN completion,NDIS_STATUS status,UINT8 *tlv,ULONG length)
{
    AIC_OWNER &o=w->Owner;
    if(o.NewsCount==AIC_OWNER_NEWS) {
        AicTraceFailure("group news lost",id,0);
        if(tlv)FreeGenerated(tlv);
        return;
    }
    o.News[o.NewsCount++]={id,completion,whom,status,tlv,length};
}
static VOID SendNews(AIC_WIFI *w)
{
    AIC_OWNER &o=w->Owner;
    for(ULONG i=0;i<o.NewsCount;++i) {
        auto &n=o.News[i];
        if(AicPortUp(GroupPort(w),n.Whom.PortId))
            AicIndicate(w,n.Id,&n.Whom,n.Completion,n.Status,n.Tlv,n.Length);
        if(n.Tlv)FreeGenerated(n.Tlv);
    }
    o.NewsCount=0;
}
static VOID TellRequest(AIC_WIFI *w,const UCHAR *mac,BOOLEAN again,const UCHAR *frame,ULONG length)
{
    WDI_INDICATION_AP_ASSOCIATION_REQUEST_PARAMETERS p;
    UINT8 *tlv=nullptr;
    ULONG size=0;
    auto &i=p.IncomingRequestInfo;
    RtlCopyMemory(i.AssocRequestParams.PeerMacAddress.Address,mac,6);
    i.AssocRequestParams.IsReassociationRequest=again;
    i.AssocRequestFrame.SimpleAssign((UINT8 *)frame+AIC_FRAME_HEADER,length-AIC_FRAME_HEADER);
    const NDIS_STATUS status=GenerateWdiIndicationApAssociationRequestReceivedFromIhv(&p,0,&w->Tlv,&size,&tlv);
    if(status!=NDIS_STATUS_SUCCESS) {
        AicTraceFailure("association request",0,(ULONG)status);
        return;
    }
    Tell(w,WDI_INDICATION_AP_ASSOCIATION_REQUEST_RECEIVED,ToPort(w),FALSE,NDIS_STATUS_SUCCESS,tlv,size);
}
static VOID TellAnswered(AIC_WIFI *w,const AIC_TASK &task,const aic_ap_association *a)
{
    WDI_INDICATION_SEND_AP_ASSOCIATION_RESPONSE_COMPLETE_PARAMETERS p;
    const USHORT frequency=w->Owner.Machine->config.channel.channel.frequency;
    UINT8 *tlv=nullptr;
    ULONG size=0;
    auto &r=p.AssocResponseResult;
    // How it went is the status of the indication.
    RtlCopyMemory(r.PeerMACAddress.Address,a->mac,6);
    r.IsReassociationRequest=a->reassociation;
    r.IsReAssociationResponse=a->reassociation;
    r.AuthAlgorithm=a->sae?WDI_AUTH_ALGO_WPA3_SAE:
        w->Owner.Protected?WDI_AUTH_ALGO_RSNA_PSK:WDI_AUTH_ALGO_80211_OPEN;
    r.UnicastCipherAlgorithm=w->Owner.Protected?WDI_CIPHER_ALGO_CCMP:WDI_CIPHER_ALGO_NONE;
    r.MulticastCipherAlgorithm=r.UnicastCipherAlgorithm;
    if(a->response_length>AIC_FRAME_HEADER)
        p.AssocResponseFrame.SimpleAssign((UINT8 *)a->response+AIC_FRAME_HEADER,(UINT32)a->response_length-AIC_FRAME_HEADER);
    // The key handshake sends the RSN element of the beacon. Despite the name, this
    // is the body from the timestamp on, as other drivers give it, not only elements.
    p.BeaconIEs.SimpleAssign((UINT8 *)a->beacon,(UINT32)a->beacon_length);
    WDI_PHY_TYPE phy=a->vht?WDI_PHY_TYPE_VHT:a->ht?WDI_PHY_TYPE_HT:frequency<5000?WDI_PHY_TYPE_ERP:WDI_PHY_TYPE_OFDM;
    p.ActivePhyList.SimpleAssign(&phy,1);
    const NDIS_STATUS status=GenerateWdiIndicationSendApAssociationResponseCompleteFromIhv(&p,0,&w->Tlv,&size,&tlv);
    if(status!=NDIS_STATUS_SUCCESS)AicTraceFailure("association response",0,(ULONG)status);
    else AicTraceDirect("client told",STATUS_SUCCESS,(ULONG)a->beacon_length,(ULONG)a->response_length);
    Tell(w,WDI_INDICATION_SEND_AP_ASSOCIATION_RESPONSE_COMPLETE,task,TRUE,
        a->ok && status==NDIS_STATUS_SUCCESS?NDIS_STATUS_SUCCESS:NDIS_STATUS_FAILURE,tlv,size);
}
// Rates and quality are what the kind of link allows: nobody has measured yet.
static VOID TellLink(AIC_WIFI *w,const aic_ap_association *a)
{
    static const UINT32 widths[]={20,40,80};
    enum { NOMINAL_RSSI = -50 };
    const aic_ap_channel &on=w->Owner.Machine->config.channel;
    WDI_INDICATION_LINK_STATE_CHANGE_PARAMETERS p;
    WDI_LINK_INFO_CONTAINER link;
    UINT8 *tlv=nullptr;
    ULONG size=0;
    auto &c=p.LinkStateChangeParameters;
    RtlCopyMemory(c.PeerMACAddress.Address,a->mac,6);
    c.TxLinkSpeed=c.RxLinkSpeed=aic_link_rate((uint8_t)(a->vht?AIC_MODE_VHT:a->ht?AIC_MODE_HT:0),on.width);
    c.LinkQuality=(UINT8)aic_link_quality(NOMINAL_RSSI);
    link.LinkID=0;
    RtlCopyMemory(link.LocalLinkMACAddress.Address,GroupPort(w)->Identity.mac,6);
    RtlCopyMemory(link.PeerLinkMACAddress.Address,a->mac,6);
    link.ChannelNumber=aic_channel_number(on.channel.frequency);
    link.BandId=on.channel.frequency<5000?WDI_BAND_ID_2400:WDI_BAND_ID_5000;
    link.RSSI=NOMINAL_RSSI;
    link.Bandwidth=widths[min((ULONG)on.width,(ULONG)ARRAYSIZE(widths)-1)];
    p.LinkInfo.SimpleAssign(&link,1);
    const NDIS_STATUS status=GenerateWdiIndicationLinkStateChangeFromIhv(&p,0,&w->Tlv,&size,&tlv);
    if(status!=NDIS_STATUS_SUCCESS) {
        AicTraceFailure("client's link state",0,(ULONG)status);
        return;
    }
    AicTraceDirect("client's link state",STATUS_SUCCESS,c.TxLinkSpeed,0);
    Tell(w,WDI_INDICATION_LINK_STATE_CHANGE,ToPort(w),FALSE,NDIS_STATUS_SUCCESS,tlv,size);
}
static VOID TellLeft(AIC_WIFI *w,const UCHAR *mac,USHORT reason,BOOLEAN local)
{
    WDI_INDICATION_DISASSOCIATION_PARAMETERS p;
    UCHAR frame[2]={(UCHAR)reason,(UCHAR)(reason>>8)};
    UINT8 *tlv=nullptr;
    ULONG size=0;
    auto &d=p.DisconnectIndicationParameters;
    RtlCopyMemory(d.MacAddress.Address,mac,6);
    if(local) {
        d.DisassociationWABIReason=WDI_ASSOC_STATUS_DISASSOCIATED_BY_HOST;
    } else if(reason==AIC_REASON_INACTIVE) {
        d.DisassociationWABIReason=WDI_ASSOC_STATUS_DISASSOCIATE_UNABLE_TO_MAINTAIN;
    } else {
        d.DisassociationWABIReason=WDI_ASSOC_STATUS_PEER_DEAUTHENTICATED;
        p.DeauthFrame.SimpleAssign(frame,sizeof(frame));
        p.Optional.DeauthFrame_IsPresent=1;
    }
    const NDIS_STATUS status=GenerateWdiIndicationDisassociationFromIhv(&p,0,&w->Tlv,&size,&tlv);
    if(status!=NDIS_STATUS_SUCCESS) {
        AicTraceFailure("group farewell",0,(ULONG)status);
        return;
    }
    Tell(w,WDI_INDICATION_DISASSOCIATION,ToPort(w),FALSE,NDIS_STATUS_SUCCESS,tlv,size);
}
// The group has ended, and it was not the system that ended it.
static VOID TellStopped(AIC_WIFI *w)
{
    WDI_INDICATION_STOP_AP_PARAMETERS p;
    UINT8 *tlv=nullptr;
    ULONG size=0;
    p.Reason=WDI_STOP_AP_REASON_CHANNEL_NOT_AVAILABLE; // the nearest of the few there are
    const NDIS_STATUS status=GenerateWdiIndicationStopApFromIhv(&p,0,&w->Tlv,&size,&tlv);
    if(status!=NDIS_STATUS_SUCCESS)AicTraceFailure("end of the group",0,(ULONG)status);
    else Tell(w,WDI_INDICATION_STOP_AP,ToPort(w),FALSE,NDIS_STATUS_SUCCESS,tlv,size);
}
static VOID Finish(AIC_WIFI *w,AIC_TASK *task,USHORT id,NDIS_STATUS status)
{
    if(task->Id)Tell(w,id,*task,TRUE,status,nullptr,0);
    task->Id=0;
}
// The system does the arithmetic of SAE. frame: the client's, from the algorithm number on.
static VOID TellSae(AIC_WIFI *w,const UCHAR *mac,WDI_SAE_INDICATION_TYPE type,const UCHAR *frame,ULONG length,
    WDI_SAE_STATUS result)
{
    ULONG size;
    UINT8 *tlv=AicSaeMessage(w,mac,type,frame,length,result,&size);
    if(tlv)Tell(w,WDI_INDICATION_SAE_AUTH_PARAMS_NEEDED,ToPort(w),FALSE,NDIS_STATUS_SUCCESS,tlv,size);
}

/* ---- keys ---- */

// 4 and 5 sign management frames to everybody, 1 to 3 are for data.
static BOOLEAN ForManagement(ULONG id) { return id>=AIC_OWNER_FIRST_SIGNING; }
static UCHAR SuiteOf(ULONG id) { return (UCHAR)(ForManagement(id)?AIC_SUITE_BIP_CMAC:AIC_SUITE_CCMP); }
// The request that waits for this key; mac nullptr: a group key.
static VOID EndKey(AIC_WIFI *w,const UCHAR *mac,UCHAR index,NTSTATUS status)
{
    for(auto &r:GroupPort(w)->KeyRequests) {
        if(!r.Request || !(mac?r.Pairwise && SameMac(r.Peer,mac):r.Groups&1u<<index))continue;
        if(mac)r.Pairwise=FALSE;
        else r.Groups&=(UCHAR)~(1u<<index);
        --r.Pending;
        if(!NT_SUCCESS(status))r.Status=status;
        return;
    }
}
static NTSTATUS OwnerStatus(int result)
{
    switch(result) {
    case AIC_AP_OK: return STATUS_SUCCESS;
    case AIC_AP_E_PARAMETER: return STATUS_INVALID_PARAMETER;
    case AIC_AP_E_BUSY: return STATUS_DEVICE_BUSY;
    default: return STATUS_INVALID_DEVICE_STATE;
    }
}
static NTSTATUS RefuseKey(int type,ULONG cipher,ULONG id,NTSTATUS status)
{
    AicTraceDirect("key of the group refused, type and cipher",status,(ULONG)type,cipher);
    AicTraceDirect("key of the group refused, index",status,id,0);
    return status;
}
NTSTATUS AicOwnerAddKey(AIC_WIFI *w,AIC_KEY_REQUEST *waiting,const WDI_SET_ADD_CIPHER_KEYS_CONTAINER &e)
{
    AIC_OWNER &o=w->Owner;
    const int type=e.CipherKeyTypeInfo.KeyType;
    const UCHAR *mac=e.PeerMacAddress.Address;
    const BOOLEAN peer=e.Optional.PeerMacAddress_IsPresent && !(mac[0]&1);
    const BOOLEAN pairwise=type==WDI_CIPHER_KEY_TYPE_PAIRWISE_KEY || (type==WDI_CIPHER_KEY_TYPE_NONE && peer);
    const UINT32 id=e.Optional.CipherKeyID_IsPresent?e.CipherKeyID.CipherKeyID:0;
    const ULONG cipher=(ULONG)e.CipherKeyTypeInfo.CipherAlgorithm;
    const BOOLEAN signing=type==WDI_CIPHER_KEY_TYPE_IGTK;
    const auto &given=signing?e.BIPKey:e.CCMPKey;
    if(!pairwise && !signing && type!=WDI_CIPHER_KEY_TYPE_GROUP_KEY && type!=WDI_CIPHER_KEY_TYPE_NONE)
        return RefuseKey(type,cipher,id,STATUS_NOT_SUPPORTED);
    if(signing?e.CipherKeyTypeInfo.CipherAlgorithm!=WDI_CIPHER_ALGO_BIP || !e.Optional.BIPKey_IsPresent:
        e.CipherKeyTypeInfo.CipherAlgorithm!=WDI_CIPHER_ALGO_CCMP || !e.Optional.CCMPKey_IsPresent)
        return RefuseKey(type,cipher,id,STATUS_NOT_SUPPORTED);
    if(given.ElementCount!=AIC_KEY_SIZE || (pairwise?id!=0 || !peer || waiting->Pairwise:
        !id || id>=AIC_AP_GROUP_KEYS || ForManagement(id)!=signing || waiting->Groups&1u<<id))
        return RefuseKey(type,cipher,id,STATUS_INVALID_PARAMETER);
    if(signing && o.Protected<AIC_AP_TRANSITION)return RefuseKey(type,cipher,id,STATUS_INVALID_DEVICE_STATE);
    const UCHAR *key=given.pElements;
    AIC_OWNER_CLIENT *c=pairwise?Find(w,mac):nullptr;
    if(pairwise && (!c || !c->Known))return RefuseKey(type,cipher,id,STATUS_INVALID_DEVICE_STATE);
    UCHAR *known=pairwise?c->Key:o.GroupKeys[id];
    UCHAR &has=pairwise?c->HasKey:o.HasGroupKey[id];
    if(has && RtlCompareMemory(known,key,AIC_KEY_SIZE)==AIC_KEY_SIZE) {
        // Using it again from the start would let old frames through.
        AicTraceKey("known already",pairwise,(UCHAR)id,0,STATUS_SUCCESS);
        return STATUS_SUCCESS;
    }
    if(o.Clearing)return STATUS_INVALID_DEVICE_STATE;
    if(!pairwise && o.Restart) {
        // The group is just starting again, see RestoreKeys.
        has=1;
        RtlCopyMemory(known,key,AIC_KEY_SIZE);
        AicTraceKey("kept for the start",FALSE,(UCHAR)id,0,STATUS_SUCCESS);
        return STATUS_SUCCESS;
    }
    // As for the station: the first key has to be known here before a frame can
    // come with it, a later one takes over when the firmware has it.
    const BOOLEAN first=!has;
    if(pairwise) {
        waiting->Pairwise=TRUE;
        RtlCopyMemory(waiting->Peer,mac,6);
    } else {
        waiting->Groups|=(UCHAR)(1u<<id);
    }
    ++waiting->Pending;
    if(pairwise && first)AicDataClientKey(&GroupPort(w)->Path,c->Station);
    has=first?1:2;
    RtlCopyMemory(known,key,AIC_KEY_SIZE);
    const int result=aic_ap_add_key(o.Machine,pairwise?mac:nullptr,(uint8_t)id,SuiteOf(id),key,AIC_KEY_SIZE);
    if(result!=AIC_AP_OK) {
        has=0;
        EndKey(w,pairwise?mac:nullptr,(UCHAR)id,OwnerStatus(result));
    }
    AicTraceKey(first?"first":"next",pairwise,(UCHAR)id,0,OwnerStatus(result));
    return OwnerStatus(result);
}

/* ---- the machine's callbacks ---- */

static int MachineSend(void *owner,uint16_t id,uint16_t confirm,const uint8_t *payload,size_t length)
{
    return aic_share_send(&Owner(owner)->Share,AicClientOwner,id,confirm,payload,length);
}
static uint32_t MachineNow(void *owner)
{
    UNREFERENCED_PARAMETER(owner);
    return (uint32_t)AicMilliseconds();
}
static void MachineTimer(void *owner,uint32_t delay)
{
    Owner(owner)->Owner.TimerArmed=delay!=0;
    Owner(owner)->Owner.TimerAt=AicMilliseconds()+delay;
}
// For the log: the farewells, and our questions whether a client is still the same (SA Query).
static VOID TellFrame(const aic_ap_frame *f,BOOLEAN sent)
{
    enum { DISASSOCIATION=0xa0, DEAUTHENTICATION=0xc0, ACTION=0xd0, SA_QUERY=8 };
    const UCHAR kind=f->frame[0];
    const NTSTATUS status=sent?STATUS_SUCCESS:STATUS_UNSUCCESSFUL;
    if(kind==DEAUTHENTICATION || kind==DISASSOCIATION)
        AicTraceDirect("farewell, station and whether protected",status,f->station,f->robust!=0);
    else if(kind==ACTION && f->length>AIC_FRAME_HEADER && f->frame[AIC_FRAME_HEADER]==SA_QUERY)
        AicTraceDirect("SA Query frame, station and whether protected",status,f->station,f->robust!=0);
}
static int MachineFrame(void *owner,const aic_ap_frame *f)
{
    const BOOLEAN sent=AicDataSendGroupFrame(&GroupPort(Owner(owner))->Path,f->vif,f->station,f->no_cck,f->robust!=0,
        f->token,f->frame,(ULONG)f->length);
    TellFrame(f,sent);
    return sent;
}
static int MachineChooseKey(void *owner,uint8_t station,const uint8_t *mac,uint32_t token)
{
    AIC_WIFI *w=Owner(owner);
    return AicDataChooseKey(&GroupPort(w)->Path,w->Owner.Machine->vif,station,mac,token);
}
static void MachineSae(void *owner,const uint8_t *mac,uint16_t transaction,const uint8_t *body,size_t length)
{
    AicTraceDirect("SAE of a client, 1 commit or 2 confirm, and bytes",STATUS_SUCCESS,transaction,(ULONG)length);
    TellSae(Owner(owner),mac,transaction==AIC_SAE_COMMIT?WDI_SAE_INDICATION_TYPE_COMMIT_FRAME:
        WDI_SAE_INDICATION_TYPE_CONFIRM_FRAME,body,(ULONG)length,WDI_SAE_STATUS_SUCCESS);
}
static void MachineSaeEnded(void *owner,const uint8_t *mac)
{
    AIC_WIFI *w=Owner(owner);
    AicTraceDirect("SAE of a client has ended",STATUS_SUCCESS,w->Owner.Machine->stop_requested,0);
    // With the group, the system forgets everybody anyway.
    if(!w->Owner.Machine->stop_requested)
        TellSae(w,mac,WDI_SAE_INDICATION_TYPE_ERROR,nullptr,0,WDI_SAE_STATUS_FAILURE);
}
static void MachineStarted(void *owner,int status)
{
    Owner(owner)->Owner.Started=TRUE;
    Owner(owner)->Owner.Status=status;
}
static void MachineStopped(void *owner) { Owner(owner)->Owner.Stopped=TRUE; }
static void MachineFailed(void *owner,int reason,uint32_t detail)
{
    AicTraceFailure("group owner",reason,detail);
    Owner(owner)->Owner.Stopped=TRUE;
    Owner(owner)->Direct.Failed=TRUE; // the firmware is gone
}
static void MachinePeer(void *owner,const aic_ap_peer *peer,int present)
{
    auto w=Owner(owner);
    AIC_OWNER &o=w->Owner;
    AIC_PATH *path=&GroupPort(w)->Path;
    AicTraceDirect(peer->group?"group entry":"client entry",STATUS_SUCCESS,peer->station,present!=0);
    // It decides how long a dozing client is given to hear the farewell.
    if(present && !peer->group)
        for(const auto &s:o.Machine->stations)
            if(s.known && s.index==peer->station)
                AicTraceDirect("client's listen interval, beacons",STATUS_SUCCESS,s.index,s.listen_interval);
    AIC_OWNER_CLIENT *c=peer->group?nullptr:Find(w,peer->mac);
    if(c) {
        c->Known=present!=0;
        c->Station=peer->station;
    }
    if(!present) {
        AicDataRemoveClient(path,peer->station);
        return;
    }
    const aic_ap_station *s=peer->group?nullptr:aic_ap_find(o.Machine,peer->mac);
    AicDataAddClient(path,o.Machine->vif,peer->station,peer->group?nullptr:peer->mac,peer->qos,
        s?s->request.uapsd_queues:(UCHAR)0,peer->asleep);
    if(peer->group) {
        o.GroupStation=peer->station;
        if(!o.Protected)AicDataClientPort(path,peer->station,TRUE);
    }
}
// For the log. What a client claims does not tell whether it follows to another band: of two
// that claim extended channel switching (bit 2) and both bands, one does not.
static VOID TellClaims(const UCHAR *frame,size_t length,BOOLEAN again)
{
    const size_t fixed=AIC_FRAME_HEADER+(again?10u:4u);
    size_t size=0,classes=0;
    if(length<=fixed)return;
    const uint8_t *c=aic_element(frame+fixed,length-fixed,AIC_ELEMENT_CLASSES,&classes);
    BOOLEAN low=FALSE,high=FALSE;
    for(size_t i=0;c && i<classes && (!i || (c[i] && c[i]!=130));++i) { // up to a delimiter
        if(c[i]>=81 && c[i]<=84)low=TRUE;
        if(c[i]>=115 && c[i]<130)high=TRUE;
    }
    const uint8_t *e=aic_element(frame+fixed,length-fixed,AIC_ELEMENT_CAPABILITIES,&size);
    AicTraceDirect("client's extended capabilities, how many and the first",STATUS_SUCCESS,(ULONG)size,size?e[0]:0);
    AicTraceDirect("client's operating classes, how many and 1: 2.4 GHz, 2: 5 GHz",STATUS_SUCCESS,
        (ULONG)classes,(low?1u:0u)|(high?2u:0u));
}
static void MachineRequest(void *owner,const uint8_t *mac,int again,const uint8_t *frame,size_t length)
{
    auto w=Owner(owner);
    AIC_OWNER &o=w->Owner;
    AIC_OWNER_CLIENT *c=Find(w,mac);
    // One that the system has never answered leaves its place behind.
    for(auto &e:o.Clients)
        if(!c && (!e.Used || !aic_ap_find(o.Machine,e.Mac)))c=&e;
    AicTraceDirect("association request",c?STATUS_SUCCESS:STATUS_INSUFFICIENT_RESOURCES,(ULONG)length,again!=0);
    if(!c)return; // the machine gives up after a while
    Clear(w,c);
    c->Used=TRUE;
    RtlCopyMemory(c->Mac,mac,6);
    TellClaims(frame,length,again!=0);
    TellRequest(w,mac,again!=0,frame,(ULONG)length);
}
static void MachineAssociated(void *owner,const aic_ap_association *a)
{
    auto w=Owner(owner);
    AIC_OWNER_CLIENT *c=Find(w,a->mac);
    AicTraceDirect(a->ok?"client associated":"client not associated",a->ok?STATUS_SUCCESS:STATUS_UNSUCCESSFUL,
        a->station,a->status);
    if(a->ok)AicTraceDirect("client uses SAE, and protected management frames",STATUS_SUCCESS,a->sae,a->mfp);
    if(!c)return;
    if(a->ok) {
        // Before the system sends the first key message.
        c->Added=w->PeerQueues;
        AicAdapterPeer(GroupPort(w),a->mac,TRUE);
    }
    if(c->Answer.Id)TellAnswered(w,c->Answer,a);
    if(a->ok && w->GroupLinkState)TellLink(w,a);
    c->Answer.Id=0;
    if(!a->ok)Clear(w,c);
    else if(!w->Owner.Protected)c->Opening=TRUE;
}
static void MachineLeft(void *owner,const uint8_t *mac,uint16_t reason,int local)
{
    auto w=Owner(owner);
    AicTraceDirect("client left",STATUS_SUCCESS,reason,local!=0);
    TellQueues(w,"client left");
    if(AIC_OWNER_CLIENT *c=Find(w,mac)) {
        if(c->Opening)EndKey(w,mac,0,STATUS_DEVICE_NOT_CONNECTED);
        Clear(w,c);
    }
    TellLeft(w,mac,reason,local!=0);
}
static void MachineKey(void *owner,const uint8_t *mac,uint8_t index,int ok)
{
    auto w=Owner(owner);
    AIC_OWNER &o=w->Owner;
    const NTSTATUS status=ok?STATUS_SUCCESS:STATUS_UNSUCCESSFUL;
    AIC_OWNER_CLIENT *c=mac?Find(w,mac):nullptr;
    AicTraceKey("installed",mac!=nullptr,index,0,status);
    if(!mac && !ok && o.Restart) {
        // The next half installs it, see RestoreKeys.
        EndKey(w,nullptr,index,STATUS_SUCCESS);
        return;
    }
    if(!mac) {
        o.HasGroupKey[index]=ok!=0;
        // Data to everybody needs a key for data: with one for signing only, it would leave in clear.
        if(ok && !ForManagement(index))AicDataClientPort(&GroupPort(w)->Path,o.GroupStation,TRUE);
    } else if(c && ok) {
        if(c->HasKey==2)AicDataClientKey(&GroupPort(w)->Path,c->Station);
        c->HasKey=1;
        c->Opening=TRUE; // the answer waits for the port
        return;
    } else if(c) {
        c->HasKey=0;
    }
    EndKey(w,mac,index,status);
}
static void MachineMoved(void *owner,int ok)
{
    AIC_OWNER &o=Owner(owner)->Owner;
    // Our own end is no refusal of the channel.
    (ok?o.Moved:o.Machine->stop_requested?o.Cut:o.Astray)=TRUE;
    AicTraceDirect("group moved",ok?STATUS_SUCCESS:STATUS_UNSUCCESSFUL,o.Machine->config.channel.channel.frequency,0);
}
static void MachineDoze(void *owner,uint8_t station,int dozing)
{
    for(auto &c:Owner(owner)->Owner.Clients)
        if(c.Used && c.Known && c.Station==station)c.Dozing=dozing!=0;
    AicDataDoze(&GroupPort(Owner(owner))->Path,station,dozing!=0);
}
static void MachineRelease(void *owner,uint8_t station,int automatic,unsigned count)
{
    AicDataRelease(&GroupPort(Owner(owner))->Path,station,automatic!=0,count);
}
static void MachineOnChannel(void *owner,int on) { AicDataPause(&GroupPort(Owner(owner))->Path,!on); }
static void MachineOnAir(void *owner,int which,const uint8_t *frame,size_t length)
{
    UNREFERENCED_PARAMETER(owner);
    AicTraceAir(which==AIC_AP_PROBE_IES?"probe response":"beacon",frame,(ULONG)length);
}
static VOID CountAnswers(AIC_WIFI *w,UCHAR station,const aic_station_info *info);
static void MachineStation(void *owner,uint8_t station,const aic_station_info *info)
{
    AIC_WIFI *w=Owner(owner);
    const BOOLEAN old=w->Owner.OldFigures;
    w->Owner.OldFigures=FALSE;
    if(!info)return;
    if(!old)CountAnswers(w,station,info);
    // The firmware's counters run on; the log shows them as they are.
    AIC_LINK_VALUES values={};
    values.Rssi=info->rssi;
    values.TxRate=info->tx_rate*100;
    values.TxFailed=info->tx_failed;
    values.AckFailed=info->ack_failed;
    values.AckSucceeded=info->ack_succeeded;
    values.ChannelTime=info->channel_time;
    values.ChannelBusy=info->channel_busy;
    values.TxFormat=info->format;
    values.TxWidth=info->width;
    AicTraceClient(station,&values);
}
static const aic_ap_ops *Operations()
{
    static aic_ap_ops ops;
    ops.send=MachineSend;
    ops.now=MachineNow;
    ops.set_timer=MachineTimer;
    ops.send_frame=MachineFrame;
    ops.choose_key=MachineChooseKey;
    ops.started=MachineStarted;
    ops.stopped=MachineStopped;
    ops.failed=MachineFailed;
    ops.peer=MachinePeer;
    ops.association_request=MachineRequest;
    ops.association_done=MachineAssociated;
    ops.left=MachineLeft;
    ops.key_done=MachineKey;
    ops.moved=MachineMoved;
    ops.sleeping=MachineDoze;
    ops.release=MachineRelease;
    ops.on_channel=MachineOnChannel;
    ops.on_air=MachineOnAir;
    ops.station_info=MachineStation;
    ops.sae=MachineSae;
    ops.sae_ended=MachineSaeEnded;
    return &ops;
}

/* ---- held frames ---- */

static USHORT TakeHeld(PVOID owner,UCHAR station,UCHAR priority)
{
    return aic_ap_take(((AIC_PORT *)owner)->Wifi->Owner.Machine,station,priority);
}
VOID AicOwnerFrames(AIC_WIFI *w)
{
    AIC_PATH *path=&GroupPort(w)->Path;
    UCHAR station,priority,mac[6];
    if(AicOwnerStopped(w))return;
    while(AicDataTakeGroupFrame(path,&w->Direct.Frame)) {
        aic_ap_on_frame(w->Owner.Machine,w->Direct.Frame.Bytes,w->Direct.Frame.Length);
        SendNews(w);
    }
    if(AicDataTakeStray(path,mac))aic_ap_on_stray(w->Owner.Machine,mac);
    while(AicDataCountHeld(path,&station,&priority))aic_ap_queue(w->Owner.Machine,station,priority);
    AicDataServe(path,TakeHeld);
}

/* ---- start and stop ---- */

// The old chips have eight entries for everything, group frames included.
UCHAR AicOwnerClients(const AIC_WIFI *w)
{
    return w->Data.StationLimit<=AIC_REMOTE_STA_OLD?(UCHAR)4:(UCHAR)8;
}

NTSTATUS AicOwnerCreate(AIC_WIFI *w)
{
    AIC_OWNER &o=w->Owner;
    if(!o.Machine)o.Machine=(aic_ap *)ExAllocatePool2(POOL_FLAG_NON_PAGED,sizeof(*o.Machine),'aciA');
    if(!o.Machine)return STATUS_INSUFFICIENT_RESOURCES;
    auto machine=o.Machine;
    RtlSecureZeroMemory(machine,sizeof(*machine)); // stopped
    RtlSecureZeroMemory(&o,sizeof(o));
    o.Machine=machine;
    return STATUS_SUCCESS;
}
VOID AicOwnerFree(AIC_WIFI *w)
{
    AIC_OWNER &o=w->Owner;
    if(!o.Machine)return;
    for(ULONG i=0;i<o.NewsCount;++i)
        if(o.News[i].Tlv)FreeGenerated(o.News[i].Tlv);
    // Both have held keys.
    RtlSecureZeroMemory(o.Machine,sizeof(*o.Machine));
    ExFreePool(o.Machine);
    RtlSecureZeroMemory(&o,sizeof(o));
}
BOOLEAN AicOwnerStopped(const AIC_WIFI *w)
{
    const aic_ap *m=w->Owner.Machine;
    return !m || m->state==AIC_AP_STOPPED || m->state==AIC_AP_FAILED;
}
static VOID SendAway(AIC_WIFI *w,const UCHAR *who,USHORT reason,ULONG station)
{
    // A copy: the entry goes away on the way.
    UCHAR mac[6];
    RtlCopyMemory(mac,who,6);
    AicTraceDirect("client sent away, reason",OwnerStatus(aic_ap_disconnect(w->Owner.Machine,mac,reason)),station,reason);
}
// Until it has confirmed the farewell, or the machine has waited long enough.
static BOOLEAN ClientLeaves(const AIC_WIFI *w)
{
    const aic_ap *m=w->Owner.Machine;
    if(m->state!=AIC_AP_RUNNING)return FALSE;
    for(auto &s:m->stations)if(s.state==AIC_PEER_LEAVING && s.armed)return TRUE;
    return FALSE;
}
BOOLEAN AicOwnerParts(const AIC_WIFI *w)
{
    return !AicOwnerStopped(w) && (w->Owner.Clearing || w->Owner.EndingAt || ClientLeaves(w) ||
        (w->Owner.Machine->stop_requested && !w->Owner.Restart));
}
BOOLEAN AicOwnerServes(const AIC_WIFI *w)
{
    if(AicOwnerStopped(w))return FALSE;
    for(const auto &c:w->Owner.Clients)if(c.Used && c.Known)return TRUE;
    return FALSE;
}
// The end of the machine takes all entries from the firmware at once. A client whose
// farewell is still on its way then takes the group for present until it misses the
// beacons, for seconds. So each gets one of its own, and the end waits for them.
VOID AicOwnerStop(AIC_WIFI *w,BOOLEAN asked)
{
    AIC_OWNER &o=w->Owner;
    o.Restart=FALSE; // the end that is under way is the last
    if(AicOwnerStopped(w))return;
    if(asked)o.Asked=TRUE;
    if(o.Clearing && w->Phase==AicUp)return; // it ends by itself, soon
    if(o.Machine->stop_requested || o.EndingAt)return;
    if(o.Machine->state==AIC_AP_RUNNING)
        for(auto &c:o.Clients)if(c.Used && c.Known)SendAway(w,c.Mac,AIC_REASON_LEAVING,c.Station);
    if(ClientLeaves(w))o.EndingAt=AicMilliseconds();
    else aic_ap_stop(o.Machine);
}
VOID AicOwnerSent(AIC_WIFI *w,ULONG token,BOOLEAN acknowledged)
{
    if(ClientLeaves(w))AicTraceDirect("frame to a client while one leaves, heard",STATUS_SUCCESS,acknowledged,0);
    aic_ap_on_sent(w->Owner.Machine,token,acknowledged);
}
static VOID SettleEnd(AIC_WIFI *w)
{
    AIC_OWNER &o=w->Owner;
    if(!o.EndingAt || ClientLeaves(w))return;
    const ULONG waited=(ULONG)(AicMilliseconds()-o.EndingAt);
    o.EndingAt=0;
    if(AicOwnerStopped(w) || o.Machine->stop_requested)return;
    AicTraceDirect("waited for the clients before the end of the group, ms",STATUS_SUCCESS,waited,0);
    aic_ap_stop(o.Machine);
}
VOID AicOwnerLost(AIC_WIFI *w)
{
    if(!AicOwnerStopped(w))aic_ap_on_bus_error(w->Owner.Machine);
    w->Owner.TimerArmed=FALSE;
}
VOID AicOwnerForget(AIC_WIFI *w)
{
    // Nobody is left to be told.
    w->Owner.Start.Id=w->Owner.Stop.Id=0;
    for(auto &c:w->Owner.Clients)c.Answer.Id=0;
    AicOwnerStop(w,TRUE);
}
VOID AicOwnerElements(AIC_WIFI *w)
{
    AIC_OWNER &o=w->Owner;
    if(!o.Machine || o.Clearing || (!o.Start.Id && AicOwnerStopped(w) && !o.Restart))return;
    for(int which=AIC_AP_BEACON_IES;which<=AIC_AP_PROBE_IES;++which) {
        UCHAR elements[AIC_AP_IES];
        const ULONG length=AicDirectGroupElements(w,which==AIC_AP_PROBE_IES,elements,sizeof(elements));
        const int result=aic_ap_set_ies(o.Machine,which,elements,length);
        AicTraceDirect(which==AIC_AP_PROBE_IES?"group's answers":"group's beacon",OwnerStatus(result),length,0);
    }
}
// link: the channel of the station if the group is to share it, else nullptr.
static BOOLEAN Pick(AIC_WIFI *w,UINT16 frequency,const aic_ap_channel *link,aic_ap_channel *out)
{
    const ULONG width=min((ULONG)w->Port->Station->config.capabilities.max_width,(ULONG)AIC_WIDTH_80);
    const aic_channel *table=w->Channels;
    aic_channel shared[AIC_SCAN_CHANNEL_MAX];
    if(w->GroupOnLink && !w->Owner.Barred && link && link->channel.frequency==frequency) {
        // The access point sends there, and its Country element says who else may.
        const AIC_LINK &l=w->Port->Link;
        RtlCopyMemory(shared,w->Channels,sizeof(shared));
        for(auto &c:shared) {
            const int away=c.frequency-link->center1,reach=link->width==AIC_WIDTH_80?30:link->width==AIC_WIDTH_40?10:0;
            if(c.flags!=AIC_CHANNEL_PASSIVE || away<-reach || away>reach)continue;
            const int power=w->GroupOnLink>1?c.max_power:aic_country_power(l.Country,l.CountryLength,c.frequency);
            if(power<=0)continue;
            c.flags=0;
            c.max_power=(int8_t)min((int)c.max_power,power);
        }
        table=shared;
    }
    return frequency &&
        aic_ap_choose(table,w->ChannelCount,frequency,(uint8_t)width,link,!link,out)==AIC_AP_OK;
}
// A channel on which a group may only be because the station is there.
static BOOLEAN Borrowed(const AIC_WIFI *w,UINT16 frequency)
{
    for(size_t i=0;i<w->ChannelCount;++i)
        if(w->Channels[i].frequency==frequency)return w->Channels[i].flags!=0;
    return FALSE;
}
static BOOLEAN StationChannel(AIC_WIFI *w,aic_ap_channel *out)
{
    const AIC_LINK &l=w->Port->Link;
    if(!l.Up)return FALSE;
    RtlZeroMemory(out,sizeof(*out));
    out->channel.frequency=l.Frequency;
    out->width=l.Width;
    out->center1=aic_channel_center(l.Frequency,l.Width);
    return TRUE;
}
UINT16 AicOwnerLinkChannel(AIC_WIFI *w)
{
    aic_ap_channel link,to;
    return StationChannel(w,&link) && Pick(w,link.channel.frequency,&link,&to)?link.channel.frequency:(UINT16)0;
}
static UINT16 FrequencyIn(WDI_BAND_ID band,UINT32 number)
{
    if(band==WDI_BAND_ID_5000)return (UINT16)(5000+5*number);
    if(band!=WDI_BAND_ID_2400 || !number || number>14)return 0;
    return number==14?(UINT16)2484:(UINT16)(2407+5*number);
}
// Whether the system lets the group be there. It names a band when the user has set
// one for the hotspot, and the clients may know no other.
static BOOLEAN Allowed(const AIC_OWNER &o,UINT16 frequency)
{
    if(!o.Bound || o.NamedBand[frequency>=5000])return TRUE;
    for(ULONG i=0;i<o.NamedCount;++i)
        if(o.Named[i]==frequency)return TRUE;
    return FALSE;
}
static const UINT16 usual[]={AIC_OWNER_FREQUENCY,2412,2462,5180,5745};
// While the station is connected, its channel: on another one, neither side could
// be reached while the radio serves the other.
static BOOLEAN PickChannel(AIC_WIFI *w,const WDI_TASK_START_AP_PARAMETERS &p,aic_ap_channel *out)
{
    AIC_OWNER &o=w->Owner;
    UINT16 (&asked)[AIC_SCAN_CHANNEL_MAX]=o.Named;
    ULONG count=0;
    aic_ap_channel link;
    BOOLEAN (&only)[2]=o.NamedBand; // a band without a list of channels
    only[0]=only[1]=FALSE;
    if(p.Optional.AdvertisedOperatingChannel_IsPresent && p.AdvertisedOperatingChannel.ChannelNumber) {
        const UINT32 number=p.AdvertisedOperatingChannel.ChannelNumber;
        asked[count++]=FrequencyIn(number>14?WDI_BAND_ID_5000:WDI_BAND_ID_2400,number);
    }
    for(UINT32 i=0;p.Optional.APBandChannelList_IsPresent && i<p.APBandChannelList.ElementCount;++i) {
        const auto &band=p.APBandChannelList.pElements[i];
        const UINT32 channels=band.Optional.ChannelList_IsPresent?band.ChannelList.ElementCount:0;
        if(!channels && band.BandID==WDI_BAND_ID_2400)only[0]=TRUE;
        if(!channels && band.BandID==WDI_BAND_ID_5000)only[1]=TRUE;
        for(UINT32 j=0;j<channels && count<ARRAYSIZE(asked);++j)
            asked[count++]=FrequencyIn(band.BandID,band.ChannelList.pElements[j]);
    }
    o.NamedCount=count;
    o.Bound=p.StaticParameters.MustUseSpecifiedChannels && (count || only[0] || only[1]);
    AicTraceDirect("channels named for the group, and bands (1: 2.4 GHz, 2: 5 GHz, 4: no others)",
        STATUS_SUCCESS,count,(only[0]?1u:0u)|(only[1]?2u:0u)|(o.Bound?4u:0u));
    if(StationChannel(w,&link) && Allowed(o,link.channel.frequency) &&
        Pick(w,link.channel.frequency,&link,out))return TRUE;
    for(ULONG i=0;i<count;++i)
        if(Pick(w,asked[i],nullptr,out))return TRUE;
    for(int again=0;again<(o.Bound?1:2);++again)
        for(UINT16 frequency:usual)
            if((again || only[frequency>=5000]) && Pick(w,frequency,nullptr,out))return TRUE;
    return FALSE;
}
template<class L,class V> static BOOLEAN Listed(const L &list,V value)
{
    for(UINT32 i=0;i<list.ElementCount;++i)
        if(list.pElements[i]==value)return TRUE;
    return FALSE;
}
template<class L> static VOID TellList(PCSTR what,const L &list)
{
    for(UINT32 i=0;i<list.ElementCount;++i)AicTraceDirect(what,STATUS_SUCCESS,(ULONG)list.pElements[i],i);
}
static NTSTATUS Configure(AIC_WIFI *w,const WDI_TASK_START_AP_PARAMETERS &p,aic_ap_config *config)
{
    AIC_OWNER &o=w->Owner;
    const aic_sta_config &station=w->Port->Station->config;
    TellList("group: authentication asked for",p.AuthenticationAlgorithms);
    TellList("group: cipher for one client asked for",p.UnicastCipherAlgorithms);
    TellList("group: cipher for all asked for",p.MulticastCipherAlgorithms);
    // The kinds behind WPA2-Personal came with WPA3, and we have only SAE of them. One that
    // is listed is wanted, so the group must not start as something weaker without it.
    for(UINT32 i=0;i<p.AuthenticationAlgorithms.ElementCount;++i) {
        const auto kind=p.AuthenticationAlgorithms.pElements[i];
        if((ULONG)kind>(ULONG)WDI_AUTH_ALGO_RSNA_PSK && (kind!=WDI_AUTH_ALGO_WPA3_SAE || !w->DirectSae))
            return STATUS_NOT_SUPPORTED;
    }
    const BOOLEAN sae=Listed(p.AuthenticationAlgorithms,WDI_AUTH_ALGO_WPA3_SAE);
    const BOOLEAN psk=Listed(p.AuthenticationAlgorithms,WDI_AUTH_ALGO_RSNA_PSK);
    o.Protected=(UCHAR)(sae?psk?AIC_AP_TRANSITION:AIC_AP_WPA3:psk?AIC_AP_WPA2:AIC_AP_OPEN);
    if(o.Protected?!Listed(p.UnicastCipherAlgorithms,WDI_CIPHER_ALGO_CCMP):
        !Listed(p.AuthenticationAlgorithms,WDI_AUTH_ALGO_80211_OPEN))return STATUS_NOT_SUPPORTED;
    if(!p.DesiredSSID.ElementCount || p.DesiredSSID.ElementCount>AIC_SSID_MAX)return STATUS_INVALID_PARAMETER;
    config->abi=station.abi;
    RtlCopyMemory(config->mac,GroupPort(w)->Identity.mac,6);
    // Wi-Fi Direct groups and the hotspot start in the same way; only the names of
    // the former always begin like this. A hotspot whose management frames are protected
    // is never a group owner to the firmware: see aic_tx_shield.
    config->group_owner=(!w->PlainHotspot && o.Protected<AIC_AP_TRANSITION) ||
        (p.DesiredSSID.ElementCount>=7 && RtlCompareMemory(p.DesiredSSID.pElements,"DIRECT-",7)==7);
    config->max_stations=AicOwnerClients(w);
    config->ssid.length=(uint8_t)p.DesiredSSID.ElementCount;
    RtlCopyMemory(config->ssid.bytes,p.DesiredSSID.pElements,p.DesiredSSID.ElementCount);
    config->allow_cck=p.StaticParameters.DataRateSupport802_11b!=0;
    config->protect=o.Protected;
    config->can_protect=1; // see MachineFrame
    config->beacon_interval=(uint16_t)min(p.StaticParameters.BeaconPeriod,1000u);
    config->dtim_period=(uint8_t)min(p.StaticParameters.DTIMPeriod,10u);
    config->modes=(uint8_t)(w->Modes&(AIC_MODE_HT|AIC_MODE_VHT));
    config->capabilities=station.capabilities;
    config->station_marker=station.station_marker;
    return PickChannel(w,p,&config->channel)?STATUS_SUCCESS:STATUS_NOT_SUPPORTED;
}
static NTSTATUS Begin(AIC_WIFI *w,const aic_ap_config *config)
{
    AIC_OWNER &o=w->Owner;
    const NTSTATUS status=OwnerStatus(aic_ap_init(o.Machine,Operations(),w,config));
    if(!NT_SUCCESS(status))return status;
    o.Ran=o.Cut=FALSE;
    if(!o.Clearing) {
        AicOwnerElements(w);
        AicDataGroupUp(&GroupPort(w)->Path,config->mac);
    }
    return OwnerStatus(aic_ap_start(o.Machine));
}
static VOID TaskStart(AIC_WIFI *w,WIFIREQUEST request,const WDI_MESSAGE_HEADER *header,UINT length)
{
    AIC_OWNER &o=w->Owner;
    AIC_PATH *path=&GroupPort(w)->Path;
    WDI_TASK_START_AP_PARAMETERS p;
    aic_ap_config config={};
    NTSTATUS status=AicTlvStatus(ParseWdiTaskStartApToIhv(length-sizeof(*header),
        (const UINT8 *)(header+1),&w->Tlv,&p));
    if(!NT_SUCCESS(status)) {
    } else if(w->Phase!=AicUp || !AicPortUp(GroupPort(w),header->PortId)) {
        status=STATUS_DEVICE_NOT_READY;
    } else if(!w->Direct.Owner || !w->RadioOn) {
        status=STATUS_INVALID_DEVICE_STATE;
    } else if(w->Quiet.Id || w->Direct.Mode.Id || o.Start.Id || !AicOwnerStopped(w)) {
        status=STATUS_DEVICE_BUSY;
    } else {
        status=Configure(w,p,&config);
        AicTraceDirect("group asked for",status,config.channel.channel.frequency,config.channel.width);
    }
    CleanupParsedWdiTaskStartApToIhv(&p);
    if(NT_SUCCESS(status)) {
        for(auto &c:o.Clients)Clear(w,&c);
        RtlSecureZeroMemory(o.GroupKeys,sizeof(o.GroupKeys));
        RtlZeroMemory(o.HasGroupKey,sizeof(o.HasGroupKey));
        o.Started=o.Stopped=o.Asked=o.Live=o.Moved=o.Astray=FALSE;
        o.Restart=FALSE;
        o.Followed=0;
        o.EndingAt=0;
        o.Start=AicTaskOf(WDI_TASK_START_AP,header);
        o.Ihv=header->IhvSpecificId;
        status=Begin(w,&config);
        if(!NT_SUCCESS(status)) {
            o.Start.Id=0;
            AicDataLinkDown(path);
        }
    }
    AicComplete(request,header,status,sizeof(*header));
}
static VOID TaskStop(AIC_WIFI *w,WIFIREQUEST request,const WDI_MESSAGE_HEADER *header)
{
    AIC_OWNER &o=w->Owner;
    const NTSTATUS status=!AicPortUp(GroupPort(w),header->PortId)?STATUS_DEVICE_NOT_READY:
        o.Stop.Id?STATUS_DEVICE_BUSY:STATUS_SUCCESS;
    if(NT_SUCCESS(status)) {
        o.Stop=AicTaskOf(WDI_TASK_STOP_AP,header);
        AicOwnerStop(w,TRUE); // AicSettleOwner does the rest
    }
    AicComplete(request,header,status,sizeof(*header));
}
static VOID TaskAnswer(AIC_WIFI *w,WIFIREQUEST request,const WDI_MESSAGE_HEADER *header,UINT length)
{
    AIC_OWNER &o=w->Owner;
    WDI_TASK_SEND_AP_ASSOCIATION_RESPONSE_PARAMETERS p;
    NTSTATUS status=AicTlvStatus(ParseWdiTaskSendApAssociationResponseToIhv(length-sizeof(*header),
        (const UINT8 *)(header+1),&w->Tlv,&p));
    if(NT_SUCCESS(status)) {
        const UCHAR *mac=p.IncomingRequestInfo.AssocRequestParams.PeerMacAddress.Address;
        const auto &answer=p.AssocResponseParameters;
        AIC_OWNER_CLIENT *c=AicPortUp(GroupPort(w),header->PortId) && !AicOwnerStopped(w)?Find(w,mac):nullptr;
        if(!c || c->Answer.Id) {
            status=STATUS_INVALID_DEVICE_STATE;
        } else {
            const USHORT code=answer.AcceptRequest?(USHORT)0:
                !answer.ReasonCode || answer.ReasonCode>0xff?(USHORT)AIC_REFUSED:answer.ReasonCode;
            // Its end may come during the call.
            c->Answer=AicTaskOf(WDI_TASK_SEND_AP_ASSOCIATION_RESPONSE,header);
            status=OwnerStatus(aic_ap_associate(o.Machine,mac,code,
                p.Optional.VendorIEs_IsPresent?p.VendorIEs.pElements:nullptr,
                p.Optional.VendorIEs_IsPresent?p.VendorIEs.ElementCount:0));
            if(!NT_SUCCESS(status))c->Answer.Id=0;
            AicTraceDirect(code?"client refused":"client accepted",status,code,0);
        }
    }
    CleanupParsedWdiTaskSendApAssociationResponseToIhv(&p);
    AicComplete(request,header,status,sizeof(*header));
}
static VOID TaskDisconnect(AIC_WIFI *w,WIFIREQUEST request,const WDI_MESSAGE_HEADER *header,UINT length)
{
    WDI_TASK_DISCONNECT_PARAMETERS p;
    const NTSTATUS status=AicTlvStatus(ParseWdiTaskDisconnectToIhv(length-sizeof(*header),
        (const UINT8 *)(header+1),&w->Tlv,&p));
    if(NT_SUCCESS(status)) {
        // One that has left already is fine.
        const int result=aic_ap_disconnect(w->Owner.Machine,p.DisconnectParameters.MacAddress.Address,
            p.DisconnectParameters.Disassociation80211Reason);
        AicTraceDirect("client sent away",OwnerStatus(result),p.DisconnectParameters.Disassociation80211Reason,0);
        const AIC_TASK task=AicTaskOf(WDI_TASK_DISCONNECT,header);
        Tell(w,WDI_INDICATION_DISCONNECT_COMPLETE,task,TRUE,NDIS_STATUS_SUCCESS,nullptr,0);
    }
    CleanupParsedWdiTaskDisconnectToIhv(&p);
    AicComplete(request,header,status,sizeof(*header));
}
BOOLEAN AicOwnerDispatch(AIC_WIFI *w,USHORT id,WIFIREQUEST request,const WDI_MESSAGE_HEADER *header,UINT length)
{
    if(!w->Owner.Machine)return FALSE;
    switch(id) {
    case WDI_TASK_START_AP:
        TaskStart(w,request,header,length);
        return TRUE;
    case WDI_TASK_STOP_AP:
        TaskStop(w,request,header);
        return TRUE;
    case WDI_TASK_SEND_AP_ASSOCIATION_RESPONSE:
        TaskAnswer(w,request,header,length);
        return TRUE;
    case WDI_TASK_DISCONNECT:
        if(!w->Direct.Owner || !AicPortUp(GroupPort(w),header->PortId))return FALSE;
        TaskDisconnect(w,request,header,length);
        return TRUE;
    default:
        return FALSE;
    }
}
BOOLEAN AicOwnerAbort(AIC_WIFI *w,ULONG id,UINT32 transaction)
{
    if(!w->Owner.Machine || !AicSameTask(&w->Owner.Start,id,transaction))return FALSE;
    AicOwnerStop(w,TRUE);
    return TRUE;
}

/* ---- Bluetooth ---- */

// The start of a group at 2.4 GHz seems to change something in the firmware that halves the speed
// of Bluetooth once the group has gone, and only an end at 2.4 GHz takes it back. Measured
// on AIC8800D80 (USB), file transfer without clients, channels at the start and at the end:
//   2437, 2437  168 kB/s
//   5180, 5180  161 to 164 kB/s, also with moves to 2437 and back in between
//   5180, 2437  165 kB/s
//   2437, 5180  88 kB/s, until the device is started again or another group has started
//               and ended at 2437; MM_SET_COEX_REQ after the move does not help
// So a group without clients does not move from 2.4 to 5 GHz but starts there again, and
// after one that has moved with its clients another one starts and ends at 2.4 GHz.
// Moving back before the end is not measured, and takes longer.

static BOOLEAN Usable(const AIC_WIFI *w)
{
    return w->Phase==AicUp && w->RadioOn && !w->Port->StationFailed && !w->Direct.Failed &&
        w->Owner.Machine->state==AIC_AP_STOPPED;
}
// Nobody is there that a restart could lose.
static BOOLEAN Empty(const AIC_WIFI *w)
{
    for(const auto &s:w->Owner.Machine->stations)if(s.state!=AIC_PEER_FREE)return FALSE;
    return TRUE;
}
// The system sees one group all the time, as with a move.
static int Restart(AIC_WIFI *w,const aic_ap_channel *to)
{
    AIC_OWNER &o=w->Owner;
    o.From=o.Machine->config.channel.channel.frequency;
    o.Next=*to;
    o.Restart=TRUE; // first: keys that are on their way are reported during the call
    const int result=aic_ap_stop(o.Machine);
    if(result!=AIC_AP_OK)o.Restart=FALSE;
    return result;
}
// The first half has ended. FALSE: so has the group.
static BOOLEAN StartNext(AIC_WIFI *w)
{
    AIC_OWNER &o=w->Owner;
    aic_ap_config config=o.Machine->config;
    config.channel=o.Next;
    if(!Usable(w))return FALSE;
    AicDataLinkDown(&GroupPort(w)->Path);
    const NTSTATUS status=Begin(w,&config);
    AicTraceDirect("group starts again on the channel of the link",status,o.From,config.channel.channel.frequency);
    return NT_SUCCESS(status);
}
// What the system has set for the group before.
static VOID RestoreKeys(AIC_WIFI *w)
{
    AIC_OWNER &o=w->Owner;
    for(UCHAR id=1;id<AIC_AP_GROUP_KEYS;++id) {
        if(!o.HasGroupKey[id])continue;
        o.HasGroupKey[id]=1;
        const int result=aic_ap_add_key(o.Machine,nullptr,id,SuiteOf(id),o.GroupKeys[id],AIC_KEY_SIZE);
        AicTraceKey("again",FALSE,id,0,OwnerStatus(result));
    }
}
// The system hears of the end only after this, so a new group waits for it. The data path
// knows nothing of this group and drops what others send to it: nobody can join.
// FALSE: there is nothing to do, or no way.
static BOOLEAN StartClearing(AIC_WIFI *w)
{
    AIC_OWNER &o=w->Owner;
    static const UCHAR name[]={'-'};
    aic_ap_config config=o.Machine->config;
    if(!o.Lodged || !w->GroupClearMs || !Usable(w) || !Pick(w,AIC_OWNER_FREQUENCY,nullptr,&config.channel))return FALSE;
    config.hidden=1;
    config.protect=AIC_AP_WPA2;
    config.max_stations=1;
    RtlZeroMemory(&config.ssid,sizeof(config.ssid));
    config.ssid.length=sizeof(name);
    RtlCopyMemory(config.ssid.bytes,name,sizeof(name));
    o.Clearing=TRUE;
    o.ClearedAt=0;
    const NTSTATUS status=Begin(w,&config);
    AicTraceDirect("2.4 GHz for Bluetooth, begins",status,config.channel.channel.frequency,w->GroupClearMs);
    if(!NT_SUCCESS(status))o.Clearing=FALSE;
    return o.Clearing;
}

/* ---- conclusions ---- */

// The port of a client has opened in the firmware.
static VOID OpenPorts(AIC_WIFI *w)
{
    AIC_OWNER &o=w->Owner;
    for(auto &c:o.Clients) {
        if(!c.Used || !c.Opening)continue;
        const aic_ap_station *s=aic_ap_find(o.Machine,c.Mac);
        if(!s || !s->port_set ||
            (o.Machine->active.kind && o.Machine->active.id==AIC_ME_SET_CONTROL_PORT_REQ))continue;
        c.Opening=FALSE;
        AicDataClientPort(&GroupPort(w)->Path,c.Station,TRUE);
        AicTraceDirect("client's port open",STATUS_SUCCESS,c.Station,0);
        EndKey(w,c.Mac,0,STATUS_SUCCESS);
    }
}
static BOOLEAN OtherBand(UINT16 a,UINT16 b) { return (a>=5000)!=(b>=5000); }
static int Move(AIC_WIFI *w,const aic_ap_channel *to)
{
    AIC_OWNER &o=w->Owner;
    o.From=o.Machine->config.channel.channel.frequency;
    // While they still hear us.
    if(w->GroupBandMove && OtherBand(o.From,to->channel.frequency))
        for(auto &c:o.Clients)if(c.Used && c.Known)SendAway(w,c.Mac,AIC_REASON_LEAVING,c.Station);
    return aic_ap_move(o.Machine,to,AIC_OWNER_MOVE_BEACONS);
}
/*
 * A move to another band can lose clients: they do not follow, and would stay in the list
 * of the system until the firmware misses them. What a client sends does not tell: one
 * that has followed may have nothing to send, and one that has not may still be heard.
 * What counts is that its radio acknowledges something after the move. That shows in the
 * firmware's count of acknowledged frames, or at the end of a question, a small frame
 * that the firmware reports the fate of.
 * A client is sent away that has let several questions go unheard while the
 * firmware's own figures say the same: frames to it are lost, none is acknowledged.
 * Or one that has answered nothing at all: it is there, but after some moves the firmware
 * keeps the data for a client, counts no loss and reports nothing. Only when it is sent
 * away it comes back at once and works again.
 * Nobody is for being silent. When the questions could not be sent, or wait here because
 * the client dozes, it stays, and the firmware drops it when it is really gone.
 */
static VOID LookForClients(AIC_WIFI *w,BOOLEAN band)
{
    AIC_OWNER &o=w->Owner;
    const ULONGLONG at=AicMilliseconds()+AIC_OWNER_FOLLOW_MS;
    ++o.Round;
    o.OldFigures=o.Machine->query.state!=0;
    o.CheckAt=0;
    for(auto &c:o.Clients) {
        // A move within the band does not lose anybody, but the search starts again.
        if(!c.Used || !c.Known || !(band || c.Follows))continue;
        AicDataAskNoMore(&GroupPort(w)->Path,c.Station);
        c.Follows=TRUE;
        c.There=c.Losing=c.Read=c.Compared=FALSE;
        c.Asked=c.Unheard=c.Sent=0;
        c.AskAt=o.CheckAt=at;
    }
}
static AIC_OWNER_CLIENT *Followed(AIC_WIFI *w,UCHAR station)
{
    for(auto &c:w->Owner.Clients)
        if(c.Used && c.Known && c.Follows && c.Station==station)return &c;
    return nullptr;
}
// Has nothing to do with the clock: the next settling looks at once.
static VOID IsThere(AIC_WIFI *w,AIC_OWNER_CLIENT *c)
{
    c->There=TRUE;
    w->Owner.CheckAt=AicMilliseconds();
}
VOID AicOwnerAnswered(AIC_WIFI *w,ULONG token,BOOLEAN done,BOOLEAN acknowledged)
{
    AIC_OWNER &o=w->Owner;
    AIC_OWNER_CLIENT *c=AicOwnerStopped(w) || token>>8!=(o.Round&0xffffff)?nullptr:Followed(w,(UCHAR)token);
    if(!c)return;
    // Since the last question; it may be the end of an older one.
    const ULONG after=(ULONG)(AicMilliseconds()+AIC_OWNER_ASK_MS-c->AskAt);
    AicTraceDirect(acknowledged?"client has heard the question, ms":done?"client has not heard the question, ms":
        "question put off, ms",STATUS_SUCCESS,c->Station,after);
    if(acknowledged) {
        IsThere(w,c);
    } else if(done && ++c->Unheard>=AIC_OWNER_UNHEARD) {
        o.CheckAt=AicMilliseconds();
    }
}
static VOID CountAnswers(AIC_WIFI *w,UCHAR station,const aic_station_info *info)
{
    AIC_OWNER_CLIENT *c=Followed(w,station);
    if(!c)return;
    if(!c->Read) {
        c->Read=TRUE;
        c->Acked=info->ack_succeeded;
        c->Failed=info->ack_failed;
    } else if(info->ack_succeeded!=c->Acked) {
        IsThere(w,c);
    } else {
        c->Compared=TRUE;
        c->Losing=info->ack_failed!=c->Failed;
        if(c->Losing && c->Unheard>=AIC_OWNER_UNHEARD)w->Owner.CheckAt=AicMilliseconds();
    }
}
static VOID CheckFollowed(AIC_WIFI *w)
{
    AIC_OWNER &o=w->Owner;
    AIC_PATH *path=&GroupPort(w)->Path;
    const ULONGLONG now=AicMilliseconds();
    o.CheckAt=0;
    for(auto &c:o.Clients) {
        if(!c.Used || !c.Known || !c.Follows)continue;
        const BOOLEAN asked=c.Asked>=AIC_OWNER_QUESTIONS && now>=c.AskAt;
        const BOOLEAN over=asked && (c.Compared || now>=c.AskAt+AIC_OWNER_COMPARE_MS);
        const BOOLEAN mute=over && c.Compared && c.Sent>=AIC_OWNER_UNHEARD;
        const BOOLEAN lost=!c.There && ((c.Losing && (c.Unheard>=AIC_OWNER_UNHEARD || over)) || mute);
        if(!c.There && !lost && !asked && now>=c.AskAt) {
            // One that cannot be sent counts as well, or it would never end.
            const BOOLEAN sent=AicDataAsk(path,c.Station,(o.Round&0xffffff)<<8|c.Station);
            ++c.Asked;
            if(sent) {
                c.Compared=FALSE;
                if(!c.Dozing)++c.Sent;
            }
            c.AskAt=now+AIC_OWNER_ASK_MS;
            AicTraceDirect("client asked, how often",sent?STATUS_SUCCESS:STATUS_DEVICE_BUSY,c.Station,c.Asked);
        }
        if(!c.There && !lost && !over) {
            const ULONGLONG next=now<c.AskAt?c.AskAt:now+AIC_OWNER_ASK_MS;
            o.CheckAt=o.CheckAt?min(o.CheckAt,next):next;
            continue;
        }
        ULONG ago=0;
        USHORT kind=0;
        AicDataAskNoMore(path,c.Station);
        if(AicDataHeardLast(path,c.Station,&ago,&kind))
            AicTraceDirect("client's last frame, kind and ms ago",STATUS_SUCCESS,kind,ago);
        AicTraceDirect(c.There?"client has followed, questions":
            lost?c.Losing?"client has not followed, questions":"client gets nothing any more, questions":
            "client stays, nothing proves that it is gone, questions",STATUS_SUCCESS,c.Station,c.Asked);
        c.Follows=FALSE;
        // Takes its time.
        if(lost)SendAway(w,c.Mac,AIC_REASON_INACTIVE,c.Station);
    }
}
static VOID TellFigures(AIC_WIFI *w,PCSTR when)
{
    AIC_PATH *path=&GroupPort(w)->Path;
    AIC_SEND_VALUES sends;
    AIC_HELD_VALUES held;
    if(!AicDataReadHeld(path,&held))return;
    AicDataReadSends(path,&sends);
    // One client at a time, and only while there is something to see.
    // Those that a move may have lost come first, see CheckFollowed.
    AIC_OWNER &o=w->Owner;
    BOOLEAN looking=FALSE;
    for(const auto &c:o.Clients)looking=looking || (c.Used && c.Known && c.Follows);
    if(sends.Sent || held.Most) {
        AicTraceSend(1,&sends,0,0);
        AicTraceHeld(when,held.Now,held.Most,held.Dropped,held.Back);
    } else if(!looking) {
        return;
    }
    if(!o.Live)return;
    for(ULONG i=0;i<(ULONG)ARRAYSIZE(o.Clients);++i) {
        o.Figured=(o.Figured+1)%(ULONG)ARRAYSIZE(o.Clients);
        const AIC_OWNER_CLIENT &c=o.Clients[o.Figured];
        if(!c.Used || !c.Known || (looking && !c.Follows))continue;
        aic_ap_query(o.Machine,c.Station);
        return;
    }
}
// A channel for a group that must leave the one it has borrowed: one that the system
// has named if there is any. The usual one otherwise: the documentation only says where
// a group may be started, and an end would cost the clients more than the other band.
static UINT16 Refuge(AIC_WIFI *w,aic_ap_channel *to)
{
    const AIC_OWNER &o=w->Owner;
    for(ULONG i=0;i<(o.Bound?o.NamedCount:0u);++i)
        if(Pick(w,o.Named[i],nullptr,to))return o.Named[i];
    for(UINT16 frequency:usual)
        if(Allowed(o,frequency) && Pick(w,frequency,nullptr,to))return frequency;
    return Pick(w,AIC_OWNER_FREQUENCY,nullptr,to)?(UINT16)AIC_OWNER_FREQUENCY:(UINT16)0;
}
// While the station roams it has no link for a moment, often enough back on the same
// channel. A move takes the clients half a second and may lose them, so the group waits
// on a borrowed channel until an access point has taken the station, and goes there at
// once if it has to: at most one move, however many of them have refused. Only 2 s
// after the end of the old link, as the group would otherwise send where nothing
// allows it to: the roams measured took up to 400 ms, a refusal 300 ms, and one that
// asks us to come back later 1.1 s. When a silent one uses up the time, the group leaves
// for its usual channel, and a success elsewhere after that is a second move.
static BOOLEAN Waits(AIC_WIFI *w)
{
    AIC_OWNER &o=w->Owner;
    const aic_ap &group=*o.Machine;
    const AIC_CONNECT_TASK &c=w->Port->Connect;
    const BOOLEAN linked=w->Port->Link.Up,roams=!linked && c.Task.Id==WDI_TASK_ROAM && !c.Aborted;
    const BOOLEAN runs=group.state==AIC_AP_RUNNING && !group.stop_requested && !o.EndingAt;
    const UINT16 frequency=group.config.channel.channel.frequency;
    const ULONGLONG now=AicMilliseconds();
    if(!roams)o.AloneUntil=0;
    else if(!o.AloneUntil)o.AloneUntil=now+w->GroupRoamMs;
    if(o.Waiting) {
        const PCSTR why=!runs?"group waited for the roam: the group ends":
            linked?"group waited for the roam: joined":
            c.Aborted?"group waited for the roam: disconnect":
            !roams?"group waited for the roam: failed":
            now>=o.AloneUntil?"group waited for the roam: limit":nullptr;
        if(why) {
            o.Waiting=FALSE;
            AicTraceDirect(why,STATUS_SUCCESS,(ULONG)(now-o.WaitingSince),linked?w->Port->Link.Frequency:0u);
        }
    } else if(roams && now<o.AloneUntil && runs && !group.move.state && !o.Clearing && Borrowed(w,frequency)) {
        o.Waiting=TRUE;
        o.WaitingSince=now;
        AicTraceDirect("group waits for the roam, at most ms",STATUS_SUCCESS,frequency,(ULONG)(o.AloneUntil-now));
    }
    return o.Waiting;
}
// The station has joined a network on another channel: the group follows it, once
// for each of them. It stays where the system insists on its band or channel, and where
// we may not send first; without a country that is all of 5 GHz. The radio then serves
// both channels in turns of about 50 ms: each side has half of the time at best, and
// what a client loads through the station passes the radio twice. Without clients it may
// start again instead of moving, see Bluetooth above. A channel that it uses only because
// the station is there it leaves with the station, but see Waits.
static VOID Follow(AIC_WIFI *w)
{
    AIC_OWNER &o=w->Owner;
    aic_ap_channel link,to;
    if(Waits(w))return;
    if(o.Machine->state!=AIC_AP_RUNNING || o.Machine->move.state || o.EndingAt || o.Clearing)return;
    const BOOLEAN linked=StationChannel(w,&link);
    const UINT16 now=o.Machine->config.channel.channel.frequency,frequency=linked?link.channel.frequency:(UINT16)0;
    const BOOLEAN stay=!Borrowed(w,now) || (frequency==now && Pick(w,now,&link,&to));
    if(frequency==now && stay)return;
    int result=AIC_AP_E_PARAMETER;
    if(linked && frequency!=now && frequency!=o.Followed) {
        o.Followed=frequency;
        if(!Allowed(o,frequency)) {
            AicTraceDirect("group stays, the system does not name the channel of the link",STATUS_SUCCESS,now,frequency);
        } else {
            const BOOLEAN again=o.Lodged && w->GroupClearMs && now<5000 && frequency>=5000 && Empty(w);
            if(Pick(w,frequency,&link,&to))result=again?Restart(w,&to):Move(w,&to);
            AicTraceDirect("group follows the station",OwnerStatus(result),frequency,0);
        }
    }
    if(stay || result==AIC_AP_OK)return;
    if(!linked)o.Followed=0; // it may come back
    const UINT16 refuge=Refuge(w,&to);
    if(refuge)result=Move(w,&to);
    AicTraceDirect("group leaves the channel of the link",OwnerStatus(result),refuge,0);
    if(result!=AIC_AP_OK)AicOwnerStop(w,FALSE);
}
// The firmware has refused a channel that is only borrowed: the usual one then, or the
// one that the group has just left.
static VOID Again(AIC_WIFI *w)
{
    AIC_OWNER &o=w->Owner;
    aic_ap_config config=o.Machine->config;
    const UINT16 refused=config.channel.channel.frequency,other=o.Restart?o.From:(UINT16)AIC_OWNER_FREQUENCY;
    if(Borrowed(w,refused))o.Barred=TRUE;
    else if(!o.Restart)return;
    if(refused==other || (!o.Restart && (o.Asked || o.Bound || !o.Start.Id || w->Quiet.Id)) ||
        !AicOwnerStopped(w) || !Pick(w,other,nullptr,&config.channel))return;
    AicTraceDirect("no group on the channel of the link",OwnerStatus(o.Status),refused,(ULONG)o.Status);
    AicDataLinkDown(&GroupPort(w)->Path);
    o.Started=FALSE; // before the next one can end
    if(NT_SUCCESS(Begin(w,&config)))return;
    o.Started=TRUE;
}
// What the group leaves behind, whether or not the system knows of its end yet.
static VOID Ended(AIC_WIFI *w)
{
    AIC_OWNER &o=w->Owner;
    AIC_PATH *path=&GroupPort(w)->Path;
    AIC_DATA_COUNTERS count;
    ULONG reasons[AIC_RX_REASONS];
    AicTraceDirect("group stopped",STATUS_SUCCESS,o.Machine->vif,o.Asked);
    AicTraceProbes("stopped",o.Machine->probes,o.Machine->answers);
    TellQueues(w,"stopped");
    TellFigures(w,"stopped");
    o.ProbesAt=o.FiguresAt=o.CheckAt=0;
    AicDataLinkDown(path);
    AicDataRead(path,&count,reasons);
    AicTraceTraffic(&count,reasons);
    o.Moved=FALSE;
    for(auto &c:o.Clients)Clear(w,&c);
    RtlSecureZeroMemory(o.GroupKeys,sizeof(o.GroupKeys));
    RtlZeroMemory(o.HasGroupKey,sizeof(o.HasGroupKey));
    for(auto &r:GroupPort(w)->KeyRequests) {
        if(!r.Request || !r.Pending)continue;
        r.Pending=0;
        r.Status=STATUS_DEVICE_NOT_CONNECTED;
    }
}
// The group that only clears has started, or has been refused.
static VOID SettleClearing(AIC_WIFI *w)
{
    AIC_OWNER &o=w->Owner;
    if(o.Started) {
        o.Started=FALSE;
        o.Ran=!o.Status;
        AicTraceDirect("2.4 GHz for Bluetooth, on the air",o.Status?STATUS_UNSUCCESSFUL:STATUS_SUCCESS,
            o.Machine->vif,(ULONG)o.Status);
        if(o.Status)o.Stopped=TRUE; // the machine has ended
        else o.ClearedAt=AicMilliseconds()+w->GroupClearMs;
    }
    if(o.ClearedAt && AicMilliseconds()>=o.ClearedAt) {
        o.ClearedAt=0;
        aic_ap_stop(o.Machine);
    }
}
VOID AicSettleOwner(AIC_WIFI *w)
{
    AIC_OWNER &o=w->Owner;
    AIC_PATH *path=&GroupPort(w)->Path;
    ULONG why=0; // the system has to hear about the channel
    if(!o.Machine)return;
    SettleEnd(w);
    if(o.Clearing)SettleClearing(w);
    if(o.Started && o.Status)Again(w);
    if(o.Started && o.Status && o.Restart) {
        // The system takes the group for running: this is an end, not a start that fails.
        o.Started=o.Restart=FALSE;
        o.Stopped=TRUE;
    }
    if(o.Started) {
        const UINT16 frequency=o.Machine->config.channel.channel.frequency;
        const BOOLEAN again=o.Restart;
        o.Started=o.Restart=FALSE;
        o.Ran=!o.Status;
        if(o.Ran && frequency<5000)o.Lodged=TRUE;
        AicTraceDirect("group started",o.Status?STATUS_UNSUCCESSFUL:STATUS_SUCCESS,o.Machine->vif,(ULONG)o.Status);
        o.Live=!o.Status;
        if(o.Live)AicDirectAdvertise(w);
        o.ProbesAt=o.Live?AicMilliseconds()+AIC_OWNER_PROBES_MS:0;
        o.FiguresAt=o.Live?AicMilliseconds()+AIC_OWNER_FIGURES_MS:0;
        o.CheckAt=0;
        if(o.Status) {
            AicDataLinkDown(path);
        } else if(again) {
            RestoreKeys(w);
            if(frequency!=o.From)why=WDI_P2P_CHANNEL_INDICATE_REASON_ECSA_GO_INITIATED; // as after a move
        } else {
            // It has to come before the end of the task.
            AicDirectChannel(w,ToPort(w),frequency,WDI_P2P_CHANNEL_INDICATE_REASON_NEW_CONNECTION);
        }
        Finish(w,&o.Start,WDI_INDICATION_START_AP_COMPLETE,o.Status?NDIS_STATUS_FAILURE:NDIS_STATUS_SUCCESS);
    }
    if(o.Stopped) {
        BOOLEAN over=TRUE;
        o.Stopped=FALSE;
        if(o.Ran && !o.Cut && o.Machine->state==AIC_AP_STOPPED && o.Machine->config.channel.channel.frequency<5000)
            o.Lodged=FALSE;
        if(o.Clearing) {
            o.Clearing=FALSE;
            o.ClearedAt=0;
            AicTraceDirect("2.4 GHz for Bluetooth, over",o.Lodged?STATUS_UNSUCCESSFUL:STATUS_SUCCESS,o.Ran,0);
        } else if(o.Restart && StartNext(w)) {
            over=FALSE;
        } else {
            o.Restart=FALSE;
            Ended(w);
            over=!StartClearing(w);
        }
        why=0;
        if(over) {
            Finish(w,&o.Start,WDI_INDICATION_START_AP_COMPLETE,o.Asked?NDIS_STATUS_REQUEST_ABORTED:NDIS_STATUS_FAILURE);
            if(o.Live && !o.Asked)TellStopped(w);
            o.Live=FALSE;
            AicDirectAdvertise(w); // the device owns no group any more
        }
    }
    if(o.Stop.Id && AicOwnerStopped(w))Finish(w,&o.Stop,WDI_INDICATION_STOP_AP_COMPLETE,NDIS_STATUS_SUCCESS);
    if(o.Astray) {
        // The clients have gone to a channel that the firmware has not.
        o.Astray=FALSE;
        if(Borrowed(w,o.Machine->move.target.channel.frequency))o.Barred=TRUE;
        AicOwnerStop(w,FALSE);
    }
    if(o.Moved) {
        o.Moved=FALSE;
        why=WDI_P2P_CHANNEL_INDICATE_REASON_ECSA_GO_INITIATED;
        LookForClients(w,OtherBand(o.From,o.Machine->config.channel.channel.frequency));
    }
    if(o.ProbesAt && AicMilliseconds()>=o.ProbesAt) {
        o.ProbesAt=AicMilliseconds()+AIC_OWNER_PROBES_MS;
        AicTraceProbes("running",o.Machine->probes,o.Machine->answers);
        TellQueues(w,"running");
    }
    if(o.FiguresAt && AicMilliseconds()>=o.FiguresAt) {
        o.FiguresAt=AicMilliseconds()+AIC_OWNER_FIGURES_MS;
        TellFigures(w,"running");
    }
    if(o.CheckAt && AicMilliseconds()>=o.CheckAt)CheckFollowed(w);
    OpenPorts(w);
    Follow(w);
    SendNews(w);
    if(why) {
        const AIC_TASK whom=ToPort(w);
        AicDirectChannel(w,whom,o.Machine->config.channel.channel.frequency,
            (WDI_P2P_CHANNEL_INDICATE_REASON)why);
    }
}
// For the log. No addresses and no contents.
static VOID TellAnswerOfSae(AIC_WIFI *w,const WDI_SET_SAE_AUTH_PARAMS_COMMAND &p)
{
    const auto &commit=p.SAECommitParams;
    const auto &has=commit.Optional;
    const AIC_OWNER_CLIENT *c=Find(w,p.BssId.Address);
    AicTraceDirect("SAE for the group, type and whose (0 nobody, 1 asks, 2 client)",STATUS_SUCCESS,
        (ULONG)p.SAERequestType,!c?0u:c->Known?2u:1u);
    if(p.Optional.SAECommitParams_IsPresent) {
        AicTraceDirect("SAE for the group, commit, status and group",STATUS_SUCCESS,commit.StatusCode,
            commit.FiniteCyclicGroup);
        AicTraceDirect("SAE for the group, bytes of scalar and element",STATUS_SUCCESS,
            has.Scalar_IsPresent?(ULONG)commit.Scalar.ElementCount:0u,has.Element_IsPresent?(ULONG)commit.Element.ElementCount:0u);
        AicTraceDirect("SAE for the group, bytes of token and refused groups",STATUS_SUCCESS,
            has.AntiCloggingToken_IsPresent?(ULONG)commit.AntiCloggingToken.ElementCount:0u,
            has.RejectedGroups_IsPresent?(ULONG)commit.RejectedGroups.ElementCount:0u);
    }
    if(p.Optional.SAEConfirmParams_IsPresent)
        AicTraceDirect("SAE for the group, confirm, number and bytes",STATUS_SUCCESS,p.SAEConfirmParams.SendConfirm,
            (ULONG)p.SAEConfirmParams.Confirm.ElementCount);
    if(p.Optional.SAEStatus_IsPresent)
        AicTraceDirect("SAE for the group, result",STATUS_SUCCESS,(ULONG)p.SAEStatus,0);
}
// The system names the client in the field that has the access point's address for a station.
NTSTATUS AicOwnerSetSae(AIC_WIFI *w,const WDI_SET_SAE_AUTH_PARAMS_COMMAND &p)
{
    aic_ap *machine=w->Owner.Machine;
    const UCHAR *mac=p.BssId.Address;
    UCHAR body[AIC_AP_SAE_MAX];
    size_t length;
    int result;
    if(AicOwnerStopped(w))return STATUS_INVALID_DEVICE_STATE;
    TellAnswerOfSae(w,p);
    switch(p.SAERequestType) {
    case WDI_SAE_REQUEST_TYPE_COMMIT_PARAMS:
    case WDI_SAE_REQUEST_TYPE_COMMIT_H2E_PARAMS:
    case WDI_SAE_REQUEST_TYPE_CONFIRM_PARAMS:
        length=AicSaeBody(p,body,sizeof(body));
        if(!length)return STATUS_INVALID_PARAMETER;
        result=aic_ap_sae_send(machine,mac,body,length);
        break;
    case WDI_SAE_REQUEST_TYPE_SUCCESS:
        result=aic_ap_sae_done(machine,mac,0);
        break;
    case WDI_SAE_REQUEST_TYPE_FAILURE:
        result=aic_ap_sae_done(machine,mac,AicSaeRefusal(p));
        break;
    default:
        return STATUS_NOT_SUPPORTED;
    }
    AicTraceDirect("SAE for the group, taken",OwnerStatus(result),(ULONG)p.SAERequestType,0);
    return OwnerStatus(result);
}

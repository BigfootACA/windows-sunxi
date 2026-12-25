/* SPDX-License-Identifier: GPL-2.0-or-later */
// WPA3 for a group of our own: the real code between the messages of the system
// and the transfers on the bus (owner.cpp, sae.cpp, security.cpp, data.cpp and
// the machine in core/), in one thread and with a clock of its own. The system,
// the firmware and the clients are played here; nobody calculates anything, so
// scalars and confirms are only patterns that have to arrive unchanged.
#include "../wifi/wifi.h"
#include "open_frame.h"
#include <array>
#include <deque>
#include <memory>

#define CHECK(e) do { if(!(e)) { fprintf(stderr,"%s:%d: %s\n",__FILE__,__LINE__,#e); abort(); } } while(0)

using BODY=std::vector<UCHAR>;
enum { VIF=3, GROUP=35, FIRST_STATION=10, GUESTS=3, GROUP_PORT=3 };
enum { PSK=2, SAE=8, MFP_CAPABLE=0x80, MFP_REQUIRED=0xc0 };
static const UCHAR own[6]={2,0,0,0,0,1},everybody[6]={255,255,255,255,255,255};

struct FAKE_REQUEST {
    USHORT Id=0;
    WDI_MESSAGE_HEADER Header={};
    bool Done=false;
    NTSTATUS Status=0;
    WDI_TASK_START_AP_PARAMETERS Start;
    WDI_TASK_SEND_AP_ASSOCIATION_RESPONSE_PARAMETERS Answer;
    WDI_TASK_DISCONNECT_PARAMETERS Disconnect;
    WDI_SET_SAE_AUTH_PARAMS_COMMAND Sae;
    std::vector<WDI_SET_ADD_CIPHER_KEYS_CONTAINER> Keys;
    std::deque<BODY> Bytes; // that the lists point to
};
struct INDICATION { USHORT Id; NDIS_STATUS Status; BODY Tlv; };
struct SAE_NEWS { UCHAR Mac[6]; int Type,Status; bool HasStatus,HasConfirm; UINT32 Length; UCHAR Bytes[AIC_AP_SAE_MAX]; };
struct ADMITTED { UCHAR Mac[6]; WDI_AUTH_ALGO Algorithm; WDI_CIPHER_ALGO Cipher; };
struct FAREWELL { UCHAR Mac[6]; UINT32 Reason; };
struct KEY { UCHAR Station,Index,Cipher; bool Pairwise; UCHAR First; };
struct AIR { UCHAR Station; ULONG Flags; bool Closed; BODY Frame; }; // Closed: came encrypted

static struct {
    ULONGLONG Now;
    AIC_WIFI *Wifi;
    std::unique_ptr<FAKE_REQUEST> Requests[256];
    ULONG RequestCount;
    std::vector<INDICATION> News;
    // The firmware.
    std::deque<std::pair<USHORT,BODY>> Answers;
    std::deque<BODY> Confirms;
    bool Mute; // it keeps the confirmations for itself
    std::vector<AIR> Air;
    std::vector<KEY> Keys;
    std::array<uint64_t,GUESTS> Last; // number of the last frame that came encrypted, with this key
    UCHAR Selected[2]; // the station whose key is in the place for 5 GHz [0] and for 2.4 GHz [1]
    bool Owner; // of a Wi-Fi Direct group, for the firmware
    std::vector<int> Starts;
    BODY Beacon;
    bool On,Port[GUESTS];
    int Frequency;
    unsigned Sequence;
    // The bus.
    UCHAR Buffer[2048];
    bool Taken;
} world;

/* ---- what the driver needs of the rest ---- */

ULONGLONG AicMilliseconds() { return world.Now; }
BOOLEAN AicPortUp(AIC_PORT *port,USHORT number) { return port->Number==AicClientGroup && number==GROUP_PORT; }
VOID AicAdapterPeer(AIC_PORT *,const UCHAR *,BOOLEAN) {}
VOID AicAdapterMagic(AIC_PORT *) {}
VOID AicDirectAdvertise(AIC_WIFI *) {}
VOID AicDirectChannel(AIC_WIFI *,const AIC_TASK &,UINT16,WDI_P2P_CHANNEL_INDICATE_REASON) {}
ULONG AicDirectGroupElements(AIC_WIFI *,BOOLEAN,UCHAR *,ULONG) { return 0; }
NTSTATUS AicTlvStatus(NDIS_STATUS status) { return status; }
AIC_TASK AicTaskOf(USHORT id,const WDI_MESSAGE_HEADER *header)
{
    return {id,header->PortId,header->TransactionId,header->IhvSpecificId};
}
BOOLEAN AicSameTask(const AIC_TASK *task,ULONG id,UINT32 transaction)
{
    return task->Id==id && task->Transaction==transaction;
}
VOID AicComplete(WIFIREQUEST request,const WDI_MESSAGE_HEADER *header,NTSTATUS status,UINT)
{
    CHECK(!request->Done && header==&request->Header);
    request->Done=true;
    request->Status=status;
}
VOID AicIndicate(AIC_WIFI *w,USHORT id,const AIC_TASK *task,BOOLEAN,NDIS_STATUS status,const UINT8 *tlv,ULONG length)
{
    CHECK(w==world.Wifi && task->PortId==GROUP_PORT);
    world.News.push_back({id,status,tlv?BODY(tlv,tlv+length):BODY()});
}
VOID AicTraceAction(const AIC_ACTION_VALUES *) {}
VOID AicTraceAir(PCSTR,const UCHAR *,ULONG) {}
VOID AicTraceClient(ULONG,const AIC_LINK_VALUES *) {}
VOID AicTraceDirect(PCSTR what,NTSTATUS status,ULONG value,ULONG other)
{
    if(getenv("AIC_TRACE"))printf("%6llu %s: %08x %u %u\n",(unsigned long long)world.Now,what,(unsigned)status,value,other);
}
VOID AicTraceEapol(PCSTR,int,ULONG,BOOLEAN) {}
VOID AicTraceEntry(const AIC_ENTRY_VALUES *) {}
VOID AicTraceFailure(PCSTR what,int reason,ULONG detail) { AicTraceDirect(what,STATUS_UNSUCCESSFUL,(ULONG)reason,detail); }
VOID AicTraceHeld(PCSTR,ULONG,ULONG,ULONG,ULONG) {}
VOID AicTraceKept(PCSTR,const AIC_KEPT_VALUES *) {}
VOID AicTraceKey(PCSTR,BOOLEAN,UCHAR,UINT64,NTSTATUS) {}
VOID AicTraceKeyFrame(PCSTR,const AIC_KEY_FRAME_VALUES *) {}
VOID AicTraceProbes(PCSTR,ULONG,ULONG) {}
VOID AicTraceQueues(PCSTR,ULONG,ULONG,ULONG) {}
VOID AicTraceReceive(const aic_meter_values *,const aic_rx_order *) {}
VOID AicTraceRowChange(ULONG,const aic_meter_change *,const LONG[2]) {}
VOID AicTraceWoken(const AIC_WOKEN_VALUES *) {}
VOID AicTraceSae(PCSTR,USHORT,USHORT,ULONG) {}
VOID AicTraceSend(ULONG,const AIC_SEND_VALUES *,ULONG,ULONG) {}
VOID AicTraceStation(int,PCSTR,ULONG,ULONG) {}
VOID AicTraceStep(PCSTR,NTSTATUS,ULONG) {}
VOID AicTraceTraffic(const AIC_DATA_COUNTERS *,const ULONG *) {}

/* ---- messages of the system ---- */

// The bytes behind the header are those of the request itself.
static FAKE_REQUEST *Behind(ULONG length,const UINT8 *bytes)
{
    CHECK(!length);
    for(ULONG i=0;i<world.RequestCount;++i)
        if((const UINT8 *)(&world.Requests[i]->Header+1)==bytes)return world.Requests[i].get();
    CHECK(!"a request");
}
#define PARSE(name,type,member) NDIS_STATUS Parse##name##ToIhv(ULONG n,const UINT8 *p,const TLV_CONTEXT *,type *out) \
    { *out=Behind(n,p)->member; return NDIS_STATUS_SUCCESS; }
PARSE(WdiTaskStartAp,WDI_TASK_START_AP_PARAMETERS,Start)
PARSE(WdiTaskSendApAssociationResponse,WDI_TASK_SEND_AP_ASSOCIATION_RESPONSE_PARAMETERS,Answer)
PARSE(WdiTaskDisconnect,WDI_TASK_DISCONNECT_PARAMETERS,Disconnect)
PARSE(WdiSetSaeAuthParams,WDI_SET_SAE_AUTH_PARAMS_COMMAND,Sae)
NDIS_STATUS ParseWdiSetAddCipherKeysToIhv(ULONG n,const UINT8 *p,const TLV_CONTEXT *,WDI_SET_ADD_CIPHER_KEYS_PARAMETERS *out)
{
    auto &keys=Behind(n,p)->Keys;
    out->SetCipherKey.SimpleAssign(keys.data(),(UINT32)keys.size());
    return NDIS_STATUS_SUCCESS;
}
NDIS_STATUS ParseWdiSetDeleteCipherKeysToIhv(ULONG,const UINT8 *,const TLV_CONTEXT *,WDI_SET_DELETE_CIPHER_KEYS_PARAMETERS *)
{
    CHECK(!"not used");
}
template<class T> static NDIS_STATUS Generated(const T &value,ULONG *length,UINT8 **out)
{
    *out=new UINT8[sizeof(value)];
    memcpy(*out,&value,sizeof(value));
    *length=sizeof(value);
    return NDIS_STATUS_SUCCESS;
}
void FreeGenerated(UINT8 *p) { delete[] p; }
#define GENERATE(name,type) NDIS_STATUS Generate##name##FromIhv(type *p,ULONG,TLV_CONTEXT *,ULONG *n,UINT8 **out)
GENERATE(WdiIndicationSaeAuthParamsNeeded,WDI_INDICATION_SAE_AUTH_PARAMS_NEEDED_PARAMETERS)
{
    SAE_NEWS s={};
    memcpy(s.Mac,p->BssId.Address,6);
    s.Type=p->SAEIndicationType;
    s.HasStatus=p->Optional.SAEStatus_IsPresent!=0;
    s.Status=p->SAEStatus;
    s.HasConfirm=p->Optional.SAEConfirmFrame_IsPresent!=0;
    if(p->Optional.SAECommitFrame_IsPresent) {
        s.Length=p->SAECommitFrame.ElementCount;
        CHECK(s.Length<=sizeof(s.Bytes));
        memcpy(s.Bytes,p->SAECommitFrame.pElements,s.Length);
    }
    CHECK(!s.HasConfirm || p->SAEConfirmFrame.ElementCount==s.Length);
    return Generated(s,n,out);
}
GENERATE(WdiIndicationApAssociationRequestReceived,WDI_INDICATION_AP_ASSOCIATION_REQUEST_PARAMETERS)
{
    return Generated(p->IncomingRequestInfo.AssocRequestParams.PeerMacAddress,n,out);
}
GENERATE(WdiIndicationSendApAssociationResponseComplete,WDI_INDICATION_SEND_AP_ASSOCIATION_RESPONSE_COMPLETE_PARAMETERS)
{
    ADMITTED a={};
    memcpy(a.Mac,p->AssocResponseResult.PeerMACAddress.Address,6);
    a.Algorithm=p->AssocResponseResult.AuthAlgorithm;
    a.Cipher=p->AssocResponseResult.UnicastCipherAlgorithm;
    return Generated(a,n,out);
}
GENERATE(WdiIndicationDisassociation,WDI_INDICATION_DISASSOCIATION_PARAMETERS)
{
    FAREWELL f={};
    memcpy(f.Mac,p->DisconnectIndicationParameters.MacAddress.Address,6);
    f.Reason=p->DisconnectIndicationParameters.DisassociationWABIReason;
    return Generated(f,n,out);
}
GENERATE(WdiIndicationLinkStateChange,WDI_INDICATION_LINK_STATE_CHANGE_PARAMETERS)
{
    return Generated(p->LinkStateChangeParameters.PeerMACAddress,n,out);
}
GENERATE(WdiIndicationStopAp,WDI_INDICATION_STOP_AP_PARAMETERS) { return Generated(p->Reason,n,out); }

template<class T> static std::vector<T> All(USHORT id)
{
    std::vector<T> all;
    for(auto &n:world.News) {
        if(n.Id!=id)continue;
        T value;
        CHECK(n.Tlv.size()==sizeof(value));
        memcpy(&value,n.Tlv.data(),sizeof(value));
        all.push_back(value);
    }
    return all;
}
static std::vector<SAE_NEWS> Sae() { return All<SAE_NEWS>(WDI_INDICATION_SAE_AUTH_PARAMS_NEEDED); }
static size_t Asked() { return All<WDI_MAC>(WDI_INDICATION_AP_ASSOCIATION_REQUEST_RECEIVED).size(); }

/* ---- the firmware and the bus ---- */

static void MacOf(int who,UCHAR *mac)
{
    memcpy(mac,own,6);
    mac[4]=9;
    mac[5]=(UCHAR)who;
}
static int GuestOf(const UCHAR *mac)
{
    UCHAR one[6];
    for(int i=0;i<GUESTS;++i) {
        MacOf(i,one);
        if(!memcmp(mac,one,6))return i;
    }
    return -1;
}
static int ToFirmware(void *,uint16_t id,uint16_t confirm,const uint8_t *p,size_t length)
{
    BODY answer={0,0,0,0};
    switch(id) {
    case AIC_MM_ADD_IF_REQ:
        world.Owner=p[8]!=0;
        answer={0,VIF};
        break;
    case AIC_APM_SET_BEACON_IE_REQ:
        world.Beacon.assign(p+4,p+4+(p[2]|p[3]<<8));
        break;
    case AIC_APM_START_REQ:
        CHECK(!world.On);
        world.On=true;
        world.Frequency=p[14]|p[15]<<8;
        world.Starts.push_back(world.Frequency);
        answer={0,VIF,2,GROUP};
        break;
    case AIC_APM_STOP_REQ:
        world.On=false;
        break;
    case AIC_ME_STA_ADD_REQ:
        CHECK(GuestOf(p)>=0);
        world.Port[GuestOf(p)]=false;
        answer={(UCHAR)(FIRST_STATION+GuestOf(p)),0,0,0};
        break;
    case AIC_MM_KEY_ADD_REQ:
        CHECK(length==AIC_KEY_ADD_SIZE && p[41]==VIF && p[4]==AIC_KEY_SIZE);
        world.Keys.push_back({p[1],p[0],p[40],p[43]!=0,p[8]});
        if(p[43])world.Last.at(p[1]-FIRST_STATION)=0;
        answer={0,(UCHAR)(p[43]?p[1]:24+p[0]),0,0};
        break;
    case AIC_ME_SET_CONTROL_PORT_REQ:
        CHECK(p[0]>=FIRST_STATION && p[0]<FIRST_STATION+GUESTS);
        world.Port[p[0]-FIRST_STATION]=p[1]!=0;
        if(p[1])world.Selected[world.Frequency<3000]=p[0]; // its first data
        break;
    default:
        break;
    }
    if(confirm)world.Answers.push_back({confirm,answer});
    return 1;
}
static NTSTATUS BusStart(PVOID) { return STATUS_SUCCESS; }
static VOID BusNothing(PVOID) {}
static NTSTATUS BusSend(PVOID,BOOLEAN,const UCHAR *,ULONG) { return STATUS_NOT_SUPPORTED; }
static PVOID BusTake(PVOID,BOOLEAN message,UCHAR **data,ULONG *capacity)
{
    CHECK(!message && !world.Taken);
    world.Taken=true;
    *data=world.Buffer;
    *capacity=sizeof(world.Buffer);
    return &world.Taken;
}
static VOID BusGive(PVOID) { world.Taken=false; }
static NTSTATUS BusSubmit(PVOID,ULONG length,PVOID context)
{
    const aic_tx_layout *layout=aic_tx_layout_get(AIC_TX_USB);
    const UCHAR *d=world.Buffer+layout->bus_header,*frame=d+layout->size;
    const size_t size=d[layout->packet_length]|(size_t)d[layout->packet_length+1]<<8;
    CHECK(length<=sizeof(world.Buffer) && frame+size<=world.Buffer+length);
    const ULONG flags=d[layout->flags]|(ULONG)d[layout->flags+1]<<8;
    CHECK(d[layout->vif]==VIF);
    // The firmware has one place per band for the key of all stations and fills it for an EAPOL
    // frame to one whose port is closed.
    if(!(flags&AIC_TXD_MGMT)) {
        const int who=d[layout->station]-FIRST_STATION;
        static const UCHAR start[]={2,1,0,0}; // the client has to ignore it
        CHECK(who>=0 && who<GUESTS && !world.Port[who] && GuestOf(d+layout->destination)==who);
        CHECK(d[layout->ethertype]==0x88 && d[layout->ethertype+1]==0x8e && size==sizeof(start) && !memcmp(frame,start,size));
        world.Selected[world.Frequency<3000]=d[layout->station];
        const UCHAR *id=d+layout->host_id;
        CHECK(id[0]|id[1]|id[2]|id[3]);
        world.Confirms.push_back({AIC_CONFIRM_DONE|AIC_CONFIRM_ACKED,0,0,0,id[0],id[1],id[2],id[3]});
        world.Taken=false;
        AicDataSent((AIC_FLIGHT *)context,STATUS_SUCCESS);
        return STATUS_SUCCESS;
    }
    BODY plain(frame,frame+size);
    const bool closed=(frame[1]&0x40)!=0;
    if(closed) {
        // The firmware must not touch it: it would spoil it.
        CHECK(!(flags&AIC_TXD_MGMT_ROBUST));
        // Without 802.11b rates it is the place for 5 GHz on both bands.
        const bool low=world.Frequency<3000 && !world.Owner && !(flags&AIC_TXD_MGMT_NO_CCK);
        CHECK(d[layout->station]==world.Selected[low]);
        CHECK(!world.Port[d[layout->station]-FIRST_STATION]);
        CHECK(OpenFrame(&world.Last.at(GuestOf(frame+4)),frame,size,&plain));
    }
    CHECK(!(flags&AIC_TXD_MGMT_ROBUST) || !memcmp(frame+4,everybody,6));
    world.Air.push_back({d[layout->station],flags,closed,plain});
    const UCHAR *host=d+layout->host_id;
    if(host[0]|host[1]|host[2]|host[3])
        world.Confirms.push_back({AIC_CONFIRM_DONE|AIC_CONFIRM_ACKED,0,0,0,host[0],host[1],host[2],host[3]});
    world.Taken=false;
    AicDataSent((AIC_FLIGHT *)context,STATUS_SUCCESS);
    return STATUS_SUCCESS;
}
static VOID BusHealth(PVOID,BOOLEAN,AIC_PIPE_HEALTH *) {}
static const AIC_BUS_OPERATIONS operations={BusStart,BusNothing,BusNothing,BusSend,BusTake,BusSubmit,BusGive,BusHealth};
static VOID Kick(PVOID,BOOLEAN) {}

/* ---- the engine ---- */

static AIC_PORT *Port() { return &world.Wifi->Port[1]; }
static void Settle()
{
    AicSettleOwner(world.Wifi);
    AicSettleKeys(Port(),FALSE);
}
// Until nothing happens by itself any more.
static void Run()
{
    AIC_WIFI *w=world.Wifi;
    static AIC_EAPOL sent;
    for(;;) {
        AicOwnerFrames(w);
        Settle();
        if(!world.Answers.empty()) {
            const auto answer=world.Answers.front();
            world.Answers.pop_front();
            CHECK(aic_share_receive(&w->Share,answer.first)==AicClientOwner);
            aic_ap_on_event(w->Owner.Machine,answer.first,answer.second.data(),answer.second.size());
        } else if(!world.Confirms.empty() && !world.Mute) {
            const BODY confirm=world.Confirms.front();
            world.Confirms.pop_front();
            AicDataConfirm(&w->Data,confirm.data(),(ULONG)confirm.size());
            while(AicDataTakeEapol(&w->Data,&sent)) {
                CHECK(sent.Management && !sent.Question);
                AicOwnerSent(w,sent.Token,sent.Acknowledged);
                Settle();
            }
        } else {
            break;
        }
        Settle();
    }
    CHECK(!w->Share.lost);
}
static void Pass(ULONG milliseconds)
{
    AIC_OWNER &o=world.Wifi->Owner;
    for(ULONG at=0;at<milliseconds;at+=10) {
        world.Now+=10;
        if(o.TimerArmed && world.Now>=o.TimerAt) {
            o.TimerArmed=FALSE;
            aic_ap_on_timeout(o.Machine);
        }
        Run();
    }
}

/* ---- the system ---- */

static FAKE_REQUEST *Request(USHORT id)
{
    CHECK(world.RequestCount<ARRAYSIZE(world.Requests));
    auto &r=world.Requests[world.RequestCount++];
    r=std::make_unique<FAKE_REQUEST>();
    r->Id=id;
    r->Header.PortId=GROUP_PORT;
    r->Header.TransactionId=1000+world.RequestCount;
    return r.get();
}
template<class L> static void Give(FAKE_REQUEST *r,L &list,const BODY &bytes)
{
    r->Bytes.push_back(bytes);
    list.SimpleAssign(r->Bytes.back().data(),(UINT32)bytes.size());
}
static NTSTATUS Submit(FAKE_REQUEST *r)
{
    AIC_WIFI *w=world.Wifi;
    switch(r->Id) {
    case WDI_SET_SAE_AUTH_PARAMS: AicSetSae(Port(),r,&r->Header,sizeof(r->Header)); break;
    case WDI_SET_ADD_CIPHER_KEYS: AicAddKeys(Port(),r,&r->Header,sizeof(r->Header)); break;
    default: CHECK(AicOwnerDispatch(w,r->Id,r,&r->Header,sizeof(r->Header))); break;
    }
    Run();
    CHECK(r->Done);
    return r->Status;
}
static UINT8 name[]="hotspot";
static NTSTATUS Start(std::vector<int> algorithms)
{
    WDI_CIPHER_ALGO cipher=WDI_CIPHER_ALGO_CCMP;
    std::vector<WDI_AUTH_ALGO> list;
    for(int a:algorithms)list.push_back((WDI_AUTH_ALGO)a);
    auto r=Request(WDI_TASK_START_AP);
    r->Start.DesiredSSID.SimpleAssign(name,7);
    r->Start.AuthenticationAlgorithms.SimpleAssign(list.data(),(UINT32)list.size());
    r->Start.UnicastCipherAlgorithms.SimpleAssign(&cipher,1);
    r->Start.MulticastCipherAlgorithms.SimpleAssign(&cipher,1);
    const NTSTATUS status=Submit(r);
    if(NT_SUCCESS(status))CHECK(world.On && world.News.back().Id==WDI_INDICATION_START_AP_COMPLETE && !world.News.back().Status);
    else CHECK(!world.On);
    return status;
}
static void Stop()
{
    CHECK(Submit(Request(WDI_TASK_STOP_AP))==STATUS_SUCCESS);
    Pass(1000);
    CHECK(!world.On && AicOwnerStopped(world.Wifi));
    CHECK(world.News.back().Id==WDI_INDICATION_STOP_AP_COMPLETE);
}
static void Forget()
{
    world.News.clear();
    world.Air.clear();
    world.Keys.clear();
}
static BODY Pattern(size_t length,int first)
{
    BODY b(length);
    for(size_t i=0;i<length;++i)b[i]=(UCHAR)(first+i);
    return b;
}
static FAKE_REQUEST *SaeRequest(int who,WDI_SAE_REQUEST_TYPE type)
{
    auto r=Request(WDI_SET_SAE_AUTH_PARAMS);
    MacOf(who,r->Sae.BssId.Address);
    r->Sae.SAERequestType=type;
    return r;
}
// The kind of the request and the status as Windows gives them to a station.
static FAKE_REQUEST *CommitRequest(int who,bool h2e,int status,int first)
{
    auto r=SaeRequest(who,h2e?WDI_SAE_REQUEST_TYPE_COMMIT_H2E_PARAMS:WDI_SAE_REQUEST_TYPE_COMMIT_PARAMS);
    auto &c=r->Sae.SAECommitParams;
    r->Sae.Optional.SAECommitParams_IsPresent=true;
    c.FiniteCyclicGroup=19;
    c.StatusCode=(UINT16)status;
    if(first>=0) {
        c.Optional.Scalar_IsPresent=c.Optional.Element_IsPresent=true;
        Give(r,c.Scalar,Pattern(32,first));
        Give(r,c.Element,Pattern(64,first+32));
    }
    return r;
}
static FAKE_REQUEST *ConfirmRequest(int who,int first)
{
    auto r=SaeRequest(who,WDI_SAE_REQUEST_TYPE_CONFIRM_PARAMS);
    r->Sae.Optional.SAEConfirmParams_IsPresent=true;
    r->Sae.SAEConfirmParams.SendConfirm=1;
    Give(r,r->Sae.SAEConfirmParams.Confirm,Pattern(32,first));
    return r;
}
static NTSTATUS Verdict(int who,int status)
{
    auto r=SaeRequest(who,status?WDI_SAE_REQUEST_TYPE_FAILURE:WDI_SAE_REQUEST_TYPE_SUCCESS);
    r->Sae.Optional.SAEStatus_IsPresent=status>0; // -1: a failure without one
    r->Sae.SAEStatus=(WDI_SAE_STATUS)status;
    return Submit(r);
}
static NTSTATUS Decide(int who,int reason)
{
    auto r=Request(WDI_TASK_SEND_AP_ASSOCIATION_RESPONSE);
    r->Answer.AssocResponseParameters={(UINT8)!reason,(UINT16)reason};
    MacOf(who,r->Answer.IncomingRequestInfo.AssocRequestParams.PeerMacAddress.Address);
    return Submit(r);
}
// -1: everybody.
static void SendAway(int who)
{
    auto r=Request(WDI_TASK_DISCONNECT);
    if(who<0)memcpy(r->Disconnect.DisconnectParameters.MacAddress.Address,everybody,6);
    else MacOf(who,r->Disconnect.DisconnectParameters.MacAddress.Address);
    r->Disconnect.DisconnectParameters.Disassociation80211Reason=3;
    CHECK(Submit(r)==STATUS_SUCCESS);
}
static void AddKey(FAKE_REQUEST *r,WDI_CIPHER_KEY_TYPE type,int who,UINT32 id,int first,WDI_CIPHER_ALGO cipher)
{
    WDI_SET_ADD_CIPHER_KEYS_CONTAINER e={};
    e.CipherKeyTypeInfo={type,cipher};
    if(who>=0) {
        e.Optional.PeerMacAddress_IsPresent=true;
        MacOf(who,e.PeerMacAddress.Address);
    }
    e.Optional.CipherKeyID_IsPresent=id!=0;
    e.CipherKeyID.CipherKeyID=id;
    const bool signing=cipher==WDI_CIPHER_ALGO_BIP;
    (signing?e.Optional.BIPKey_IsPresent:e.Optional.CCMPKey_IsPresent)=true;
    Give(r,signing?e.BIPKey:e.CCMPKey,BODY(16,(UCHAR)first));
    r->Keys.push_back(e);
}
static NTSTATUS PairwiseKey(int who,int first)
{
    auto r=Request(WDI_SET_ADD_CIPHER_KEYS);
    AddKey(r,WDI_CIPHER_KEY_TYPE_PAIRWISE_KEY,who,0,first,WDI_CIPHER_ALGO_CCMP);
    return Submit(r);
}
static NTSTATUS DataKey(UINT32 id,int first)
{
    auto r=Request(WDI_SET_ADD_CIPHER_KEYS);
    AddKey(r,WDI_CIPHER_KEY_TYPE_GROUP_KEY,-1,id,first,WDI_CIPHER_ALGO_CCMP);
    return Submit(r);
}
static NTSTATUS SigningKey(UINT32 id,int first,WDI_CIPHER_ALGO cipher=WDI_CIPHER_ALGO_BIP)
{
    auto r=Request(WDI_SET_ADD_CIPHER_KEYS);
    AddKey(r,WDI_CIPHER_KEY_TYPE_IGTK,-1,id,first,cipher);
    return Submit(r);
}

/* ---- the clients ---- */

static void FromGuest(int who,int type,const BODY &body)
{
    BODY f(24);
    f[0]=(UCHAR)type;
    memcpy(&f[4],own,6);
    MacOf(who,&f[10]);
    memcpy(&f[16],own,6);
    const unsigned sequence=world.Sequence++;
    f[22]=(UCHAR)(sequence<<4);
    f[23]=(UCHAR)(sequence>>4);
    f.insert(f.end(),body.begin(),body.end());
    BODY p(AIC_RX_DESCRIPTOR);
    p[0]=(UCHAR)f.size();
    p[1]=(UCHAR)(f.size()>>8);
    p[17]=(UCHAR)-50;
    p[42]=(UCHAR)world.Frequency;
    p[43]=(UCHAR)(world.Frequency>>8);
    p[48]=0x42;
    p[49]=p[50]=0xff;
    p.insert(p.end(),f.begin(),f.end());
    AicDataFrame(&world.Wifi->Data,p.data(),(ULONG)p.size());
    Run();
}
static BODY SaeBody(int transaction,int status,const BODY &rest)
{
    BODY b={3,0,(UCHAR)transaction,0,(UCHAR)status,0};
    b.insert(b.end(),rest.begin(),rest.end());
    return b;
}
static BODY CommitOf(int first,bool h2e=false)
{
    BODY rest={19,0};
    const BODY numbers=Pattern(96,first);
    rest.insert(rest.end(),numbers.begin(),numbers.end());
    return SaeBody(1,h2e?126:0,rest);
}
static BODY ConfirmOf(int first)
{
    BODY rest={1,0};
    const BODY numbers=Pattern(32,first);
    rest.insert(rest.end(),numbers.begin(),numbers.end());
    return SaeBody(2,0,rest);
}
static void Associate(int who,int akm,int capabilities,bool h2e=false)
{
    BODY b={0x11,0x04,10,0, 0,7,'h','o','t','s','p','o','t', 1,8,12,18,24,36,48,72,96,108,
        48,20,1,0,0,0x0f,0xac,4,1,0,0,0x0f,0xac,4,1,0,0,0x0f,0xac,(UCHAR)akm,(UCHAR)capabilities,0,
        221,7,0,0x50,0xf2,2,0,1,0};
    if(h2e)b.insert(b.end(),{244,1,0x20});
    FromGuest(who,0x00,b);
}
// The last frame on the air: from us to this client, not encrypted.
static void CheckSaeFrame(int who,const BODY &body)
{
    CHECK(!world.Air.empty());
    const AIR &a=world.Air.back();
    UCHAR mac[6];
    MacOf(who,mac);
    CHECK(a.Frame[0]==0xb0 && !memcmp(&a.Frame[4],mac,6) && !memcmp(&a.Frame[10],own,6) && !memcmp(&a.Frame[16],own,6));
    CHECK(!a.Closed);
    CHECK(BODY(a.Frame.begin()+24,a.Frame.end())==body);
}
static void CheckNews(const SAE_NEWS &news,int who,int type,const BODY &body)
{
    CHECK(GuestOf(news.Mac)==who && news.Type==type && !news.HasStatus);
    CHECK(news.HasConfirm==(type==WDI_SAE_INDICATION_TYPE_CONFIRM_FRAME));
    CHECK(BODY(news.Bytes,news.Bytes+news.Length)==body);
}
static void Exchange(int who,bool h2e)
{
    static int first;
    const size_t before=Sae().size();
    first=(first+7)%100;
    const BODY commit=CommitOf(first,h2e),confirm=ConfirmOf(first+1);
    FromGuest(who,0xb0,commit);
    CHECK(Sae().size()==before+1);
    CheckNews(Sae().back(),who,WDI_SAE_INDICATION_TYPE_COMMIT_FRAME,commit);
    CHECK(Submit(CommitRequest(who,h2e,h2e?126:0,first+2))==STATUS_SUCCESS);
    CheckSaeFrame(who,CommitOf(first+2,h2e));
    FromGuest(who,0xb0,confirm);
    CHECK(Sae().size()==before+2);
    CheckNews(Sae().back(),who,WDI_SAE_INDICATION_TYPE_CONFIRM_FRAME,confirm);
    CHECK(Submit(ConfirmRequest(who,first+3))==STATUS_SUCCESS);
    CheckSaeFrame(who,ConfirmOf(first+3));
    CHECK(Verdict(who,0)==STATUS_SUCCESS);
}
static void Join(int who,int akm,int capabilities,bool h2e=false)
{
    if(akm==SAE)Exchange(who,h2e);
    else FromGuest(who,0xb0,{0,0,1,0,0,0});
    const size_t asked=Asked(),sae=Sae().size();
    Associate(who,akm,capabilities,h2e);
    CHECK(Asked()==asked+1);
    CHECK(Decide(who,0)==STATUS_SUCCESS);
    const auto admitted=All<ADMITTED>(WDI_INDICATION_SEND_AP_ASSOCIATION_RESPONSE_COMPLETE);
    CHECK(GuestOf(admitted.back().Mac)==who && admitted.back().Cipher==WDI_CIPHER_ALGO_CCMP);
    CHECK(admitted.back().Algorithm==(akm==SAE?WDI_AUTH_ALGO_WPA3_SAE:WDI_AUTH_ALGO_RSNA_PSK));
    CHECK(PairwiseKey(who,0x30+who)==STATUS_SUCCESS && world.Port[who]);
    CHECK(Sae().size()==sae);
}
// Whether the farewell to this client is to be encrypted, or that to everybody (-1) signed.
static bool Farewell(int who)
{
    for(auto &a:world.Air) {
        if(a.Frame[0]!=0xc0 || (who<0?memcmp(&a.Frame[4],everybody,6)!=0:GuestOf(&a.Frame[4])!=who))continue;
        CHECK(a.Station==(who<0?(int)GROUP:FIRST_STATION+who));
        CHECK(a.Frame.size()==26 && a.Frame[24]==3 && !a.Frame[25]);
        return who<0?(a.Flags&AIC_TXD_MGMT_ROBUST)!=0:a.Closed;
    }
    CHECK(!"a farewell");
}
static bool Protects(int who)
{
    world.Air.clear();
    SendAway(who);
    return Farewell(who);
}

/* ---- the tests ---- */

static void Create(BOOLEAN sae=TRUE)
{
    static AIC_BUS_LINK link;
    AIC_WIFI *w=new AIC_WIFI();
    world.Wifi=w;
    world.Now=100000;
    world.RequestCount=0;
    world.On=false;
    world.Starts.clear();
    Forget();
    w->Phase=AicUp;
    w->RadioOn=TRUE;
    w->DirectSae=sae;
    w->Modes=AIC_MODE_HT|AIC_MODE_VHT;
    w->GroupLinkState=TRUE;
    w->GroupOnLink=2; // without asking for the country of the access point
    for(unsigned i=0;i<AIC_PATHS;++i) {
        w->Port[i].Wifi=w;
        w->Port[i].Number=i;
    }
    w->Port->Station=new aic_sta();
    CHECK(aic_sta_config_device(&w->Port->Station->config,aic_device_find(AIC_BUS_USB,0xa69c,0x8d81),0,w->Modes,AIC_WIDTH_80));
    memcpy(Port()->Identity.mac,own,6);
    Port()->PortId=GROUP_PORT;
    w->Direct.Owner=TRUE;
    w->ChannelCount=aic_channels_world(w->Channels,ARRAYSIZE(w->Channels));
    KeInitializeEvent(&w->Wake,SynchronizationEvent,FALSE);
    aic_share_init(&w->Share,ToFirmware,w);
    AicDataInit(&w->Data,&w->Wake,Kick);
    for(auto &port:w->Port)AicDataAddPath(&w->Data,&port.Path,&port);
    link={};
    link.Operations=&operations;
    link.Layout=AIC_TX_USB;
    link.DataSends=AIC_DATA_SENDS;
    CHECK(AicDataOpen(&w->Data,&link,AIC_REMOTE_STA)==STATUS_SUCCESS);
    CHECK(AicOwnerCreate(w)==STATUS_SUCCESS);
}
static void Destroy()
{
    AIC_WIFI *w=world.Wifi;
    CHECK(AicOwnerStopped(w) && world.Answers.empty() && world.Confirms.empty() && !world.Taken);
    for(ULONG i=0;i<world.RequestCount;++i)CHECK(world.Requests[i]->Done);
    AicOwnerFree(w);
    AicDataClose(&w->Data);
    delete w->Port->Station;
    delete w;
    CHECK(!fake_allocations);
}
// What the beacon says: its key managements as bits, and its RSN capabilities.
static unsigned Announced(int *capabilities)
{
    const BODY &b=world.Beacon;
    for(size_t at=36;at+2<=b.size();at+=2u+b[at+1]) {
        if(b[at]!=48)continue;
        const UCHAR *rsn=&b[at+2];
        unsigned suites=0;
        const int count=rsn[12];
        for(int i=0;i<count;++i)suites|=1u<<rsn[14+4*i+3];
        *capabilities=rsn[14+4*count];
        return suites;
    }
    *capabilities=0;
    return 0;
}
// Which kind of group the list of the system makes.
static void TestModes()
{
    static const struct {
        std::vector<int> List;
        bool Allowed; // DirectSae
        int Mode;
        unsigned Suites;
        int Capabilities; // about protection
    } cases[]={
        {{7},TRUE,AIC_AP_WPA2,1<<PSK,0},
        {{7},FALSE,AIC_AP_WPA2,1<<PSK,0},
        {{9,7},TRUE,AIC_AP_TRANSITION,1<<PSK|1<<SAE,MFP_CAPABLE},
        {{7,9},TRUE,AIC_AP_TRANSITION,1<<PSK|1<<SAE,MFP_CAPABLE},
        {{9},TRUE,AIC_AP_WPA3,1<<SAE,MFP_REQUIRED},
        {{1},TRUE,AIC_AP_OPEN,0,0},
    };
    for(auto &c:cases) {
        Create(c.Allowed);
        int capabilities;
        CHECK(Start(c.List)==STATUS_SUCCESS);
        CHECK(world.Wifi->Owner.Protected==c.Mode && Announced(&capabilities)==c.Suites);
        CHECK((capabilities&MFP_REQUIRED)==c.Capabilities);
        Stop();
        Destroy();
    }
}
static void TestJoin()
{
    // Both methods for the element, both kinds of group, and a client with the
    // password alone beside them.
    for(int only=0;only<2;++only) {
        Create();
        CHECK(Start(only?std::vector<int>{9}:std::vector<int>{9,7})==STATUS_SUCCESS);
        CHECK(DataKey(1,0x11)==STATUS_SUCCESS);
        Join(0,SAE,MFP_REQUIRED);
        Join(1,SAE,MFP_CAPABLE,true);
        if(!only) {
            Join(2,PSK,0);
            CHECK(!Protects(2));
            Join(2,PSK,MFP_CAPABLE);
            CHECK(Protects(2));
        } else {
            // The password alone is not enough here.
            FromGuest(2,0xb0,{0,0,1,0,0,0});
            const size_t asked=Asked();
            Associate(2,PSK,MFP_CAPABLE);
            CHECK(Asked()==asked);
        }
        CHECK(Protects(0));
        // It may come back, with another exchange.
        Pass(1000);
        Join(0,SAE,MFP_REQUIRED,true);
        CHECK(Protects(1) && Protects(0));
        Stop();
        Destroy();
    }
}
// Our commit that is not one: the client is to try again.
static void TestRefusals()
{
    Create();
    CHECK(Start({9})==STATUS_SUCCESS);
    const BODY token=Pattern(40,0x60);
    for(int h2e=0;h2e<2;++h2e) {
        FromGuest(0,0xb0,CommitOf(1,h2e!=0));
        auto r=CommitRequest(0,h2e!=0,76,-1);
        r->Sae.SAECommitParams.Optional.AntiCloggingToken_IsPresent=true;
        Give(r,r->Sae.SAECommitParams.AntiCloggingToken,token);
        CHECK(Submit(r)==STATUS_SUCCESS);
        BODY rest={19,0};
        if(h2e)rest.insert(rest.end(),{255,(UCHAR)(token.size()+1),93});
        rest.insert(rest.end(),token.begin(),token.end());
        CheckSaeFrame(0,SaeBody(1,76,rest));
        // That was the end of it.
        CHECK(Verdict(0,0)==STATUS_INVALID_DEVICE_STATE);
        FromGuest(0,0xb0,CommitOf(1,h2e!=0));
        CHECK(Submit(CommitRequest(0,false,77,-1))==STATUS_SUCCESS);
        CheckSaeFrame(0,SaeBody(1,77,{19,0}));
    }
    // The verdict: the numbers of the system become status codes of 802.11.
    static const struct { int Given,Sent; } verdicts[]={{-1,1},{1,1},{35,15},{13,77},{14,77},{15,1},{34,1},{50,1},{53,1}};
    for(auto &v:verdicts) {
        for(int confirmed=0;confirmed<2;++confirmed) {
            FromGuest(0,0xb0,CommitOf(2));
            CHECK(Submit(CommitRequest(0,false,0,3))==STATUS_SUCCESS);
            if(confirmed)FromGuest(0,0xb0,ConfirmOf(4));
            CHECK(Verdict(0,v.Given)==STATUS_SUCCESS);
            const BODY &f=world.Air.back().Frame;
            CHECK(f[0]==0xb0 && f[24]==3 && f[26]==(confirmed?2:1) && f[28]==v.Sent && !f[29]);
            CHECK(Verdict(0,v.Given)==STATUS_INVALID_DEVICE_STATE);
        }
    }
    // Who has been refused does not get in.
    const size_t asked=Asked();
    Associate(0,SAE,MFP_REQUIRED);
    CHECK(Asked()==asked);
    // All of these ends are the system's own, so it hears nothing of them.
    for(auto &s:Sae())CHECK(s.Type!=WDI_SAE_INDICATION_TYPE_ERROR);
    Stop();
    Destroy();
}
// Requests that say too little, come too early or are about nobody.
static void TestWrong()
{
    Create();
    CHECK(Verdict(0,0)==STATUS_INVALID_DEVICE_STATE); // no group
    CHECK(Start({9,7})==STATUS_SUCCESS);
    CHECK(Submit(CommitRequest(0,false,0,1))==STATUS_INVALID_DEVICE_STATE);
    FromGuest(0,0xb0,CommitOf(1));
    CHECK(Submit(CommitRequest(1,false,0,1))==STATUS_INVALID_DEVICE_STATE);
    CHECK(Submit(CommitRequest(0,false,0,-1))==STATUS_INVALID_PARAMETER); // no numbers
    CHECK(Submit(SaeRequest(0,WDI_SAE_REQUEST_TYPE_COMMIT_PARAMS))==STATUS_INVALID_PARAMETER);
    CHECK(Submit(SaeRequest(0,WDI_SAE_REQUEST_TYPE_CONFIRM_PARAMS))==STATUS_INVALID_PARAMETER);
    CHECK(Submit(SaeRequest(0,(WDI_SAE_REQUEST_TYPE)7))==STATUS_NOT_SUPPORTED);
    CHECK(Submit(ConfirmRequest(0,1))==STATUS_INVALID_DEVICE_STATE); // before the commit
    CHECK(Verdict(0,0)==STATUS_INVALID_DEVICE_STATE); // before the client's confirm
    CHECK(world.Air.empty());
    // None of it has done harm; both of ours in a row are fine, too.
    CHECK(Submit(CommitRequest(0,false,0,1))==STATUS_SUCCESS && Submit(ConfirmRequest(0,2))==STATUS_SUCCESS);
    CHECK(world.Air.size()==2 && world.Air[0].Frame[26]==1 && world.Air[1].Frame[26]==2);
    FromGuest(0,0xb0,ConfirmOf(3));
    CHECK(Verdict(0,0)==STATUS_SUCCESS);
    const size_t asked=Asked();
    Associate(0,SAE,MFP_REQUIRED);
    CHECK(Asked()==asked+1);
    // The other half of the port, the client of a group, is not concerned.
    world.Wifi->Direct.Owner=FALSE;
    CHECK(Verdict(0,0)==STATUS_INVALID_DEVICE_STATE);
    world.Wifi->Direct.Owner=TRUE;
    Stop();
    Destroy();
}
// The system hears when a client has given up, but not when the group ends.
static void TestEnded()
{
    Create();
    CHECK(Start({9})==STATUS_SUCCESS);
    FromGuest(0,0xb0,CommitOf(1));
    CHECK(Submit(CommitRequest(0,false,0,1))==STATUS_SUCCESS);
    CHECK(Sae().size()==1);
    Pass(AIC_AP_SAE_MS+100);
    CHECK(Sae().size()==2);
    const SAE_NEWS end=Sae().back();
    CHECK(GuestOf(end.Mac)==0 && end.Type==WDI_SAE_INDICATION_TYPE_ERROR && end.HasStatus &&
        end.Status==WDI_SAE_STATUS_FAILURE && !end.Length);
    CHECK(Submit(ConfirmRequest(0,1))==STATUS_INVALID_DEVICE_STATE);
    // Accepted, but it never asks to be associated.
    Exchange(1,false);
    CHECK(Sae().size()==4);
    Pass(AIC_AP_SAE_ACCEPTED_MS+100);
    CHECK(Sae().size()==5 && GuestOf(Sae().back().Mac)==1 && Sae().back().Type==WDI_SAE_INDICATION_TYPE_ERROR);
    FromGuest(2,0xb0,CommitOf(1));
    CHECK(Sae().size()==6);
    Stop();
    CHECK(Sae().size()==6);
    Destroy();
}
// A verdict after the association request, which may overtake it.
static void TestLate()
{
    for(int accepted=0;accepted<2;++accepted) {
        Create();
        CHECK(Start({9})==STATUS_SUCCESS && DataKey(1,0x11)==STATUS_SUCCESS);
        FromGuest(0,0xb0,CommitOf(1));
        CHECK(Submit(CommitRequest(0,false,0,1))==STATUS_SUCCESS);
        FromGuest(0,0xb0,ConfirmOf(1));
        CHECK(Submit(ConfirmRequest(0,1))==STATUS_SUCCESS);
        Associate(0,SAE,MFP_REQUIRED);
        CHECK(Asked()==1);
        CHECK(Verdict(0,accepted?0:1)==STATUS_SUCCESS);
        const NTSTATUS answer=Decide(0,0);
        if(accepted) {
            CHECK(answer==STATUS_SUCCESS && PairwiseKey(0,0x31)==STATUS_SUCCESS && world.Port[0]);
            // By now the handshake has proven the password.
            CHECK(Verdict(0,1)==STATUS_INVALID_DEVICE_STATE && world.Port[0]);
        } else {
            CHECK(answer==STATUS_INVALID_DEVICE_STATE && PairwiseKey(0,0x31)==STATUS_INVALID_DEVICE_STATE);
        }
        Stop();
        Destroy();
    }
}
static bool GroupOpen()
{
    const AIC_GROUP_DATA *g=Port()->Path.Group;
    CHECK(g);
    return g->Clients[0].Route.port_open!=0;
}
static void TestKeys()
{
    static const int kinds[]={AIC_AP_WPA2,AIC_AP_TRANSITION,AIC_AP_WPA3};
    for(int kind:kinds) {
        Create();
        CHECK(Start(kind==AIC_AP_WPA2?std::vector<int>{7}:kind==AIC_AP_WPA3?std::vector<int>{9}:std::vector<int>{9,7})==STATUS_SUCCESS);
        CHECK(world.Wifi->Owner.Protected==kind);
        const NTSTATUS signing=SigningKey(4,0x41);
        CHECK(signing==(kind==AIC_AP_WPA2?STATUS_INVALID_DEVICE_STATE:STATUS_SUCCESS));
        // It is no key for data.
        CHECK(!GroupOpen());
        CHECK(DataKey(1,0x11)==STATUS_SUCCESS && GroupOpen());
        CHECK(SigningKey(4,0x41,WDI_CIPHER_ALGO_CCMP)==STATUS_NOT_SUPPORTED);
        CHECK(SigningKey(3,0x41)==STATUS_INVALID_PARAMETER && SigningKey(6,0x41)==STATUS_INVALID_PARAMETER);
        CHECK(DataKey(4,0x12)==STATUS_INVALID_PARAMETER && DataKey(0,0x12)==STATUS_INVALID_PARAMETER);
        CHECK(world.Keys.size()==(kind==AIC_AP_WPA2?1u:2u));
        const KEY data=world.Keys.back();
        CHECK(data.Station==0xff && data.Index==1 && data.Cipher==AIC_SUITE_CCMP && data.First==0x11 && !data.Pairwise);
        if(kind!=AIC_AP_WPA2) {
            const KEY &first=world.Keys.front();
            CHECK(first.Station==0xff && first.Index==4 && first.Cipher==AIC_SUITE_BIP_CMAC && first.First==0x41 && !first.Pairwise);
            // The same one again changes nothing, another one does.
            CHECK(SigningKey(4,0x41)==STATUS_SUCCESS && world.Keys.size()==2);
            CHECK(SigningKey(5,0x51)==STATUS_SUCCESS && world.Keys.size()==3 && world.Keys.back().Index==5);
            // Both kinds in one request, as after a new handshake.
            auto r=Request(WDI_SET_ADD_CIPHER_KEYS);
            AddKey(r,WDI_CIPHER_KEY_TYPE_GROUP_KEY,-1,2,0x22,WDI_CIPHER_ALGO_CCMP);
            AddKey(r,WDI_CIPHER_KEY_TYPE_IGTK,-1,4,0x42,WDI_CIPHER_ALGO_BIP);
            CHECK(Submit(r)==STATUS_SUCCESS && world.Keys.size()==5);
        }
        // What goes to everybody is signed once there is a key for it. The end of a group
        // has no such frame: each client gets one of its own first, and then nobody is left.
        const bool guarded=kind!=AIC_AP_WPA2;
        const int akm=guarded?SAE:PSK,capabilities=guarded?MFP_REQUIRED:0;
        Join(0,akm,capabilities);
        CHECK(Protects(-1)==guarded);
        Join(1,akm,capabilities);
        world.Air.clear();
        Stop();
        CHECK(Farewell(1)==guarded);
        for(auto &a:world.Air)CHECK(memcmp(&a.Frame[4],everybody,6));
        // The next group has none of them.
        world.Keys.clear();
        CHECK(Start({9})==STATUS_SUCCESS && world.Keys.empty() && !GroupOpen());
        CHECK(SigningKey(4,0x41)==STATUS_SUCCESS && world.Keys.size()==1);
        Stop();
        Destroy();
    }
}
// A group that starts again on the channel of the station gets its keys back,
// each for its purpose.
static void TestRestart()
{
    Create();
    AIC_WIFI *w=world.Wifi;
    w->GroupClearMs=300;
    CHECK(Start({9,7})==STATUS_SUCCESS && world.Frequency<5000);
    CHECK(DataKey(2,0x12)==STATUS_SUCCESS && SigningKey(4,0x41)==STATUS_SUCCESS && SigningKey(5,0x51)==STATUS_SUCCESS);
    world.Keys.clear();
    AIC_LINK &l=w->Port->Link;
    l.Up=TRUE;
    l.Frequency=5180;
    l.Width=AIC_WIDTH_20;
    Pass(1000);
    CHECK(world.On && world.Starts.size()==2 && world.Frequency==5180);
    CHECK(w->Owner.Protected==AIC_AP_TRANSITION);
    int capabilities;
    CHECK(Announced(&capabilities)==(1u<<PSK|1u<<SAE));
    CHECK(world.Keys.size()==3);
    static const UCHAR index[]={2,4,5},cipher[]={AIC_SUITE_CCMP,AIC_SUITE_BIP_CMAC,AIC_SUITE_BIP_CMAC},first[]={0x12,0x41,0x51};
    for(int i=0;i<3;++i) {
        const KEY &k=world.Keys[i];
        CHECK(k.Station==0xff && k.Index==index[i] && k.Cipher==cipher[i] && k.First==first[i]);
    }
    CHECK(GroupOpen());
    Join(0,SAE,MFP_REQUIRED);
    CHECK(Protects(0));
    Stop();
    Destroy();
}
// A group with the password alone is what it was: SAE is nothing it knows.
static void TestWpa2()
{
    Create();
    CHECK(Start({7})==STATUS_SUCCESS && DataKey(1,0x11)==STATUS_SUCCESS);
    FromGuest(0,0xb0,CommitOf(1));
    CHECK(Sae().empty() && Submit(CommitRequest(0,false,0,1))==STATUS_INVALID_DEVICE_STATE);
    Join(1,PSK,0);
    Join(2,PSK,MFP_CAPABLE);
    CHECK(!Protects(1) && !Protects(2));
    CHECK(Sae().empty());
    Stop();
    for(auto &a:world.Air)CHECK(!(a.Flags&AIC_TXD_MGMT_ROBUST) && !a.Closed);
    Destroy();
}
// The firmware confirms a farewell to everybody late or never. Nobody waits for it, so
// neither may harm the next group, and a list full of them may not keep a frame back.
static void TestUnconfirmed()
{
    for(int guarded=0;guarded<2;++guarded) {
        const int akm=guarded?SAE:PSK,capabilities=guarded?MFP_REQUIRED:0;
        Create();
        AIC_DATA *d=&world.Wifi->Data;
        for(int late=0;late<2;++late) {
            CHECK(Start({guarded?9:7})==STATUS_SUCCESS && DataKey(1,0x11)==STATUS_SUCCESS);
            if(guarded)CHECK(SigningKey(4,0x41)==STATUS_SUCCESS);
            Join(0,akm,capabilities);
            world.Mute=true;
            for(int i=0;i<AIC_EAPOL_SLOTS+2;++i)CHECK(Protects(-1)==(guarded!=0));
            const auto kept=world.Confirms;
            CHECK(kept.size()==AIC_EAPOL_SLOTS+2);
            world.Confirms.clear();
            Stop();
            for(auto &e:d->Eapol)CHECK(e.State==AIC_EAPOL::Free);
            static AIC_EAPOL sent;
            for(auto &c:kept)if(late)AicDataConfirm(d,c.data(),(ULONG)c.size());
            CHECK(!AicDataTakeEapol(d,&sent) && d->Strays==(late?kept.size():0u));
            world.Mute=false;
        }
        // Late ones that belong to the group before.
        CHECK(Start({guarded?9:7})==STATUS_SUCCESS && DataKey(1,0x11)==STATUS_SUCCESS);
        Join(0,akm,capabilities);
        CHECK(Protects(0)==(guarded!=0));
        Stop();
        Destroy();
    }
}
int main()
{
    fake_init();
    TestModes();
    TestJoin();
    TestRefusals();
    TestWrong();
    TestEnded();
    TestLate();
    TestKeys();
    TestRestart();
    TestWpa2();
    TestUnconfirmed();
    puts("group with WPA3: ok");
}

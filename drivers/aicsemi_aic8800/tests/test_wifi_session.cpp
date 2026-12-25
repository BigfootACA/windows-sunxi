/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * The transport stream, the session, the engine thread, the WDI commands and
 * the station state machine together, against simulated firmware behind
 * simulated USB pipes. Everything runs on real threads. A wait that never
 * ends is the failure this test looks for first; alarm() ends it and shows
 * where the threads stand.
 */
#undef NDEBUG
#include "../wifi/wifi.h"
#include "../chip/aic_start.h"
#include "../wifi/trace.h"
#include "open_frame.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <csignal>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <unistd.h>
#include <utility>

#define CHECK(e) do { if(!(e)) { fprintf(stderr,"%s:%d: %s\n",__FILE__,__LINE__,#e); abort(); } } while(0)
#define ABORTED ((NDIS_STATUS)0xc001000c)

static std::mutex guard;
static std::condition_variable news;
// Looks again after every report, and once a millisecond for the rest.
template<class F> static void WaitFor(F f)
{
    std::unique_lock<std::mutex> l(guard);
    while(!f())news.wait_for(l,std::chrono::milliseconds(1));
}

/* ---- the rest of the fake WiFiCx ---- */

struct FAKE_REQUEST {
    USHORT Id,Port=1;
    UINT Length=sizeof(WDI_MESSAGE_HEADER);
    struct : WDI_MESSAGE_HEADER { UINT8 Rest[256]; } Header={};
    WDI_SCAN_PARAMETERS Scan;
    WDI_TASK_ABORT_PARAMETERS Abort={};
    WDI_TASK_CONNECT_PARAMETERS Connect; // of a roam task as well
    WDI_SET_SAE_AUTH_PARAMS_COMMAND Sae;
    WDI_TASK_P2P_DISCOVER_PARAMETERS Discover;
    WDI_TASK_P2P_SEND_REQUEST_ACTION_FRAME_PARAMETERS Ask;
    WDI_TASK_P2P_SEND_RESPONSE_ACTION_FRAME_PARAMETERS Answer;
    WDI_SET_P2P_LISTEN_STATE_PARAMETERS Listen;
    WDI_SET_ADVERTISEMENT_INFORMATION_PARAMETERS Advertise;
    WDI_TASK_CHANGE_OPERATION_MODE_PARAMETERS Mode;
    WDI_TASK_START_AP_PARAMETERS Start;
    WDI_TASK_SEND_AP_ASSOCIATION_RESPONSE_PARAMETERS Admit;
    UINT16 Reason=0;
    WDI_MAC Peer={};
    std::vector<WDI_SET_ADD_CIPHER_KEYS_CONTAINER> Keys;
    UINT8 KeyBytes[16]={};
    std::shared_ptr<void> Store;
    std::vector<UINT8> Reply;
    UINT8 Radio=1;
    int Completed=0;
    NTSTATUS Status=0;
};
struct INDICATION { USHORT Id,Port; UINT32 Transaction,Ihv; NDIS_STATUS Status; std::vector<UINT8> Body; };
static std::map<UINT32,std::shared_ptr<FAKE_REQUEST>> requests; // by transaction
static std::vector<INDICATION> indications;
static int deviceFailed;
static FAKE_REQUEST *parsing;

USHORT WifiRequestGetMessageId(WIFIREQUEST r) { return r->Id; }
PVOID WifiRequestGetInOutBuffer(WIFIREQUEST r,UINT *in,UINT *out)
{
    std::lock_guard<std::mutex> l(guard);
    CHECK(!r->Completed);
    parsing=r;
    *in=r->Length;
    *out=sizeof(r->Header);
    return &r->Header;
}
void WifiRequestComplete(WIFIREQUEST r,NTSTATUS status,UINT written)
{
    std::lock_guard<std::mutex> l(guard);
    CHECK(++r->Completed==1);
    r->Status=status;
    CHECK(written<=sizeof(r->Header));
    r->Reply.assign((UINT8 *)&r->Header,(UINT8 *)&r->Header+written);
    // Nobody may look into it any more.
    memset(&r->Header,0xdd,sizeof(r->Header));
    news.notify_all();
}
static void System(const INDICATION &);
void WifiDeviceReceiveIndication(WDFDEVICE,USHORT id,WDFMEMORY memory)
{
    size_t size;
    auto h=(WDI_MESSAGE_HEADER *)fake_memory(memory,&size);
    std::unique_lock<std::mutex> l(guard);
    INDICATION i={id,h->PortId,h->TransactionId,h->IhvSpecificId,h->Status,{}};
    i.Body.assign((UINT8 *)(h+1),(UINT8 *)h+size);
    if(i.Transaction) {
        // A completion follows its request, and only an accepted one has any.
        auto r=requests.at(i.Transaction);
        CHECK(r->Completed==1 && NT_SUCCESS(r->Status));
        for(auto &old:indications)CHECK(old.Transaction!=i.Transaction);
        CHECK(i.Ihv==i.Transaction+1000 && i.Port==r->Port);
    }
    indications.push_back(i);
    news.notify_all();
    l.unlock();
    if(id==WDI_INDICATION_SAE_AUTH_PARAMS_NEEDED)System(i);
}
NDIS_STATUS ParseWdiTaskScanToIhv(ULONG,const UINT8 *,const TLV_CONTEXT *,WDI_SCAN_PARAMETERS *p)
{
    *p=parsing->Scan;
    return NDIS_STATUS_SUCCESS;
}
NDIS_STATUS ParseWdiAbortTaskToIhv(ULONG,const UINT8 *,const TLV_CONTEXT *,WDI_TASK_ABORT_PARAMETERS *p)
{
    *p=parsing->Abort;
    return NDIS_STATUS_SUCCESS;
}
NDIS_STATUS ParseWdiTaskConnectToIhv(ULONG,const UINT8 *,const TLV_CONTEXT *,WDI_TASK_CONNECT_PARAMETERS *p)
{
    *p=parsing->Connect;
    return NDIS_STATUS_SUCCESS;
}
NDIS_STATUS ParseWdiTaskRoamToIhv(ULONG,const UINT8 *,const TLV_CONTEXT *,WDI_TASK_ROAM_PARAMETERS *p)
{
    p->ConnectParameters=parsing->Connect.ConnectParameters;
    p->PreferredBSSEntryList=parsing->Connect.PreferredBSSEntryList;
    return NDIS_STATUS_SUCCESS;
}
NDIS_STATUS ParseWdiTaskDisconnectToIhv(ULONG,const UINT8 *,const TLV_CONTEXT *,WDI_TASK_DISCONNECT_PARAMETERS *p)
{
    p->DisconnectParameters.Disassociation80211Reason=parsing->Reason;
    p->DisconnectParameters.MacAddress=parsing->Peer;
    return NDIS_STATUS_SUCCESS;
}
NDIS_STATUS ParseWdiSetAddCipherKeysToIhv(ULONG,const UINT8 *,const TLV_CONTEXT *,WDI_SET_ADD_CIPHER_KEYS_PARAMETERS *p)
{
    p->SetCipherKey.SimpleAssign(parsing->Keys.data(),(UINT32)parsing->Keys.size());
    return NDIS_STATUS_SUCCESS;
}
NDIS_STATUS ParseWdiSetDeleteCipherKeysToIhv(ULONG,const UINT8 *,const TLV_CONTEXT *,WDI_SET_DELETE_CIPHER_KEYS_PARAMETERS *p)
{
    p->CipherKeyInfo.SimpleAssign(parsing->Keys.data(),(UINT32)parsing->Keys.size());
    return NDIS_STATUS_SUCCESS;
}
NDIS_STATUS ParseWdiTaskSetRadioStateToIhv(ULONG,const UINT8 *,const TLV_CONTEXT *,WDI_SET_RADIO_STATE_PARAMETERS *p)
{
    p->SoftwareRadioState=parsing->Radio;
    return NDIS_STATUS_SUCCESS;
}
NDIS_STATUS ParseWdiTaskDot11ResetToIhv(ULONG,const UINT8 *,const TLV_CONTEXT *,WDI_TASK_DOT11_RESET_PARAMETERS *)
{
    return NDIS_STATUS_SUCCESS;
}
NDIS_STATUS ParseWdiSetAdapterConfigurationToIhv(ULONG,const UINT8 *,const TLV_CONTEXT *,
    WDI_SET_FIRMWARE_CONFIGURATION_PARAMETERS *)
{
    return NDIS_STATUS_SUCCESS;
}
NDIS_STATUS ParseWdiSetSaeAuthParamsToIhv(ULONG,const UINT8 *,const TLV_CONTEXT *,WDI_SET_SAE_AUTH_PARAMS_COMMAND *p)
{
    *p=parsing->Sae;
    return NDIS_STATUS_SUCCESS;
}
#define PARSED(name,type,field) \
    NDIS_STATUS Parse##name##ToIhv(ULONG,const UINT8 *,const TLV_CONTEXT *,type *p) \
    { \
        *p=parsing->field; \
        return NDIS_STATUS_SUCCESS; \
    }
PARSED(WdiTaskP2pDiscover,WDI_TASK_P2P_DISCOVER_PARAMETERS,Discover)
PARSED(WdiTaskP2pSendRequestActionFrame,WDI_TASK_P2P_SEND_REQUEST_ACTION_FRAME_PARAMETERS,Ask)
PARSED(WdiTaskP2pSendResponseActionFrame,WDI_TASK_P2P_SEND_RESPONSE_ACTION_FRAME_PARAMETERS,Answer)
PARSED(WdiSetP2pListenState,WDI_SET_P2P_LISTEN_STATE_PARAMETERS,Listen)
PARSED(WdiSetAdvertisementInformation,WDI_SET_ADVERTISEMENT_INFORMATION_PARAMETERS,Advertise)
PARSED(WdiTaskChangeOperationMode,WDI_TASK_CHANGE_OPERATION_MODE_PARAMETERS,Mode)
PARSED(WdiTaskStartAp,WDI_TASK_START_AP_PARAMETERS,Start)
PARSED(WdiTaskSendApAssociationResponse,WDI_TASK_SEND_AP_ASSOCIATION_RESPONSE_PARAMETERS,Admit)
static NDIS_STATUS Generated(const void *p,size_t n,ULONG *length,UINT8 **out)
{
    *out=new UINT8[n];
    memcpy(*out,p,n);
    *length=(ULONG)n;
    return NDIS_STATUS_SUCCESS;
}
void FreeGenerated(UINT8 *p) { delete[] p; }
NDIS_STATUS GenerateWdiIndicationRadioStatusFromIhv(WDI_INDICATION_RADIO_STATUS_PARAMETERS *p,ULONG,
    TLV_CONTEXT *,ULONG *n,UINT8 **out)
{
    return Generated(p,sizeof(*p),n,out);
}
// An action frame, received or sent.
struct ACTION { UINT8 Peer[6],Token,Type; USHORT Context; UINT32 Length; UINT8 Bytes[512]; };
static NDIS_STATUS GeneratedAction(int type,const UINT8 *peer,UINT8 token,const BYTES &elements,const BYTES *context,
    ULONG *n,UINT8 **out)
{
    ACTION a={};
    memcpy(a.Peer,peer,6);
    a.Token=token;
    a.Type=(UINT8)type;
    a.Length=elements.ElementCount;
    CHECK(a.Length<=sizeof(a.Bytes));
    if(a.Length)memcpy(a.Bytes,elements.pElements,a.Length);
    if(context)a.Context=(USHORT)(context->pElements[0]|context->pElements[1]<<8);
    return Generated(&a,sizeof(a),n,out);
}
NDIS_STATUS GenerateWdiIndicationP2pActionFrameReceivedFromIhv(WDI_INDICATION_P2P_ACTION_FRAME_RECEIVED_PARAMETERS *p,ULONG,
    TLV_CONTEXT *,ULONG *n,UINT8 **out)
{
    const auto &i=p->FrameInfo;
    CHECK(i.Optional.DeviceContext_IsPresent && i.DeviceContext.ElementCount==2);
    return GeneratedAction(i.FrameParams.ActionFrameType,i.FrameParams.PeerDeviceAddress.Address,
        i.FrameParams.DialogToken,i.FrameIEs,&i.DeviceContext,n,out);
}
NDIS_STATUS GenerateWdiIndicationP2pSendRequestActionFrameCompleteFromIhv(
    WDI_INDICATION_P2P_SEND_REQUEST_ACTION_FRAME_COMPLETE_PARAMETERS *p,ULONG,TLV_CONTEXT *,ULONG *n,UINT8 **out)
{
    const auto &r=p->SendActionFrameResult;
    return GeneratedAction(0,r.FrameParameters.PeerDeviceAddress.Address,r.FrameParameters.DialogToken,r.FrameIEs,nullptr,n,out);
}
NDIS_STATUS GenerateWdiIndicationP2pSendResponseActionFrameCompleteFromIhv(
    WDI_INDICATION_P2P_SEND_RESPONSE_ACTION_FRAME_COMPLETE_PARAMETERS *p,ULONG,TLV_CONTEXT *,ULONG *n,UINT8 **out)
{
    const auto &r=p->SendActionFrameResult;
    return GeneratedAction(0,r.FrameParameters.PeerDeviceAddress.Address,r.FrameParameters.DialogToken,r.FrameIEs,nullptr,n,out);
}
NDIS_STATUS GenerateWdiIndicationP2pGroupOperatingChannelFromIhv(
    WDI_INDICATION_P2P_GROUP_OPERATING_CHANNEL_PARAMETERS *p,ULONG,TLV_CONTEXT *,ULONG *n,UINT8 **out)
{
    CHECK(p->APBandInformation.BandID==(p->Channel.ChannelNumber<15?WDI_BAND_ID_2400:WDI_BAND_ID_5000));
    const UINT32 values[3]={p->Channel.OperatingClass,p->Channel.ChannelNumber,(UINT32)p->IndicateReason};
    return Generated(values,sizeof(values),n,out);
}
struct NETWORK { UINT8 Bssid[6],Channel,Beacon,Response; signed char Rssi; };
NDIS_STATUS GenerateWdiIndicationBssEntryListFromIhv(WDI_INDICATION_BSS_ENTRY_LIST_PARAMETERS *p,ULONG,
    TLV_CONTEXT *,ULONG *n,UINT8 **out)
{
    std::vector<NETWORK> list;
    CHECK(p->Optional.DeviceDescriptor_IsPresent && p->DeviceDescriptor.ElementCount);
    for(auto &e:p->DeviceDescriptor.Storage) {
        NETWORK w={};
        memcpy(w.Bssid,e.BSSID.Address,6);
        w.Channel=(UINT8)e.ChannelInfo.ChannelNumber;
        w.Rssi=(signed char)e.SignalInfo.RSSI;
        w.Beacon=(UINT8)e.Optional.BeaconFrame_IsPresent;
        w.Response=(UINT8)e.Optional.ProbeResponseFrame_IsPresent;
        // A body starts at the timestamp.
        if(w.Beacon)CHECK(e.BeaconFrame.pElements[0]==0x5a);
        list.push_back(w);
    }
    return Generated(list.data(),list.size()*sizeof(NETWORK),n,out);
}
struct ASSOCIATION { UINT8 Bssid[6]; int Status,Code; bool Psk,Sae,Mfp; int Phy,Cipher; UINT32 Request,Response,Beacon,Answer; UINT8 Bytes[12]; };
NDIS_STATUS GenerateWdiIndicationAssociationResultFromIhv(WDI_INDICATION_ASSOCIATION_RESULT_LIST *p,ULONG,
    TLV_CONTEXT *,ULONG *n,UINT8 **out)
{
    auto &e=p->AssociationResults.Storage.at(0);
    auto &r=e.AssociationResultParameters;
    ASSOCIATION a={};
    memcpy(a.Bssid,e.BSSID.Address,6);
    a.Status=r.AssociationStatus;
    a.Code=(int)r.StatusCode;
    a.Psk=r.AuthAlgorithm==WDI_AUTH_ALGO_RSNA_PSK && r.UnicastCipherAlgorithm==WDI_CIPHER_ALGO_CCMP;
    a.Sae=r.AuthAlgorithm==WDI_AUTH_ALGO_WPA3_SAE && r.UnicastCipherAlgorithm==WDI_CIPHER_ALGO_CCMP;
    a.Mfp=r.MulticastMgmtCipherAlgorithm==WDI_CIPHER_ALGO_BIP;
    if(e.Optional.AuthenticationResponseFrame_IsPresent)a.Answer=e.AuthenticationResponseFrame.ElementCount;
    CHECK(e.ActivePhyTypeList.ElementCount==1 && !r.PortAuthorized);
    a.Phy=e.ActivePhyTypeList.pElements[0];
    a.Cipher=r.UnicastCipherAlgorithm;
    if(e.Optional.AssociationRequestFrame_IsPresent) {
        a.Request=e.AssociationRequestFrame.ElementCount;
        a.Response=e.AssociationResponseFrame.ElementCount;
        a.Beacon=e.BeaconProbeResponse.ElementCount;
        memcpy(a.Bytes,e.AssociationRequestFrame.pElements,6);
        memcpy(a.Bytes+6,e.AssociationResponseFrame.pElements,6);
    }
    return Generated(&a,sizeof(a),n,out);
}
struct NEEDED { UINT8 Bssid[6]; int Type,Status; UINT32 Commit,Confirm; UINT8 Bytes[6]; };
NDIS_STATUS GenerateWdiIndicationSaeAuthParamsNeededFromIhv(WDI_INDICATION_SAE_AUTH_PARAMS_NEEDED_PARAMETERS *p,ULONG,
    TLV_CONTEXT *,ULONG *n,UINT8 **out)
{
    NEEDED s={};
    memcpy(s.Bssid,p->BssId.Address,6);
    s.Type=p->SAEIndicationType;
    if(p->Optional.SAEStatus_IsPresent)s.Status=p->SAEStatus;
    if(p->Optional.SAECommitFrame_IsPresent) {
        s.Commit=p->SAECommitFrame.ElementCount;
        memcpy(s.Bytes,p->SAECommitFrame.pElements,6);
    }
    if(p->Optional.SAEConfirmFrame_IsPresent)s.Confirm=p->SAEConfirmFrame.ElementCount;
    return Generated(&s,sizeof(s),n,out);
}
struct LINKSTATE { UINT8 Bssid[6]; UINT32 Rate,ReceiveRate,Channel; int Rssi,Quality; UINT32 Width; };
NDIS_STATUS GenerateWdiIndicationLinkStateChangeFromIhv(WDI_INDICATION_LINK_STATE_CHANGE_PARAMETERS *p,ULONG,
    TLV_CONTEXT *,ULONG *n,UINT8 **out)
{
    LINKSTATE s={};
    CHECK(p->LinkInfo.ElementCount==1);
    auto &l=p->LinkInfo.pElements[0];
    memcpy(s.Bssid,p->LinkStateChangeParameters.PeerMACAddress.Address,6);
    s.Rate=p->LinkStateChangeParameters.TxLinkSpeed;
    s.ReceiveRate=p->LinkStateChangeParameters.RxLinkSpeed;
    s.Quality=p->LinkStateChangeParameters.LinkQuality;
    s.Channel=l.ChannelNumber;
    s.Rssi=l.RSSI;
    s.Width=l.Bandwidth;
    return Generated(&s,sizeof(s),n,out);
}
NDIS_STATUS GenerateWdiIndicationRoamingNeededFromIhv(WDI_INDICATION_ROAMING_NEEDED_PARAMETERS *p,ULONG,
    TLV_CONTEXT *,ULONG *n,UINT8 **out)
{
    const int reason=p->RoamingReason;
    return Generated(&reason,sizeof(reason),n,out);
}
struct FAREWELL { UINT8 Bssid[6]; int Status,Reason; };
NDIS_STATUS GenerateWdiIndicationDisassociationFromIhv(WDI_INDICATION_DISASSOCIATION_PARAMETERS *p,ULONG,
    TLV_CONTEXT *,ULONG *n,UINT8 **out)
{
    FAREWELL f={};
    memcpy(f.Bssid,p->DisconnectIndicationParameters.MacAddress.Address,6);
    f.Status=(int)p->DisconnectIndicationParameters.DisassociationWABIReason;
    if(p->Optional.DeauthFrame_IsPresent)f.Reason=p->DeauthFrame.pElements[0]|p->DeauthFrame.pElements[1]<<8;
    return Generated(&f,sizeof(f),n,out);
}
// A station that wants to join our group, and what has become of it.
struct CALLER { UINT8 Mac[6]; int Again; UINT32 Length; UINT8 Bytes[4]; };
NDIS_STATUS GenerateWdiIndicationApAssociationRequestReceivedFromIhv(WDI_INDICATION_AP_ASSOCIATION_REQUEST_PARAMETERS *p,ULONG,
    TLV_CONTEXT *,ULONG *n,UINT8 **out)
{
    CALLER c={};
    const auto &i=p->IncomingRequestInfo;
    memcpy(c.Mac,i.AssocRequestParams.PeerMacAddress.Address,6);
    c.Again=i.AssocRequestParams.IsReassociationRequest;
    c.Length=i.AssocRequestFrame.ElementCount;
    memcpy(c.Bytes,i.AssocRequestFrame.pElements,4);
    return Generated(&c,sizeof(c),n,out);
}
struct ADMITTED { UINT8 Mac[6]; int Code; bool Psk; int Phy; UINT32 Response,Beacon; bool Rsn; };
NDIS_STATUS GenerateWdiIndicationSendApAssociationResponseCompleteFromIhv(
    WDI_INDICATION_SEND_AP_ASSOCIATION_RESPONSE_COMPLETE_PARAMETERS *p,ULONG,TLV_CONTEXT *,ULONG *n,UINT8 **out)
{
    ADMITTED a={};
    const auto &r=p->AssocResponseResult;
    memcpy(a.Mac,r.PeerMACAddress.Address,6);
    CHECK(r.IsReassociationRequest==r.IsReAssociationResponse);
    a.Psk=r.AuthAlgorithm==WDI_AUTH_ALGO_RSNA_PSK && r.UnicastCipherAlgorithm==WDI_CIPHER_ALGO_CCMP;
    CHECK(r.MulticastCipherAlgorithm==r.UnicastCipherAlgorithm && p->ActivePhyList.ElementCount==1);
    a.Phy=p->ActivePhyList.pElements[0];
    a.Response=p->AssocResponseFrame.ElementCount;
    // Capabilities, status, association ID.
    a.Code=a.Response<4?-1:p->AssocResponseFrame.pElements[2]|p->AssocResponseFrame.pElements[3]<<8;
    a.Beacon=p->BeaconIEs.ElementCount;
    // As the system does it: a frame body, with timestamp, interval and capabilities.
    for(UINT32 i=12;i+2<=a.Beacon;i+=2+p->BeaconIEs.pElements[i+1])
        a.Rsn|=p->BeaconIEs.pElements[i]==AIC_ELEMENT_RSN;
    return Generated(&a,sizeof(a),n,out);
}
NDIS_STATUS GenerateWdiIndicationStopApFromIhv(WDI_INDICATION_STOP_AP_PARAMETERS *p,ULONG,TLV_CONTEXT *,ULONG *n,UINT8 **out)
{
    CHECK(p->Reason>=1 && p->Reason<=3);
    return Generated(&p->Reason,sizeof(p->Reason),n,out);
}
struct STATISTICS { WDI_MESSAGE_HEADER Header; UINT32 Peers; UINT64 Sent,Received; int Phy; };
NDIS_STATUS GenerateWdiGetStatisticsFromIhv(WDI_GET_STATISTICS_PARAMETERS *p,ULONG reserved,
    TLV_CONTEXT *,ULONG *n,UINT8 **out)
{
    STATISTICS s={};
    CHECK(reserved==sizeof(s.Header) && p->PhyStatistics.ElementCount==1);
    s.Peers=p->PeerMACStatistics.ElementCount;
    s.Sent=p->PeerMACStatistics.pElements[0].TransmittedFrameCount;
    s.Received=p->PeerMACStatistics.pElements[0].ReceivedFrameCount;
    s.Phy=p->PhyStatistics.pElements[0].PhyType;
    return Generated(&s,sizeof(s),n,out);
}
struct TOKEN { WDI_MESSAGE_HEADER Header; UINT8 Token; };
NDIS_STATUS GenerateWdiGetNextActionFrameDialogTokenFromIhv(WDI_GET_NEXT_ACTION_FRAME_DIALOG_TOKEN_PARAMETERS *p,
    ULONG reserved,TLV_CONTEXT *,ULONG *n,UINT8 **out)
{
    TOKEN t={};
    CHECK(reserved==sizeof(t.Header) && p->NextDialogToken);
    t.Token=p->NextDialogToken;
    return Generated(&t,sizeof(t),n,out);
}
void WdfDeviceSetFailed(WDFDEVICE,int)
{
    std::lock_guard<std::mutex> l(guard);
    ++deviceFailed;
    news.notify_all();
}
struct THREAD { KEVENT Done; KSTART_ROUTINE *Routine; PVOID Context; pthread_t Thread; };
static thread_local THREAD *self;
static void *ThreadMain(void *p)
{
    self=(THREAD *)p;
    self->Routine(self->Context);
    return nullptr;
}
NTSTATUS PsCreateSystemThread(HANDLE *h,int,OBJECT_ATTRIBUTES *,void *,void *,KSTART_ROUTINE *f,PVOID c)
{
    auto t=new THREAD{{},f,c,{}};
    KeInitializeEvent(&t->Done,NotificationEvent,FALSE);
    pthread_create(&t->Thread,nullptr,ThreadMain,t);
    *h=t;
    return STATUS_SUCCESS;
}
void PsTerminateSystemThread(NTSTATUS) { KeSetEvent(&self->Done,0,FALSE); }
void ObDereferenceObject(PVOID p)
{
    auto t=(THREAD *)p;
    pthread_join(t->Thread,nullptr);
    delete t;
}

/* ---- NetAdapterCx: a thread per queue ---- */

// Received by the system, in order; under guard.
static std::vector<std::vector<UCHAR>> received;
struct FAKE_QUEUE {
    alignas(16) char Context[256]={};
    enum { Packets=16, Fragments=64, Capacity=4096 };
    bool Transmit;
    NET_PACKET_QUEUE_CONFIG Config;
    EVT_WDF_OBJECT_CONTEXT_CLEANUP *Cleanup;
    NET_PACKET Packet[Packets]={};
    NET_FRAGMENT Fragment[Fragments]={};
    NET_FRAGMENT_VIRTUAL_ADDRESS Address[Fragments]={};
    NET_PACKET_IEEE8021Q Priority[Packets]={};
    NET_RING PacketRing={0,0,0,Packets,Packet};
    NET_RING FragmentRing={0,0,0,Fragments,Fragment};
    NET_RING_COLLECTION Rings={{&PacketRing,&FragmentRing}};
    std::vector<std::vector<UCHAR>> Memory;
    std::mutex Lock;
    std::condition_variable Change;
    bool Armed=false,Notified=false,Stop=false;
    std::vector<std::pair<std::vector<UCHAR>,UCHAR>> Out; // frame, priority
    size_t Next=0;
    pthread_t Thread;
};
struct FAKE_ADAPTER {
    alignas(16) char Context[256]={};
    NET_ADAPTER_DATAPATH_CALLBACKS Callbacks;
    EVT_WDF_OBJECT_CONTEXT_CLEANUP *Cleanup;
    FAKE_QUEUE *Tx=nullptr,*Rx=nullptr;
    // With a queue for each client: Peers at most.
    size_t Peers=0;
    std::mutex PeerLock;
    std::map<std::vector<UCHAR>,FAKE_QUEUE *> Peer;
    WIFI_ADAPTER_TYPE Type;
};
struct NETADAPTER_INIT { WIFI_ADAPTER_TYPE Type; NET_ADAPTER_DATAPATH_CALLBACKS Callbacks; size_t Peers=0; };
WIFI_ADAPTER_TYPE WifiAdapterInitGetType(NETADAPTER_INIT *i) { return i->Type; }
ULONG WifiAdapterGetPortId(NETADAPTER a) { return a->Type==WIFI_ADAPTER_WIFI_DIRECT_ROLE?3:1; }
struct FAKE_DIRECT {
    alignas(16) char Context[256]={};
    EVT_WDF_OBJECT_CONTEXT_CLEANUP *Cleanup;
};
NTSTATUS WifiDirectDeviceCreate(WIFIDIRECT_DEVICE_INIT *,WDF_OBJECT_ATTRIBUTES *a,WIFIDIRECTDEVICE *out)
{
    *out=new FAKE_DIRECT;
    (*out)->Cleanup=a->EvtCleanupCallback;
    return STATUS_SUCCESS;
}

// Puts waiting frames on the ring, each in up to three pieces.
static bool Post(FAKE_QUEUE *q)
{
    bool posted=false;
    auto &p=q->PacketRing,&f=q->FragmentRing;
    std::lock_guard<std::mutex> l(q->Lock);
    while(q->Next<q->Out.size() && NetRingIncrementIndex(&p,p.EndIndex)!=p.BeginIndex) {
        const auto &frame=q->Out[q->Next].first;
        // An empty one stands for a packet that the system has given up.
        const UINT32 count=frame.empty()?0:(UINT32)(q->Next%3+1);
        if((f.BeginIndex+f.NumberOfElements-f.EndIndex-1)%f.NumberOfElements<count)break;
        q->Packet[p.EndIndex]={f.EndIndex,(UINT16)count,{},(UINT8)frame.empty()};
        q->Priority[p.EndIndex].PriorityCodePoint=q->Out[q->Next].second;
        size_t at=0;
        for(UINT32 i=0;i<count;++i) {
            // The first cut is in the middle of the header.
            const size_t n=i+1==count?frame.size()-at:i?20:17;
            q->Memory[f.EndIndex].assign(frame.begin()+(long)at,frame.begin()+(long)(at+n));
            // The offset counts.
            q->Memory[f.EndIndex].insert(q->Memory[f.EndIndex].begin(),5,0xee);
            q->Address[f.EndIndex].VirtualAddress=q->Memory[f.EndIndex].data();
            q->Fragment[f.EndIndex]={n,n+5,5};
            at+=n;
            f.EndIndex=NetRingIncrementIndex(&f,f.EndIndex);
        }
        p.EndIndex=NetRingIncrementIndex(&p,p.EndIndex);
        ++q->Next;
        posted=true;
    }
    return posted;
}
static void Collect(FAKE_QUEUE *q,UINT32 from,bool cancelled)
{
    auto &p=q->PacketRing,&f=q->FragmentRing;
    std::lock_guard<std::mutex> l(guard);
    for(;from!=p.BeginIndex;from=NetRingIncrementIndex(&p,from)) {
        const auto &packet=q->Packet[from];
        if(cancelled) {
            CHECK(packet.Ignore);
            continue;
        }
        CHECK(!packet.Ignore && packet.FragmentCount==1 && packet.Layout.Layer2HeaderLength==24);
        const auto &fragment=q->Fragment[packet.FragmentIndex];
        const auto *data=(UCHAR *)q->Address[packet.FragmentIndex].VirtualAddress;
        CHECK(!fragment.Offset && fragment.ValidLength>24);
        received.emplace_back(data,data+fragment.ValidLength);
    }
    p.EndIndex=(p.BeginIndex+p.NumberOfElements-1)%p.NumberOfElements;
    f.EndIndex=(f.BeginIndex+p.NumberOfElements-1)%f.NumberOfElements;
    news.notify_all();
}
static void *QueueMain(void *context)
{
    auto q=(FAKE_QUEUE *)context;
    auto &p=q->PacketRing;
    q->Config.EvtStart(q);
    if(!q->Transmit)Collect(q,p.BeginIndex,false);
    for(;;) {
        const UINT32 begin=p.BeginIndex;
        const bool posted=q->Transmit && Post(q);
        q->Config.Advance(q);
        if(!q->Transmit)Collect(q,begin,false);
        if(posted || begin!=p.BeginIndex)continue;
        {
            std::lock_guard<std::mutex> l(q->Lock);
            if(q->Stop)break;
            q->Armed=true;
            q->Notified=false;
        }
        q->Config.Notify(q,TRUE);
        {
            std::unique_lock<std::mutex> l(q->Lock);
            const bool full=NetRingIncrementIndex(&p,p.EndIndex)==p.BeginIndex;
            q->Change.wait(l,[&]{ return q->Notified || q->Stop || (q->Transmit && !full && q->Next<q->Out.size()); });
        }
        q->Config.Notify(q,FALSE);
        std::lock_guard<std::mutex> l(q->Lock);
        q->Armed=false;
    }
    const UINT32 begin=p.BeginIndex;
    q->Config.Cancel(q);
    q->Config.EvtStop(q);
    CHECK(p.BeginIndex==p.EndIndex && q->FragmentRing.BeginIndex==q->FragmentRing.EndIndex);
    if(!q->Transmit)Collect(q,begin,true);
    return nullptr;
}
static NTSTATUS NewQueue(WDF_OBJECT_ATTRIBUTES *a,NET_PACKET_QUEUE_CONFIG *c,bool transmit,NETPACKETQUEUE *out)
{
    auto q=*out=new FAKE_QUEUE;
    q->Transmit=transmit;
    q->Config=*c;
    q->Cleanup=a->EvtCleanupCallback;
    q->Memory.resize(FAKE_QUEUE::Fragments);
    if(!transmit) {
        for(int i=0;i<FAKE_QUEUE::Fragments;++i) {
            q->Memory[(size_t)i].resize(FAKE_QUEUE::Capacity);
            q->Address[i].VirtualAddress=q->Memory[(size_t)i].data();
            q->Fragment[i]={0,FAKE_QUEUE::Capacity,99};
        }
    }
    return STATUS_SUCCESS;
}
NTSTATUS NetTxQueueCreate(NETTXQUEUE_INIT *i,WDF_OBJECT_ATTRIBUTES *a,NET_PACKET_QUEUE_CONFIG *c,NETPACKETQUEUE *q)
{
    const NTSTATUS status=NewQueue(a,c,true,q);
    i->Queue=*q;
    return status;
}
NTSTATUS NetRxQueueCreate(NETRXQUEUE_INIT *i,WDF_OBJECT_ATTRIBUTES *a,NET_PACKET_QUEUE_CONFIG *c,NETPACKETQUEUE *q)
{
    const NTSTATUS status=NewQueue(a,c,false,q);
    i->Adapter->Rx=*q;
    return status;
}
const NET_RING_COLLECTION *NetTxQueueGetRingCollection(NETPACKETQUEUE q) { return &q->Rings; }
void NetTxQueueGetExtension(NETPACKETQUEUE q,NET_EXTENSION_QUERY *query,NET_EXTENSION *e)
{
    *e={true,query->Name==NET_FRAGMENT_EXTENSION_VIRTUAL_ADDRESS_NAME?(void *)q->Address:(void *)q->Priority};
}
void NetTxQueueNotifyMoreCompletedPacketsAvailable(NETPACKETQUEUE q)
{
    std::lock_guard<std::mutex> l(q->Lock);
    CHECK(q->Armed && !q->Notified);
    q->Notified=true;
    q->Change.notify_all();
}
void NetRxQueueNotifyMoreReceivedPacketsAvailable(NETPACKETQUEUE q)
{
    NetTxQueueNotifyMoreCompletedPacketsAvailable(q);
}
void NetAdapterInitSetDatapathCallbacks(NETADAPTER_INIT *i,NET_ADAPTER_DATAPATH_CALLBACKS *c) { i->Callbacks=*c; }
NTSTATUS NetAdapterCreate(NETADAPTER_INIT *i,WDF_OBJECT_ATTRIBUTES *a,NETADAPTER *out)
{
    *out=new FAKE_ADAPTER;
    (*out)->Callbacks=i->Callbacks;
    (*out)->Type=i->Type;
    (*out)->Peers=i->Peers;
    (*out)->Cleanup=a->EvtCleanupCallback;
    return STATUS_SUCCESS;
}
static void OpenQueues(FAKE_ADAPTER *a)
{
    NETTXQUEUE_INIT tx={a,nullptr};
    NETRXQUEUE_INIT rx={a};
    CHECK(a->Callbacks.Tx(a,&tx)==STATUS_SUCCESS && a->Callbacks.Rx(a,&rx)==STATUS_SUCCESS);
    a->Tx=tx.Queue;
    for(auto q:{a->Tx,a->Rx})pthread_create(&q->Thread,nullptr,QueueMain,q);
}
static void CloseQueue(FAKE_QUEUE *q)
{
    {
        std::lock_guard<std::mutex> l(q->Lock);
        q->Stop=true;
        q->Change.notify_all();
    }
    pthread_join(q->Thread,nullptr);
    q->Cleanup((WDFOBJECT)(void *)q);
    delete q;
}
void WifiAdapterInitAddTxDemux(NETADAPTER_INIT *i,WIFI_ADAPTER_TX_DEMUX *d) { i->Peers=d->Peers; }
void NetAdapterSetDataPathCapabilities(NETADAPTER a,NET_ADAPTER_TX_CAPABILITIES *t,NET_ADAPTER_RX_CAPABILITIES *)
{
    CHECK(t->MaximumNumberOfQueues==a->Peers+1);
}
void WifiAdapterAddPeer(NETADAPTER a,const NET_EUI48_ADDRESS *mac)
{
    NETTXQUEUE_INIT tx={a,nullptr};
    std::lock_guard<std::mutex> l(a->PeerLock);
    CHECK(a->Peer.size()<a->Peers && a->Callbacks.Tx(a,&tx)==STATUS_SUCCESS);
    CHECK(a->Peer.insert({{mac->Address,mac->Address+6},tx.Queue}).second);
    pthread_create(&tx.Queue->Thread,nullptr,QueueMain,tx.Queue);
}
void WifiAdapterRemovePeer(NETADAPTER a,const NET_EUI48_ADDRESS *mac)
{
    std::lock_guard<std::mutex> l(a->PeerLock);
    const auto p=a->Peer.find({mac->Address,mac->Address+6});
    CHECK(p!=a->Peer.end());
    CloseQueue(p->second);
    a->Peer.erase(p);
}
static void CloseQueues(FAKE_ADAPTER *a)
{
    CHECK(a->Peer.empty());
    for(auto q:{a->Tx,a->Rx})
        if(q)CloseQueue(q);
    a->Tx=a->Rx=nullptr;
}
static void Transmit(FAKE_ADAPTER *a,std::vector<UCHAR> frame,UCHAR priority=0)
{
    std::lock_guard<std::mutex> peers(a->PeerLock);
    auto q=a->Tx;
    if(frame.size()>10) {
        const auto p=a->Peer.find({frame.begin()+4,frame.begin()+10});
        if(p!=a->Peer.end())q=p->second;
    }
    std::lock_guard<std::mutex> l(q->Lock);
    q->Out.emplace_back(std::move(frame),priority);
    q->Change.notify_all();
}

// The synchronous path is not used here.
NTSTATUS AicUsbWrite(AIC_USB *,BOOLEAN,const UCHAR *,ULONG) { abort(); }

// With AIC_TEST_TRACE set the events go to stderr.
static const bool tracing=getenv("AIC_TEST_TRACE")!=nullptr;
#define TRACE(...) do { if(tracing)fprintf(stderr,__VA_ARGS__); } while(0)
VOID AicTraceStep(PCSTR s,NTSTATUS st,ULONG v) { TRACE("step %s %#x %u\n",s,(unsigned)st,v); }
static struct { int Split,Stations; } plugged; // what the driver says about the device
VOID AicTraceChip(PCSTR name,const aic_device_id *id,BOOLEAN super,const AIC_USB_CHIP *chip,int split,UCHAR stations)
{
    TRACE("chip %s %04x:%04x super %u revision %x h %u split %d stations %u\n",name,id->vendor,id->product,
        super,chip->Revision,chip->HVariant,split,stations);
    plugged={split,stations};
}
VOID AicTraceState(PCSTR a,PCSTR b) { TRACE("state %s -> %s\n",a,b); }
static std::atomic<unsigned> preSwitches;
VOID AicTraceMessage(PCSTR d,USHORT id,ULONG n,NTSTATUS st,const UCHAR *,ULONG)
{
    TRACE("message %s %#x %u %#x\n",d,id,n,(unsigned)st);
    if(id==AIC_MM_CHANNEL_PRE_SWITCH_IND)++preSwitches;
}
VOID AicTraceCommand(PCSTR s,USHORT id,USHORT,UINT32 t,NTSTATUS st,ULONG)
{
    TRACE("wdi %s %u %u %#x\n",s,id,t,(unsigned)st);
}
VOID AicTraceIndication(USHORT id,USHORT,UINT32 t,NTSTATUS st,ULONG n)
{
    TRACE("indication %u %u %#x %u\n",id,t,(unsigned)st,n);
}
static std::atomic<unsigned> dropped; // messages that a station had no use for
static std::atomic<unsigned> resumed; // sending, without word from the firmware
VOID AicTraceStation(int l,PCSTR s,ULONG a,ULONG b)
{
    TRACE("station %d %s %u %u\n",l,s,a,b);
    dropped+=!strcmp(s,"message dropped");
    resumed+=!strcmp(s,"sending resumed by timeout");
}
static void Scanned(PCSTR stage);
VOID AicTraceScan(PCSTR s,ULONG,ULONG c,ULONG,ULONG n,ULONG ms,NTSTATUS st)
{
    TRACE("scan %s channels %u networks %u %u ms %#x\n",s,c,n,ms,(unsigned)st);
    Scanned(s);
}
VOID AicTraceFailure(PCSTR s,int r,ULONG d) { TRACE("failure %s %d %#x\n",s,r,d); }
VOID AicTraceCounters(ULONG m,ULONG d,ULONG b,ULONG l,ULONG u) { TRACE("counters %u %u %u %u %u\n",m,d,b,l,u); }
VOID AicTraceSurvey(ULONG c,ULONG f,LONG n,ULONG b) { TRACE("survey %u %u %d %u\n",c,f,n,b); }
VOID AicTraceConnect(PCSTR s,ULONG n,ULONG c,int o,ULONG code,ULONG ms)
{
    TRACE("connect %s %u candidate %u outcome %d code %u %u ms\n",s,n,c,o,code,ms);
}
VOID AicTraceSecurity(ULONG n,ULONG c,BOOLEAN s,BOOLEAN m,BOOLEAN r,BOOLEAN h)
{
    TRACE("security %u candidate %u sae %d mfp %d required %d h2e %d\n",n,c,s,m,r,h);
}
VOID AicTraceSae(PCSTR s,USHORT g,USHORT st,ULONG n) { TRACE("sae %s group %u status %u %u bytes\n",s,g,st,n); }
VOID AicTraceKey(PCSTR s,BOOLEAN p,UCHAR i,UINT64,NTSTATUS st) { TRACE("key %s %d %d %#x\n",s,p,i,(unsigned)st); }
// What it says about a group that waits for a roam, and the first value.
static struct {
    std::mutex Lock;
    std::vector<std::pair<std::string,ULONG>> Seen;
    // And in the end about each client that may not have followed a move.
    struct VERDICT { std::string What; ULONG Station,Questions; };
    std::vector<VERDICT> Clients;
} waits;
VOID AicTraceDirect(PCSTR what,NTSTATUS st,ULONG a,ULONG b)
{
    TRACE("direct %s %#x %u %u\n",what,(unsigned)st,a,b);
    std::lock_guard<std::mutex> l(waits.Lock);
    if(!strncmp(what,"client",6) && strstr(what,", questions"))waits.Clients.push_back({what,a,b});
    if(strncmp(what,"group wait",10))return;
    waits.Seen.push_back({what,strstr(what,"at most")?b:a});
}
// Wake-on-WLAN: what the log says, and the reference on D0.
static struct {
    std::vector<std::string> Steps; // under guard
    std::vector<AIC_WOKEN_VALUES> Woken; // the same
    int Offered, Bitmaps, Arps;
    std::atomic<int> Held{0},Holds{0},Reported{0};
    std::atomic<bool> Refuse{false}; // the framework gives none
} standby;
VOID AicTraceStandby(PCSTR what,NTSTATUS st,ULONG a,ULONG b)
{
    TRACE("standby %s %#x %#x %#x\n",what,(unsigned)st,a,b);
    std::lock_guard<std::mutex> l(guard);
    standby.Steps.push_back(NT_SUCCESS(st)?what:std::string(what)+"!");
}
VOID AicTraceWoken(const AIC_WOKEN_VALUES *v)
{
    TRACE("woken by %#x length %u all %d magic %d, %u left\n",v->EtherType,v->Length,v->ToAll,v->Magic,v->Left);
    std::lock_guard<std::mutex> l(guard);
    standby.Woken.push_back(*v);
}
BOOLEAN AicHoldAwake(AIC_WIFI *,BOOLEAN hold)
{
    if(hold && standby.Refuse)return FALSE;
    ++standby.Holds;
    const int now=standby.Held+=hold?1:-1;
    CHECK(now==(hold?1:0));
    return TRUE;
}
void NetAdapterWakeSetMagicPacketCapabilities(NETADAPTER,NET_ADAPTER_WAKE_MAGIC_PACKET_CAPABILITIES *c)
{
    CHECK(c->MagicPacket);
    ++standby.Offered;
}
void NetAdapterReportWakeReasonPacket(NETADAPTER a,const NET_ADAPTER_WAKE_REASON_PACKET *r)
{
    CHECK(r->Magic && WifiAdapterGetPortId(a)==1);
    ++standby.Reported;
}
// Without these two the system would keep the device in D0.
void NetAdapterPowerOffloadSetArpCapabilities(NETADAPTER,const NET_ADAPTER_POWER_OFFLOAD_ARP_CAPABILITIES *c)
{
    CHECK(c->ArpOffload && c->MaximumOffloadCount==1);
    ++standby.Arps;
}
void NetAdapterWakeSetBitmapCapabilities(NETADAPTER,NET_ADAPTER_WAKE_BITMAP_CAPABILITIES *c)
{
    CHECK(c->BitmapPattern && c->MaximumPatternCount && c->MaximumPatternSize);
    ++standby.Bitmaps;
}
// What the log says about the Wi-Fi Direct device.
static struct {
    std::mutex Lock;
    struct STAY { aic_p2p_stay_report Report; ULONG Probes,Lost; };
    std::vector<STAY> Stays;
    std::vector<AIC_SEARCH_VALUES> Searches;
    std::map<std::string,unsigned> Elements;
    std::vector<aic_noa_update> Absences;
    std::vector<std::pair<std::string,AIC_FRAME_VALUES>> Requests; // to send action frames
    std::vector<std::pair<std::string,AIC_KEPT_VALUES>> Kept;
    std::vector<std::pair<std::string,std::vector<UCHAR>>> Air;
    std::string ProbesWhen;
    std::vector<AIC_ENTRY_VALUES> Entries;
    std::vector<AIC_ACTION_VALUES> Actions;
    std::vector<std::pair<std::string,AIC_KEY_FRAME_VALUES>> Keys;
    ULONG Advances,Packets,Skipped; // when the group stopped
    ULONG Heard,Answered,Regular;
} told;
VOID AicTraceStay(const aic_p2p_stay_report *r,ULONG probes,ULONG lost)
{
    TRACE("stay %d for %d %u MHz there %d implied %d %u+%u ms, probes %u/%u mute %u answers %u acked %u/%u lost %u\n",r->event,
        r->purpose,r->frequency,r->there,r->implied,r->wait_ms,r->on_ms,r->probes,probes,r->mute,r->answers,
        r->acknowledged,r->unacknowledged,lost);
    std::lock_guard<std::mutex> l(told.Lock);
    told.Stays.push_back({*r,probes,lost});
}
VOID AicTraceSearch(const AIC_SEARCH_VALUES *v,NTSTATUS st)
{
    TRACE("search %u find %d channels %u heard %u direct %u devices %u networks %u %#x\n",v->Number,v->Find,v->Channels,
        v->Heard,v->Direct,v->Devices,v->Networks,(unsigned)st);
    std::lock_guard<std::mutex> l(told.Lock);
    told.Searches.push_back(*v);
}
VOID AicTraceFrame(PCSTR why,NTSTATUS st,const AIC_FRAME_VALUES *v)
{
    TRACE("frame %s %#x type %u parts %#x %u bytes, elements %u/%u attributes %#x %u MHz token %u\n",why,(unsigned)st,
        v->Type,v->Parts,v->Length,v->Elements,v->Before,v->Attributes,v->Frequency,v->DialogToken);
    std::lock_guard<std::mutex> l(told.Lock);
    told.Requests.push_back({why,*v});
}
VOID AicTraceKept(PCSTR what,const AIC_KEPT_VALUES *v)
{
    TRACE("%s: path %u why %d type %#x %u bytes linked %d all %d clients %u\n",what,v->Path,v->Why,v->EtherType,v->Length,
        v->Linked,v->ToAll,v->Clients);
    std::lock_guard<std::mutex> l(told.Lock);
    told.Kept.push_back({what,*v});
}
VOID AicTraceAction(const AIC_ACTION_VALUES *v)
{
    TRACE("action heard on %u to %s result %d category %u action %u subtype %d token %u length %u status %#x flags %#x\n",
        v->Frequency,v->To,v->Result,v->Category,v->Action,v->Subtype,v->Token,v->Length,v->Status,v->Flags);
    std::lock_guard<std::mutex> l(told.Lock);
    told.Actions.push_back(*v);
}
VOID AicTraceEntry(const AIC_ENTRY_VALUES *v)
{
    TRACE("entry queue %u type %#x %u bytes in %u parsed %d ignored %d linked %d all %d known %d dozing %d\n",v->Queue,
        v->EtherType,v->Length,v->Fragments,v->Parsed,v->Ignored,v->Linked,v->ToAll,v->Known,v->Dozing);
    std::lock_guard<std::mutex> l(told.Lock);
    told.Entries.push_back(*v);
}
VOID AicTraceQueues(PCSTR when,ULONG advances,ULONG packets,ULONG skipped)
{
    TRACE("queues %s: advances %u packets %u skipped %u\n",when,advances,packets,skipped);
    std::lock_guard<std::mutex> l(told.Lock);
    told.Advances=advances;
    told.Packets=packets;
    told.Skipped=skipped;
}
VOID AicTraceAir(PCSTR what,const UCHAR *frame,ULONG length)
{
    TRACE("on the air: %s, %u bytes\n",what,length);
    std::lock_guard<std::mutex> l(told.Lock);
    told.Air.push_back({what,{frame,frame+length}});
}
VOID AicTraceProbes(PCSTR when,ULONG heard,ULONG answered)
{
    TRACE("%s: probes %u answered %u\n",when,heard,answered);
    std::lock_guard<std::mutex> l(told.Lock);
    told.ProbesWhen=when;
    told.Heard=heard;
    told.Answered=answered;
    told.Regular+=told.ProbesWhen=="running";
}
VOID AicTraceAbsence(const aic_noa_update *u)
{
    TRACE("absence vif %u %u times %u of %u us\n",u->vif,u->count,u->duration_us,u->interval_us);
    std::lock_guard<std::mutex> l(told.Lock);
    told.Absences.push_back(*u);
}
VOID AicTraceElements(PCSTR what,ULONG n,unsigned has)
{
    TRACE("elements %s %u %#x\n",what,n,has);
    std::lock_guard<std::mutex> l(told.Lock);
    told.Elements[what]=has;
}
VOID AicTraceEapol(PCSTR d,int m,ULONG n,BOOLEAN f) { TRACE("eapol %s %d %u %d\n",d,m,n,f); }
VOID AicTraceKeyFrame(PCSTR what,const AIC_KEY_FRAME_VALUES *v)
{
    TRACE("key frame %s: path %u host %#x status %#x raw %#x message %d %u bytes queue %u tid %u interface %u station %u flags %#x open %d "
        "%u of %u stopped %d us %u\n",what,v->Path,v->Host,(unsigned)v->Status,v->Raw,v->Message,v->Length,v->Queue,v->Tid,
        v->Interface,v->Station,v->Flags,v->PortOpen,v->Outstanding,v->Limit,v->Stopped,v->Us);
    std::lock_guard<std::mutex> l(told.Lock);
    told.Keys.push_back({what,*v});
}
VOID AicTraceLink(const AIC_LINK_VALUES *v)
{
    TRACE("link %d %u/%u format %u/%u width %u/%u\n",v->Rssi,v->TxRate,v->RxRate,v->TxFormat,v->RxFormat,v->TxWidth,v->RxWidth);
}
static struct { std::atomic<unsigned> Mode,Width,Request,Response; } modesTraced;
VOID AicTraceModes(ULONG n,UCHAR m,UCHAR wide,unsigned b,unsigned q,unsigned r)
{
    TRACE("modes %u mode %u width %u he %u %u %u\n",n,m,wide,b,q,r);
    modesTraced.Mode=m;modesTraced.Width=wide;modesTraced.Request=q;modesTraced.Response=r;
}
static struct { std::atomic<ULONGLONG> Unicast,Agreed,Aggregated; std::atomic<unsigned> Row,Credits; } rows;
VOID AicTraceAggregation(const AIC_DATA_COUNTERS *c,ULONG credits)
{
    TRACE("aggregation %llu %llu %llu %u credits %u\n",(unsigned long long)c->Unicast,(unsigned long long)c->Agreed,(unsigned long long)c->Aggregated,c->LongestRow,credits);
    rows.Unicast=c->Unicast;rows.Agreed=c->Agreed;rows.Aggregated=c->Aggregated;rows.Row=c->LongestRow;rows.Credits=credits;
}
static struct { unsigned Seconds,Frames,Transfers,Agreed; } meter; // under guard
struct TURN { ULONG Path; aic_meter_change Change; LONG Moved[2]; };
static std::vector<TURN> turns; // under guard
// Summed up: the engine reads them whenever it likes.
static AIC_SEND_VALUES sends;
static struct { unsigned Sends,Clients; ULONG Frames; AIC_HELD_VALUES Held; std::string When; } groupFigures; // under guard
VOID AicTraceHeld(PCSTR when,ULONG now,ULONG most,ULONG dropped,ULONG back)
{
    TRACE("held %s: %u, at most %u, dropped %u, held back %u\n",when,now,most,dropped,back);
    CHECK(now<=most);
    std::lock_guard<std::mutex> l(guard);
    groupFigures.Held={now,max(groupFigures.Held.Most,most),dropped,back};
    groupFigures.When=when;
}
VOID AicTraceClient(ULONG station,const AIC_LINK_VALUES *v)
{
    TRACE("client %u: rate %u, acknowledged %u, failed %u\n",station,v->TxRate,v->AckSucceeded,v->AckFailed);
    CHECK(station>=2 && v->TxRate);
    std::lock_guard<std::mutex> l(guard);
    ++groupFigures.Clients;
}
VOID AicTraceSend(ULONG path,const AIC_SEND_VALUES *v,ULONG,ULONG)
{
    TRACE("send path %u: %u us %u frames, acks %u: %u %u %u, flow %u %u, %u advances\n",path,v->Us,v->Sent,v->PureAcks,v->AckSeen,v->AckDropped,v->AckTaken,
        v->FlowMost,v->FlowStops,v->Advances);
    CHECK(v->Us && v->FlowMost<=AIC_STREAM_DATA_SENDS && v->FlowSum<=(ULONGLONG)v->FlowCount*v->FlowMost);
    CHECK(v->AckDropped<=v->AckSeen && v->Advances<=v->AdvancePackets);
    std::lock_guard<std::mutex> l(guard);
    if(path) {
        ++groupFigures.Sends;
        groupFigures.Frames+=v->Sent;
        return;
    }
    sends.Sent+=v->Sent;
    sends.PureAcks+=v->PureAcks;sends.AckSeen+=v->AckSeen;sends.AckDropped+=v->AckDropped;sends.AckTaken+=v->AckTaken;
    sends.FlowStops+=v->FlowStops;sends.FlowMost=max(sends.FlowMost,v->FlowMost);
    sends.AdvancePackets+=v->AdvancePackets;
    for(int i=0;i<AIC_SEND_TIMES;++i)sends.Completed[i]+=v->Completed[i];
}
VOID AicTraceReceive(const aic_meter_values *v,const aic_rx_order *)
{
    TRACE("receive %u us %u frames %u rows %u transfers\n",v->us,v->frames,v->rows,v->transfers);
    CHECK(v->frames>=100 && v->us && v->transfers && v->rows && v->rows<=v->frames);
    std::lock_guard<std::mutex> l(guard);
    meter.Frames+=v->frames;meter.Transfers+=v->transfers;meter.Agreed+=v->agreed;++meter.Seconds;
}
VOID AicTraceRowChange(ULONG path,const aic_meter_change *c,const LONG moved[2])
{
    TRACE("rows %u: %u to %s, %u rows before, %u us %u frames %u missing, moved %d %d\n",path,c->number,c->is_long?"long":"short",
        c->before,c->us,c->frames,c->missing,(int)moved[0],(int)moved[1]);
    CHECK(c->before<=AIC_ROW_BEFORE && c->frames>=AIC_ROW_RUN);
    std::lock_guard<std::mutex> l(guard);
    turns.push_back({path,*c,{moved[0],moved[1]}});
    news.notify_all();
}
VOID AicTraceTraffic(const AIC_DATA_COUNTERS *c,const ULONG *r)
{
    TRACE("traffic %llu %llu refused %u %d failed %u overrun %u\n",(unsigned long long)c->Sent,
        (unsigned long long)c->Received,c->SendRefused,c->LastRefusal,c->SendFailed,c->Overrun);
    for(int i=0;i<AIC_RX_REASONS;++i)if(r[i])TRACE(" %d:%u",i,r[i]);
    TRACE("\n");
}
VOID AicTraceBus(PCSTR w,PCSTR v,USHORT c,ULONG a,const AIC_PIPE_HEALTH *,const AIC_PIPE_HEALTH *)
{
    TRACE("bus %s: %s %#x %u\n",w,v,c,a);
}
struct RECOVERY { std::string Stage,Cause; AIC_RECEIVE_RESTART Restart; };
static std::vector<RECOVERY> recoveries;
static void Reached(PCSTR stage);
static void WaitOrder(PCSTR stage);
VOID AicTraceRecovery(PCSTR s,PCSTR c,ULONG n,ULONG ms,const AIC_RECEIVE_RESTART *r,NTSTATUS st)
{
    TRACE("recovery %u %s (%s) %u ms, cancelled %u with %u bytes, unreported %u, late %u %#x\n",n,s,c,ms,
        r->Cancelled,r->Bytes,r->Unreported,r->Completed,(unsigned)st);
    std::unique_lock<std::mutex> l(guard);
    Reached(s);
    recoveries.push_back({s,c,*r});
    news.notify_all();
    l.unlock();
    WaitOrder(s);
}

// What outlives a cycle of the port, and the port; under guard.
static struct {
    ULONGLONG At[AIC_CYCLES_KEPT],Now;
    int Cycles,Saves;
    ULONG Drops;
    NTSTATUS Save,Cycle;
    // The system takes the device away when the driver has come this far; "" is inside the cycle.
    AIC_WIFI *Device;
    PCSTR Removal;
    PCSTR Order; // the engine stays at this stage until an order has come
    bool Mute; // one of the replies after the next scan gets lost
} kept;
// By a thread of its own, and seen without any other synchronization: only the flag itself
// may be what makes it safe.
static void Reached(PCSTR stage)
{
    if(!kept.Removal || strcmp(stage,kept.Removal))return;
    kept.Removal=nullptr;
    volatile LONG *gone=&kept.Device->Cycle.Gone;
    std::thread([gone]{ InterlockedExchange(gone,TRUE); }).detach();
    while(!__atomic_load_n(gone,__ATOMIC_RELAXED))std::this_thread::yield();
}
static void WaitOrder(PCSTR stage)
{
    {
        std::lock_guard<std::mutex> l(guard);
        if(!kept.Order || strcmp(stage,kept.Order))return;
        kept.Order=nullptr;
    }
    while(!InterlockedCompareExchange(&kept.Device->Order,0,0))std::this_thread::yield();
}
// The engine calls this, so its settings can be changed here.
static void Scanned(PCSTR stage)
{
    std::lock_guard<std::mutex> l(guard);
    if(!kept.Mute || strcmp(stage,"end"))return;
    kept.Mute=false;
    kept.Device->Cycle.Drops=kept.Drops;
    kept.Device->Cycle.DropAfter=5;
}
VOID AicLoadCycles(AIC_WIFI *,ULONGLONG at[AIC_CYCLES_KEPT])
{
    std::lock_guard<std::mutex> l(guard);
    memcpy(at,kept.At,sizeof(kept.At));
}
NTSTATUS AicSaveCycles(AIC_WIFI *,const ULONGLONG at[AIC_CYCLES_KEPT])
{
    std::lock_guard<std::mutex> l(guard);
    if(!NT_SUCCESS(kept.Save))return kept.Save;
    ++kept.Saves;
    memcpy(kept.At,at,sizeof(kept.At));
    return STATUS_SUCCESS;
}
NTSTATUS AicSaveDrops(AIC_WIFI *,ULONG count)
{
    std::lock_guard<std::mutex> l(guard);
    if(NT_SUCCESS(kept.Save))kept.Drops=count;
    return kept.Save;
}
ULONGLONG AicUptime()
{
    std::lock_guard<std::mutex> l(guard);
    return kept.Now;
}
NTSTATUS AicCyclePort(AIC_WIFI *w)
{
    std::lock_guard<std::mutex> l(guard);
    // It is noted first, and nothing uses the bus any more.
    CHECK(kept.Saves==kept.Cycles+1 && w->Phase==AicDead);
    for(auto p:{w->Bus.DataIn,w->Bus.DataOut,w->Bus.MessageIn,w->Bus.MessageOut})CHECK(!p || !fake_pending((FAKE_PIPE *)p));
    ++kept.Cycles;
    Reached("");
    return kept.Cycle;
}
/* ---- the firmware ---- */

static struct {
    FAKE_PIPE *DataIn,*DataOut,*MessageIn,*MessageOut;
    FAKE_PIPE *Answers; // the one that brings messages
    bool Low;           // no 5 GHz
    std::atomic<int> Mute{-1};     // this request gets no answer
    std::atomic<int> Unanswered{0};
    std::atomic<int> Commands{0},MuteAt{0}; // the one with this number gets no answer; 0: none
    std::atomic<unsigned> OnAir;   // requests after which something is sent
    std::atomic<int> Networks{40}; // per scan
    std::atomic<int> Extra; // one more, with this number; 0: none
    std::atomic<bool> He{false}; // what the station has configured
    std::atomic<bool> HoldScan{false};
    std::atomic<int> HoldAt{0};    // this scan does not end by itself
    std::atomic<int> Scans{0};
    std::atomic<int> Busy{-1};     // percent, on every channel; -1: not measured
    std::atomic<int> Deaf{0};      // see TestDeaf
    std::atomic<int> Resets{0},Restarts{0}; // of the MAC, of the data receives
    std::atomic<int> Held{-1};     // this request waits for its answer
    std::atomic<bool> Holding{false};
    std::atomic<int> Wakes{0},Words{0}; // of wake-on-WLAN
    std::atomic<int> ArpOn{0},ArpOff{0}; // ARP, on and off
    std::atomic<int> Narrow{0},Wide{0}; // the receive filter, without and with multicast
    std::atomic<bool> Narrowed{false}; // the last of them
    std::atomic<unsigned> Config{0x1a0000},Known{0x0001000a},Keep{0x01000000}; // what the words are
    size_t Unterminated; // a frame that still needs its empty packet
    const aic_tx_layout *Layout;
} firmware;
enum { CuredByReceives=1, CuredByReset, Incurable };
static std::vector<FAKE_PIPE *> Pipes()
{
    return {firmware.DataIn,firmware.DataOut,firmware.MessageIn,firmware.MessageOut};
}
static void Reply(int id,const std::vector<UCHAR> &payload)
{
    std::vector<UCHAR> f(16+payload.size());
    const size_t body=12+payload.size();
    f[0]=(UCHAR)body;f[1]=(UCHAR)(body>>8);f[2]=0x11;
    f[4]=(UCHAR)id;f[5]=(UCHAR)(id>>8);
    f[6]=0xea;f[7]=0xdb;f[8]=0x47;f[9]=0x0b; // garbage, as on the board
    f[10]=(UCHAR)payload.size();f[11]=(UCHAR)(payload.size()>>8);
    std::copy(payload.begin(),payload.end(),f.begin()+16);
    while(f.size()%4)f.push_back(0);
    fake_deliver(firmware.Answers,f.data(),f.size());
}
// The same, but it is a Wi-Fi Direct device.
static void NetworkPeer();
static void Network(int i)
{
    std::vector<UCHAR> p(12+24+12+3);
    const USHORT frequency=i%2?2437:5180;
    p[0]=39;
    p[2]=0x80;
    p[4]=(UCHAR)frequency;p[5]=(UCHAR)(frequency>>8);
    p[6]=frequency>5000;
    p[9]=(UCHAR)-60;
    p[12]=0x80;
    p[12+16]=2;p[12+20]=(UCHAR)(i>>8);p[12+21]=(UCHAR)i;
    p[36]=0x5a;
    p[48]=3;p[49]=1;p[50]=6;
    Reply(AIC_SCANU_RESULT_IND,p);
}
static std::vector<std::string> asked; // the names in each scan; under p2p.Lock
/* ---- the access points behind the firmware ---- */

static const UCHAR ownMac[6]={2,1,2,3,4,5},server[6]={2,7,7,7,7,7};
enum { HE_BYTES=24 };
// The one of the station, and the owner of a Wi-Fi Direct group. Code that is
// about the second one sets the index.
static struct AIR {
    std::mutex Lock;
    UCHAR Vif=1,Station=5;
    UCHAR Local[6]={2,1,2,3,4,5};
    bool Connecting,Linked,Protected,Pairwise,Port,Message4;
    UCHAR Bssid[6];
    USHORT Frequency;
    uint64_t Packet; // number of the last encrypted frame
    uint64_t Protects; // the number of our last encrypted management frame
    UCHAR Selected; // the station whose key the firmware takes
    unsigned Sequence;
    unsigned Row; // so many frames in an A-MPDU
    int KeysAdded;
    std::vector<std::vector<UCHAR>> Frames; // ordinary payloads that arrived
    std::vector<UCHAR> Priorities;
    std::map<int,int> Reject; // by the last byte of the BSSID: status
    bool Hold;    // no answer to a connection request
    bool Early;   // message 1 comes before the end of the association
    bool Echo;    // ordinary frames come back
    bool NoConfirm; // the end of a key message is not reported
    bool Linger;    // the farewell to our own disconnect does not come
    bool Vanish;    // after a rejection the bus takes no more commands
    bool Race;    // links come and go under the traffic
    int Rssi;
    int Later;    // so many times it answers status 30
    // Protected management frames, and what of the connection request says so.
    bool Mfp,Sae,H2e;
    unsigned Capabilities,Flags;
    int ManagementKeys,Queries,Responses;
    bool Silent;  // does not answer an SA Query
    // SAE.
    bool Asked,Token,Overtake;
    bool Delay;   // after a commit the data pipe takes nothing
    int Commits,Confirms,Results;
    int LoseCommits,LoseConfirms;
    int Group;    // the only one it takes; 0: any
    int RefuseCommit,RefuseConfirm; // status
    bool He;      // it offers 802.11ax
    std::vector<UCHAR> Elements; // of the last connection request
} airs[2];
static thread_local int airIndex;
#define air (airs[airIndex])
#define STATION (air.Station)
struct GROUP {
    GROUP() { airIndex=1; }
    ~GROUP() { airIndex=0; }
};
// Another Wi-Fi Direct device, and what the firmware does for ours.
static const UCHAR deviceMac[6]={0,1,2,3,4,5},clientMac[6]={0,1,2,3,0x84,5},peerMac[6]={2,9,9,9,9,9};
static struct {
    std::mutex Lock;
    int Vifs;        // added since the reset
    int Refuse;      // this one gets none; 0: nobody
    std::map<int,std::vector<UCHAR>> Macs; // by interface; the last byte: the P2P flag
    bool Staying,On;
    USHORT Frequency; // of the stay
    ULONGLONG Until,Over; // Over: when the last one ended
    USHORT Listens;  // the peer is there; 0: nowhere
    int Unheard;     // so many frames are not acknowledged
    struct SENT { USHORT Frequency; std::vector<UCHAR> Bytes; };
    std::vector<SENT> Frames;
    std::vector<UCHAR> Scan,ScanElements;
    int Refusals;    // of stays, to come
    bool Near;       // the peer answers searches
    bool Lost;       // that the radio is on the channel is not reported
    bool Quiet;      // nor what became of probe responses
    UCHAR Context;   // of the message about the radio
    std::vector<std::vector<USHORT>> Searches; // the channels of each scan
    std::atomic<bool> Lasting;                // a stay does not end by itself
    std::atomic<int> Stays,Cancels,StaysThen; // begun; ended early; Stays as a group ended
    std::atomic<int> Asked;                   // how long the last one shall be, ms
} p2p;
static void NetworkPeer()
{
    std::vector<UCHAR> p={0,0,0x50,0,0x85,0x09,0,0,0,(UCHAR)-50,0,0, 0x50,0,0,0, 0,0,0,0,0,0, 0,0,0,0,0,0, 0,0,0,0,0,0,
        0,0, 1,2,3,4,5,6,7,8,100,0,1,0, 0,7,'D','I','R','E','C','T','-', 3,1,6,
        221,9,0x50,0x6f,0x9a,9,2,2,0,0x25,0};
    memcpy(&p[16],deviceMac,6);
    memcpy(&p[22],peerMac,6);
    memcpy(&p[28],peerMac,6);
    p[0]=(UCHAR)(p.size()-12);
    Reply(AIC_SCANU_RESULT_IND,p);
}
static std::vector<UCHAR> AirFrame(const UCHAR *payload,size_t n,unsigned type,bool encrypted)
{
    std::vector<UCHAR> p(AIC_RX_DESCRIPTOR);
    p.reserve(AIC_RX_DESCRIPTOR+40+n);
    p.push_back(0x08);
    p.push_back(encrypted?0x42:0x02);
    p.insert(p.end(),2,0);
    p.insert(p.end(),air.Local,air.Local+6);
    p.insert(p.end(),air.Bssid,air.Bssid+6);
    p.insert(p.end(),server,server+6);
    const unsigned sequence=air.Sequence++;
    p.push_back((UCHAR)(sequence<<4));p.push_back((UCHAR)(sequence>>4));
    if(encrypted) {
        const uint64_t pn=++air.Packet;
        const UCHAR ccmp[8]={(UCHAR)pn,(UCHAR)(pn>>8),0,0x20,(UCHAR)(pn>>16),(UCHAR)(pn>>24),0,0};
        p.insert(p.end(),ccmp,ccmp+8);
    }
    const UCHAR llc[8]={0xaa,0xaa,3,0,0,0,(UCHAR)(type>>8),(UCHAR)type};
    p.insert(p.end(),llc,llc+8);
    p.insert(p.end(),payload,payload+n);
    const size_t length=p.size()-AIC_RX_DESCRIPTOR;
    p[0]=(UCHAR)length;p[1]=(UCHAR)(length>>8);
    if(air.He && firmware.He) {
        // 80 MHz, 0.8 us, MCS 9; on 2.4 GHz 20 MHz, 1.6 us, MCS 0.
        p[12]=air.Frequency>5000?0x25:0x05;
        p[18]=air.Frequency>5000?0:4;
        p[24]=air.Frequency>5000?9:0;
        // Under an agreement, in rows.
        p[3]=(UCHAR)(sequence%air.Row | (sequence/air.Row%4)<<6);
    }
    p[17]=(UCHAR)-55;
    p[36]=(UCHAR)((encrypted?AIC_CIPHER_CCMP128:0)<<2);
    p[48]=air.He && firmware.He?0x60:0x40;
    p[49]=air.Vif;p[50]=STATION;
    return p;
}
static void Air(const UCHAR *payload,size_t n,unsigned type,bool encrypted)
{
    const auto p=AirFrame(payload,n,type,encrypted);
    fake_deliver(firmware.DataIn,p.data(),p.size());
}
// So many frames in one transfer.
static void AirBurst(int count)
{
    const UCHAR payload[100]={};
    std::vector<UCHAR> all;
    for(int i=0;i<count;++i) {
        const auto p=AirFrame(payload,sizeof(payload),0x0800,false);
        all.insert(all.end(),p.begin(),p.end());
    }
    fake_deliver(firmware.DataIn,all.data(),all.size());
}
// A management frame of the AP, or of somebody who sends in its name.
static void AirManagement(AIC_FRAME_TYPE type,const std::vector<UCHAR> &body,bool encrypted,const UCHAR *from=nullptr)
{
    std::vector<UCHAR> p(AIC_RX_DESCRIPTOR);
    p.reserve(AIC_RX_DESCRIPTOR+40+body.size());
    p.push_back((UCHAR)(type<<4));
    p.push_back(encrypted?0x40:0);
    p.insert(p.end(),2,0);
    p.insert(p.end(),air.Local,air.Local+6);
    for(int i=0;i<2;++i)p.insert(p.end(),from?from:air.Bssid,(from?from:air.Bssid)+6);
    p.insert(p.end(),2,0);
    if(encrypted) {
        const uint64_t pn=++air.Packet;
        const UCHAR ccmp[8]={(UCHAR)pn,(UCHAR)(pn>>8),0,0x20,(UCHAR)(pn>>16),(UCHAR)(pn>>24),0,0};
        p.insert(p.end(),ccmp,ccmp+8);
    }
    p.insert(p.end(),body.begin(),body.end());
    const size_t length=p.size()-AIC_RX_DESCRIPTOR;
    p[0]=(UCHAR)length;p[1]=(UCHAR)(length>>8);
    p[17]=(UCHAR)-55;
    p[36]=(UCHAR)((encrypted?AIC_CIPHER_CCMP128:0)<<2);
    p[48]=0x42;
    p[49]=air.Linked?air.Vif:0xff;p[50]=air.Linked?STATION:0xff;
    fake_deliver(firmware.DataIn,p.data(),p.size());
}
static std::vector<UCHAR> Eapol(unsigned info,size_t data)
{
    std::vector<UCHAR> f(99+data);
    f[0]=2;f[1]=3;f[3]=(UCHAR)(95+data);f[4]=2;
    f[5]=(UCHAR)(info>>8);f[6]=(UCHAR)info;
    f[98]=(UCHAR)data;
    return f;
}
static void AirEapol(unsigned info,size_t data)
{
    const auto f=Eapol(info,data);
    Air(f.data(),f.size(),AIC_ETHERTYPE_EAPOL,false);
}
static void Associate(int status)
{
    std::vector<UCHAR> p(AIC_CONNECT_RESULT_SIZE);
    std::vector<UCHAR> ies;
    air.Connecting=false;
    p[0]=(UCHAR)status;p[1]=(UCHAR)(status>>8);
    memcpy(&p[2],air.Bssid,6);
    p[9]=air.Vif;p[10]=STATION;p[11]=(UCHAR)(1+airIndex);p[12]=1;
    if(!status) {
        if(air.Protected) {
            ies.resize(AIC_RSN_SIZE);
            aic_rsn_put(ies.data(),air.Sae,air.Mfp,(air.Capabilities&0x40)!=0);
        }
        const UCHAR capabilities[]={255,22,35},operation[]={255,7,36};
        const auto extended=[&](const UCHAR *head) {
            ies.insert(ies.end(),head,head+3);
            ies.resize(ies.size()+head[1]-1);
        };
        // The firmware offers what it was told to; the AP answers in kind.
        const bool he=air.He && firmware.He;
        if(firmware.He)extended(capabilities);
        p[14]=(UCHAR)ies.size();
        const UCHAR response[]={45,1,0,191,1,0};
        ies.insert(ies.end(),response,response+6);
        if(he) {
            extended(capabilities);
            extended(operation);
        }
        p[16]=(UCHAR)(ies.size()-p[14]);
        std::copy(ies.begin(),ies.end(),p.begin()+20);
        p[820]=7;
        p[822]=air.Frequency>5000;
        p[824]=(UCHAR)air.Frequency;p[825]=(UCHAR)(air.Frequency>>8);
        p[826]=air.Frequency>5000?2:0;
        air.Linked=true;
        air.Pairwise=air.Port=air.Message4=false;
        air.Packet=0;
        if(air.Protected && air.Early)AirEapol(0x008a,0);
    }
    Reply(AIC_SM_CONNECT_IND,p);
    if(!status && air.Protected && !air.Early)AirEapol(0x008a,0);
}
static void Farewell(int reason)
{
    air.Linked=false;
    Reply(AIC_SM_DISCONNECT_IND,{(UCHAR)reason,(UCHAR)(reason>>8),air.Vif,0,0,0});
}
// A command that concerns the link; the caller holds the lock.
static void LinkCommand(int id,const UCHAR *p)
{
    switch(id) {
    case AIC_SM_CONNECT_REQ: {
        CHECK(!air.Linked && !air.Connecting);
        air.Connecting=true;
        memcpy(air.Bssid,p+34,6);
        air.Frequency=(USHORT)(p[40]|p[41]<<8);
        air.Elements.assign(p+64,p+64+p[54]);
        air.Protected=p[54] && p[64]==AIC_ELEMENT_RSN;
        air.Flags=p[48];
        air.Sae=p[59]==AIC_AUTH_SAE;
        air.H2e=!airIndex && p[54]>AIC_RSN_SIZE && p[64+AIC_RSN_SIZE]==AIC_ELEMENT_RSNX;
        air.Capabilities=0;
        air.Asked=false;
        air.Confirms=0;
        if(air.Protected) {
            CHECK(airIndex || p[54]==AIC_RSN_SIZE+(air.H2e?AIC_RSNX_SIZE:0));
            CHECK(p[64+19]==(air.Sae?8:2));
            air.Capabilities=p[64+20];
        }
        air.Mfp=(air.Capabilities&0x80)!=0;
        // The firmware hears of it whenever it is in use.
        CHECK(((air.Flags&AIC_CONNECT_MFP)!=0)==air.Mfp);
        CHECK(!air.Sae || air.Capabilities==0xc0);
        Reply(id+1,{0,0,0,0});
        auto status=air.Reject.find(air.Bssid[5]);
        if(air.Vanish)fake_break(firmware.MessageOut,STATUS_UNSUCCESSFUL);
        if(air.Hold)break;
        if(air.Sae && !firmware.Deaf) {
            air.Asked=true;
            std::vector<UCHAR> asked(44);
            asked[0]=1;asked[1]=4;
            memcpy(&asked[2],"test",4);
            memcpy(&asked[34],air.Bssid,6);
            asked[40]=8;asked[41]=0xac;asked[42]=0x0f;
            Reply(AIC_SM_EXTERNAL_AUTH_IND,asked);
            break;
        }
        if(air.Later) {
            --air.Later;
            Associate(30);
            break;
        }
        Associate(firmware.Deaf?1:status==air.Reject.end()?0:status->second);
        break;
    }
    case AIC_SM_EXTERNAL_AUTH_RSP: {
        const int result=p[2]|p[3]<<8;
        ++air.Results;
        if(!air.Connecting || !air.Asked)break;
        air.Asked=false;
        // The confirm goes another way, but it has to be here before this.
        CHECK(result || air.Confirms);
        const auto refused=air.Reject.find(air.Bssid[5]);
        Associate(result?1:refused==air.Reject.end()?0:refused->second);
        break;
    }
    case AIC_SM_DISCONNECT_REQ:
        Reply(id+1,{0,0,0,0});
        if(air.Linger)break;
        if(air.Connecting)Associate(1);
        else if(air.Linked)Farewell(3);
        break;
    case AIC_MM_KEY_ADD_REQ:
        if(p[40]==AIC_SUITE_BIP_CMAC) {
            CHECK(!p[43] && air.Mfp && (p[0]==4 || p[0]==5) && p[4]==16);
            ++air.ManagementKeys;
            Reply(id+1,{0,(UCHAR)(24+p[0]),0,0});
            break;
        }
        if(p[43]) {
            // The AP would not understand message 4 any more.
            CHECK(air.Message4 && p[1]==STATION);
            air.Pairwise=true;
            air.Protects=0;
        }
        ++air.KeysAdded;
        Reply(id+1,{0,(UCHAR)(p[43]?9:20+p[0]),0,0});
        // The AP does not wait for the end of the command.
        if(p[43])Air((const UCHAR *)"first",5,0x0800,true);
        break;
    case AIC_ME_SET_CONTROL_PORT_REQ:
        CHECK(p[0]==STATION && (!p[1] || !air.Protected || air.Pairwise));
        air.Port=p[1]!=0;
        if(p[1])air.Selected=p[0]; // its first data
        Reply(id+1,{0,0,0,0});
        // An agreement for priority 0; a firmware that was not told of the
        // protection does not get one.
        if(p[1] && air.Mfp==((air.Flags&AIC_CONNECT_MFP)!=0))Reply(AIC_ME_TX_CREDITS_UPDATE_IND,{STATION,0,4});
        break;
    case AIC_MM_GET_STA_INFO_REQ: {
        std::vector<UCHAR> v(32);
        v[0]=7;v[1]=2<<3; // HT, MCS 7
        if(air.He && firmware.He) {
            v[0]=0x0b;v[1]=0x29; // HE, 80 MHz, 0.8 us, MCS 11
            if(air.Frequency<5000)v[0]=5,v[1]=0x28; // 20 MHz, MCS 5
        }
        v[8]=(UCHAR)air.Rssi;
        Reply(id+1,v);
        break;
    }
    }
}
static std::vector<UCHAR> SaeBody(int sequence,int status,size_t rest,int group=0)
{
    std::vector<UCHAR> b(8+rest,0x5e);
    b[0]=3;b[1]=0;b[2]=(UCHAR)sequence;b[3]=0;b[4]=(UCHAR)status;b[5]=0;b[6]=(UCHAR)group;b[7]=0;
    return b;
}
static const UCHAR token[8]={'T','O','K','E','N','1','2','3'};
static void Commit(const UCHAR *b,size_t length)
{
    const int status=b[4]|b[5]<<8,group=b[6]|b[7]<<8;
    ++air.Commits;
    // Another one than the association request will tell of is no use.
    CHECK(status==(air.H2e?126:0));
    if(air.LoseCommits) {
        --air.LoseCommits;
        return;
    }
    // Replies to an unknown group repeat its number.
    if(air.Group && group!=air.Group) {
        AirManagement(AIC_FRAME_AUTHENTICATION,SaeBody(1,77,0,group),false);
        return;
    }
    const size_t numbers=group==20?48+96:32+64;
    const bool with=length!=8+numbers;
    if(with)CHECK(length==8+numbers+8+(air.H2e?3:0) && !memcmp(air.H2e?b+length-8:b+8,token,8));
    if(air.Delay)fake_stall(firmware.DataOut,1);
    if(air.Token && !with) {
        auto wanted=SaeBody(1,76,8,group);
        memcpy(&wanted[8],token,8);
        AirManagement(AIC_FRAME_AUTHENTICATION,wanted,false);
        return;
    }
    AirManagement(AIC_FRAME_AUTHENTICATION,SaeBody(1,air.RefuseCommit?air.RefuseCommit:status,numbers,group),false);
    if(air.Overtake)AirManagement(AIC_FRAME_AUTHENTICATION,SaeBody(2,0,32),false);
}
static void Confirm(const UCHAR *b,size_t length)
{
    ++air.Confirms;
    CHECK(length==8+32 && (b[6]|b[7]<<8)==air.Confirms); // each has a new number
    if(air.LoseConfirms) {
        --air.LoseConfirms;
        return;
    }
    auto confirm=SaeBody(2,air.RefuseConfirm,32);
    if(air.RefuseConfirm)confirm.resize(6); // nothing follows the status
    if(!air.Overtake)AirManagement(AIC_FRAME_AUTHENTICATION,confirm,false);
}
// The caller holds the lock.
static void SentManagement(const UCHAR *d,const UCHAR *f,size_t length)
{
    std::vector<UCHAR> plain;
    const bool closed=(f[1]&0x40)!=0;
    CHECK(!(d[26]&AIC_TXD_MGMT_ROBUST)); // the firmware would spoil it
    if(closed) {
        CHECK(air.Pairwise && d[25]!=0xff && d[25]==air.Selected);
        CHECK(OpenFrame(&air.Protects,f,length,&plain));
        f=plain.data();
        length=plain.size();
    }
    const UCHAR *b=f+24;
    const bool confirm=d[4]|d[5]|d[6]|d[7];
    CHECK(length>=26 && !f[1] && !memcmp(f+10,air.Local,6) && !memcmp(f+4,f+16,6));
    if(f[0]==AIC_FRAME_AUTHENTICATION<<4) {
        CHECK(d[25]==0xff && !confirm && !closed && b[0]==3);
        // One that was still on the way when the attempt ended.
        if(!air.Connecting || !air.Asked || memcmp(f+4,air.Bssid,6))return;
        if(b[2]==1)Commit(b,length-24);
        else Confirm(b,length-24);
        return;
    }
    CHECK(f[0]==AIC_FRAME_ACTION<<4 && confirm);
    const UCHAR c[12]={8,0,0x12,0,0x09,0,0,0,d[4],d[5],d[6],d[7]};
    fake_deliver(firmware.Answers,c,sizeof(c));
    if(!air.Linked)return;
    // Never before the keys, and never in the clear.
    CHECK(d[25]==STATION && air.Mfp && closed && length==28 && b[0]==8);
    if(b[1]) {
        CHECK(b[2]==0x34 && b[3]==0x12);
        ++air.Responses;
    } else {
        ++air.Queries;
        if(!air.Silent)AirManagement(AIC_FRAME_ACTION,{8,1,b[2],b[3]},true);
    }
}
// Frames of the Wi-Fi Direct device.
static void SentByDevice(const UCHAR *d,const UCHAR *f,size_t length)
{
    std::lock_guard<std::mutex> l(p2p.Lock);
    CHECK(d[25]==0xff && !memcmp(f+10,deviceMac,6));
    if(!p2p.On) {
        // It was on its way when the stay ended: nobody hears it.
        const ULONGLONG late=AicMilliseconds()-p2p.Over;
        TRACE("late frame %#x, %llu ms\n",f[0],(unsigned long long)late);
        CHECK(p2p.Over && late<4000); // 100 ms of ours
        const UCHAR c[12]={8,0,0x12,0,1,0,0,0,d[4],d[5],d[6],d[7]};
        if(d[4]|d[5]|d[6]|d[7])fake_deliver(firmware.Answers,c,sizeof(c));
        return;
    }
    p2p.Frames.push_back({p2p.Frequency,{f,f+length}});
    const bool confirm=d[4]|d[5]|d[6]|d[7];
    CHECK(confirm==(f[0]==0xd0 || f[0]==0x50));
    CHECK((p2p.Frequency<3000)==((d[26]&AIC_TXD_MGMT_NO_CCK)!=0));
    if(!confirm || (f[0]==0x50 && p2p.Quiet))return;
    const bool heard=p2p.Listens==p2p.Frequency && !p2p.Unheard;
    if(p2p.Listens==p2p.Frequency && p2p.Unheard)--p2p.Unheard;
    const UCHAR c[12]={8,0,0x12,0,(UCHAR)(heard?0x09:0x01),0,0,0,d[4],d[5],d[6],d[7]};
    fake_deliver(firmware.Answers,c,sizeof(c));
}
// Something for it, heard on the channel where it listens. FALSE: it does not.
static bool PeerSends(USHORT frequency,const std::vector<UCHAR> &frame)
{
    std::lock_guard<std::mutex> l(p2p.Lock);
    if(!p2p.On || p2p.Frequency!=frequency)return false;
    std::vector<UCHAR> p(AIC_RX_DESCRIPTOR+frame.size());
    std::copy(frame.begin(),frame.end(),p.begin()+AIC_RX_DESCRIPTOR);
    p[0]=(UCHAR)frame.size();p[1]=(UCHAR)(frame.size()>>8);
    p[17]=(UCHAR)-55;
    p[42]=(UCHAR)frequency;p[43]=(UCHAR)(frequency>>8);
    p[48]=0x42;p[49]=p[50]=0xff;
    fake_deliver(firmware.DataIn,p.data(),p.size());
    return true;
}
static void EndStay()
{
    p2p.Staying=p2p.On=false;
    p2p.Over=AicMilliseconds();
    Reply(AIC_MM_REMAIN_ON_CHANNEL_EXP_IND,{2,0});
}
static void StayCommand(int id,const UCHAR *p)
{
    std::lock_guard<std::mutex> l(p2p.Lock);
    if(p[0]) {
        Reply(id+1,{1,0,0});
        if(p2p.Staying) {
            ++p2p.Cancels;
            EndStay();
        }
        return;
    }
    CHECK(!p2p.Staying && p[1]==2);
    if(p2p.Refusals) {
        --p2p.Refusals;
        Reply(id+1,{0,1,0});
        return;
    }
    ++p2p.Stays;
    p2p.Staying=p2p.On=true;
    p2p.Frequency=(USHORT)(p[4]|p[5]<<8);
    p2p.Asked=p[12]|p[13]<<8;
    p2p.Until=AicMilliseconds()+(ULONGLONG)p2p.Asked;
    Reply(id+1,{0,0,0});
    if(!p2p.Lost)Reply(AIC_MM_CHANNEL_SWITCH_IND,{p2p.Context,1,2,0});
}
/* ---- a group of our own ---- */

enum { CELL_VIF=3, CELL_GROUP=35, GUESTS=2, GUEST_STATION=10 };
static const UCHAR everybody[6]={255,255,255,255,255,255};
static struct CELL {
    std::mutex Lock;
    bool Added,On,Plain; // Plain: not the owner of a Wi-Fi Direct group
    int Frequency,Width,Announced; // Announced: beacons until the channel changes
    int GroupKeys,Refuse,RefuseAt,Power; // RefuseAt: a frequency
    int Moves; // how often one was announced
    int LastGroupKey; // its index
    std::vector<int> Starts; // the frequency of each
    std::vector<UCHAR> Beacon;
    std::vector<std::vector<UCHAR>> Broadcasts; // ordinary payloads
    struct GUEST {
        UCHAR Mac[6];
        bool Known,Keyed,Port,Deaf; // Deaf: acknowledges nothing
        int Keys,Farewell;          // Farewell: reason of a deauthentication
        ULONGLONG ToldAt,GoneAt;    // one for it alone; the end of its entry
        unsigned Sequence;
        uint64_t Packet;
        std::vector<std::vector<UCHAR>> Frames;
        std::vector<int> Flags;     // of the descriptors
        // What the firmware does with a question of the driver, whether the client has
        // followed a move. Tells: reports and counts it. Silent: counts it only. Doubts:
        // reports it unheard, and counts what is true. Keeps: neither.
        enum WAY { Tells, Silent, Doubts, Keeps } Way=Tells;
        int Questions=0,Misses=0;   // it does not hear the next Misses of them
        ULONG Heard=0,Lost=0;       // the firmware's figures
    } Guests[GUESTS];
} cell;
// The caller holds the lock. A frame of a guest, from its frame control field on.
static void FromGuest(int who,std::vector<UCHAR> frame,bool encrypted=false)
{
    auto &g=cell.Guests[who];
    const unsigned sequence=g.Sequence++;
    frame[22]=(UCHAR)(sequence<<4);frame[23]=(UCHAR)(sequence>>4);
    std::vector<UCHAR> p(AIC_RX_DESCRIPTOR);
    p[0]=(UCHAR)frame.size();p[1]=(UCHAR)(frame.size()>>8);
    p[17]=(UCHAR)-50;
    p[36]=(UCHAR)((encrypted?AIC_CIPHER_CCMP128:0)<<2);
    p[42]=(UCHAR)cell.Frequency;p[43]=(UCHAR)(cell.Frequency>>8);
    p[48]=(frame[0]&0x0c)==0x08?0x40:0x42;
    p[49]=g.Known?CELL_VIF:0xff;p[50]=g.Known?(UCHAR)(GUEST_STATION+who):0xff;
    p.insert(p.end(),frame.begin(),frame.end());
    fake_deliver(firmware.DataIn,p.data(),p.size());
}
static std::vector<UCHAR> GuestHeader(int who,int control,int flags,const UCHAR *third)
{
    std::vector<UCHAR> f={(UCHAR)control,(UCHAR)flags,0,0};
    f.insert(f.end(),clientMac,clientMac+6);
    f.insert(f.end(),cell.Guests[who].Mac,cell.Guests[who].Mac+6);
    f.insert(f.end(),third,third+6);
    f.insert(f.end(),2,0);
    return f;
}
static void GuestData(int who,const UCHAR *to,const std::vector<UCHAR> &payload,unsigned type,bool encrypted)
{
    auto f=GuestHeader(who,0x08,encrypted?0x41:0x01,to);
    if(encrypted) {
        const uint64_t pn=++cell.Guests[who].Packet;
        const UCHAR ccmp[8]={(UCHAR)pn,(UCHAR)(pn>>8),0,0x20,(UCHAR)(pn>>16),(UCHAR)(pn>>24),0,0};
        f.insert(f.end(),ccmp,ccmp+8);
    }
    const UCHAR llc[8]={0xaa,0xaa,3,0,0,0,(UCHAR)(type>>8),(UCHAR)type};
    f.insert(f.end(),llc,llc+8);
    f.insert(f.end(),payload.begin(),payload.end());
    FromGuest(who,f,encrypted);
}
static void GuestManagement(int who,int type,const std::vector<UCHAR> &body)
{
    auto f=GuestHeader(who,type,0,clientMac);
    f.insert(f.end(),body.begin(),body.end());
    FromGuest(who,f);
}
static int GuestOf(const UCHAR *mac)
{
    for(int i=0;i<GUESTS;++i)
        if(!memcmp(cell.Guests[i].Mac,mac,6))return i;
    return -1;
}
// What the driver sends for the group.
static void SentByOwner(const UCHAR *d,const UCHAR *f,size_t length)
{
    std::lock_guard<std::mutex> l(cell.Lock);
    if(!cell.On)return; // too late
    const bool confirm=d[4]|d[5]|d[6]|d[7],management=(d[26]&AIC_TXD_MGMT)!=0;
    const UCHAR *to=management?f+4:d+8;
    const int who=GuestOf(to);
    if(to[0]&1)CHECK(d[25]==CELL_GROUP || d[25]==0xff);
    else if(!management)CHECK(who>=0 && d[25]==GUEST_STATION+who);
    const bool question=!management && d[20]==0x88 && d[21]==0xb5;
    bool heard=(to[0]&1) || (who>=0 && !cell.Guests[who].Deaf),tells=confirm;
    if(question) {
        CHECK(confirm && who>=0 && cell.Guests[who].Port);
        auto &g=cell.Guests[who];
        ++g.Questions;
        if(g.Misses)--g.Misses,heard=false;
        if(g.Way!=g.Keeps)++(heard?g.Heard:g.Lost);
        tells=g.Way==g.Tells || g.Way==g.Doubts;
        if(g.Way==g.Doubts)heard=false;
    } else if(!management && who>=0) {
        ++(heard?cell.Guests[who].Heard:cell.Guests[who].Lost);
    }
    if(tells) {
        const UCHAR c[12]={8,0,0x12,0,(UCHAR)(heard?0x09:0x01),0,0,0,d[4],d[5],d[6],d[7]};
        fake_deliver(firmware.Answers,c,sizeof(c));
    }
    if(question)return; // not for the client's system
    if(management) {
        CHECK(!memcmp(f+10,clientMac,6) && !memcmp(f+16,clientMac,6));
        for(int i=0;i<GUESTS;++i)
            if((who==i || (to[0]&1)) && f[0]==0xc0)cell.Guests[i].Farewell=f[24]|f[25]<<8;
        if(who>=0 && f[0]==0xc0)cell.Guests[who].ToldAt=AicMilliseconds();
        if(who>=0 && f[0]==0xb0) {
            // Accepted: it goes on with its association request.
            CHECK(length==30 && f[26]==2 && !f[28]);
            std::vector<UCHAR> body={0x11,0x04,10,0, 0,11,'D','I','R','E','C','T','-','t','e','s','t',
                1,8,12,18,24,36,48,72,96,108, 48,20,1,0,0,0x0f,0xac,4,1,0,0,0x0f,0xac,4,1,0,0,0x0f,0xac,2,0,0,
                221,7,0,0x50,0xf2,2,0,1,0};
            if(who==1)body.insert(body.end(),{59,3,115,81,115,127,1,4}); // it can change the band with us
            GuestManagement(who,0x00,body);
        }
        return;
    }
    if(d[20]==0x88 && d[21]==0x8e) {
        const int message=aic_eapol_message(f,length);
        CHECK(confirm && who>=0);
        if(message==1)GuestData(who,clientMac,Eapol(0x010a,22),AIC_ETHERTYPE_EAPOL,false);
        else if(message==3)GuestData(who,clientMac,Eapol(0x030a,0),AIC_ETHERTYPE_EAPOL,false);
        return;
    }
    if(to[0]&1) {
        CHECK(cell.GroupKeys);
        cell.Broadcasts.emplace_back(f,f+length);
        return;
    }
    CHECK(cell.Guests[who].Port);
    cell.Guests[who].Frames.emplace_back(f,f+length);
    cell.Guests[who].Flags.push_back(d[26]|d[27]<<8);
}
// FALSE: not about the group.
static bool CellCommand(int id,const UCHAR *p,size_t length)
{
    std::lock_guard<std::mutex> l(cell.Lock);
    switch(id) {
    case AIC_MM_ADD_IF_REQ:
        if(p[0]!=2)return false;
        CHECK(!cell.Added && !memcmp(p+2,clientMac,6) && p[8]==!cell.Plain);
        cell.Added=true;
        return false;
    case AIC_MM_REMOVE_IF_REQ:
        if(p[0]!=CELL_VIF || !cell.Added)return false;
        CHECK(!cell.On);
        cell.Added=false;
        return false;
    case AIC_APM_SET_BEACON_IE_REQ:
        CHECK(p[0]==CELL_VIF && length>=4u+(p[2]|p[3]<<8));
        cell.Beacon.assign(p+4,p+4+(p[2]|p[3]<<8));
        Reply(id+1,{0,0,0,0});
        return true;
    case AIC_APM_START_REQ:
        CHECK(p[51]==CELL_VIF && cell.Added && !cell.On && !cell.Beacon.empty());
        CHECK(p[48]==0x88 && p[49]==0x8e); // the port filter compares it as it is on the air
        cell.Frequency=p[14]|p[15]<<8;
        cell.Starts.push_back(cell.Frequency);
        cell.Width=p[28];
        cell.Announced=0;
        cell.Power=(signed char)p[18];
        cell.On=!cell.Refuse && cell.Frequency!=cell.RefuseAt;
        Reply(id+1,{(UCHAR)(cell.Refuse?cell.Refuse:!cell.On),CELL_VIF,2,CELL_GROUP});
        return true;
    case AIC_APM_STOP_REQ:
        p2p.StaysThen=p2p.Stays.load();
        cell.On=false;
        Reply(id+1,{0,0,0,0});
        return true;
    case AIC_MM_BCN_CHANGE_REQ:
        // As with the vendor's driver, a beacon without counts comes between two moves.
        CHECK(!p[10] || !cell.Announced);
        if(p[10])++cell.Moves;
        cell.Announced=p[10]?cell.Beacon[p[10]]:0;
        Reply(id+1,{0,0,0,0});
        return true;
    case AIC_ME_STA_ADD_REQ: {
        const int who=GuestOf(p);
        CHECK(who>=0 && !cell.Guests[who].Known && p[129]==CELL_VIF);
        cell.Guests[who].Known=true;
        cell.Guests[who].Keyed=cell.Guests[who].Port=false;
        Reply(id+1,{(UCHAR)(GUEST_STATION+who),0,0,0});
        return true;
    }
    case AIC_MM_GET_STA_INFO_REQ: {
        const int who=p[0]-GUEST_STATION;
        if(who<0 || who>=GUESTS)return false;
        std::vector<UCHAR> v(32);
        v[0]=7;v[1]=2<<3; // HT, MCS 7
        v[8]=(UCHAR)-50;
        for(int i=0;i<4;++i) {
            v[20+i]=(UCHAR)(cell.Guests[who].Lost>>8*i);
            v[24+i]=(UCHAR)(cell.Guests[who].Heard>>8*i);
        }
        Reply(id+1,v);
        return true;
    }
    case AIC_ME_STA_DEL_REQ:
        CHECK(cell.Guests[p[0]-GUEST_STATION].Known);
        cell.Guests[p[0]-GUEST_STATION].Known=false;
        cell.Guests[p[0]-GUEST_STATION].GoneAt=AicMilliseconds();
        Reply(id+1,{0,0,0,0});
        return true;
    case AIC_MM_KEY_ADD_REQ:
        if(p[41]!=CELL_VIF || !cell.On)return false;
        if(p[43]) {
            auto &g=cell.Guests[p[1]-GUEST_STATION];
            CHECK(g.Known);
            g.Keyed=true;
            ++g.Keys;
        } else {
            ++cell.GroupKeys;
            cell.LastGroupKey=p[0];
        }
        Reply(id+1,{0,(UCHAR)(p[43]?p[1]:24+p[0]),0,0});
        return true;
    case AIC_ME_SET_CONTROL_PORT_REQ: {
        const int who=p[0]-GUEST_STATION;
        if(who<0 || who>=GUESTS)return false;
        CHECK(cell.Guests[who].Keyed);
        cell.Guests[who].Port=p[1]!=0;
        Reply(id+1,{0,0,0,0});
        return true;
    }
    default:
        return false;
    }
}
// The firmware's clock; only for the stays.
static void *Clock(void *stop)
{
    while(!*(std::atomic<bool> *)stop) {
        {
            std::lock_guard<std::mutex> l(p2p.Lock);
            if(p2p.Staying && !p2p.Lasting && AicMilliseconds()>=p2p.Until)EndStay();
        }
        usleep(500);
    }
    return nullptr;
}
static size_t dataUnterminated;
static void SentData(const UCHAR *f,size_t n)
{

    if(!n) {
        CHECK(dataUnterminated);
        dataUnterminated=0;
        return;
    }
    CHECK(!dataUnterminated);
    if(n%512==0)dataUnterminated=n;
    const UCHAR *d=f+4;
    const size_t length=(size_t)(d[0]|d[1]<<8);
    size_t said=(size_t)((f[0]|f[1]<<8)&0xfff);
    if(!firmware.Layout->length_header)said+=4;
    CHECK(n>=32 && said==(firmware.Layout->length_padded?n:32+length) && f[2]==1);
    CHECK(!firmware.Layout->pad_always || (n%4==0 && n<32+length+4));
    CHECK(!firmware.Layout->checksum==!f[3]);
    CHECK(32+length<=n && d[24]>=1 && d[24]<=3);
    if(d[24]==2) {
        CHECK(d[26]&AIC_TXD_MGMT);
        SentByDevice(d,f+32,length);
        return;
    }
    if(d[24]==CELL_VIF) {
        bool owner;
        {
            std::lock_guard<std::mutex> l(cell.Lock);
            owner=cell.Added;
        }
        if(owner) {
            SentByOwner(d,f+32,length);
            return;
        }
    }
    struct REST { ~REST() { airIndex=0; } } rest;
    airIndex=d[24]==3;
    if(d[26]&AIC_TXD_MGMT) {
        std::lock_guard<std::mutex> l(air.Lock);
        SentManagement(d,f+32,length);
        return;
    }
    CHECK(d[25]==STATION && !memcmp(d+14,air.Local,6));
    std::lock_guard<std::mutex> l(air.Lock);
    // What was under way when the link ended is lost.
    if(!air.Linked)return;
    const bool confirm=d[4]|d[5]|d[6]|d[7];
    if(d[20]==0x88 && d[21]==0x8e) {
        CHECK(confirm);
        const int message=aic_eapol_message(f+32,length);
        const UCHAR c[12]={8,0,0x12,0,0x09,0,0,0,d[4],d[5],d[6],d[7]};
        if(message==4)air.Message4=true;
        if(!air.NoConfirm)fake_deliver(firmware.Answers,c,sizeof(c));
        if(message==2)AirEapol(0x13ca,56);
        return;
    }
    // One that was still on the way from the link before this one.
    if(air.Race && !air.Port)return;
    CHECK(!confirm && air.Port);
    air.Frames.emplace_back(f+32,f+32+length);
    air.Priorities.push_back(d[23]);
    if(air.Echo)Air(f+32,length,(unsigned)(d[20]<<8|d[21]),air.Protected);
}

// What the driver writes to the message pipe, as text, while it is wanted.
static struct { std::mutex Lock; bool On; std::vector<std::string> Frames; } wire;
static void Record(const UCHAR *f,size_t n)
{
    std::lock_guard<std::mutex> l(wire.Lock);
    if(!wire.On)return;
    std::string s;
    for(size_t i=0;i<n;++i) {
        char hex[3];
        snprintf(hex,sizeof(hex),"%02x",f[i]);
        s+=hex;
    }
    wire.Frames.push_back(s);
}
static void Sent(const UCHAR *f,size_t n)
{
    Record(f,n);
    if(!n) {
        CHECK(firmware.Unterminated);
        firmware.Unterminated=0;
        return;
    }
    CHECK(!firmware.Unterminated);
    if(n%512==0)firmware.Unterminated=n;
    CHECK(n>=16 && f[2]==0x11 && (size_t)(f[0]|f[1]<<8)==n-4);
    const int id=f[8]|f[9]<<8;
    if(id==AIC_ME_CONFIG_REQ)firmware.He=f[16+105]!=0;
    CHECK((f[10]|f[11]<<8)==id>>10 && f[12]==100);
    if(id==AIC_SM_CONNECT_REQ || id==AIC_SCANU_START_REQ)++firmware.OnAir;
    if(++firmware.Commands==firmware.MuteAt || firmware.Mute==id) {
        ++firmware.Unanswered;
        return;
    }
    if(firmware.Held==id) {
        firmware.Holding=true;
        return;
    }
    if(CellCommand(id,f+16,n-16))return;
    if((id>=AIC_SM_CONNECT_REQ && id<=AIC_SM_EXTERNAL_AUTH_RSP) || id==AIC_MM_KEY_ADD_REQ || id==AIC_ME_SET_CONTROL_PORT_REQ ||
        id==AIC_MM_GET_STA_INFO_REQ) {
        const UCHAR *p=f+16;
        airIndex=id==AIC_SM_CONNECT_REQ?p[61]==3:id==AIC_SM_DISCONNECT_REQ?p[2]==3:
            id==AIC_MM_KEY_ADD_REQ?p[41]==3:id==AIC_SM_EXTERNAL_AUTH_RSP?p[0]==3:p[0]==airs[1].Station;
        {
            std::lock_guard<std::mutex> l(air.Lock);
            LinkCommand(id,p);
        }
        airIndex=0;
        return;
    }
    switch(id) {
    case AIC_MM_SET_VENDOR_HWCONFIG_REQ: {
        UCHAR wake[AIC_WAKE_MAGIC_SIZE];
        ++firmware.Wakes;
        CHECK(aic_put_wake_magic(wake,sizeof(wake)) && n>=16+sizeof(wake) && !memcmp(f+16,wake,sizeof(wake)));
        Reply(id+1,{}); // as the firmware 0x011801 does
        break;
    }
    case AIC_MM_SET_ARPOFFLOAD_REQ: {
        static const UCHAR host[4]={10,1,2,3},none[4]={};
        CHECK(n>=16+AIC_ARP_ANSWER_SIZE && f[21]==airs[0].Vif && !memcmp(f+16,f[20]?host:none,4));
        ++(f[20]?firmware.ArpOn:firmware.ArpOff);
        Reply(id+1,{0});
        break;
    }
    case AIC_MM_SET_FILTER_REQ: {
        const unsigned filter=f[16]|f[17]<<8|f[18]<<16|(unsigned)f[19]<<24;
        CHECK(n>=16+AIC_RECEIVE_FILTER_SIZE && (filter==0x3503848c || filter==0x35038488));
        firmware.Narrowed=!(filter&4);
        ++(filter&4?firmware.Wide:firmware.Narrow);
        Reply(id+1,{});
        break;
    }
    case AIC_DBG_MEM_READ_REQ: {
        const unsigned at=f[16]|f[17]<<8|f[18]<<16|(unsigned)f[19]<<24,config=firmware.Config;
        const unsigned word=at==0x120198?config:at==config+0x170?firmware.Known.load():firmware.Keep.load();
        ++firmware.Words;
        CHECK(at==0x120198 || at==config+0x170 || at==config+0x19c);
        std::vector<UCHAR> v(f+16,f+20);
        for(int i=0;i<4;++i)v.push_back((UCHAR)(word>>8*i));
        Reply(id+1,v);
        break;
    }
    case AIC_MM_RESET_REQ: {
        ++firmware.Resets;
        if(firmware.Deaf==CuredByReset) {
            firmware.Deaf=0;
            fake_stall(firmware.DataIn,0);
        }
        std::lock_guard<std::mutex> l(air.Lock);
        air.Linked=air.Connecting=false;
        airs[1].Linked=airs[1].Connecting=false;
        {
            std::lock_guard<std::mutex> m(p2p.Lock);
            p2p.Vifs=0;
            p2p.Macs.clear();
            p2p.Staying=p2p.On=false;
            p2p.Over=AicMilliseconds();
        }
        Reply(id+1,{0,0,0,0});
        break;
    }
    case AIC_MM_SET_STACK_START_REQ: Reply(id+1,{(UCHAR)!firmware.Low,1}); break;
    case AIC_MM_GET_FW_VERSION_REQ: Reply(id+1,{3,'s','i','m'}); break;
    case AIC_MM_GET_MAC_ADDR_REQ: Reply(id+1,{2,1,2,3,4,5}); break;
    case AIC_MM_VERSION_REQ: {
        std::vector<UCHAR> v(28);
        v[0]=1;v[24]=32;v[26]=4;
        Reply(id+1,v);
        break;
    }
    case AIC_MM_ADD_IF_REQ: {
        std::lock_guard<std::mutex> l(p2p.Lock);
        const int number=++p2p.Vifs;
        if(number==p2p.Refuse) {
            Reply(id+1,{1,0});
            break;
        }
        p2p.Macs[number]={f+18,f+25};
        Reply(id+1,{0,(UCHAR)number});
        break;
    }
    case AIC_MM_REMOVE_IF_REQ: {
        std::lock_guard<std::mutex> l(p2p.Lock);
        CHECK(p2p.Macs.erase(f[16])==1);
        // The next client gets the same number.
        if(f[16]==p2p.Vifs)--p2p.Vifs;
        Reply(id+1,{0,0,0,0});
        break;
    }
    case AIC_MM_REMAIN_ON_CHANNEL_REQ: StayCommand(id,f+16); break;
    case AIC_SCANU_VENDOR_IE_REQ:
        {
            std::lock_guard<std::mutex> l(p2p.Lock);
            p2p.ScanElements.assign(f+16,f+n);
        }
        Reply(AIC_SCANU_VENDOR_IE_CFM,{0,0,0,0}); break;
    case AIC_SCANU_START_REQ:
        ++firmware.Scans;
        {
            std::lock_guard<std::mutex> l(p2p.Lock);
            p2p.Scan.assign(f+16,f+n);
            p2p.Searches.push_back({});
            for(int i=0;i<f[16+367];++i)p2p.Searches.back().push_back((USHORT)(f[16+6*i]|f[17+6*i]<<8));
            std::string names;
            for(int i=0;i<f[16+368];++i)names+=std::string((const char *)f+16+252+33*i+1,f[16+252+33*i])+"/";
            asked.push_back(names);
        }
        Reply(AIC_SCANU_START_ACCEPTED,{0,0,0,0});
        if(firmware.Busy>=0)Reply(AIC_MM_CHANNEL_SURVEY_IND,{0x85,0x09,(UCHAR)-95,0,100,0,0,0,(UCHAR)firmware.Busy,0,0,0});
        for(int i=0;!firmware.Deaf && i<firmware.Networks;++i)Network(i);
        if(!firmware.Deaf && firmware.Extra)Network(firmware.Extra);
        if(p2p.Near)NetworkPeer();
        // Another beacon of a known network.
        if(!firmware.Deaf && firmware.Networks)Network(firmware.Networks-1);
        if(!firmware.HoldScan && firmware.Scans!=firmware.HoldAt)Reply(AIC_SCANU_START_CFM,{0,0,0});
        break;
    case AIC_SCANU_CANCEL_REQ:
        Reply(AIC_SCANU_CANCEL_CFM,{0,0,0,0});
        Reply(AIC_SCANU_START_CFM,{0,1,0});
        break;
    default: Reply(id+1,{0,0,0,0}); break;
    }
}

/* ---- the system's part of SAE ---- */

static UINT8 numbers[96];
static struct {
    AIC_WIFI *Wifi;
    bool H2e;       // the method it chooses, whatever the AP offers
    int Mute;       // says nothing more from this indication of an attempt on; 0: never
    bool Doubts;    // does not like the AP's confirm
    int Group,Confirms;
    std::atomic<int> Seen;
    std::mutex Lock;
    std::vector<UINT32> Requests; // under Lock
} os;

/* ---- an SDIO card: its frames and its loading, on the pipes of the model ---- */

struct AIC_SDIO {
    const aic_device_id *Id;
    UCHAR Revision;
    BOOLEAN HVariant;
    BOOLEAN Real=FALSE; // wants the firmware files
    BOOLEAN Loaded=FALSE,Started=FALSE;
    int Loads=0;
    AIC_STREAM *Stream=nullptr;
};
NTSTATUS AicSdioLoad(AIC_SDIO *card,AIC_SDIO_IMAGE image,PVOID context,aic_loader *loader)
{
    CHECK(!card->Loaded && !card->Started);
    memset(loader,0,sizeof(*loader));
    if(card->Real) {
        const uint8_t *bytes;
        uint32_t size;
        uint8_t hash[AIC_SHA256_SIZE];
        const aic_firmware file={};
        const int status=image(context,&file,&bytes,&size,hash);
        if(status)return status;
    }
    loader->chip_id=card->Revision;
    loader->h_variant=card->HVariant;
    card->Loaded=TRUE;
    ++card->Loads;
    return STATUS_SUCCESS;
}
static NTSTATUS CardStart(PVOID card)
{
    auto c=(AIC_SDIO *)card;
    CHECK(c->Loaded && !c->Started);
    c->Started=TRUE;
    return AicStreamStart(c->Stream);
}
static VOID CardStop(PVOID card)
{
    auto c=(AIC_SDIO *)card;
    AicStreamStop(c->Stream);
    c->Loaded=c->Started=FALSE;
}
static VOID CardDelete(PVOID card)
{
    CHECK(!((AIC_SDIO *)card)->Loaded);
    AicStreamDelete(((AIC_SDIO *)card)->Stream);
}
static NTSTATUS CardSend(PVOID card,BOOLEAN message,const UCHAR *data,ULONG length)
{
    return AicStreamSend(((AIC_SDIO *)card)->Stream,message,data,length);
}
static PVOID CardTake(PVOID card,BOOLEAN message,UCHAR **data,ULONG *capacity)
{
    return AicStreamTake(((AIC_SDIO *)card)->Stream,message,data,capacity);
}
static NTSTATUS CardSubmit(PVOID send,ULONG length,PVOID context)
{
    CHECK(length%4==0);
    return AicStreamSubmit((AIC_SEND *)send,length,context);
}
static VOID CardGive(PVOID send) { AicStreamGive((AIC_SEND *)send); }
static VOID CardHealth(PVOID card,BOOLEAN message,AIC_PIPE_HEALTH *health)
{
    AicStreamHealth(((AIC_SDIO *)card)->Stream,message,health);
}
static bool IsOld(const aic_device_id *id) { return id->chip==AIC_CHIP_8800 || id->chip==AIC_CHIP_DCDW; }
NTSTATUS AicBusCreateSdio(AIC_SDIO *card,const AIC_STREAM_EVENTS *events,PVOID owner,AIC_BUS_LINK *link)
{
    static const AIC_BUS_OPERATIONS operations={CardStart,CardStop,CardDelete,CardSend,CardTake,CardSubmit,CardGive,CardHealth};
    *link={&operations,card,IsOld(card->Id)?AIC_TX_SDIO_OLD:AIC_TX_SDIO,AIC_SPLIT_SDIO,AIC_SPLIT_SDIO,20};
    return AicStreamCreate(os.Wifi->Device,&os.Wifi->Bus,events,owner,&card->Stream);
}

/* ---- the driver, as driver.cpp sets it up ---- */

struct DEVICE { USHORT Vendor,Product; UCHAR Revision; BOOLEAN HVariant,SuperSpeed,Sdio=FALSE; };
static bool bluetooth=false; // the setting Coexistence
static AIC_WIFI *Create(UCHAR modes=AIC_MODE_HT|AIC_MODE_VHT|AIC_MODE_HE,ULONG limits=0,
    const DEVICE &device={0xa69c,0x8d81,0,FALSE,FALSE},bool direct=false)
{
    auto w=(AIC_WIFI *)calloc(1,sizeof(AIC_WIFI));
    w->Device=w;
    w->Direct.Enabled=direct;
    AicAdapterInit(w);
    KeInitializeEvent(&w->Wake,SynchronizationEvent,FALSE);
    KeInitializeEvent(&w->OrderDone,NotificationEvent,FALSE);
    firmware.DataIn=fake_pipe(TRUE,nullptr);
    firmware.DataOut=fake_pipe(FALSE,SentData);
    firmware.MessageIn=fake_pipe(TRUE,nullptr);
    firmware.MessageOut=fake_pipe(FALSE,Sent);
    firmware.Mute=-1;
    firmware.Unanswered=0;
    firmware.Commands=firmware.MuteAt=0;
    firmware.HoldScan=false;
    firmware.HoldAt=0;
    firmware.Unterminated=0;
    firmware.Scans=firmware.Deaf=firmware.Resets=firmware.Restarts=0;
    firmware.Busy=firmware.Held=-1;
    firmware.Networks=40;
    firmware.Extra=0;
    firmware.Holding=false;
    firmware.Wakes=firmware.Words=0;
    firmware.ArpOn=firmware.ArpOff=0;
    firmware.Narrow=firmware.Wide=0;
    firmware.Narrowed=false;
    firmware.Config=0x1a0000;
    firmware.Known=0x0001000a;
    firmware.Keep=0x01000000;
    standby.Steps.clear();
    standby.Woken.clear();
    standby.Offered=standby.Bitmaps=standby.Arps=0;
    standby.Held=standby.Holds=0;
    standby.Refuse=false;
    w->Recovery.Enabled=TRUE;
    w->Security=AicSecurityWpa3;
    w->OptionalPmf=TRUE;
    w->Modes=modes;
    w->RadioLimits=limits;
    w->Coexistence=bluetooth;
    os.H2e=os.Doubts=false;
    os.Mute=0;
    os.Requests.clear();
    os.Wifi=w;
    recoveries.clear();
    kept={};
    {
        std::lock_guard<std::mutex> l(p2p.Lock);
        p2p.Vifs=p2p.Refuse=p2p.Unheard=p2p.Refusals=0;
        p2p.Macs.clear();
        p2p.Frames.clear();
        p2p.Staying=p2p.On=false;
        p2p.Listens=0;
        p2p.Near=p2p.Lost=p2p.Quiet=false;
        p2p.Context=0;
        p2p.Searches.clear();
    }
    for(int i=0;i<2;++i) {
        airIndex=i;
        std::lock_guard<std::mutex> l(air.Lock);
        air.Vif=i?3:1;
        air.Station=i?6:5;
        air.Row=4;
        memcpy(air.Local,i?clientMac:ownMac,6);
        air.Connecting=air.Linked=air.Hold=air.Early=air.Echo=air.Race=air.NoConfirm=air.Vanish=false;
        air.Reject.clear();
        air.Later=air.Commits=air.Confirms=air.Results=air.LoseCommits=air.LoseConfirms=0;
        air.ManagementKeys=air.Queries=air.Responses=0;
        air.Group=air.RefuseCommit=air.RefuseConfirm=0;
        air.Silent=air.Token=air.Overtake=air.Delay=air.He=false;
        air.Rssi=-42;
    }
    airIndex=0;
    {
        std::lock_guard<std::mutex> l(cell.Lock);
        cell.Added=cell.On=false;
        cell.Refuse=cell.RefuseAt=cell.GroupKeys=cell.Announced=0;
        cell.Broadcasts.clear();
        cell.Starts.clear();
        for(int i=0;i<GUESTS;++i)cell.Guests[i]={{2,8,8,8,8,(UCHAR)(i+1)},false,false,false,false,0,0,0,0,0,0,{},{}};
    }
    received.clear();
    w->Chip={aic_device_find(device.Sdio?AIC_BUS_SDIO:AIC_BUS_USB,device.Vendor,device.Product),device.Revision,device.HVariant,{}};
    CHECK(w->Chip.Id);
    if(device.Sdio) {
        w->Sdio=new AIC_SDIO{w->Chip.Id,device.Revision,device.HVariant};
        w->Chip.Revision=0;
        w->Chip.HVariant=FALSE;
    }
    firmware.Layout=aic_tx_layout_get(!device.Sdio?AIC_TX_USB:IsOld(w->Chip.Id)?AIC_TX_SDIO_OLD:AIC_TX_SDIO);
    const aic_chip *chip=aic_chip_get(w->Chip.Id->chip);
    // As AicUsbOpen does it.
    const bool two=!device.Sdio && chip->usb_message_in;
    firmware.Answers=two?firmware.MessageIn:firmware.DataIn;
    firmware.Low=!chip->has_5g;
    w->Bus={1,firmware.DataIn,firmware.DataOut,two?firmware.MessageIn:nullptr,firmware.MessageOut,
        device.Vendor,device.Product,device.SuperSpeed};
    indications.clear();
    requests.clear();
    deviceFailed=0;
    CHECK(NT_SUCCESS(AicOpenSession(w)));
    static unsigned made;
    AicDataMergeAcks(&w->Port->Path,made++%2?10:0,5000);
    CHECK(NT_SUCCESS(AicDirectCreate(w)) && NT_SUCCESS(AicEngineCreate(w)));
    return w;
}
static void RemoveAdapter(AIC_PORT *port)
{
    auto a=port->Adapter;
    CloseQueues(a);
    a->Cleanup((WDFOBJECT)(void *)a);
    CHECK(!port->Adapter && !port->ReceiveQueue);
    for(auto &t:port->Transmit)CHECK(!t.Queue);
    delete a;
}
static void Destroy(AIC_WIFI *w)
{
    AicEngineOrder(w,AicOrderQuit);
    CHECK(!w->Thread && !w->Accept && !w->RequestCount);
    for(auto &port:w->Port)
        if(port.Adapter)RemoveAdapter(&port);
    if(auto d=w->Direct.Device) {
        d->Cleanup((WDFOBJECT)(void *)d);
        CHECK(!w->Direct.Device);
        delete d;
    }
    AicSessionClose(&w->Session);
    delete w->Sdio;
    for(auto p:Pipes()) {
        CHECK(!fake_pending(p));
        fake_pipe_free(p);
    }
    ExFreePool(w->Port->Station);
    AicDirectFree(w);
    free(w);
    CHECK(!fake_allocations);
    for(auto &r:requests) {
        CHECK(r.second->Completed==1);
        const USHORT id=r.second->Id;
        if(!NT_SUCCESS(r.second->Status) ||
            (id!=WDI_TASK_SCAN && id!=WDI_TASK_DOT11_RESET && id!=WDI_TASK_SET_RADIO_STATE &&
                id!=WDI_TASK_CONNECT && id!=WDI_TASK_ROAM && id!=WDI_TASK_DISCONNECT && id!=WDI_TASK_P2P_DISCOVER &&
                id!=WDI_TASK_P2P_SEND_REQUEST_ACTION_FRAME && id!=WDI_TASK_P2P_SEND_RESPONSE_ACTION_FRAME &&
                id!=WDI_TASK_CHANGE_OPERATION_MODE && id!=WDI_TASK_START_AP && id!=WDI_TASK_STOP_AP &&
                id!=WDI_TASK_SEND_AP_ASSOCIATION_RESPONSE))continue;
        // Every accepted task has had its end.
        int ends=0;
        for(auto &i:indications)ends+=i.Transaction==r.first;
        CHECK(ends==1);
    }
}
static void Up(AIC_WIFI *w)
{
    firmware.Unterminated=dataUnterminated=0;
    CHECK(AicEngineOrder(w,AicOrderStart)==STATUS_SUCCESS);
    CHECK(w->Phase==AicUp && w->Port->Identity.mac[0]==2 && w->Port->Identity.mac[5]==5);
    if(!w->Port->Adapter) {
        NETADAPTER_INIT init={};
        CHECK(AicCreateAdapter(w,&init)==STATUS_SUCCESS && AicCreateAdapter(w,&init)==STATUS_DEVICE_BUSY);
    }
}
static UINT32 nextTransaction=1;
static std::shared_ptr<FAKE_REQUEST> Request(USHORT id,USHORT port=0)
{
    if(!port)port=airIndex?3:1;
    auto r=std::make_shared<FAKE_REQUEST>();
    r->Id=id;
    r->Port=port;
    std::lock_guard<std::mutex> l(guard);
    static_cast<WDI_MESSAGE_HEADER &>(r->Header)={port,0,0,nextTransaction,nextTransaction+1000};
    requests[nextTransaction++]=r;
    return r;
}
static UINT32 Submit(AIC_WIFI *w,const std::shared_ptr<FAKE_REQUEST> &r)
{
    const UINT32 transaction=r->Header.TransactionId;
    AicSendCommand(w->Device,r.get());
    return transaction;
}
static UINT32 SetSae(AIC_WIFI *w,WDI_SAE_REQUEST_TYPE type,const UINT8 *bssid,bool withToken=false)
{
    auto r=Request(WDI_SET_SAE_AUTH_PARAMS);
    auto &p=r->Sae;
    memcpy(p.BssId.Address,bssid,6);
    p.SAERequestType=type;
    if(type==WDI_SAE_REQUEST_TYPE_COMMIT_PARAMS || type==WDI_SAE_REQUEST_TYPE_COMMIT_H2E_PARAMS) {
        auto &c=p.SAECommitParams;
        p.Optional.SAECommitParams_IsPresent=true;
        c.Optional.Scalar_IsPresent=c.Optional.Element_IsPresent=true;
        c.FiniteCyclicGroup=(UINT16)os.Group;
        c.Scalar.SimpleAssign(numbers,os.Group==20?48:32);
        c.Element.SimpleAssign(numbers,os.Group==20?96:64);
        c.Optional.AntiCloggingToken_IsPresent=withToken;
        if(withToken)c.AntiCloggingToken.SimpleAssign(const_cast<UCHAR *>(token),8);
    } else if(type==WDI_SAE_REQUEST_TYPE_CONFIRM_PARAMS) {
        p.Optional.SAEConfirmParams_IsPresent=true;
        p.SAEConfirmParams.SendConfirm=(UINT16)++os.Confirms;
        p.SAEConfirmParams.Confirm.SimpleAssign(numbers,32);
    }
    return Submit(w,r);
}
// On the engine's thread, as it may be.
static void System(const INDICATION &i)
{
    NEEDED n;
    CHECK(i.Body.size()==sizeof(n) && !i.Transaction && i.Port==1);
    memcpy(&n,i.Body.data(),sizeof(n));
    if(n.Type==WDI_SAE_INDICATION_TYPE_COMMIT_REQUEST_PARAMS_NEEDED)os.Seen=0;
    if(os.Mute && ++os.Seen>=os.Mute)return;
    const int status=n.Bytes[4]|n.Bytes[5]<<8;
    auto type=os.H2e?WDI_SAE_REQUEST_TYPE_COMMIT_H2E_PARAMS:WDI_SAE_REQUEST_TYPE_COMMIT_PARAMS;
    bool withToken=false;
    switch(n.Type) {
    case WDI_SAE_INDICATION_TYPE_COMMIT_REQUEST_PARAMS_NEEDED:
        os.Group=19;
        os.Confirms=0;
        break;
    case WDI_SAE_INDICATION_TYPE_COMMIT_FRAME:
        CHECK(n.Commit>=8);
        if(status==76)withToken=true;
        else if(status==77)os.Group=20;
        else if(!status || status==126)type=WDI_SAE_REQUEST_TYPE_CONFIRM_PARAMS;
        else type=WDI_SAE_REQUEST_TYPE_FAILURE;
        break;
    case WDI_SAE_INDICATION_TYPE_CONFIRM_FRAME:
        CHECK(n.Confirm==40 && n.Commit==40);
        type=os.Doubts?WDI_SAE_REQUEST_TYPE_FAILURE:WDI_SAE_REQUEST_TYPE_SUCCESS;
        break;
    case WDI_SAE_INDICATION_TYPE_CONFIRM_REQUEST_RESEND_REQUEST:
        CHECK(n.Status==WDI_SAE_STATUS_CONFIRM_MESSAGE_RESEND_REQUEST);
        type=WDI_SAE_REQUEST_TYPE_CONFIRM_PARAMS;
        break;
    default:
        return;
    }
    const UINT32 request=SetSae(os.Wifi,type,n.Bssid,withToken);
    std::lock_guard<std::mutex> l(os.Lock);
    os.Requests.push_back(request);
}
static NTSTATUS Completed(UINT32 transaction)
{
    NTSTATUS status=0;
    WaitFor([&]{
        auto &r=requests.at(transaction);
        status=r->Status;
        return r->Completed!=0;
    });
    return status;
}
static NDIS_STATUS Ended(UINT32 transaction)
{
    NDIS_STATUS status=0;
    const NTSTATUS accepted=Completed(transaction);
    if(!NT_SUCCESS(accepted))fprintf(stderr,"request %u of kind %u: %08x\n",transaction,(unsigned)requests.at(transaction)->Id,(unsigned)accepted);
    CHECK(NT_SUCCESS(accepted));
    WaitFor([&]{
        for(auto &i:indications) {
            if(i.Transaction!=transaction)continue;
            status=i.Status;
            return true;
        }
        return false;
    });
    return status;
}
static NTSTATUS Simple(AIC_WIFI *w,USHORT id) { return Completed(Submit(w,Request(id))); }
static std::map<int,NETWORK> Reported()
{
    std::lock_guard<std::mutex> l(guard);
    std::map<int,NETWORK> found;
    for(auto &i:indications) {
        if(i.Id!=WDI_INDICATION_BSS_ENTRY_LIST)continue;
        CHECK(!i.Transaction && i.Body.size()%sizeof(NETWORK)==0 && i.Body.size()/sizeof(NETWORK)<=16);
        for(size_t k=0;k<i.Body.size();k+=sizeof(NETWORK)) {
            NETWORK n;
            memcpy(&n,&i.Body[k],sizeof(n));
            found[n.Bssid[4]<<8|n.Bssid[5]]=n;
        }
    }
    return found;
}

/* ---- tests ---- */

static void TestScan()
{
    auto w=Create();
    CHECK(Simple(w,WDI_TASK_SCAN)==STATUS_DEVICE_NOT_READY); // not started yet
    Up(w);
    CHECK(Simple(w,WDI_SET_ADAPTER_CONFIGURATION)==STATUS_SUCCESS);
    CHECK(Simple(w,99)==STATUS_NOT_SUPPORTED);
    CHECK(Simple(w,WDI_TASK_CONNECT)==STATUS_NOT_SUPPORTED); // it asks for nothing
    CHECK(Ended(Submit(w,Request(WDI_TASK_DOT11_RESET)))==NDIS_STATUS_SUCCESS);
    CHECK(Ended(Submit(w,Request(WDI_TASK_SCAN)))==NDIS_STATUS_SUCCESS);
    auto found=Reported();
    CHECK(found.size()==40);
    CHECK(found[1].Channel==6 && found[2].Channel==36 && found[1].Beacon && !found[1].Response);
    {
        // The list comes before the end of the scan.
        std::lock_guard<std::mutex> l(guard);
        CHECK(indications.back().Id==WDI_INDICATION_SCAN_COMPLETE);
        for(auto i=indications.begin();i!=indications.end();)
            i=i->Id==WDI_INDICATION_BSS_ENTRY_LIST?indications.erase(i):i+1;
    }
    // One network, one band.
    auto r=Request(WDI_TASK_SCAN);
    const UINT8 bssid[6]={2,0,0,0,0,7};
    memcpy(r->Scan.BSSID.Address,bssid,6);
    UINT32 numbers[]={1,6,99};
    WDI_SCAN_PARAMETERS::BAND band={WDI_BAND_ID_2400,{}};
    band.ChannelList.pElements=numbers;
    band.ChannelList.ElementCount=3;
    r->Scan.BandChannelList.pElements=&band;
    r->Scan.BandChannelList.ElementCount=1;
    r->Scan.Optional.BandChannelList_IsPresent=true;
    CHECK(Ended(Submit(w,r))==NDIS_STATUS_SUCCESS);
    CHECK(Reported().size()==1 && firmware.Scans==2);
    // A request without a complete header.
    r=Request(WDI_TASK_SCAN);
    r->Length=4;
    CHECK(Completed(Submit(w,r))==STATUS_INVALID_PARAMETER);
    CHECK(!deviceFailed && !w->Session.Malformed && !w->Session.Dropped);
    Destroy(w);
}
// The firmware takes three names at once; the fourth gets a scan of its own.
static void TestNames()
{
    auto w=Create();
    Up(w);
    UINT8 names[5]={'a','b','c','d','e'};
    BYTES list[5];
    for(int i=0;i<5;++i)list[i].SimpleAssign(names+i,1);
    auto scan=[&](UINT32 count) {
        auto r=Request(WDI_TASK_SCAN);
        r->Scan.SSIDList.SimpleAssign(list,count);
        firmware.Scans=0;
        {
            std::lock_guard<std::mutex> l(p2p.Lock);
            asked.clear();
        }
        {
            std::lock_guard<std::mutex> l(guard);
            for(auto i=indications.begin();i!=indications.end();)
                i=i->Id==WDI_INDICATION_BSS_ENTRY_LIST?indications.erase(i):i+1;
        }
        return Submit(w,r);
    };
    auto seen=[] {
        std::lock_guard<std::mutex> l(p2p.Lock);
        return asked;
    };
    using LIST=std::vector<std::string>;
    CHECK(Ended(scan(3))==NDIS_STATUS_SUCCESS && seen()==LIST{"a/b/c/"});
    CHECK(Ended(scan(4))==NDIS_STATUS_SUCCESS && seen()==(LIST{"a/b/c/","d/"}));
    CHECK(Reported().size()==40);
    CHECK(Ended(scan(5))==NDIS_STATUS_SUCCESS && seen()==(LIST{"a/b/c/","d/"}));
    CHECK(Ended(scan(0))==NDIS_STATUS_SUCCESS && seen()==LIST{"/"});
    // An abort ends all of it, in either half.
    for(int half=1;half<3;++half) {
        firmware.HoldAt=half;
        const UINT32 task=scan(4);
        WaitFor([&]{ return firmware.Scans==half; });
        auto a=Request(WDI_ABORT_TASK);
        a->Abort.CancelParameters={WDI_TASK_SCAN,task};
        CHECK(Completed(Submit(w,a))==STATUS_SUCCESS);
        CHECK(Ended(task)==ABORTED && firmware.Scans==half);
    }
    // So does a reset.
    const UINT32 task=scan(4);
    WaitFor([]{ return firmware.Scans==2; });
    CHECK(Ended(Submit(w,Request(WDI_TASK_DOT11_RESET)))==NDIS_STATUS_SUCCESS);
    CHECK(Ended(task)==ABORTED);
    CHECK(!deviceFailed && !w->Session.Malformed);
    Destroy(w);
}
static void TestAbort()
{
    auto w=Create();
    Up(w);
    firmware.HoldScan=true;
    for(int form=0;form<2;++form) {
        const UINT32 scan=Submit(w,Request(WDI_TASK_SCAN));
        CHECK(NT_SUCCESS(Completed(scan)));
        CHECK(Simple(w,WDI_TASK_SCAN)==STATUS_DEVICE_BUSY);
        auto a=Request(WDI_ABORT_TASK); // somebody else's task
        a->Abort.CancelParameters={WDI_TASK_SCAN,scan+77};
        CHECK(Completed(Submit(w,a))==STATUS_SUCCESS);
        a=Request(WDI_ABORT_TASK);
        a->Abort.CancelParameters={form?(ULONG)WDI_DEFINE_OID(WDI_TASK_SCAN):(ULONG)WDI_TASK_SCAN,scan};
        CHECK(Completed(Submit(w,a))==STATUS_SUCCESS);
        CHECK(Ended(scan)==ABORTED);
    }
    // Reset and radio off end the scan first; radio off refuses the next.
    UINT32 scan=Submit(w,Request(WDI_TASK_SCAN));
    CHECK(Ended(Submit(w,Request(WDI_TASK_DOT11_RESET)))==NDIS_STATUS_SUCCESS);
    CHECK(Ended(scan)==ABORTED);
    scan=Submit(w,Request(WDI_TASK_SCAN));
    auto off=Request(WDI_TASK_SET_RADIO_STATE);
    off->Radio=0;
    const UINT32 task=Submit(w,off);
    CHECK(Ended(task)==NDIS_STATUS_SUCCESS && Ended(scan)==ABORTED);
    {
        std::lock_guard<std::mutex> l(guard);
        const size_t n=indications.size();
        CHECK(indications[n-1].Transaction==task && indications[n-2].Id==WDI_INDICATION_RADIO_STATUS);
        CHECK(indications[n-2].Body[0]==1 && indications[n-2].Body[1]==0);
        CHECK(indications[n-3].Transaction==scan);
    }
    CHECK(Simple(w,WDI_TASK_SCAN)==STATUS_INVALID_DEVICE_STATE);
    CHECK(Ended(Submit(w,Request(WDI_TASK_SET_RADIO_STATE)))==NDIS_STATUS_SUCCESS);
    firmware.HoldScan=false;
    CHECK(Ended(Submit(w,Request(WDI_TASK_SCAN)))==NDIS_STATUS_SUCCESS);
    Destroy(w);
}
// Leaving D0, also with a scan running, and coming back.
static void TestPower()
{
    auto w=Create();
    for(int i=0;i<20;++i) {
        Up(w);
        CHECK(AicEngineOrder(w,AicOrderStart)==STATUS_SUCCESS); // D0 entry
        firmware.HoldScan=i%2;
        const UINT32 scan=Submit(w,Request(WDI_TASK_SCAN));
        if(i%3)CHECK(NT_SUCCESS(Completed(scan)));
        CHECK(AicEngineOrder(w,AicOrderStop)==STATUS_SUCCESS);
        CHECK(w->Phase==AicDown);
        for(auto p:Pipes())CHECK(!fake_pending(p));
        CHECK(AicEngineOrder(w,AicOrderStop)==STATUS_SUCCESS);
        CHECK(Simple(w,WDI_TASK_SCAN)==STATUS_DEVICE_NOT_READY);
    }
    CHECK(!deviceFailed);
    Destroy(w);
}
enum class Lost { DataIn, MessageIn, MessageOut, All };
static void TestLost(Lost what,bool scanning)
{
    auto w=Create();
    Up(w);
    firmware.HoldScan=true;
    UINT32 scan=0;
    if(scanning) {
        scan=Submit(w,Request(WDI_TASK_SCAN));
        CHECK(NT_SUCCESS(Completed(scan)));
        WaitFor([]{ return firmware.Scans==1; });
    }
    if(what==Lost::DataIn || what==Lost::All)fake_break(firmware.DataIn,STATUS_DEVICE_NOT_CONNECTED);
    if(what==Lost::MessageIn || what==Lost::All)fake_break(firmware.MessageIn,STATUS_DEVICE_NOT_CONNECTED);
    if(what==Lost::MessageOut || what==Lost::All)fake_break(firmware.MessageOut,STATUS_UNSUCCESSFUL);
    if(what==Lost::MessageOut) {
        // Nobody notices before the next command.
        if(scanning) {
            auto a=Request(WDI_ABORT_TASK);
            a->Abort.CancelParameters={WDI_TASK_SCAN,scan};
            CHECK(Completed(Submit(w,a))==STATUS_SUCCESS);
        } else {
            scan=Submit(w,Request(WDI_TASK_SCAN));
        }
    }
    if(scan)CHECK(Ended(scan)==ABORTED);
    WaitFor([]{ return deviceFailed!=0; });
    CHECK(Simple(w,WDI_TASK_SCAN)==STATUS_DEVICE_NOT_READY);
    CHECK(Simple(w,WDI_TASK_DOT11_RESET)==STATUS_DEVICE_NOT_READY);
    CHECK(AicEngineOrder(w,AicOrderStop)==STATUS_SUCCESS); // D0 exit
    CHECK(AicEngineOrder(w,AicOrderStart)==STATUS_DEVICE_HARDWARE_ERROR);
    CHECK(deviceFailed==1);
    Destroy(w);
}
// Firmware that does not answer: during the start, a scan, or the stop.
static void TestSilence()
{
    auto w=Create();
    firmware.Mute=AIC_MM_START_REQ;
    CHECK(AicEngineOrder(w,AicOrderStart)==STATUS_DEVICE_HARDWARE_ERROR);
    CHECK(w->Phase==AicDead && !deviceFailed); // the start itself reports it
    Destroy(w);

    w=Create();
    Up(w);
    firmware.Mute=AIC_SCANU_START_REQ;
    CHECK(Ended(Submit(w,Request(WDI_TASK_SCAN)))==ABORTED);
    WaitFor([]{ return deviceFailed!=0; });
    Destroy(w);

    w=Create();
    Up(w);
    firmware.Mute=AIC_MM_REMOVE_IF_REQ;
    CHECK(AicEngineOrder(w,AicOrderStop)==STATUS_SUCCESS);
    CHECK(w->Phase==AicDead && !deviceFailed);
    Destroy(w);

    // The controller never finishes a transfer.
    w=Create();
    fake_stall(firmware.MessageOut,1);
    CHECK(AicEngineOrder(w,AicOrderStart)==STATUS_DEVICE_HARDWARE_ERROR);
    CHECK(!fake_pending(firmware.MessageOut));
    Destroy(w);
}
// Requests from several threads while the device goes away.
// A TCP segment over IPv4 between two fixed ends.
static std::vector<UCHAR> Segment(bool ours,ULONG sequence,ULONG number,UCHAR flags,size_t data=0)
{
    const size_t n=40+data;
    std::vector<UCHAR> p(n,0x33);
    const UCHAR head[40]={0x45,0,(UCHAR)(n>>8),(UCHAR)n,0,0,0x40,0,64,6,0,0, 10,0,0,(UCHAR)(ours?1:2), 10,0,0,(UCHAR)(ours?2:1),
        0x20,(UCHAR)(ours?1:2),0x20,(UCHAR)(ours?2:1),
        (UCHAR)(sequence>>24),(UCHAR)(sequence>>16),(UCHAR)(sequence>>8),(UCHAR)sequence,
        (UCHAR)(number>>24),(UCHAR)(number>>16),(UCHAR)(number>>8),(UCHAR)number, 0x50,flags,0x10,0, 0,0,0,0};
    memcpy(p.data(),head,sizeof(head));
    return p;
}
enum { TcpAck=0x10, TcpPush=0x18 };
struct RACER { AIC_WIFI *Wifi; std::atomic<bool> Stop{false}; std::atomic<int> Requests{0}; };
static void *Race(void *p)
{
    auto a=(RACER *)p;
    for(int i=0;!a->Stop && i<200;++i) {
        Completed(Submit(a->Wifi,Request(i%3?WDI_TASK_SCAN:i%2?WDI_TASK_DOT11_RESET:WDI_GET_STATISTICS)));
        ++a->Requests;
    }
    return nullptr;
}
static void TestRace()
{
    for(int round=0;round<20;++round) {
        RACER racer;
        pthread_t threads[3];
        auto w=racer.Wifi=Create();
        Up(w);
        for(auto &t:threads)pthread_create(&t,nullptr,Race,&racer);
        WaitFor([&]{ return racer.Requests>=round*3; });
        if(round%2)fake_break(firmware.MessageIn,STATUS_DEVICE_NOT_CONNECTED);
        AicEngineOrder(w,AicOrderStop);
        AicEngineOrder(w,AicOrderQuit);
        racer.Stop=true;
        for(auto &t:threads)pthread_join(t,nullptr);
        Destroy(w);
    }
}


/* ---- connections ---- */

static const UINT8 key1[]="PAIRWISEPAIRWISE",key2[]="GROUPGROUPGROUP!",key3[]="NEWGROUPNEWGROUP";
static std::vector<UINT8> country; // the element of the next networks
static std::vector<UINT8> Beacon(bool psk)
{
    std::vector<UINT8> b(12);
    b[10]=psk?0x11:0x01;
    b.insert(b.end(),{0,4,'t','e','s','t'});
    if(psk) {
        UINT8 rsn[AIC_RSN_SIZE];
        aic_rsn_put(rsn,0,0,0);
        b.insert(b.end(),rsn,rsn+sizeof(rsn));
    }
    b.insert(b.end(),country.begin(),country.end());
    return b;
}
// What the lists of a request point to.
struct STORE {
    std::vector<UINT8> Body;
    WDI_AUTH_ALGO Auth;
    WDI_CIPHER_ALGO Unicast,Multicast[2];
    AKM Akm=rsna_akm_psk;
    UINT8 Ssid[4]={'t','e','s','t'};
    BYTES SsidEntry;
    WDI_CANDIDATE Candidates[4];
};
static std::shared_ptr<FAKE_REQUEST> Connect(bool psk,std::vector<UINT8> aps)
{
    auto r=Request(WDI_TASK_CONNECT);
    auto s=std::make_shared<STORE>();
    auto &c=r->Connect.ConnectParameters;
    r->Store=s;
    s->Body=Beacon(psk);
    s->Auth=psk?WDI_AUTH_ALGO_RSNA_PSK:WDI_AUTH_ALGO_80211_OPEN;
    s->Unicast=psk?WDI_CIPHER_ALGO_CCMP:WDI_CIPHER_ALGO_NONE;
    s->Multicast[0]=WDI_CIPHER_ALGO_NONE;
    s->Multicast[1]=WDI_CIPHER_ALGO_CCMP;
    s->SsidEntry.SimpleAssign(s->Ssid,4);
    c.AuthenticationAlgorithms.SimpleAssign(&s->Auth,1);
    c.UnicastCipherAlgorithms.SimpleAssign(&s->Unicast,1);
    c.MulticastCipherAlgorithms.SimpleAssign(s->Multicast,2);
    c.SSIDList.SimpleAssign(&s->SsidEntry,1);
    c.RsnaAkmSuites.SimpleAssign(&s->Akm,1);
    for(size_t i=0;i<aps.size();++i) {
        auto &e=s->Candidates[i];
        e.Optional.ProbeResponseFrame_IsPresent=true;
        e.ProbeResponseFrame.SimpleAssign(s->Body.data(),(UINT32)s->Body.size());
        e.BSSID={{2,0,0,0,1,aps[i]}};
        e.ChannelInfo=aps[i]%2?WDI_CHANNEL{6,WDI_BAND_ID_2400}:WDI_CHANNEL{aps[i]==10?149u:36u,WDI_BAND_ID_5000};
    }
    r->Connect.PreferredBSSEntryList.SimpleAssign(s->Candidates,(UINT32)aps.size());
    return r;
}
template<class T> static T Body(const INDICATION &i)
{
    T t;
    CHECK(i.Body.size()==sizeof(t));
    memcpy(&t,i.Body.data(),sizeof(t));
    return t;
}
// The bodies of all indications of one kind so far.
template<class T> static std::vector<T> All(USHORT id)
{
    std::vector<T> all;
    std::lock_guard<std::mutex> l(guard);
    for(auto &i:indications)
        if(i.Id==id)all.push_back(Body<T>(i));
    return all;
}
static size_t Count(USHORT id)
{
    std::lock_guard<std::mutex> l(guard);
    size_t n=0;
    for(auto &i:indications)n+=i.Id==id;
    return n;
}
static void Forget()
{
    std::lock_guard<std::mutex> l(guard);
    received.clear();
    for(auto i=indications.begin();i!=indications.end();)
        i=i->Transaction?i+1:indications.erase(i);
}
static std::vector<UCHAR> Outgoing(const std::vector<UCHAR> &payload,unsigned type,UCHAR ap)
{
    const UCHAR *own=air.Local;
    const UCHAR head[32]={0x08,1,0,0, 2,0,0,0,1,ap, own[0],own[1],own[2],own[3],own[4],own[5], 2,7,7,7,7,7, 0,0,
        0xaa,0xaa,3,0,0,0,(UCHAR)(type>>8),(UCHAR)type};
    std::vector<UCHAR> f(head,head+32);
    f.insert(f.end(),payload.begin(),payload.end());
    return f;
}
static void WaitEapol(int message)
{
    WaitFor([&]{
        for(auto &f:received)
            if(f.size()>32 && f[30]==0x88 && f[31]==0x8e && aic_eapol_message(&f[32],f.size()-32)==message)return true;
        return false;
    });
}
static WDI_SET_ADD_CIPHER_KEYS_CONTAINER Key(bool pairwise,UINT32 id,UINT8 *bytes)
{
    WDI_SET_ADD_CIPHER_KEYS_CONTAINER e={};
    e.CipherKeyTypeInfo={pairwise?WDI_CIPHER_KEY_TYPE_PAIRWISE_KEY:WDI_CIPHER_KEY_TYPE_GROUP_KEY,WDI_CIPHER_ALGO_CCMP};
    e.Optional.CipherKeyID_IsPresent=!pairwise;
    e.CipherKeyID.CipherKeyID=id;
    e.Optional.CCMPKey_IsPresent=true;
    e.CCMPKey.SimpleAssign(bytes,16);
    return e;
}
static UINT32 AddKey(AIC_WIFI *w,bool pairwise,UINT32 id,const UINT8 *bytes)
{
    auto r=Request(WDI_SET_ADD_CIPHER_KEYS);
    memcpy(r->KeyBytes,bytes,16);
    r->Keys={Key(pairwise,id,r->KeyBytes)};
    return Submit(w,r);
}
template<class F> static void Setup(F f)
{
    std::lock_guard<std::mutex> l(air.Lock);
    f();
}
static void Pass(ULONG milliseconds)
{
    const ULONGLONG end=AicMilliseconds()+milliseconds;
    WaitFor([&]{ return AicMilliseconds()>=end; });
}
// New queues for a new link. What the old one has not passed on goes with it, and our
// access points do not repeat message 1, so that has to be through before.
static void Reopen(FAKE_ADAPTER *a,bool keys=true)
{
    if(keys && a->Rx)WaitEapol(1);
    CloseQueues(a);
    OpenQueues(a);
}
// What the system does: messages 2 and 4, and the keys right behind.
static void Messages(AIC_WIFI *w,UCHAR ap)
{
    WaitEapol(1);
    Transmit(w->Port[airIndex].Adapter,Outgoing(Eapol(0x010a,22),AIC_ETHERTYPE_EAPOL,ap));
    WaitEapol(3);
    Transmit(w->Port[airIndex].Adapter,Outgoing(Eapol(0x030a,0),AIC_ETHERTYPE_EAPOL,ap));
    WaitFor([]{
        std::lock_guard<std::mutex> l(air.Lock);
        return air.Message4;
    });
}
static void Handshake(AIC_WIFI *w,UCHAR ap)
{
    Messages(w,ap);
    const UINT32 pairwise=AddKey(w,true,0,key1),group=AddKey(w,false,1,key2);
    CHECK(Completed(pairwise)==STATUS_SUCCESS);
    {
        std::lock_guard<std::mutex> l(air.Lock);
        CHECK(air.Pairwise && air.Port);
    }
    CHECK(Completed(group)==STATUS_SUCCESS);
    // The frame that came with the new key at once.
    WaitFor([]{ return !received.empty() && received.back().size()==37; });
}
// Only the engine writes this, and nothing is derived from it but an end of the
// wait, so the sanitizer need not see it.
__attribute__((noinline,no_sanitize("thread"))) static bool Connecting(AIC_WIFI *w)
{
    return *(volatile USHORT *)&w->Port[airIndex].Connect.Task.Id!=0;
}
static bool PortOpen(AIC_WIFI *w)
{
    KIRQL irql;
    KeAcquireSpinLock(&w->Data.Lock,&irql);
    const bool open=w->Port[airIndex].Path.Route.port_open;
    KeReleaseSpinLock(&w->Data.Lock,irql);
    return open;
}
static void Join(AIC_WIFI *w,bool psk,UCHAR ap)
{
    Forget();
    CHECK(Ended(Submit(w,Connect(psk,{ap})))==NDIS_STATUS_SUCCESS);
    Reopen(w->Port[airIndex].Adapter,psk);
    if(psk)Handshake(w,ap);
    // The firmware has opened the port before the driver knows it.
    else WaitFor([&]{ return PortOpen(w); });
    WaitFor([&]{ return !Connecting(w); });
}
static FAREWELL Leave(AIC_WIFI *w)
{
    auto r=Request(WDI_TASK_DISCONNECT);
    r->Reason=3;
    CHECK(Ended(Submit(w,r))==NDIS_STATUS_SUCCESS);
    auto f=All<FAREWELL>(WDI_INDICATION_DISASSOCIATION);
    CHECK(f.size()==1);
    return f[0];
}
// Frames of many lengths out and back, in order and unharmed.
static void Exchange(AIC_WIFI *w,UCHAR ap,bool stall)
{
    std::vector<std::vector<UCHAR>> sent;
    size_t before;
    {
        std::lock_guard<std::mutex> l(air.Lock);
        air.Frames.clear();
        air.Priorities.clear();
        air.Echo=true;
    }
    {
        std::lock_guard<std::mutex> l(guard);
        received.clear();
        before=0;
    }
    if(stall)fake_stall(firmware.DataOut,1);
    for(int i=0;i<300;++i) {
        std::vector<UCHAR> p((size_t)(20+i*5%1480));
        for(size_t k=0;k<p.size();++k)p[k]=(UCHAR)(k*7+(size_t)i);
        sent.push_back(p);
        Transmit(w->Port[airIndex].Adapter,Outgoing(p,0x0800,ap),(UCHAR)(i%8));
        if(i%50==0)AddKey(w,false,9,key2); // refused, in between
    }
    // A frame that is too long is dropped, not kept.
    Transmit(w->Port[airIndex].Adapter,Outgoing(std::vector<UCHAR>(1600),0x0800,ap));
    if(stall) {
        WaitFor([&]{ return fake_pending(firmware.DataOut)>=28; });
        fake_stall(firmware.DataOut,0);
    }
    WaitFor([&]{ return received.size()>=before+300; });
    std::lock_guard<std::mutex> m(guard);
    std::lock_guard<std::mutex> l(air.Lock);
    CHECK(air.Frames==sent && received.size()==300);
    for(size_t i=0;i<300;++i) {
        CHECK(air.Priorities[i]==i%8);
        CHECK(std::vector<UCHAR>(received[i].begin()+32,received[i].end())==sent[i]);
        CHECK(received[i][0]==0x08 && received[i][1]==2 && !memcmp(&received[i][4],air.Local,6));
    }
}
static STATISTICS Statistics(AIC_WIFI *w)
{
    STATISTICS s;
    auto r=Request(WDI_GET_STATISTICS);
    CHECK(Completed(Submit(w,r))==STATUS_SUCCESS && r->Reply.size()==sizeof(s));
    memcpy(&s,r->Reply.data(),sizeof(s));
    return s;
}
// The firmware visits another channel, and once forgets to say that it is back.
static void TestAway(AIC_WIFI *w,UCHAR ap)
{
    const auto paused=[&]{
        KIRQL irql;
        KeAcquireSpinLock(&w->Data.Lock,&irql);
        const bool p=w->Port->Path.Paused;
        KeReleaseSpinLock(&w->Data.Lock,irql);
        return p;
    };
    const auto arrived=[]{
        std::lock_guard<std::mutex> l(air.Lock);
        return air.Frames.size();
    };
    size_t answers;
    {
        std::lock_guard<std::mutex> l(guard);
        answers=received.size();
    }
    for(bool back:{true,false}) {
        const size_t before=arrived();
        {
            // Another channel context is none of our business.
            std::lock_guard<std::mutex> l(air.Lock);
            Reply(AIC_MM_CHANNEL_PRE_SWITCH_IND,{2,0,0,0});
            Reply(AIC_MM_CHANNEL_PRE_SWITCH_IND,{1,0,0,0});
        }
        if(back) {
            WaitFor(paused);
            for(int i=0;i<40;++i)Transmit(w->Port[airIndex].Adapter,Outgoing(std::vector<UCHAR>(50),0x0800,ap));
            std::lock_guard<std::mutex> l(air.Lock);
            Reply(AIC_MM_CHANNEL_SWITCH_IND,{1,0,1,0});
        } else {
            for(int i=0;i<40;++i)Transmit(w->Port[airIndex].Adapter,Outgoing(std::vector<UCHAR>(50),0x0800,ap));
        }
        // The AP answers each; none may be left to come after the link has ended.
        answers+=40;
        WaitFor([&]{ return arrived()==before+40 && !paused() && received.size()==answers; });
    }
}
// The start of the AIC8800D80, byte by byte as version 1.0.0.11 did it: start,
// stop, start again and the end. An empty line is a zero-length packet.
static const struct { UCHAR Modes; ULONG Limits; std::vector<const char *> Frames; } knownStarts[]={
#include "start_8800d80.inc"
};
static void TestKnownStart()
{
    const bool record=getenv("AIC_RECORD")!=nullptr;
    static const struct { UCHAR Modes; ULONG Limits; } cases[]={{AIC_MODE_HT|AIC_MODE_VHT,0},
        {AIC_MODE_HT|AIC_MODE_VHT|AIC_MODE_HE,0},{AIC_MODE_HT|AIC_MODE_VHT|AIC_MODE_HE,7}};
    for(size_t c=0;c<ARRAYSIZE(cases);++c) {
        {
            std::lock_guard<std::mutex> l(wire.Lock);
            wire.Frames.clear();
            wire.On=true;
        }
        auto w=Create(cases[c].Modes,cases[c].Limits);
        Up(w);
        CHECK(AicEngineOrder(w,AicOrderStop)==STATUS_SUCCESS);
        Up(w);
        Destroy(w);
        std::lock_guard<std::mutex> l(wire.Lock);
        wire.On=false;
        if(record) {
            printf("RECORD {0x%02x,%u,{\n",cases[c].Modes,cases[c].Limits);
            for(auto &f:wire.Frames)printf("RECORD     \"%s\",\n",f.c_str());
            puts("RECORD }},");
            continue;
        }
        const auto &known=knownStarts[c];
        CHECK(known.Modes==cases[c].Modes && known.Limits==cases[c].Limits);
        CHECK(known.Frames.size()==wire.Frames.size() && !known.Frames.empty());
        for(size_t i=0;i<known.Frames.size();++i)CHECK(wire.Frames[i]==known.Frames[i]);
    }
}
static void TestOpen()
{
    auto w=Create();
    Up(w);
    CHECK(Statistics(w).Peers==1);
    Join(w,false,2);
    {
        std::lock_guard<std::mutex> l(guard);
        std::vector<USHORT> order;
        for(auto &i:indications)order.push_back(i.Id);
        CHECK((order==std::vector<USHORT>{WDI_INDICATION_ASSOCIATION_RESULT,WDI_INDICATION_LINK_STATE_CHANGE,
            WDI_INDICATION_CONNECT_COMPLETE}) || order.size()>3);
    }
    const auto a=All<ASSOCIATION>(WDI_INDICATION_ASSOCIATION_RESULT).at(0);
    CHECK(!a.Status && !a.Psk && a.Phy==WDI_PHY_TYPE_VHT && a.Request==4+HE_BYTES && a.Response==12 && a.Bssid[5]==2);
    CHECK(a.Bytes[0]==1 && a.Bytes[8]==0 && a.Bytes[10]==7 && a.Bytes[11]==0xc0);
    auto s=All<LINKSTATE>(WDI_INDICATION_LINK_STATE_CHANGE).at(0);
    CHECK(s.Channel==36 && s.Width==80 && s.Rate==433300);
    // The first look at the link tells the real strength.
    WaitFor([]{ return indications.back().Id==WDI_INDICATION_LINK_STATE_CHANGE; });
    s=All<LINKSTATE>(WDI_INDICATION_LINK_STATE_CHANGE).back();
    CHECK(s.Rssi==-42 && s.Rate==65000);
    Exchange(w,2,false);
    Exchange(w,2,true);
    const auto count=Statistics(w);
    CHECK(count.Peers==2 && count.Sent==600 && count.Received==600 && count.Phy==WDI_PHY_TYPE_VHT);
    TestAway(w,2);
    // No keys here, and no second connection.
    CHECK(Completed(AddKey(w,true,0,key1))==STATUS_INVALID_DEVICE_STATE);
    CHECK(Completed(Submit(w,Connect(false,{4})))==STATUS_DEVICE_BUSY);
    CHECK(Ended(Submit(w,Request(WDI_TASK_SCAN)))==NDIS_STATUS_SUCCESS);
    CHECK(Leave(w).Status==WDI_ASSOC_STATUS_DISASSOCIATED_BY_HOST);
    CHECK(Ended(Submit(w,Request(WDI_TASK_DISCONNECT)))==NDIS_STATUS_SUCCESS);
    // Frames without a link, both ways.
    Forget();
    {
        std::lock_guard<std::mutex> l(air.Lock);
        Air((const UCHAR *)"late",4,0x0800,false);
    }
    for(int i=0;i<100;++i)Transmit(w->Port[airIndex].Adapter,Outgoing(std::vector<UCHAR>(100),0x0800,2));
    WaitFor([&]{
        AIC_DATA_COUNTERS c;
        ULONG reasons[AIC_RX_REASONS];
        AicDataRead(&w->Port->Path,&c,reasons);
        return c.Unlinked==1 && c.SendRefused==102;
    });
    CHECK(received.empty() && !deviceFailed && !w->Session.Malformed);
    Destroy(w);
}
// An AP with 802.11ax, on both bands, and the setting that turns it off.
/* ---- the other chips ---- */

static int Identifier(const std::string &frame)
{
    return (int)strtoul(frame.substr(18,2).c_str(),nullptr,16)<<8|(int)strtoul(frame.substr(16,2).c_str(),nullptr,16);
}
static std::string Frame(const aic_start_message &m,const UCHAR *payload)
{
    UCHAR frame[1024];
    std::string s;
    const ULONG n=AicBuildCommand(frame,sizeof(frame),m.id,(USHORT)(m.id>>10),payload,m.length);
    CHECK(n);
    for(ULONG i=0;i<n;++i) {
        char hex[3];
        snprintf(hex,sizeof(hex),"%02x",frame[i]);
        s+=hex;
    }
    return s;
}
// Every chip starts with its own messages in the right place, finds a network,
// carries data and is asked for the state of the link in its own way.
static void TestChips()
{
    static const struct { DEVICE Device; int Split,Stations; size_t Radio,Running,Question; } cases[]={
        {{0xa69c,0x8801,3,FALSE,FALSE},AIC_SPLIT_SINGLE,8,2,0,4},
        {{0xa69c,0x88dc,2,FALSE,FALSE},AIC_SPLIT_SINGLE,8,6,1,4},
        {{0xa69c,0x88dd,3,TRUE,FALSE},AIC_SPLIT_SINGLE,32,6,1,4},
        {{0x368b,0x8871,3,FALSE,FALSE},AIC_SPLIT_USB_DATA,32,2,0,4},
        {{0x368b,0x8d81,0,FALSE,FALSE},AIC_SPLIT_USB_DATA,32,2,0,4},
        {{0x368b,0x8d45,3,FALSE,FALSE},AIC_SPLIT_USB_DATA,32,2,0,4},
        {{0x368b,0x8d91,0,FALSE,FALSE},AIC_SPLIT_USB_DATA,32,2,0,1},
        {{0x368b,0x8d99,0,FALSE,TRUE},AIC_SPLIT_SINGLE,32,2,0,1},
        {{0x5449,0x0145,3,FALSE,FALSE,TRUE},AIC_SPLIT_SDIO,8,2,0,4},
        {{0xc8a1,0xc08d,2,FALSE,FALSE,TRUE},AIC_SPLIT_SDIO,8,6,1,4},
        {{0xc8a1,0xc08d,3,TRUE,FALSE,TRUE},AIC_SPLIT_SDIO,32,6,1,4},
        {{0xc8a1,0x0082,3,FALSE,FALSE,TRUE},AIC_SPLIT_SDIO,32,2,0,4},
        {{0xc8a1,0x9081,3,FALSE,FALSE,TRUE},AIC_SPLIT_SDIO,32,2,0,4},
        {{0xc8a1,0x2082,0,FALSE,FALSE,TRUE},AIC_SPLIT_SDIO,32,2,0,1}};
    for(auto &c:cases) {
        {
            std::lock_guard<std::mutex> l(wire.Lock);
            wire.Frames.clear();
            wire.On=true;
        }
        auto w=Create(AIC_MODE_HT|AIC_MODE_VHT|AIC_MODE_HE,0,c.Device);
        const UCHAR chip=w->Chip.Id->chip;
        for(int again=0;again<2;++again) {
            std::vector<int> expected;
            std::vector<std::string> own;
            aic_start_message m;
            UCHAR payload[AIC_REQUEST_MAX];
            size_t radio=0,running=0;
            if(again) {
                CHECK(AicEngineOrder(w,AicOrderStop)==STATUS_SUCCESS);
                std::lock_guard<std::mutex> l(wire.Lock);
                wire.Frames.clear();
            }
            // Once for each load of the firmware, which a card gets every time.
            if(!again || w->Sdio) {
                expected={AIC_MM_SET_STACK_START_REQ,AIC_MM_GET_FW_VERSION_REQ};
                for(;aic_start_radio(chip,c.Device.HVariant,(unsigned)radio,&m,payload,sizeof(payload))>0;++radio) {
                    expected.push_back(m.id);
                    own.push_back(Frame(m,payload));
                }
                CHECK(radio==c.Radio);
                expected.push_back(AIC_MM_GET_MAC_ADDR_REQ);
            }
            expected.insert(expected.end(),{AIC_MM_RESET_REQ,AIC_MM_VERSION_REQ,AIC_ME_CONFIG_REQ,
                AIC_ME_CHAN_CONFIG_REQ,AIC_MM_START_REQ});
            for(;aic_start_running(chip,(unsigned)running,&m,payload,sizeof(payload))>0;++running) {
                expected.push_back(m.id);
                own.push_back(Frame(m,payload));
            }
            CHECK(running==c.Running);
            expected.push_back(AIC_MM_ADD_IF_REQ);
            Up(w);
            // A card tells its revision only when it is loaded.
            CHECK(plugged.Split==c.Split && plugged.Stations==c.Stations);
            CHECK(!w->Sdio || (w->Sdio->Loads==again+1 && w->Chip.HVariant==c.Device.HVariant));
            std::lock_guard<std::mutex> l(wire.Lock);
            std::vector<int> seen;
            size_t next=0;
            for(auto &f:wire.Frames) {
                if(f.empty())continue;
                seen.push_back(Identifier(f));
                if(next<own.size() && f==own[next])++next;
            }
            CHECK(seen==expected && next==own.size());
        }
        const UCHAR ap=firmware.Low?3:2;
        CHECK(Ended(Submit(w,Request(WDI_TASK_SCAN)))==NDIS_STATUS_SUCCESS);
        Join(w,false,ap);
        Exchange(w,ap,false);
        WaitFor([]{ return indications.back().Id==WDI_INDICATION_LINK_STATE_CHANGE; });
        Leave(w);
        CHECK(!deviceFailed && !w->Session.Malformed && !w->Session.Dropped);
        Destroy(w);
        std::lock_guard<std::mutex> l(wire.Lock);
        wire.On=false;
        size_t questions=0;
        for(auto &f:wire.Frames) {
            if(f.empty() || Identifier(f)!=AIC_MM_GET_STA_INFO_REQ)continue;
            ++questions;
            CHECK(f.size()==2*(16+c.Question+(4-c.Question%4)%4) || f.size()==2*(16+c.Question));
            CHECK(f.substr(28,4)==(c.Question==4?"0400":"0100"));
        }
        CHECK(questions);
    }
}
// The files of a card cannot be read yet: every start fails, and cleanly.
static void TestCardWithoutFirmware()
{
    auto w=Create(AIC_MODE_HT|AIC_MODE_VHT,0,{0xc8a1,0x0082,0,FALSE,FALSE,TRUE});
    w->Sdio->Real=TRUE;
    for(int i=0;i<2;++i)CHECK(AicEngineOrder(w,AicOrderStart)==STATUS_NOT_IMPLEMENTED);
    CHECK(w->Phase==AicDown);
    w->Sdio->Real=FALSE;
    Up(w);
    Destroy(w);
}
static void TestHe()
{
    const struct { UCHAR Ap; bool On; int Phy; unsigned Mode,First,Rate,ReceiveRate; } cases[]={
        {2,true,WDI_PHY_TYPE_HE,AIC_MODE_HE,600400,600400,480300},
        {1,true,WDI_PHY_TYPE_HE,AIC_MODE_HE,143300,68800,8100},
        {2,false,WDI_PHY_TYPE_VHT,AIC_MODE_VHT,433300,65000,65000},
        {1,false,WDI_PHY_TYPE_HT,AIC_MODE_HT,72200,65000,65000}};
    for(auto &t:cases) {
        auto w=Create((UCHAR)(AIC_MODE_HT|AIC_MODE_VHT|(t.On?AIC_MODE_HE:0)));
        Setup([]{ air.He=true; });
        Up(w);
        CHECK(firmware.He==t.On);
        Join(w,false,t.Ap);
        const auto a=All<ASSOCIATION>(WDI_INDICATION_ASSOCIATION_RESULT).at(0);
        CHECK(!a.Status && a.Phy==t.Phy);
        CHECK(a.Request==4u+(t.On?HE_BYTES:0) && a.Response==12u+(t.On?HE_BYTES+9:0));
        CHECK(modesTraced.Mode==t.Mode && modesTraced.Request==(t.On?1u:0u) &&
            modesTraced.Response==(t.On?3u:0u));
        const auto s=All<LINKSTATE>(WDI_INDICATION_LINK_STATE_CHANGE).at(0);
        CHECK(s.Rate==t.First && s.ReceiveRate==t.First && s.Width==(t.Ap%2?20u:80u));
        Exchange(w,t.Ap,false);
        // The rates of both directions, once the link has been looked at.
        WaitFor([&]{
            const auto &i=indications.back();
            if(i.Id!=WDI_INDICATION_LINK_STATE_CHANGE)return false;
            const auto now=Body<LINKSTATE>(i);
            return now.Rate==t.Rate && now.ReceiveRate==t.ReceiveRate;
        });
        CHECK(Statistics(w).Phy==t.Phy);
        // Enough traffic for a full second of the statistics, however slow we are.
        const auto seconds=[]{
            std::lock_guard<std::mutex> l(guard);
            return meter.Seconds;
        };
        {
            std::lock_guard<std::mutex> l(guard);
            meter={};
        }
        while(!seconds()) {
            Setup([]{ for(int i=0;i<4;++i)AirBurst(16); });
            Pass(50);
        }
        {
            std::lock_guard<std::mutex> l(guard);
            CHECK(meter.Frames>=100 && (t.On?meter.Agreed==meter.Frames:!meter.Agreed));
        }
        if(t.On)WaitFor([]{ return rows.Row==3 && rows.Unicast>=300 && rows.Agreed==rows.Unicast && rows.Aggregated*4==rows.Unicast*3 && rows.Credits==1; });
        if(t.On) {
            // Long rows, a message about another channel, short ones.
            const auto turned=[](size_t n){ WaitFor([n]{ return turns.size()==n; }); };
            {
                std::lock_guard<std::mutex> l(guard);
                turns.clear();
            }
            Setup([]{
                if(air.Sequence%32)AirBurst((int)(32-air.Sequence%32));
                air.Row=32;
                for(int i=0;i<20;++i)AirBurst(32);
            });
            turned(1);
            const unsigned told=preSwitches;
            Setup([]{ Reply(AIC_MM_CHANNEL_PRE_SWITCH_IND,{2,0,0,0}); });
            while(preSwitches==told)Pass(1);
            Setup([]{ air.Row=8;for(int i=0;i<24;++i)AirBurst(8); });
            turned(2);
            std::lock_guard<std::mutex> l(guard);
            for(int i=0;i<2;++i) {
                const auto &c=turns[(size_t)i];
                CHECK(!c.Path && c.Change.number==i+1u && c.Change.is_long==!i && c.Change.before==AIC_ROW_BEFORE);
                CHECK(c.Moved[0]==AIC_NEVER && (i?c.Moved[1]>=0 && c.Moved[1]<AIC_NEVER:c.Moved[1]==AIC_NEVER));
                CHECK(c.Change.frames==(i?16u*8:16u*32) && !c.Change.missing);
                const auto &r=c.Change.row[AIC_ROW_BEFORE-1];
                CHECK(r.frames==(i?32:r.frames) && r.mcs==(t.Ap%2?0:9) && r.rate && !r.in_flight);
            }
        }
        CHECK(Leave(w).Status==WDI_ASSOC_STATUS_DISASSOCIATED_BY_HOST);
        CHECK(!deviceFailed && !w->Session.Malformed);
        Destroy(w);
    }
}
// Our lists name open with WEP, for Protected Setup only: any other connection with it is
// refused before anything is sent.
static void NoWep(AIC_WIFI *w,const std::vector<UINT8> &setup,WDI_CIPHER_ALGO cipher)
{
    static const UINT8 other[]={221,5,0,0x50,0xf2,1,0}; // an element, but not that of the setup
    for(int how=0;how<5;++how) {
        const bool shared=how>2;
        const unsigned before=firmware.OnAir;
        const size_t ends=Count(WDI_INDICATION_CONNECT_COMPLETE);
        auto r=Connect(false,{1});
        auto s=std::static_pointer_cast<STORE>(r->Store);
        auto &c=r->Connect.ConnectParameters;
        s->Auth=shared?WDI_AUTH_ALGO_80211_SHARED_KEY:WDI_AUTH_ALGO_80211_OPEN;
        s->Unicast=cipher;
        // The capability bit of a network with WEP.
        if(how==1)s->Body[10]|=0x10;
        if(how==2)c.AssociationRequestVendorIE.SimpleAssign(const_cast<UINT8 *>(other),sizeof(other));
        if(how==4)c.AssociationRequestVendorIE.SimpleAssign(const_cast<UINT8 *>(setup.data()),(UINT32)setup.size());
        c.Optional.AssociationRequestVendorIE_IsPresent=how==2 || how==4;
        Forget();
        CHECK(Completed(Submit(w,r))==STATUS_NOT_SUPPORTED);
        Pass(1000);
        CHECK(firmware.OnAir==before && !Count(WDI_INDICATION_ASSOCIATION_RESULT) &&
            Count(WDI_INDICATION_CONNECT_COMPLETE)==ends);
    }
}
static void TestWpa2()
{
    fake_secret="PAIRWISE";
    auto w=Create();
    Up(w);
    for(int i=0;i<12;++i) {
        const UCHAR ap=(UCHAR)(1+i%4);
        Setup([&]{ air.Early=i%2; air.NoConfirm=i==5; });
        Join(w,true,ap);
        const auto a=All<ASSOCIATION>(WDI_INDICATION_ASSOCIATION_RESULT).at(0);
        CHECK(!a.Status && a.Psk && a.Request==4+AIC_RSN_SIZE+HE_BYTES && a.Bytes[0]==0x11 && a.Bytes[4]==AIC_ELEMENT_RSN);
        if(i<4)Exchange(w,ap,i==3);
        int keys;
        {
            std::lock_guard<std::mutex> l(air.Lock);
            keys=air.KeysAdded;
        }
        // The same key again is not installed again; a new one is.
        CHECK(Completed(AddKey(w,false,1,key2))==STATUS_SUCCESS);
        CHECK(Completed(AddKey(w,true,0,key1))==STATUS_SUCCESS);
        CHECK(Completed(AddKey(w,false,2,key3))==STATUS_SUCCESS);
        {
            std::lock_guard<std::mutex> l(air.Lock);
            CHECK(air.KeysAdded==keys+1);
        }
        CHECK(Simple(w,WDI_SET_DELETE_CIPHER_KEYS)==STATUS_SUCCESS);
        FAREWELL f;
        if(i%3) {
            {
                std::lock_guard<std::mutex> l(air.Lock);
                Farewell(i%3==1?7:4);
            }
            WaitFor([]{ return indications.back().Id==WDI_INDICATION_DISASSOCIATION; });
            f=All<FAREWELL>(WDI_INDICATION_DISASSOCIATION).at(0);
            CHECK(i%3==1?f.Status==WDI_ASSOC_STATUS_PEER_DEAUTHENTICATED && f.Reason==7:
                f.Status==WDI_ASSOC_STATUS_DISASSOCIATE_UNABLE_TO_MAINTAIN && !f.Reason);
        } else {
            f=Leave(w);
            CHECK(f.Status==WDI_ASSOC_STATUS_DISASSOCIATED_BY_HOST);
        }
        CHECK(f.Bssid[5]==ap);
        CHECK(Completed(AddKey(w,true,0,key1))==STATUS_INVALID_DEVICE_STATE);
    }
    CloseQueues(w->Port->Adapter);
    AicEngineOrder(w,AicOrderQuit);
    KeFlushQueuedDpcs();
    for(auto k:{key1,key2,key3}) {
        CHECK(!memmem(w,sizeof(*w),k,16));
        CHECK(!memmem(w->Port->Station,sizeof(aic_sta),k,16));
    }
    CHECK(!deviceFailed && !w->Session.Malformed);
    Destroy(w);
    fake_secret=nullptr;
}
static void TestAttempts()
{
    auto w=Create();
    Up(w);
    // The second candidate takes us.
    Setup([]{ air.Reject={{1,17},{3,30}}; });
    CHECK(Ended(Submit(w,Connect(true,{1,4})))==NDIS_STATUS_SUCCESS);
    auto a=All<ASSOCIATION>(WDI_INDICATION_ASSOCIATION_RESULT);
    CHECK(a.size()==2 && a[0].Status==WDI_ASSOC_STATUS_ASSOC_FAILED_BY_PEER && a[0].Code==17 && a[0].Bssid[5]==1);
    CHECK(!a[1].Status && a[1].Bssid[5]==4);
    Leave(w);
    Forget();
    // Nobody does.
    CHECK(Ended(Submit(w,Connect(true,{1,3})))==NDIS_STATUS_FAILURE);
    CHECK(All<ASSOCIATION>(WDI_INDICATION_ASSOCIATION_RESULT).size()==2);
    CHECK(All<LINKSTATE>(WDI_INDICATION_LINK_STATE_CHANGE).empty());
    Forget();
    // No answer.
    Setup([]{ air.Hold=true; });
    CHECK(Ended(Submit(w,Connect(false,{2})))==NDIS_STATUS_FAILURE);
    CHECK(All<ASSOCIATION>(WDI_INDICATION_ASSOCIATION_RESULT).at(0).Status==WDI_ASSOC_STATUS_UNREACHABLE);
    // Aborted, by name, by disconnect, by reset: no second candidate.
    for(int how=0;how<3;++how) {
        Forget();
        const UINT32 task=Submit(w,Connect(false,{2,4}));
        CHECK(NT_SUCCESS(Completed(task)));
        auto r=Request(how==0?WDI_ABORT_TASK:how==1?WDI_TASK_DISCONNECT:WDI_TASK_DOT11_RESET);
        r->Abort.CancelParameters={WDI_TASK_CONNECT,task};
        const UINT32 end=Submit(w,r);
        CHECK(Ended(task)==ABORTED);
        if(how)CHECK(Ended(end)==NDIS_STATUS_SUCCESS);
        CHECK(All<ASSOCIATION>(WDI_INDICATION_ASSOCIATION_RESULT).size()==1);
    }
    Setup([]{ air.Hold=false; });
    // Refused at once: other methods, other networks, no network.
    auto r=Connect(true,{2});
    std::static_pointer_cast<STORE>(r->Store)->Akm=rsna_akm_1x;
    r->Connect.ConnectParameters.Optional.RsnaAkmSuites_IsPresent=true;
    CHECK(Completed(Submit(w,r))==STATUS_NOT_SUPPORTED);
    r=Connect(true,{2});
    auto store=std::static_pointer_cast<STORE>(r->Store);
    store->Body=Beacon(false);
    r->Connect.PreferredBSSEntryList.pElements[0].ProbeResponseFrame.SimpleAssign(store->Body.data(),(UINT32)store->Body.size());
    CHECK(Completed(Submit(w,r))==STATUS_NOT_SUPPORTED);
    CHECK(Completed(Submit(w,Connect(true,{})))==STATUS_NOT_SUPPORTED);
    // A scan gives way.
    firmware.HoldScan=true;
    const UINT32 scan=Submit(w,Request(WDI_TASK_SCAN));
    CHECK(Ended(Submit(w,Connect(false,{2})))==NDIS_STATUS_SUCCESS && Ended(scan)==ABORTED);
    firmware.HoldScan=false;
    CHECK(!deviceFailed);
    Destroy(w);
}
// The bus is gone when the second candidate's turn comes.
static void TestVanish()
{
    auto w=Create();
    Up(w);
    Setup([]{ air.Reject={{1,17}}; air.Vanish=true; });
    CHECK(Ended(Submit(w,Connect(true,{1,2})))==NDIS_STATUS_FAILURE);
    CHECK(All<ASSOCIATION>(WDI_INDICATION_ASSOCIATION_RESULT).size()>=1);
    WaitFor([]{ return deviceFailed!=0; });
    CHECK(deviceFailed==1);
    Destroy(w);
}
// Everything that ends a link from the outside.
static void TestLinkEnds()
{
    for(int how=0;how<6;++how) {
        auto w=Create();
        Up(w);
        Join(w,true,2);
        auto a=w->Port->Adapter;
        for(int i=0;i<40;++i)Transmit(a,Outgoing(std::vector<UCHAR>(500),0x0800,2));
        CHECK(Simple(w,WDI_SET_DEFAULT_KEY_ID)==STATUS_SUCCESS);
        if(how<2) {
            auto r=Request(how==0?WDI_TASK_DOT11_RESET:WDI_TASK_SET_RADIO_STATE);
            r->Radio=0;
            CHECK(Ended(Submit(w,r))==NDIS_STATUS_SUCCESS);
        }
        if(how==2)CHECK(AicEngineOrder(w,AicOrderStop)==STATUS_SUCCESS);
        if(how==3)fake_break(firmware.DataIn,STATUS_DEVICE_NOT_CONNECTED);
        if(how==4)for(auto p:Pipes())fake_break(p,STATUS_DEVICE_NOT_CONNECTED);
        if(how==5)firmware.Mute=AIC_MM_GET_STA_INFO_REQ; // silent firmware
        WaitFor([]{
            for(auto &i:indications)
                if(i.Id==WDI_INDICATION_DISASSOCIATION)return true;
            return false;
        });
        const auto f=All<FAREWELL>(WDI_INDICATION_DISASSOCIATION);
        CHECK(f.size()==1 && f[0].Status==(how<2?WDI_ASSOC_STATUS_DISASSOCIATED_BY_HOST:
            WDI_ASSOC_STATUS_DISASSOCIATE_BY_DEVICE_RESET));
        if(how>2)WaitFor([]{ return deviceFailed==1; });
        if(how==1)CHECK(Completed(Submit(w,Connect(false,{2})))==STATUS_INVALID_DEVICE_STATE);
        if(how==2) {
            // D0 again.
            firmware.Unterminated=0;
            {
                std::lock_guard<std::mutex> l(air.Lock);
                air.Linked=false;
            }
            Up(w);
            Join(w,true,4);
            Exchange(w,4,false);
        }
        Destroy(w);
    }
}
/* ---- roaming ---- */

static std::shared_ptr<FAKE_REQUEST> Roam(bool psk,std::vector<UINT8> aps)
{
    auto r=Connect(psk,aps);
    r->Id=WDI_TASK_ROAM;
    return r;
}
// What the system has heard of the link since the last Forget(), and the end of the task.
static std::vector<USHORT> Told(UINT32 task)
{
    std::lock_guard<std::mutex> l(guard);
    std::vector<USHORT> ids;
    for(auto &i:indications)
        if(i.Transaction==task || (!i.Transaction && (i.Id==WDI_INDICATION_DISASSOCIATION ||
            i.Id==WDI_INDICATION_ASSOCIATION_RESULT || i.Id==WDI_INDICATION_LINK_STATE_CHANGE)))ids.push_back(i.Id);
    return ids;
}
static const USHORT gone=WDI_INDICATION_DISASSOCIATION,result=WDI_INDICATION_ASSOCIATION_RESULT,
    linkState=WDI_INDICATION_LINK_STATE_CHANGE,roamed=WDI_INDICATION_ROAM_COMPLETE;
static void InOrder(UINT32 task,std::vector<USHORT> expected)
{
    auto told=Told(task);
    // The regular looks at the old and the new link come at any time.
    for(size_t i=0;i<told.size();)
        if(told[i]==linkState && (!i || told[i-1]!=result))told.erase(told.begin()+(long)i);
        else ++i;
    CHECK(told==expected);
}
static void TestRoam()
{
    auto w=Create();
    Up(w);
    // Without a link it is a connection like any other.
    Forget();
    UINT32 task=Submit(w,Roam(true,{1}));
    CHECK(Ended(task)==NDIS_STATUS_SUCCESS);
    InOrder(task,{result,linkState,roamed});
    Reopen(w->Port->Adapter);
    Handshake(w,1);
    // There and back with traffic; the old one may be further down in the list.
    for(int i=0;i<4;++i) {
        const UINT8 from=i%2?2:1,to=i%2?1:2;
        CloseQueues(w->Port->Adapter);
        OpenQueues(w->Port->Adapter);
        Exchange(w,from,false);
        // Frames that are still on their way when the link ends.
        Setup([]{ air.Echo=false; air.Race=true; });
        for(int k=0;k<40;++k)Transmit(w->Port->Adapter,Outgoing(std::vector<UCHAR>(700),0x0800,from));
        Forget();
        task=Submit(w,Roam(true,{to,from}));
        CHECK(Ended(task)==NDIS_STATUS_SUCCESS);
        InOrder(task,{gone,result,linkState,roamed});
        const auto f=All<FAREWELL>(gone).at(0);
        CHECK(f.Status==WDI_ASSOC_STATUS_DISASSOCIATED_BY_HOST && f.Bssid[5]==from);
        const auto a=All<ASSOCIATION>(result).at(0);
        CHECK(!a.Status && a.Bssid[5]==to);
        CHECK(All<LINKSTATE>(linkState).at(0).Channel==(to%2?6u:36u));
        // Nothing passes before the new keys are there.
        CHECK(!PortOpen(w));
        Handshake(w,to);
        WaitFor([&]{ return !Connecting(w); });
    }
    // The system prefers what we have: nothing happens to the link.
    Forget();
    task=Submit(w,Roam(true,{1,2}));
    CHECK(Ended(task)==NDIS_STATUS_SUCCESS);
    CHECK(!Count(gone) && !Count(result));
    CloseQueues(w->Port->Adapter);
    OpenQueues(w->Port->Adapter);
    Exchange(w,1,false);
    // Refused at once: the link and its keys are untouched, another key can follow.
    CHECK(Completed(Submit(w,Roam(true,{})))==STATUS_NOT_SUPPORTED);
    CHECK(Completed(Submit(w,Connect(true,{2})))==STATUS_DEVICE_BUSY);
    CHECK(Completed(AddKey(w,false,2,key3))==STATUS_SUCCESS);
    CHECK(!Count(gone));
    // The better one refuses: the old one takes us back.
    Setup([]{ air.Reject={{2,17}}; });
    Forget();
    task=Submit(w,Roam(true,{2,1}));
    CHECK(Ended(task)==NDIS_STATUS_SUCCESS);
    InOrder(task,{gone,result,result,linkState,roamed});
    CHECK(All<ASSOCIATION>(result).at(0).Code==17 && All<ASSOCIATION>(result).at(1).Bssid[5]==1);
    Handshake(w,1);
    WaitFor([&]{ return !Connecting(w); });
    // Nobody does.
    Setup([]{ air.Reject={{1,17},{2,17}}; });
    Forget();
    task=Submit(w,Roam(true,{2,1}));
    CHECK(Ended(task)==NDIS_STATUS_FAILURE);
    InOrder(task,{gone,result,result,roamed});
    Setup([]{ air.Reject.clear(); });
    CHECK(Statistics(w).Peers==1);
    // The access point says farewell at the same moment.
    for(int i=0;i<4;++i) {
        Join(w,false,1);
        Forget();
        Setup([]{ Farewell(8); });
        if(i%2)Pass(20);
        task=Submit(w,Roam(false,{2}));
        CHECK(Ended(task)==NDIS_STATUS_SUCCESS);
        InOrder(task,{gone,result,linkState,roamed});
        WaitFor([&]{ return !Connecting(w); });
        Forget();
        Leave(w);
    }
    // A scan gives way to it.
    Join(w,false,1);
    Forget();
    firmware.HoldScan=true;
    const UINT32 scan=Submit(w,Request(WDI_TASK_SCAN));
    CHECK(Ended(Submit(w,Roam(false,{2})))==NDIS_STATUS_SUCCESS && Ended(scan)==ABORTED);
    firmware.HoldScan=false;
    Forget();
    Leave(w);
    CHECK(!deviceFailed && !w->Session.Malformed);
    Destroy(w);
}
// Something else happens before the old link has ended.
static void TestRoamCut()
{
    for(int how=0;how<7;++how) {
        auto w=Create();
        Up(w);
        Join(w,false,1);
        Setup([]{ air.Linger=true; });
        Forget();
        const UINT32 task=Submit(w,Roam(false,{2}));
        CHECK(NT_SUCCESS(Completed(task)));
        // One at a time.
        CHECK(Completed(Submit(w,Roam(false,{2})))==STATUS_DEVICE_BUSY);
        CHECK(Completed(Submit(w,Connect(false,{2})))==STATUS_DEVICE_BUSY);
        CHECK(!Count(gone) && !Count(result));
        UINT32 other=0;
        if(how==0) {
            auto r=Request(WDI_ABORT_TASK);
            r->Abort.CancelParameters={WDI_TASK_ROAM,task};
            CHECK(Completed(Submit(w,r))==STATUS_SUCCESS);
        } else if(how<4) {
            auto r=Request(how==1?WDI_TASK_DISCONNECT:how==2?WDI_TASK_DOT11_RESET:WDI_TASK_SET_RADIO_STATE);
            r->Radio=0;
            other=Submit(w,r);
            CHECK(NT_SUCCESS(Completed(other)));
        }
        if(how==4)for(auto p:Pipes())fake_break(p,STATUS_DEVICE_NOT_CONNECTED);
        if(how==5)CHECK(AicEngineOrder(w,AicOrderStop)==STATUS_SUCCESS);
        // 6: the farewell gets lost. The station does not wait for it forever, and goes on.
        if(how==6)Setup([]{ air.Linked=false; });
        if(how<4)Setup([]{ air.Linger=false; Farewell(3); });
        const NDIS_STATUS end=Ended(task);
        CHECK(how<4?end==ABORTED:how==6?end==NDIS_STATUS_SUCCESS:end!=NDIS_STATUS_SUCCESS);
        if(other)CHECK(Ended(other)==NDIS_STATUS_SUCCESS);
        CHECK(Count(gone)==1 && Count(result)==(how==6?1u:0u));
        Setup([]{ air.Linger=false; });
        if(how<3) {
            CHECK(!w->Port->Link.Up);
            Join(w,false,2);
            Forget();
            Leave(w);
        }
        if(how==4)WaitFor([]{ return deviceFailed==1; });
        Destroy(w);
    }
}
// The system is asked for something better, but not again and again.
static void TestWeak()
{
    const auto wanted=[]{
        for(auto &i:indications)if(i.Id==WDI_INDICATION_ROAMING_NEEDED)return true;
        return false;
    };
    auto w=Create();
    Up(w);
    Setup([]{ air.Rssi=-73; });
    Join(w,false,1);
    Pass(20000);
    CHECK(!Count(WDI_INDICATION_ROAMING_NEEDED));
    Setup([]{ air.Rssi=-80; });
    ULONGLONG since=AicMilliseconds();
    WaitFor(wanted);
    CHECK(AicMilliseconds()-since>=8000);
    CHECK(All<int>(WDI_INDICATION_ROAMING_NEEDED).at(0)==WDI_ASSOC_STATUS_ROAMING_LOW_LINK_QUALITY);
    Forget();
    since=AicMilliseconds();
    WaitFor(wanted);
    CHECK(AicMilliseconds()-since>=50000);
    // Between the two limits nothing starts afresh; above them it does.
    Setup([]{ air.Rssi=-60; });
    Pass(10000);
    Forget();
    Setup([]{ air.Rssi=-80; });
    since=AicMilliseconds();
    WaitFor(wanted);
    CHECK(AicMilliseconds()-since>=8000);
    Destroy(w);
    // The test: the access point in use looks weak after a while, and only this one.
    w=Create();
    w->RoamTest=10;
    Up(w);
    Join(w,false,1);
    firmware.Extra=0x101;
    Forget();
    WaitFor(wanted);
    CHECK(All<LINKSTATE>(linkState).back().Rssi==-90);
    CHECK(Ended(Submit(w,Request(WDI_TASK_SCAN)))==NDIS_STATUS_SUCCESS);
    auto found=Reported();
    CHECK(found.at(0x101).Rssi==-90 && found.at(1).Rssi==-60);
    Forget();
    CHECK(Ended(Submit(w,Roam(false,{2,1})))==NDIS_STATUS_SUCCESS);
    WaitFor([&]{ return PortOpen(w); }); // before that a scan is refused
    CHECK(Ended(Submit(w,Request(WDI_TASK_SCAN)))==NDIS_STATUS_SUCCESS);
    CHECK(Reported().at(0x101).Rssi==-60);
    Destroy(w);
}
// Connections, traffic and their ends from several threads.
static void *RaceLink(void *p)
{
    auto a=(RACER *)p;
    static std::atomic<unsigned> count;
    for(int i=0;!a->Stop && i<60;++i) {
        const unsigned what=count++%7;
        std::shared_ptr<FAKE_REQUEST> r;
        if(what<3)r=Connect(what==1,{2,4});
        else if(what==5)r=Request(WDI_TASK_SCAN);
        else if(what==6)r=Request(WDI_GET_STATISTICS);
        else r=Request(what==3?WDI_TASK_DISCONNECT:WDI_TASK_DOT11_RESET);
        const UINT32 t=Submit(a->Wifi,r);
        Completed(t);
        Transmit(a->Wifi->Port->Adapter,Outgoing(std::vector<UCHAR>(300),0x0800,2));
        for(ULONG k=0;k<5;++k)Transmit(a->Wifi->Port->Adapter,Outgoing(Segment(true,1,count*8+k,TcpAck),0x0800,2));
        if(what%2) {
            std::lock_guard<std::mutex> l(air.Lock);
            if(air.Linked && what==5)Farewell(8);
            else Air((const UCHAR *)"race",4,0x0800,false);
        }
        ++a->Requests;
    }
    return nullptr;
}
static void TestLinkRace()
{
    for(int round=0;round<20;++round) {
        RACER racer;
        pthread_t threads[3];
        auto w=racer.Wifi=Create();
        Up(w);
        OpenQueues(w->Port->Adapter);
        Setup([&]{ air.Early=round%2; air.Race=true; });
        for(auto &t:threads)pthread_create(&t,nullptr,RaceLink,&racer);
        WaitFor([&]{ return racer.Requests>=round*6; });
        if(round%4==1)fake_break(firmware.MessageIn,STATUS_DEVICE_NOT_CONNECTED);
        if(round%4==3)fake_break(firmware.DataOut,STATUS_DEVICE_NOT_CONNECTED);
        AicEngineOrder(w,AicOrderStop);
        AicEngineOrder(w,AicOrderQuit);
        racer.Stop=true;
        for(auto &t:threads)pthread_join(t,nullptr);
        Destroy(w);
    }
}

/* ---- a deaf receiver ---- */

static std::atomic<bool> holdStop,stopHeld;
static void ReceivesStopped()
{
    stopHeld=true;
    while(holdStop)std::this_thread::yield();
    if(firmware.Deaf==CuredByReceives) {
        firmware.Deaf=0;
        fake_stall(firmware.DataIn,0);
    }
}
static int Stages(const char *stage)
{
    std::lock_guard<std::mutex> l(guard);
    int n=0;
    for(auto &r:recoveries)n+=r.Stage==stage;
    return n;
}
static void WaitStage(const char *stage,int count=1)
{
    WaitFor([&]{
        int n=0;
        for(auto &r:recoveries)n+=r.Stage==stage;
        return n>=count;
    });
}
static std::vector<std::string> History()
{
    std::lock_guard<std::mutex> l(guard);
    std::vector<std::string> all;
    for(auto &r:recoveries)all.push_back(r.Stage);
    return all;
}
using STAGES=std::vector<std::string>;
// Long enough ago for the last data to be suspicious.
static void Stall(int cure,bool backlog)
{
    firmware.Busy=40;
    firmware.Deaf=cure;
    fake_jam(firmware.DataIn,1000,ReceivesStopped);
    if(backlog) {
        std::lock_guard<std::mutex> l(air.Lock);
        Air((const UCHAR *)"kept",4,0x0800,false);
    }
    Pass(9000);
}
enum class Sign { LinkLost, NoAnswer, EmptyScan };
static void Show(AIC_WIFI *w,Sign sign)
{
    if(sign==Sign::LinkLost) {
        std::lock_guard<std::mutex> l(air.Lock);
        Farewell(1);
    } else if(sign==Sign::NoAnswer) {
        CHECK(Ended(Submit(w,Connect(false,{2})))==NDIS_STATUS_FAILURE);
    } else {
        CHECK(Ended(Submit(w,Request(WDI_TASK_SCAN)))==NDIS_STATUS_SUCCESS);
    }
}
static const char *const signs[]={"link lost","no answer","empty scan"};
static void TestDeafCured()
{
    for(int cure:{CuredByReceives,CuredByReset}) {
        for(auto sign:{Sign::LinkLost,Sign::NoAnswer,Sign::EmptyScan}) {
            auto w=Create();
            Up(w);
            Join(w,false,2);
            if(sign==Sign::NoAnswer)Leave(w);
            const bool linked=sign==Sign::EmptyScan;
            Stall(cure,true);
            Show(w,sign);
            if(cure==CuredByReceives) {
                WaitStage("cured by the receives");
                const auto h=History();
                CHECK(h==(linked?STAGES{"suspected","receives sent again","data moves again","cured by the receives"}:
                    STAGES{"suspected","receives sent again","data moves again","listening","cured by the receives"}));
                CHECK(firmware.Resets==1);
            } else {
                WaitStage("cured by the restart");
                CHECK((History()==STAGES{"suspected","receives sent again","listening","station restarts",
                    "station restarted","listening","cured by the restart"}));
                CHECK(firmware.Resets==3); // start, stop, start
            }
            {
                std::lock_guard<std::mutex> l(guard);
                CHECK(recoveries[0].Cause==signs[(int)sign]);
                const auto &r=recoveries[1].Restart;
                CHECK(r.Cancelled==20 && r.Bytes==1000 && !r.Unreported && !r.Completed);
            }
            if(linked && cure==CuredByReceives) {
                // The link has survived.
                CHECK(All<FAREWELL>(WDI_INDICATION_DISASSOCIATION).empty());
                Exchange(w,2,false);
            } else {
                Join(w,true,4);
                Exchange(w,4,false);
            }
            CHECK(!deviceFailed);
            Destroy(w);
        }
    }
}
static void TestIncurable()
{
    auto w=Create();
    Up(w);
    Join(w,true,2);
    Stall(Incurable,false);
    Show(w,Sign::LinkLost);
    WaitFor([]{ return deviceFailed!=0; });
    Pass(20000);
    CHECK((History()==STAGES{"suspected","receives sent again","listening","station restarts","station restarted",
        "listening","device failed"}));
    CHECK(deviceFailed==1 && firmware.Resets==3);
    CHECK(Simple(w,WDI_TASK_SCAN)==STATUS_DEVICE_NOT_READY);
    CHECK(AicEngineOrder(w,AicOrderStop)==STATUS_SUCCESS);
    CHECK(AicEngineOrder(w,AicOrderStart)==STATUS_DEVICE_HARDWARE_ERROR);
    Destroy(w);

    // A card is left alone: it must not be loaded again without a power cycle.
    w=Create(AIC_MODE_HT|AIC_MODE_VHT,0,{0xc8a1,0x0082,3,FALSE,FALSE,TRUE});
    Up(w);
    firmware.Busy=40;
    firmware.Deaf=Incurable;
    Pass(9000);
    Show(w,Sign::EmptyScan);
    Pass(20000);
    CHECK(History().empty() && !deviceFailed && w->Sdio->Loads==1 && firmware.Resets==1);
    Destroy(w);

    // The restart itself fails.
    w=Create();
    Up(w);
    Join(w,true,2);
    Stall(Incurable,false);
    firmware.Mute=AIC_MM_START_REQ;
    Show(w,Sign::LinkLost);
    WaitFor([]{ return deviceFailed!=0; });
    CHECK(History().back()=="restart failed" && deviceFailed==1);
    Destroy(w);

    // The fourth fault within an hour is one too many.
    w=Create();
    Up(w);
    for(int i=1;i<=3;++i) {
        Join(w,true,2);
        Stall(CuredByReset,false);
        Show(w,Sign::LinkLost);
        WaitStage("cured by the restart",i);
    }
    CHECK(!deviceFailed);
    Join(w,true,2);
    Stall(CuredByReset,false);
    Show(w,Sign::LinkLost);
    WaitFor([]{ return deviceFailed!=0; });
    CHECK(Stages("receives sent again")==3 && Stages("station restarts")==3 && Stages("too many faults")==1);
    CHECK(deviceFailed==1);
    Destroy(w);
}
/* ---- the firmware is gone ---- */

static const ULONGLONG hour=36000000000ull;
static int Cycles()
{
    std::lock_guard<std::mutex> l(guard);
    return kept.Cycles;
}
// Connected; the reply to one of the regular questions gets lost.
static AIC_WIFI *Silent(std::vector<ULONGLONG> before,NTSTATUS save=STATUS_SUCCESS,NTSTATUS cycle=STATUS_SUCCESS,
    PCSTR removal=nullptr,PCSTR order=nullptr)
{
    auto w=Create();
    w->Cycle.Enabled=TRUE;
    {
        std::lock_guard<std::mutex> l(guard);
        kept.Now=100*hour;
        kept.Cycle=cycle;
        kept.Removal=removal;
        kept.Order=order;
        kept.Drops=2;
        kept.Device=w;
        std::copy(before.begin(),before.end(),kept.At);
    }
    Up(w);
    Join(w,true,2);
    CHECK(History().empty());
    {
        std::lock_guard<std::mutex> l(guard);
        kept.Mute=true;
    }
    firmware.Networks=1; // only its end is needed
    CHECK(Ended(Submit(w,Request(WDI_TASK_SCAN)))==NDIS_STATUS_SUCCESS);
    WaitStage("a reply dropped on purpose");
    {
        std::lock_guard<std::mutex> l(guard);
        CHECK(kept.Drops==1);
        kept.Save=save;
    }
    WaitStage("firmware lost");
    WaitFor([]{
        for(auto &i:indications)if(i.Id==WDI_INDICATION_DISASSOCIATION)return true;
        return false;
    });
    return w;
}
static void TestCycle()
{
    const STAGES lost{"a reply dropped on purpose","firmware lost"};
    const auto then=[&](STAGES more) {
        STAGES all=lost;
        all.insert(all.end(),more.begin(),more.end());
        return all;
    };
    // The device goes away and comes back; for this driver it is the end.
    auto w=Silent({},STATUS_SUCCESS,STATUS_SUCCESS,"port cycle done");
    WaitStage("port cycle done");
    CHECK(History()==then({"port cycle","port cycle done"}) && Cycles()==1 && !deviceFailed);
    {
        std::lock_guard<std::mutex> l(guard);
        CHECK(recoveries.back().Cause=="no reply" && kept.At[0]==100*hour);
    }
    CHECK(Completed(Submit(w,Connect(false,{2})))==STATUS_DEVICE_NOT_READY);
    Pass(20000);
    CHECK(!deviceFailed && Cycles()==1);
    AicEngineOrder(w,AicOrderQuit);
    AicCycleAtRelease(w);
    CHECK(Cycles()==1);
    Destroy(w);

    // It stays although the cycle is said to have worked.
    w=Silent({100*hour-1,99*hour-1,100*hour-5});
    WaitFor([]{ return deviceFailed!=0; });
    CHECK(History()==then({"port cycle","port cycle done","device failed"}) && Cycles()==1 && deviceFailed==1);
    {
        // The one of more than an hour ago has made room.
        std::lock_guard<std::mutex> l(guard);
        CHECK(kept.At[0]==100*hour-1 && kept.At[1]==100*hour && kept.At[2]==100*hour-5);
    }
    Destroy(w);

    // Often enough.
    w=Silent({100*hour-1,99*hour+1,100*hour-5});
    WaitFor([]{ return deviceFailed!=0; });
    CHECK(History()==then({"too many port cycles","device failed"}) && !Cycles() && deviceFailed==1);
    Destroy(w);

    // Times that cannot be right, as after a restart of the system, do not block it.
    w=Silent({100*hour+1,300*hour,~0ull});
    WaitStage("port cycle done");
    CHECK(Cycles()==1 && kept.At[0]==100*hour);
    Destroy(w);

    // It cannot be written down, or does not work.
    w=Silent({},STATUS_UNSUCCESSFUL);
    WaitFor([]{ return deviceFailed!=0; });
    CHECK(History()==then({"port cycle not noted","device failed"}) && !Cycles());
    Destroy(w);
    w=Silent({},STATUS_SUCCESS,STATUS_UNSUCCESSFUL);
    WaitFor([]{ return deviceFailed!=0; });
    CHECK(History()==then({"port cycle","port cycle done","device failed"}) && Cycles()==1 && deviceFailed==1);
    Destroy(w);

    // The driver is stopped in between: the next start fails, and Release does it.
    w=Silent({},STATUS_SUCCESS,STATUS_SUCCESS,nullptr,"firmware lost");
    CHECK(AicEngineOrder(w,AicOrderStop)==STATUS_SUCCESS);
    Pass(3000);
    CHECK(Cycles()==0);
    CHECK(AicEngineOrder(w,AicOrderStart)==STATUS_DEVICE_HARDWARE_ERROR);
    AicEngineOrder(w,AicOrderQuit);
    AicCycleAtRelease(w);
    CHECK(Cycles()==1 && !deviceFailed);
    AicCycleAtRelease(w);
    CHECK(Cycles()==1);
    Destroy(w);

    // Unplugged: the bus fails, and the system says why a little later. That may be before the
    // driver tries the cycle, during it (it fails, or it still works) or after it has failed.
    // In no case a second cycle or a failed device.
    const struct { PCSTR At; NTSTATUS Cycle; int Cycles; STAGES All; } unplugged[]={
        {"firmware lost",STATUS_SUCCESS,0,{"firmware lost","device gone"}},
        {"port cycle",STATUS_DEVICE_NOT_CONNECTED,1,{"firmware lost","port cycle","port cycle done"}},
        {"",STATUS_DEVICE_NOT_CONNECTED,1,{"firmware lost","port cycle","port cycle done"}},
        {"",STATUS_SUCCESS,1,{"firmware lost","port cycle","port cycle done"}},
        {"port cycle done",STATUS_DEVICE_NOT_CONNECTED,1,{"firmware lost","port cycle","port cycle done"}},
        // Later than the driver waits: it has reported the failure, and leaves it at that.
        {"device failed",STATUS_DEVICE_NOT_CONNECTED,1,{"firmware lost","port cycle","port cycle done","device failed"}}};
    for(const auto &u:unplugged) {
        w=Create();
        w->Cycle.Enabled=TRUE;
        {
            std::lock_guard<std::mutex> l(guard);
            kept.Now=100*hour;
            kept.Device=w;
            kept.Removal=u.At;
            kept.Cycle=u.Cycle;
        }
        Up(w);
        for(auto p:Pipes())fake_break(p,STATUS_DEVICE_NOT_CONNECTED);
        WaitStage(u.All.back().c_str());
        Pass(20000);
        CHECK(History()==u.All);
        CHECK(Cycles()==u.Cycles);
        CHECK(deviceFailed==(u.All.back()=="device failed"));
        // The system lets the driver go, as in Release().
        CHECK(AicEngineOrder(w,AicOrderStop)==STATUS_SUCCESS);
        AicEngineOrder(w,AicOrderQuit);
        AicCycleAtRelease(w);
        CHECK(Cycles()==u.Cycles);
        Destroy(w);
    }

    // The start itself: with the setting, and without.
    for(const bool on:{true,false}) {
        w=Create();
        w->Cycle.Enabled=on;
        w->Cycle.Drops=1;
        CHECK(AicEngineOrder(w,AicOrderStart)==STATUS_DEVICE_HARDWARE_ERROR);
        AicEngineOrder(w,AicOrderQuit);
        AicCycleAtRelease(w);
        CHECK(Cycles()==on && !deviceFailed && !kept.Drops);
        Destroy(w);
    }
    // The setting is off.
    w=Create();
    Up(w);
    fake_break(firmware.DataIn,STATUS_DEVICE_NOT_CONNECTED);
    WaitFor([]{ return deviceFailed!=0; });
    CHECK(History().empty() && !Cycles());
    Destroy(w);
}
// No answer to one of the steps of a connect. The request ends, and so does the wait for it:
// by itself after the limit for one command, or when the system stops the driver meanwhile.
static void TestUnanswered()
{
    enum { Link, Pairwise, Group };
    for(const bool stopped:{false,true})
        for(const int step:{Link,Pairwise,Group}) {
            auto w=Create();
            w->Cycle.Enabled=TRUE;
            {
                std::lock_guard<std::mutex> l(guard);
                kept.Now=100*hour;
            }
            Up(w);
            Forget();
            UINT32 key=0;
            if(step==Link)firmware.Mute=AIC_SM_CONNECT_REQ;
            const UINT32 connect=Submit(w,Connect(true,{2}));
            if(step!=Link) {
                CHECK(Ended(connect)==NDIS_STATUS_SUCCESS);
                Reopen(w->Port->Adapter);
                Messages(w,2);
                if(step==Group)CHECK(Completed(AddKey(w,true,0,key1))==STATUS_SUCCESS);
                firmware.Mute=AIC_MM_KEY_ADD_REQ;
                key=AddKey(w,step==Pairwise,step==Pairwise?0:1,step==Pairwise?key1:key2);
            }
            WaitFor([]{ return firmware.Unanswered!=0; });
            if(stopped)CHECK(AicEngineOrder(w,AicOrderStop)==STATUS_SUCCESS);
            if(step==Link) {
                CHECK(Ended(connect)!=NDIS_STATUS_SUCCESS);
            } else {
                CHECK(!NT_SUCCESS(Completed(key)));
                WaitFor([]{
                    for(auto &i:indications)if(i.Id==WDI_INDICATION_DISASSOCIATION)return true;
                    return false;
                });
                CHECK(All<FAREWELL>(WDI_INDICATION_DISASSOCIATION).size()==1);
            }
            WaitFor([&]{ return !Connecting(w); });
            if(!stopped) {
                WaitStage("port cycle done");
                CHECK((History()==STAGES{"firmware lost","port cycle","port cycle done"}));
                std::lock_guard<std::mutex> l(guard);
                CHECK(recoveries.back().Cause=="no reply");
            }
            CHECK(AicEngineOrder(w,AicOrderStop)==STATUS_SUCCESS);
            AicEngineOrder(w,AicOrderQuit);
            AicCycleAtRelease(w);
            CHECK(Cycles()==!stopped);
            CHECK(!deviceFailed);
            Destroy(w);
        }
}
// As the driver does it when the device goes and comes back: only the memory of the device
// stays, and the firmware is new.
static void Renew(AIC_WIFI *w)
{
    AicEngineOrder(w,AicOrderQuit);
    AicSessionClose(&w->Session);
    AicCycleAtRelease(w);
    for(auto p:Pipes())CHECK(!fake_pending(p));
    ExFreePool(w->Port->Station);
    w->Port->Station=nullptr;
    AicDirectFree(w);
    CHECK(!w->Direct.Machine && !w->Port[1].Station && !w->Owner.Machine);
    firmware.Mute=-1;
    firmware.MuteAt=0;
    {
        std::lock_guard<std::mutex> l(p2p.Lock);
        p2p.Vifs=0;
    }
    CHECK(NT_SUCCESS(AicOpenSession(w)));
    CHECK(NT_SUCCESS(AicDirectCreate(w)));
    CHECK(NT_SUCCESS(AicEngineCreate(w)));
}
// Every step of a start can be the last one, also with Wi-Fi Direct, whose parts are set up
// only when the station is there. Then the next start works.
static void TestStartFails()
{
    enum { Alone, Stopped, Quit };
    const struct { UCHAR Roles; bool Ran; int How; } cases[]={
        {0,false,Alone},{1,false,Alone},{1,false,Stopped},{1,false,Quit},{1,true,Alone},{2,false,Alone}};
    for(const auto &c:cases) {
        int last=1;
        for(int step=1;step<=last;++step) {
            auto w=Create(AIC_MODE_HT|AIC_MODE_VHT,0,{0xa69c,0x8d81,0,FALSE,FALSE},c.Roles!=0);
            w->Direct.Roles=c.Roles;
            w->Cycle.Enabled=TRUE;
            {
                std::lock_guard<std::mutex> l(guard);
                kept.Now=100*hour;
            }
            const auto before=[&]{
                if(c.Ran) {
                    Up(w);
                    CHECK(AicEngineOrder(w,AicOrderStop)==STATUS_SUCCESS);
                }
                firmware.Commands=0;
            };
            before();
            if(step==1) {
                // How many there are; fewer when the station knows the chip already.
                Up(w);
                last=firmware.Commands;
                CHECK(last>5);
                Renew(w);
                before();
            }
            firmware.MuteAt=step;
            if(c.How==Alone) {
                CHECK(AicEngineOrder(w,AicOrderStart)==STATUS_DEVICE_HARDWARE_ERROR);
            } else {
                // Nobody waits for this one, so another order can come.
                InterlockedExchange(&w->Order,AicOrderStart);
                KeSetEvent(&w->Wake,IO_NO_INCREMENT,FALSE);
                WaitFor([]{ return firmware.Unanswered!=0; });
                if(c.How==Stopped)CHECK(AicEngineOrder(w,AicOrderStop)==STATUS_SUCCESS);
            }
            CHECK(firmware.Unanswered==1);
            Renew(w);
            CHECK(Cycles()==(c.How==Alone));
            CHECK(!deviceFailed);
            Up(w);
            CHECK(AicDirectUsable(w)==(c.Roles!=0));
            Destroy(w);
        }
    }
    // What the board does for a test: the driver ignores the first reply.
    auto w=Create(AIC_MODE_HT|AIC_MODE_VHT,0,{0xa69c,0x8d81,0,FALSE,FALSE},true);
    w->Direct.Roles=1;
    w->Cycle.Enabled=TRUE;
    w->Cycle.Drops=1;
    CHECK(AicEngineOrder(w,AicOrderStart)==STATUS_DEVICE_HARDWARE_ERROR);
    Renew(w);
    CHECK(Cycles()==1);
    Up(w);
    Destroy(w);

    // Wi-Fi Direct could not even be set up, and later the firmware is lost.
    w=Create(AIC_MODE_HT|AIC_MODE_VHT,0,{0xa69c,0x8d81,0,FALSE,FALSE},true);
    w->ChannelCount=0;
    Up(w);
    CHECK(!AicDirectUsable(w));
    fake_break(firmware.DataIn,STATUS_DEVICE_NOT_CONNECTED);
    WaitFor([]{ return deviceFailed!=0; });
    Destroy(w);
}
// What looks like it and is none.
static void TestNotDeaf()
{
    auto w=Create();
    Up(w);
    Join(w,true,2);
    firmware.Busy=40;
    Pass(20000);
    CHECK(Ended(Submit(w,Request(WDI_TASK_SCAN)))==NDIS_STATUS_SUCCESS);
    // Nobody there, and nobody sending.
    firmware.Networks=0;
    firmware.Busy=2;
    CHECK(Ended(Submit(w,Request(WDI_TASK_SCAN)))==NDIS_STATUS_SUCCESS);
    // A scan for one network finds nothing on a busy channel.
    firmware.Networks=40;
    firmware.Extra=0;
    firmware.Busy=40;
    auto r=Request(WDI_TASK_SCAN);
    r->Scan.BSSID.Address[0]=2;
    r->Scan.BSSID.Address[5]=99;
    CHECK(Ended(Submit(w,r))==NDIS_STATUS_SUCCESS);
    Pass(1000);
    CHECK(History().empty());
    Leave(w);
    Pass(9000);
    CHECK(Ended(Submit(w,Request(WDI_TASK_SCAN)))==NDIS_STATUS_SUCCESS);
    CHECK(History().empty());
    // The access point is switched off after a quiet time; others are there.
    Join(w,true,2);
    Pass(9000);
    Show(w,Sign::LinkLost);
    WaitStage("not deaf");
    CHECK((History()==STAGES{"suspected","receives sent again","listening","not deaf"}));
    // It does not start again at once.
    Setup([]{ air.Reject={{2,1}}; });
    CHECK(Ended(Submit(w,Connect(false,{2})))==NDIS_STATUS_FAILURE);
    Pass(1000);
    CHECK(History().size()==4 && firmware.Resets==1 && !deviceFailed);
    Destroy(w);

    // The only one far and wide.
    w=Create();
    Up(w);
    Join(w,true,2);
    Pass(9000);
    firmware.Networks=0;
    firmware.Busy=2;
    Show(w,Sign::LinkLost);
    WaitStage("nothing to hear");
    CHECK(firmware.Resets==1 && !deviceFailed);
    Destroy(w);

    // Turned off: only a note.
    w=Create();
    w->Recovery.Enabled=FALSE;
    Up(w);
    Join(w,true,2);
    Stall(CuredByReceives,false);
    Show(w,Sign::LinkLost);
    WaitStage("turned off");
    Show(w,Sign::EmptyScan);
    Pass(10000);
    CHECK((History()==STAGES{"suspected","turned off"}));
    CHECK(firmware.Resets==1 && firmware.Deaf && !deviceFailed);
    Destroy(w);
}
// Stop, removal or a lost bus in the middle of every step.
enum class Point { Receives, Waiting, Listening, Stopping, Starting, ListeningAgain, Count };
enum class End { Stop, Quit, Lost, Count };
static void TestDeafInterrupted()
{
    for(int point=0;point<(int)Point::Count;++point)for(int end=0;end<(int)End::Count;++end) {
        const auto at=(Point)point;
        auto w=Create();
        Up(w);
        Join(w,true,2);
        holdStop=at==Point::Receives;
        stopHeld=false;
        firmware.HoldScan=at==Point::Listening;
        if(at==Point::Stopping)firmware.Held=AIC_MM_REMOVE_IF_REQ;
        if(at==Point::Starting)firmware.Held=AIC_MM_START_REQ;
        Stall(Incurable,false);
        Show(w,Sign::LinkLost);
        switch(at) {
        case Point::Receives: WaitFor([]{ return stopHeld.load(); }); break;
        case Point::Waiting: WaitStage("receives sent again"); break;
        case Point::Listening: WaitStage("listening"); break;
        case Point::ListeningAgain:
            WaitStage("station restarts");
            firmware.HoldScan=true;
            WaitStage("listening",2);
            break;
        default: WaitFor([]{ return firmware.Holding.load(); }); break;
        }
        if((End)end==End::Lost)for(auto p:Pipes())fake_break(p,STATUS_DEVICE_NOT_CONNECTED);
        std::thread order([&]{
            if((End)end==End::Lost)WaitFor([]{ return deviceFailed!=0; });
            AicEngineOrder(w,(End)end==End::Quit?AicOrderQuit:AicOrderStop);
        });
        Pass(1000);
        holdStop=false;
        const int held=firmware.Held.exchange(-1);
        if(held>=0)Reply(held+1,{0,0,0,0});
        order.join();
        const auto h=History();
        CHECK(Stages("device failed")==0 && Stages("interrupted")+Stages("restart failed")+Stages("bus failed")==1);
        CHECK(deviceFailed==((End)end==End::Lost));
        if((End)end==End::Stop) {
            // And back, with a healthy device.
            CHECK(w->Phase==AicDown);
            firmware.Deaf=0;
            firmware.HoldScan=false;
            fake_stall(firmware.DataIn,0);
            Up(w);
            CHECK(Ended(Submit(w,Request(WDI_TASK_SCAN)))==NDIS_STATUS_SUCCESS);
            Join(w,true,4);
            Exchange(w,4,false);
        }
        CHECK(History()==h);
        Destroy(w);
    }
}

/* ---- the stream alone ---- */

static struct { std::vector<int> Seen[2]; int Failures; std::atomic<int> Inside[2]; } sink;
static VOID OnReceived(PVOID,BOOLEAN message,const UCHAR *data,ULONG n)
{
    int v;
    CHECK(++sink.Inside[message]==1 && n>=4);
    memcpy(&v,data,4);
    {
        std::lock_guard<std::mutex> l(guard);
        sink.Seen[message].push_back(v);
        news.notify_all();
    }
    --sink.Inside[message];
}
static VOID OnFailed(PVOID,NTSTATUS)
{
    std::lock_guard<std::mutex> l(guard);
    ++sink.Failures;
    news.notify_all();
}
static std::vector<size_t> lengths;
static void Lengths(const UCHAR *,size_t n)
{
    std::lock_guard<std::mutex> l(guard);
    lengths.push_back(n);
    news.notify_all();
}
static void TestStream()
{
    AIC_USB bus={1,fake_pipe(TRUE,nullptr),fake_pipe(FALSE,Lengths),
        fake_pipe(TRUE,nullptr),fake_pipe(FALSE,Lengths),0xa69c,0x8d81,FALSE};
    const AIC_STREAM_EVENTS events={OnReceived,OnFailed,nullptr};
    // As a key would be: gone from the send buffers afterwards.
    fake_secret="\7\7\7\7\7\7\7\7";
    const std::vector<UCHAR> big(4096,7);
    AIC_STREAM *s;
    CHECK(NT_SUCCESS(AicStreamCreate(&bus,&bus,&events,nullptr,&s)));
    CHECK(AicStreamSend(s,TRUE,big.data(),4)==STATUS_DEVICE_NOT_CONNECTED);
    int next=0;
    for(int round=0;round<5;++round) {
        const int first=next;
        for(auto &v:sink.Seen)v.clear();
        lengths.clear();
        // Some transfers are waiting before the stream starts.
        for(int i=0;i<100;++i,++next) {
            fake_deliver(bus.DataIn,&next,4);
            fake_deliver(bus.MessageIn,&next,4);
            if(i%10==0)fake_deliver(bus.MessageIn,&next,0);
            if(i==20)CHECK(AicStreamStart(s)==STATUS_SUCCESS);
        }
        CHECK(AicStreamStart(s)==STATUS_INVALID_DEVICE_STATE);
        WaitFor([]{ return sink.Seen[0].size()==100 && sink.Seen[1].size()==100; });
        for(auto &v:sink.Seen)for(int i=0;i<100;++i)CHECK(v[(size_t)i]==first+i);
        // Only a frame that fills its last packet is terminated.
        CHECK(AicStreamSend(s,TRUE,big.data(),511)==STATUS_SUCCESS);
        CHECK(AicStreamSend(s,TRUE,big.data(),1024)==STATUS_SUCCESS);
        CHECK(AicStreamSend(s,TRUE,big.data(),513)==STATUS_SUCCESS);
        WaitFor([]{ return lengths.size()==4; });
        CHECK((lengths==std::vector<size_t>{511,1024,0,513}));
        CHECK(AicStreamSend(s,TRUE,big.data(),0)==STATUS_INVALID_PARAMETER);
        AicStreamStop(s);
        AicStreamStop(s);
        CHECK(!fake_pending(bus.DataIn) && !fake_pending(bus.MessageIn) && !sink.Failures);
    }
    // Stopped in the middle of a flood, with receives being submitted again.
    for(int round=0;round<50;++round) {
        CHECK(AicStreamStart(s)==STATUS_SUCCESS);
        {
            std::lock_guard<std::mutex> l(guard);
            sink.Seen[0].clear();
        }
        for(int i=0;i<60;++i)fake_deliver(bus.DataIn,&next,4);
        WaitFor([&]{ return sink.Seen[0].size()>=(size_t)round%7+1; });
        AicStreamStop(s);
        CHECK(!fake_pending(bus.DataIn) && !sink.Inside[0] && !sink.Failures);
    }
    // The data receives are sent again in the middle of a flood: nothing is
    // lost or out of order, and the other pipes do not notice.
    CHECK(AicStreamStart(s)==STATUS_SUCCESS);
    // What the flood has left in the pipe comes first; it ends with a mark.
    const int mark=-1;
    fake_deliver(bus.DataIn,&mark,4);
    WaitFor([&]{ return !sink.Seen[0].empty() && sink.Seen[0].back()==mark; });
    AIC_RECEIVE_RESTART result;
    for(int round=0;round<50;++round) {
        const int first=next;
        {
            std::lock_guard<std::mutex> l(guard);
            for(auto &v:sink.Seen)v.clear();
        }
        for(int i=0;i<60;++i) {
            fake_deliver(bus.DataIn,&next,4);
            fake_deliver(bus.MessageIn,&next,4);
            ++next;
        }
        WaitFor([&]{ return sink.Seen[0].size()>=(size_t)round%7+1; });
        CHECK(AicStreamRestartReceive(s,FALSE,&result)==STATUS_SUCCESS);
        CHECK(result.Cancelled<=20 && !result.Bytes && !result.Unreported);
        CHECK(AicStreamSend(s,TRUE,big.data(),100)==STATUS_SUCCESS);
        WaitFor([]{ return sink.Seen[0].size()==60 && sink.Seen[1].size()==60; });
        for(auto &v:sink.Seen)for(int i=0;i<60;++i)CHECK(v[(size_t)i]==first+i);
        AIC_PIPE_HEALTH health;
        AicStreamHealth(s,FALSE,&health);
        CHECK(health.Receives==20 && !sink.Failures);
    }
    // What the cancelled ones say: bytes that had arrived, or no number.
    for(size_t arrived:{(size_t)5000,(size_t)20480}) {
        fake_jam(bus.DataIn,arrived,nullptr);
        CHECK(AicStreamRestartReceive(s,FALSE,&result)==STATUS_SUCCESS);
        CHECK(result.Cancelled==20 && !result.Completed);
        CHECK(result.Bytes==(arrived==5000?5000u:0u) && result.Unreported==(arrived!=5000));
    }
    fake_stall(bus.DataIn,0);
    AicStreamStop(s);
    CHECK(AicStreamRestartReceive(s,FALSE,&result)==STATUS_DEVICE_NOT_CONNECTED);
    lengths.clear();
    // All send buffers in flight on a pipe that takes nothing.
    CHECK(AicStreamStart(s)==STATUS_SUCCESS);
    fake_stall(bus.MessageOut,1);
    int accepted=0;
    while(AicStreamSend(s,TRUE,big.data(),100)==STATUS_SUCCESS)++accepted;
    CHECK(accepted==8 && AicStreamSend(s,TRUE,big.data(),100)==STATUS_DEVICE_BUSY);
    AicStreamStop(s);
    CHECK(!sink.Failures);
    fake_stall(bus.MessageOut,0);
    // Two processors send: no frame between one that fills its last packet and
    // its terminator.
    CHECK(AicStreamStart(s)==STATUS_SUCCESS);
    lengths.clear();
    std::thread senders[2];
    for(int t=0;t<2;++t)senders[t]=std::thread([&,t] {
        for(int i=0;i<3000;++i)
            while(AicStreamSend(s,FALSE,big.data(),t?100:512)==STATUS_DEVICE_BUSY)std::this_thread::yield();
    });
    for(auto &t:senders)t.join();
    WaitFor([]{ return lengths.size()==9000; });
    for(size_t i=0;i<lengths.size();++i)CHECK((lengths[i]==512)==(i+1<lengths.size() && !lengths[i+1]));
    AicStreamStop(s);
    CHECK(!sink.Failures);
    // Everything fails at once: one report.
    CHECK(AicStreamStart(s)==STATUS_SUCCESS);
    fake_break(bus.DataIn,STATUS_DEVICE_NOT_CONNECTED);
    fake_break(bus.MessageIn,STATUS_DEVICE_NOT_CONNECTED);
    WaitFor([]{ return sink.Failures!=0; });
    CHECK(AicStreamSend(s,TRUE,big.data(),4)==STATUS_DEVICE_NOT_CONNECTED);
    AicStreamStop(s);
    CHECK(sink.Failures==1);
    AicStreamDelete(s);
    fake_secret=nullptr;
    for(auto p:{bus.DataIn,bus.DataOut,bus.MessageIn,bus.MessageOut})fake_pipe_free(p);
    CHECK(!fake_allocations);
}
/* ---- protected management frames and SAE ---- */

static const UINT8 key4[]="MANAGEMENTFRAMES";
enum { Capable=0x80, Required=0x40, Psk=1, Sae=2, H2e=4 };
static std::vector<UINT8> SecureBeacon(int methods,int capabilities,int groupManagement=0)
{
    std::vector<UINT8> b=Beacon(false),r={1,0, 0,0x0f,0xac,4, 1,0, 0,0x0f,0xac,4, 0,0};
    b[10]=0x11;
    for(int m:{Psk,Sae}) {
        if(!(methods&m))continue;
        ++r[12];
        r.insert(r.end(),{0,0x0f,0xac,(UINT8)(m==Psk?2:8)});
    }
    r.insert(r.end(),{(UINT8)capabilities,0});
    if(groupManagement)r.insert(r.end(),{0,0, 0,0x0f,0xac,(UINT8)groupManagement});
    b.insert(b.end(),{48,(UINT8)r.size()});
    b.insert(b.end(),r.begin(),r.end());
    if(methods&H2e)b.insert(b.end(),{244,1,0x20});
    return b;
}
struct SECURE : STORE {
    WDI_AUTH_ALGO Auths[2]={WDI_AUTH_ALGO_RSNA_PSK,WDI_AUTH_ALGO_WPA3_SAE};
    AKM Akms[2]={rsna_akm_psk,rsna_akm_sae_pmk256};
    std::vector<UINT8> Other; // of a second kind of access point
};
// methods: what the profile of the system allows.
static std::shared_ptr<FAKE_REQUEST> SecureConnect(std::vector<UINT8> aps,const std::vector<UINT8> &beacon,int methods,
    bool mfp=true)
{
    auto r=Connect(true,aps);
    auto old=std::static_pointer_cast<STORE>(r->Store);
    auto s=std::make_shared<SECURE>();
    auto &c=r->Connect.ConnectParameters;
    static_cast<STORE &>(*s)=*old;
    s->Body=beacon;
    s->SsidEntry.SimpleAssign(s->Ssid,4);
    const int first=methods&Psk?0:1;
    const UINT32 count=(UINT32)((methods&Psk?1:0)+(methods&Sae?1:0));
    c.AuthenticationAlgorithms.SimpleAssign(s->Auths+first,count);
    c.RsnaAkmSuites.SimpleAssign(s->Akms+first,count);
    c.Optional.RsnaAkmSuites_IsPresent=true;
    c.UnicastCipherAlgorithms.SimpleAssign(&s->Unicast,1);
    c.MulticastCipherAlgorithms.SimpleAssign(s->Multicast,2);
    c.SSIDList.SimpleAssign(&s->SsidEntry,1);
    c.ConnectionSettings.MFPEnabled=mfp;
    for(auto &e:s->Candidates)e.ProbeResponseFrame.SimpleAssign(s->Body.data(),(UINT32)s->Body.size());
    r->Connect.PreferredBSSEntryList.SimpleAssign(s->Candidates,(UINT32)aps.size());
    r->Store=s;
    return r;
}
template<class F> static auto Look(F f)
{
    std::lock_guard<std::mutex> l(air.Lock);
    return f();
}
static UINT32 AddManagementKey(AIC_WIFI *w,UINT32 id,const UINT8 *bytes,size_t length=16)
{
    auto r=Request(WDI_SET_ADD_CIPHER_KEYS);
    memcpy(r->KeyBytes,bytes,16);
    auto k=Key(false,id,r->KeyBytes);
    k.CipherKeyTypeInfo={WDI_CIPHER_KEY_TYPE_IGTK,WDI_CIPHER_ALGO_BIP};
    k.Optional.CCMPKey_IsPresent=false;
    k.Optional.BIPKey_IsPresent=true;
    k.BIPKey.SimpleAssign(r->KeyBytes,(UINT32)length);
    r->Keys={k};
    return Submit(w,r);
}
static void SecureJoin(AIC_WIFI *w,UCHAR ap,const std::vector<UINT8> &beacon,int methods,bool mfp=true)
{
    Forget();
    CHECK(Ended(Submit(w,SecureConnect({ap},beacon,methods,mfp)))==NDIS_STATUS_SUCCESS);
    Reopen(w->Port->Adapter);
    Handshake(w,ap);
    WaitFor([&]{ return !Connecting(w); });
}
static int Needed(int type)
{
    int n=0;
    for(auto &i:All<NEEDED>(WDI_INDICATION_SAE_AUTH_PARAMS_NEEDED))n+=i.Type==type;
    return n;
}
static size_t Answers()
{
    std::lock_guard<std::mutex> l(os.Lock);
    return os.Requests.size();
}
static void AllTaken()
{
    std::vector<UINT32> all;
    {
        std::lock_guard<std::mutex> l(os.Lock);
        all.swap(os.Requests);
    }
    for(auto t:all)CHECK(Completed(t)==STATUS_SUCCESS);
}
// Two bands of one router with one name: 2.4 GHz has WPA2 only, 5 GHz SAE as well.
static std::shared_ptr<FAKE_REQUEST> RoamBands(std::vector<UINT8> aps,int methods)
{
    auto r=SecureConnect(aps,SecureBeacon(Psk|Sae,Capable),methods);
    auto s=std::static_pointer_cast<SECURE>(r->Store);
    s->Other=SecureBeacon(Psk,0);
    for(size_t i=0;i<aps.size();++i)
        if(aps[i]%2)s->Candidates[i].ProbeResponseFrame.SimpleAssign(s->Other.data(),(UINT32)s->Other.size());
    r->Id=WDI_TASK_ROAM;
    return r;
}
static void TestRoamMethods()
{
    os.H2e=false;
    for(const auto security:{AicSecurityPmf,AicSecurityWpa3}) {
        const bool wpa3=security==AicSecurityWpa3;
        auto w=Create();
        w->Security=security;
        Up(w);
        const auto to=[&](std::vector<UINT8> aps,UINT8 at,bool linked) {
            const bool sae=wpa3 && !(at%2);
            Forget();
            const UINT32 task=Submit(w,RoamBands(aps,Psk|Sae));
            CHECK(Ended(task)==NDIS_STATUS_SUCCESS);
            CHECK(Count(gone)==(linked?1u:0u));
            const auto a=All<ASSOCIATION>(result).back();
            CHECK(!a.Status && a.Bssid[5]==at && a.Sae==sae && a.Psk==!sae && a.Mfp==!(at%2));
            CHECK(Look([]{ return air.Sae; })==sae && Look([]{ return air.Mfp; })==!(at%2));
            Reopen(w->Port->Adapter);
            Handshake(w,at);
            WaitFor([&]{ return !Connecting(w); });
            AllTaken();
            if(!(at%2))CHECK(Completed(AddManagementKey(w,4,key4))==STATUS_SUCCESS);
            else CHECK(Completed(AddManagementKey(w,4,key4))==STATUS_INVALID_DEVICE_STATE);
            Exchange(w,at,false);
        };
        to({1},1,false);
        for(int i=0;i<2;++i) {
            to({2,1},2,true);
            to({1,2},1,true);
        }
        if(wpa3) {
            // Only SAE is allowed, and the other band does not have it.
            to({2},2,true);
            Forget();
            CHECK(Completed(Submit(w,RoamBands({1},Sae)))==STATUS_NOT_SUPPORTED);
            Exchange(w,2,false);
            to({1},1,true);
            // SAE fails: back with WPA2.
            Setup([]{ air.RefuseCommit=1; });
            to({2,1},1,true);
            CHECK(All<ASSOCIATION>(result).size()==2 && All<ASSOCIATION>(result).at(0).Status);
            Setup([]{ air.RefuseCommit=0; });
        }
        Forget();
        Leave(w);
        CHECK(!deviceFailed);
        Destroy(w);
    }
}
// Which way is taken with which AP and profile. expected: 'p' WPA2, 'm' WPA2
// with protected management frames, 'r' the same and the AP insists, 's' SAE,
// '-' none.
static void TestMethods()
{
    static const struct { int Offers,Capabilities,GroupManagement,Profile; bool Mfp; char Expected[4]; } cases[]={
        {Psk,0,0,Psk,true,"ppp"},
        {Psk,Capable,0,Psk,true,"pmm"},
        {Psk,Capable,6,Psk,true,"pmm"},
        {Psk,Capable,11,Psk,true,"ppp"},           // BIP-GMAC only
        {Psk,Capable,0,Psk,false,"ppp"},           // the system does not want it
        {Psk,Capable|Required,0,Psk,true,"-rr"},
        {Psk,Capable|Required,11,Psk,true,"---"},
        {Psk,Capable|Required,0,Psk,false,"---"},
        {Sae,Capable|Required,0,Sae,true,"--s"},
        {Sae|H2e,Capable|Required,0,Sae,true,"--s"},
        {Sae,0,0,Sae,true,"---"},                  // not allowed
        {Psk|Sae,Capable,0,Psk|Sae,true,"pms"},
        {Psk|Sae,Capable,0,Psk,true,"pmm"},
        {Psk|Sae,Capable,0,Sae,true,"--s"},
        {Psk,Capable,0,Psk|Sae,true,"pmm"},
        {Psk,Capable,0,Sae,true,"---"},
    };
    auto w=Create();
    Up(w);
    for(const auto &c:cases) {
        for(int security=0;security<3;++security) {
            const char e=c.Expected[security];
            w->Security=(AIC_SECURITY)security; // the engine is idle
            os.H2e=(c.Offers&H2e)!=0;
            Forget();
            const UINT32 t=Submit(w,SecureConnect({2},SecureBeacon(c.Offers,c.Capabilities,c.GroupManagement),
                c.Profile,c.Mfp));
            if(e=='-') {
                CHECK(Completed(t)==STATUS_NOT_SUPPORTED);
                continue;
            }
            CHECK(Ended(t)==NDIS_STATUS_SUCCESS);
            const auto a=All<ASSOCIATION>(WDI_INDICATION_ASSOCIATION_RESULT);
            CHECK(a.size()==1 && !a[0].Status && a[0].Sae==(e=='s') && a[0].Psk==(e!='s') && a[0].Mfp==(e!='p'));
            CHECK(a[0].Answer==(e=='s'?40u:0u));
            CHECK(Look([]{ return air.Capabilities; })==(e=='p'?0u:e=='m'?0x80u:0xc0u));
            CHECK(Look([]{ return air.Sae; })==(e=='s') && Look([]{ return air.H2e; })==(e=='s' && (c.Offers&H2e)));
            AllTaken();
            Leave(w);
        }
    }
    // Without the optional kind; what needs it still has it.
    const struct { int Offers,Capabilities,Profile; char Expected; } sparing[]={
        {Psk,Capable,Psk,'p'},{Psk,Capable|Required,Psk,'r'},{Psk|Sae,Capable,Psk|Sae,'s'},{Psk|Sae,Capable,Psk,'p'}};
    w->OptionalPmf=FALSE;
    w->Security=AicSecurityWpa3;
    for(const auto &c:sparing) {
        os.H2e=false;
        Forget();
        CHECK(Ended(Submit(w,SecureConnect({2},SecureBeacon(c.Offers,c.Capabilities,0),c.Profile,true)))==NDIS_STATUS_SUCCESS);
        CHECK(Look([]{ return air.Capabilities; })==(c.Expected=='p'?0u:0xc0u));
        const auto a=All<ASSOCIATION>(WDI_INDICATION_ASSOCIATION_RESULT);
        CHECK(a.size()==1 && a[0].Mfp==(c.Expected!='p') && a[0].Sae==(c.Expected=='s'));
        AllTaken();
        Leave(w);
    }
    CHECK(!deviceFailed);
    Destroy(w);
}
static void TestSae()
{
    const auto beacon=SecureBeacon(Sae|H2e,Capable|Required),old=SecureBeacon(Sae,Capable|Required);
    fake_secret="PAIRWISE";
    auto w=Create();
    Up(w);
    // The whole way, with traffic. A token against flooding and a confirm that
    // overtakes ours, by both methods; then another group; then lost frames.
    for(int i=0;i<8;++i) {
        const bool h2e=i&1;
        Setup([&]{
            air.Token=(i&2)!=0;
            air.Overtake=(i&4)!=0;
            air.Group=i==5?20:0;
            air.LoseCommits=i==6?2:0;
            air.LoseConfirms=i==7||i==1?2:0;
            air.Commits=air.Confirms=air.Results=0;
        });
        os.H2e=h2e;
        SecureJoin(w,2,h2e?beacon:old,Sae);
        CHECK(Completed(AddManagementKey(w,4,key4))==STATUS_SUCCESS);
        const auto a=All<ASSOCIATION>(WDI_INDICATION_ASSOCIATION_RESULT);
        CHECK(a.size()==1 && !a[0].Status && a[0].Sae && a[0].Mfp && a[0].Answer==40);
        CHECK(a[0].Request==4+AIC_RSN_SIZE+HE_BYTES);
        Setup([&]{
            CHECK(air.Commits>=1+(i&2?1:0)+(i==5)+(i==6?2:0) && air.Results==1 && air.ManagementKeys==i+1);
            CHECK(air.Confirms>=(i==1?3:1));
        });
        CHECK(Needed(WDI_SAE_INDICATION_TYPE_CONFIRM_FRAME)==1 && !Needed(WDI_SAE_INDICATION_TYPE_ERROR));
        AllTaken();
        if(i<2)Exchange(w,2,i!=0);
        // Too late for anything of it.
        const UINT8 bssid[6]={2,0,0,0,1,2};
        CHECK(Completed(SetSae(w,WDI_SAE_REQUEST_TYPE_SUCCESS,bssid))==STATUS_INVALID_DEVICE_STATE);
        Leave(w);
    }
    // The system chooses the other method: the same AP again, untold.
    for(bool h2e:{false,true}) {
        Setup([]{ air.Token=air.Overtake=false; air.Commits=air.Results=0; });
        os.H2e=h2e;
        Forget();
        CHECK(Ended(Submit(w,SecureConnect({2},h2e?old:beacon,Sae)))==NDIS_STATUS_SUCCESS);
        CHECK(All<ASSOCIATION>(WDI_INDICATION_ASSOCIATION_RESULT).size()==1);
        CHECK(Needed(WDI_SAE_INDICATION_TYPE_COMMIT_REQUEST_PARAMS_NEEDED)==2);
        Setup([&]{ CHECK(air.Results==2 && air.Commits==1 && air.H2e==h2e); });
        AllTaken();
        Leave(w);
    }
    // Our confirm is held up, and the AP's has come already: the firmware must
    // not go on before ours has left, and not at all if it does not.
    os.H2e=true;
    for(bool ever:{true,false}) {
        for(int tries=0;;++tries) {
            CHECK(tries<100);
            Setup([]{ air.Token=false; air.Overtake=air.Delay=true; air.Results=air.Confirms=0; });
            Forget();
            const ULONGLONG start=AicMilliseconds();
            const UINT32 task=Submit(w,SecureConnect({2},beacon,Sae));
            // The commit, the confirm and the verdict of the system.
            while(Answers()<3)Pass(1);
            AllTaken();
            if(ever) {
                Pass(200);
                Setup([]{ air.Delay=false; });
                fake_stall(firmware.DataOut,0);
                // The order of confirm and result is checked where they arrive.
                if(Ended(task)!=NDIS_STATUS_SUCCESS) {
                    // This thread was away for longer than the driver waits.
                    CHECK(AicMilliseconds()-start>=3000);
                    continue;
                }
                Setup([]{ CHECK(air.Confirms==1 && air.Results==1); });
                Leave(w);
            } else {
                CHECK(Ended(task)==NDIS_STATUS_FAILURE);
                Setup([]{ CHECK(!air.Confirms && air.Results==1); air.Delay=false; });
                fake_stall(firmware.DataOut,0);
            }
            break;
        }
    }
    Setup([]{ air.Overtake=false; });
    // Failures. The next AP has its turn after each but is as bad.
    const struct { void (*Air)(); int Mute; bool Doubts; int Status,Code,Error; } failures[]={
        {[]{ air.RefuseCommit=1; },0,false,WDI_ASSOC_STATUS_AUTH_EXCHANGE_FAILURE,1,0},
        {[]{ air.RefuseConfirm=15; },0,false,WDI_ASSOC_STATUS_AUTH_FAILED_BY_PEER,15,0},
        {[]{ air.LoseCommits=100; },0,false,WDI_ASSOC_STATUS_NO_AUTH_RESPONSE,1,0},
        {[]{ air.LoseConfirms=100; },0,false,WDI_ASSOC_STATUS_NO_AUTH_RESPONSE,1,0},
        {[]{},0,true,WDI_ASSOC_STATUS_AUTH_EXCHANGE_FAILURE,1,0},
        {[]{},1,false,WDI_ASSOC_STATUS_FAILURE,1,WDI_SAE_STATUS_TIMEOUT_WAITING_FOR_COMMIT_REQUEST},
        {[]{},2,false,WDI_ASSOC_STATUS_FAILURE,1,WDI_SAE_STATUS_TIMEOUT_WAITING_FOR_CONFIRM_REQUEST},
        {[]{},3,false,WDI_ASSOC_STATUS_FAILURE,1,WDI_SAE_STATUS_TIMEOUT_WAITING_FOR_STATUS},
    };
    for(const auto &f:failures) {
        Setup([&]{
            air.RefuseCommit=air.RefuseConfirm=air.LoseCommits=air.LoseConfirms=0;
            f.Air();
        });
        os.Mute=f.Mute;
        os.Seen=0;
        os.Doubts=f.Doubts;
        Forget();
        CHECK(Ended(Submit(w,SecureConnect({2,4},beacon,Sae)))==NDIS_STATUS_FAILURE);
        const auto a=All<ASSOCIATION>(WDI_INDICATION_ASSOCIATION_RESULT);
        CHECK(a.size()==2 && a[0].Bssid[5]==2 && a[1].Bssid[5]==4);
        // The refusal itself, six bytes, has to come with this status and with no other.
        const ULONG refusal=f.Status==WDI_ASSOC_STATUS_AUTH_FAILED_BY_PEER?6:0;
        for(auto &e:a)CHECK(e.Status==f.Status && e.Code==f.Code && e.Sae && e.Answer==refusal);
        int errors=0;
        for(auto &i:All<NEEDED>(WDI_INDICATION_SAE_AUTH_PARAMS_NEEDED)) {
            if(i.Type!=WDI_SAE_INDICATION_TYPE_ERROR)continue;
            CHECK(i.Status==f.Error);
            ++errors;
        }
        CHECK(errors==(f.Error?2:0));
        {
            std::lock_guard<std::mutex> l(os.Lock);
            os.Requests.clear();
        }
    }
    Setup([]{ air.LoseCommits=air.LoseConfirms=0; });
    os.Mute=0;
    os.Doubts=false;
    // The association fails after a good SAE.
    Setup([]{ air.Reject={{2,17}}; });
    Forget();
    CHECK(Ended(Submit(w,SecureConnect({2},beacon,Sae)))==NDIS_STATUS_FAILURE);
    CHECK(All<ASSOCIATION>(WDI_INDICATION_ASSOCIATION_RESULT).at(0).Code==17);
    Setup([]{ air.Reject.clear(); });
    // Aborted while the system thinks; frames from nowhere and wrong commands.
    for(int how=0;how<4;++how) {
        Forget();
        os.Mute=1;
        os.Seen=0;
        const UINT32 task=Submit(w,SecureConnect({2,4},beacon,Sae));
        WaitFor([]{ return os.Seen==1; });
        const UINT8 bssid[6]={2,0,0,0,1,2},other[6]={2,0,0,0,1,4};
        CHECK(Completed(SetSae(w,WDI_SAE_REQUEST_TYPE_CONFIRM_PARAMS,bssid))==STATUS_INVALID_DEVICE_STATE);
        CHECK(Completed(SetSae(w,WDI_SAE_REQUEST_TYPE_COMMIT_H2E_PARAMS,other))==STATUS_INVALID_DEVICE_STATE);
        Setup([&]{
            AirManagement(AIC_FRAME_AUTHENTICATION,SaeBody(2,0,32),false);
            AirManagement(AIC_FRAME_AUTHENTICATION,SaeBody(1,1,0),false,other);
            AirManagement(AIC_FRAME_AUTHENTICATION,{0,0,2,0,0,0},false);
            AirManagement(AIC_FRAME_AUTHENTICATION,{3},false);
            AirManagement(AIC_FRAME_DEAUTHENTICATION,{7,0},false);
        });
        if(how==3) {
            CHECK(AicEngineOrder(w,AicOrderStop)==STATUS_SUCCESS);
            CHECK(Ended(task)!=NDIS_STATUS_SUCCESS);
            break;
        }
        auto r=Request(how==0?WDI_ABORT_TASK:how==1?WDI_TASK_DISCONNECT:WDI_TASK_DOT11_RESET);
        r->Abort.CancelParameters={WDI_TASK_CONNECT,task};
        const UINT32 end=Submit(w,r);
        CHECK(Ended(task)==ABORTED);
        if(how)CHECK(Ended(end)==NDIS_STATUS_SUCCESS);
        CHECK(All<ASSOCIATION>(WDI_INDICATION_ASSOCIATION_RESULT).size()==1);
        CHECK(Completed(SetSae(w,WDI_SAE_REQUEST_TYPE_COMMIT_H2E_PARAMS,bssid))==STATUS_INVALID_DEVICE_STATE);
    }
    CHECK(!deviceFailed && !w->Session.Malformed);
    Destroy(w);
    fake_secret=nullptr;
}
static void TestManagement()
{
    const auto beacon=SecureBeacon(Psk,Capable);
    const auto farewells=[]{ return All<FAREWELL>(WDI_INDICATION_DISASSOCIATION).size(); };
    fake_secret="MANAGEMENT";
    auto w=Create();
    Up(w);
    // Without protection there is no such key, no query and no answer.
    Join(w,true,2);
    CHECK(Completed(AddManagementKey(w,4,key4))==STATUS_INVALID_DEVICE_STATE);
    Setup([]{
        AirManagement(AIC_FRAME_DEAUTHENTICATION,{7,0},false);
        AirManagement(AIC_FRAME_ACTION,{8,0,0x34,0x12},false);
    });
    Pass(400);
    Setup([]{ CHECK(!air.Queries && !air.Responses); });
    CHECK(farewells()==0);
    Leave(w);

    SecureJoin(w,2,beacon,Psk);
    CHECK(Completed(AddManagementKey(w,4,key4))==STATUS_SUCCESS);
    CHECK(Completed(AddManagementKey(w,4,key4))==STATUS_SUCCESS); // known
    CHECK(Completed(AddManagementKey(w,5,key3))==STATUS_SUCCESS);
    CHECK(Completed(AddManagementKey(w,6,key4))==STATUS_INVALID_PARAMETER);
    CHECK(Completed(AddManagementKey(w,1,key4))==STATUS_INVALID_PARAMETER);
    CHECK(Completed(AddManagementKey(w,4,key3,15))==STATUS_INVALID_PARAMETER);
    Setup([]{ CHECK(air.ManagementKeys==2); });
    // The AP asks. A question in the clear counts for nothing, nor do other
    // actions.
    Setup([]{
        AirManagement(AIC_FRAME_ACTION,{8,0,0x99,0x99},false);
        AirManagement(AIC_FRAME_ACTION,{3,0,0x34,0x12},true);
        AirManagement(AIC_FRAME_ACTION,{8,0,0x34},true);
        for(int i=0;i<3;++i)AirManagement(AIC_FRAME_ACTION,{8,0,0x34,0x12},true);
    });
    WaitFor([]{ return Look([]{ return air.Responses; })==3; });
    // A forged farewell: one question, one answer, and the link stays. The
    // next one within ten seconds is not even asked about.
    Setup([]{
        AirManagement(AIC_FRAME_DEAUTHENTICATION,{3,0},false); // the AP knows us
        AirManagement(AIC_FRAME_DEAUTHENTICATION,{7,0},false);
    });
    WaitFor([]{ return Look([]{ return air.Queries; })==1; });
    Pass(1500);
    Setup([]{ AirManagement(AIC_FRAME_DISASSOCIATION,{7,0},false); });
    Pass(1500);
    CHECK(Look([]{ return air.Queries; })==1 && farewells()==0);
    Exchange(w,2,false);
    // The AP has really forgotten us. Replies that are not protected, or to
    // other questions, do not help.
    Pass(8000);
    Setup([]{
        air.Silent=true;
        air.Queries=0;
        AirManagement(AIC_FRAME_DISASSOCIATION,{6,0},false);
    });
    WaitFor([]{ return Look([]{ return air.Queries; })>=1; });
    Setup([]{
        AirManagement(AIC_FRAME_ACTION,{8,1,0x34,0x12},true);
        AirManagement(AIC_FRAME_ACTION,{8,1,0,0},false);
    });
    WaitFor([]{ return indications.back().Id==WDI_INDICATION_DISASSOCIATION; });
    const auto f=All<FAREWELL>(WDI_INDICATION_DISASSOCIATION);
    CHECK(f.size()==1 && f[0].Status==WDI_ASSOC_STATUS_PEER_DEAUTHENTICATED && f[0].Reason==6);
    Setup([]{ CHECK(air.Queries>=2 && air.Queries<=5 && !air.Linked); air.Silent=false; });
    // Left while a question is open.
    SecureJoin(w,4,beacon,Psk);
    Setup([]{
        air.Silent=true;
        air.Queries=0;
        AirManagement(AIC_FRAME_DEAUTHENTICATION,{7,0},false);
    });
    WaitFor([]{ return Look([]{ return air.Queries; })>=1; });
    CHECK(Leave(w).Status==WDI_ASSOC_STATUS_DISASSOCIATED_BY_HOST);
    CHECK(!deviceFailed && !w->Session.Malformed);
    CloseQueues(w->Port->Adapter);
    AicEngineOrder(w,AicOrderQuit);
    KeFlushQueuedDpcs();
    for(auto k:{key1,key2,key3,key4}) {
        CHECK(!memmem(w,sizeof(*w),k,16));
        CHECK(!memmem(w->Port->Station,sizeof(aic_sta),k,16));
    }
    Destroy(w);
    fake_secret=nullptr;
}
// The AP still believes in our last connection, asks and says "later".
static void TestLater()
{
    const auto beacon=SecureBeacon(Psk,Capable);
    auto w=Create();
    Up(w);
    Setup([]{ air.Later=2; });
    ULONGLONG start=AicMilliseconds();
    CHECK(Ended(Submit(w,SecureConnect({2,4},beacon,Psk)))==NDIS_STATUS_SUCCESS);
    auto a=All<ASSOCIATION>(WDI_INDICATION_ASSOCIATION_RESULT);
    CHECK(a.size()==1 && !a[0].Status && a[0].Bssid[5]==2 && AicMilliseconds()-start>=2200);
    Leave(w);
    // Not for ever.
    Setup([]{ air.Later=3; });
    Forget();
    CHECK(Ended(Submit(w,SecureConnect({2,4},beacon,Psk)))==NDIS_STATUS_SUCCESS);
    a=All<ASSOCIATION>(WDI_INDICATION_ASSOCIATION_RESULT);
    CHECK(a.size()==2 && a[0].Code==30 && a[0].Bssid[5]==2 && !a[1].Status && a[1].Bssid[5]==4);
    Leave(w);
    // Ended in between.
    for(int how=0;how<4;++how) {
        Setup([]{ air.Later=1; });
        Forget();
        const UINT32 task=Submit(w,SecureConnect({2,4},beacon,Psk));
        WaitFor([]{ return Look([]{ return !air.Later && !air.Connecting; }); });
        Pass(200);
        if(how==3) {
            CHECK(AicEngineOrder(w,AicOrderStop)==STATUS_SUCCESS);
            CHECK(Ended(task)!=NDIS_STATUS_SUCCESS);
            break;
        }
        auto r=Request(how==0?WDI_ABORT_TASK:how==1?WDI_TASK_DISCONNECT:WDI_TASK_DOT11_RESET);
        r->Abort.CancelParameters={WDI_TASK_CONNECT,task};
        const UINT32 end=Submit(w,r);
        CHECK(Ended(task)==ABORTED);
        if(how)CHECK(Ended(end)==NDIS_STATUS_SUCCESS);
        Pass(1500);
        CHECK(!Look([]{ return air.Connecting || air.Linked; }));
    }
    CHECK(!deviceFailed);
    Destroy(w);
}
// The time for a missing frame ends in the middle of a transfer that brings
// it, and in the middle of one that does not.
static void TestOrder()
{
    static AIC_DATA d;
    static AIC_PATH path;
    KEVENT wake;
    aic_connect_result link={};
    ULONG reasons[AIC_RX_REASONS];
    AIC_DATA_COUNTERS c;
    unsigned sequence=100;
    const auto counts=[&]{ AicDataRead(&path,&c,reasons); };
    const auto frame=[&](unsigned number) {
        std::vector<UCHAR> p;
        {
            std::lock_guard<std::mutex> l(air.Lock);
            p=AirFrame((const UCHAR *)"order",5,0x0800,false);
        }
        // A QoS frame under an agreement.
        p.insert(p.begin()+AIC_RX_DESCRIPTOR+24,2,0);
        p[AIC_RX_DESCRIPTOR]=0x88;
        p[AIC_RX_DESCRIPTOR+22]=(UCHAR)(number<<4);p[AIC_RX_DESCRIPTOR+23]=(UCHAR)(number>>4);
        p[0]=(UCHAR)(p[0]+2);
        p[48]=0x60;
        AicDataFrame(&d,p.data(),(ULONG)p.size());
    };
    KeInitializeEvent(&wake,SynchronizationEvent,FALSE);
    AicDataInit(&d,&wake,[](PVOID,BOOLEAN){});
    AicDataAddPath(&d,&path,nullptr);
    const AIC_BUS_LINK bus={nullptr,nullptr,AIC_TX_USB,AIC_SPLIT_USB_DATA,AIC_SPLIT_USB_MESSAGE,AIC_STREAM_DATA_SENDS};
    CHECK(AicDataOpen(&d,&bus,32)==STATUS_SUCCESS);
    link.station=STATION;link.qos=1;
    memcpy(link.bssid,air.Bssid,6);
    AicDataLinkUp(&path,1,ownMac,&link);
    AicDataSetPort(&path,TRUE);
    for(bool comes:{true,false}) {
        // The timer may end before the second transfer starts; not what is meant.
        for(int tries=0;;++tries) {
            CHECK(tries<1000);
            counts();
            const ULONG before=reasons[AIC_RX_TIMEOUTS],delivered=reasons[AIC_RX_MSDUS]+1;
            AicDataTransferStart(&d);
            frame(sequence);
            frame(sequence+2);
            AicDataTransferEnd(&d);
            AicDataTransferStart(&d);
            counts();
            const bool early=reasons[AIC_RX_TIMEOUTS]!=before;
            Pass(4*AIC_RX_REORDER_MS);
            KeFlushQueuedDpcs();
            const ULONG old=reasons[AIC_RX_OLD];
            if(comes || early)frame(sequence+1);
            AicDataTransferEnd(&d);
            counts();
            sequence+=3;
            if(early)continue;
            CHECK(reasons[AIC_RX_OLD]==old);
            CHECK(reasons[AIC_RX_TIMEOUTS]==before+!comes);
            CHECK(reasons[AIC_RX_MSDUS]==delivered+(comes?2:1));
            break;
        }
    }
    // Without a transfer the timer is enough.
    counts();
    const ULONG before=reasons[AIC_RX_TIMEOUTS];
    AicDataTransferStart(&d);
    frame(sequence+1);
    AicDataTransferEnd(&d);
    WaitFor([&]{ counts(); return reasons[AIC_RX_TIMEOUTS]==before+1; });
    AicDataClose(&d);
}
// Acknowledgements through the whole driver; which of them wait is a matter of
// time here, but none may be lost for good and none be counted twice.
static void TestAcks()
{
    const auto numbers=[] {
        std::lock_guard<std::mutex> l(air.Lock);
        std::vector<ULONG> n;
        for(auto &f:air.Frames)
            if(f.size()==40)n.push_back((ULONG)f[28]<<24|(ULONG)f[29]<<16|(ULONG)f[30]<<8|f[31]);
        return n;
    };
    const auto clear=[] {
        std::lock_guard<std::mutex> m(guard);
        std::lock_guard<std::mutex> l(air.Lock);
        air.Frames.clear();
        sends={};
    };
    for(int merge:{0,10}) {
        auto w=Create();
        const auto send=[&](std::vector<UCHAR> p) { Transmit(w->Port[airIndex].Adapter,Outgoing(p,0x0800,2)); };
        // Created without and with it by turns.
        if((w->Port->Path.AckTimer!=nullptr)!=(merge!=0)) {
            Destroy(w);
            w=Create();
        }
        CHECK(w->Port->Path.Acks.every==(ULONG)merge);
        Up(w);
        Join(w,false,2);
        // One stream, and data the other way at the same time.
        ULONG number=1000,dropped=0;
        for(int round=0;round<20;++round) {
            clear();
            for(int i=0;i<200;++i) {
                send(Segment(true,1,number+=2920,TcpAck));
                if(i%2)continue;
                std::lock_guard<std::mutex> l(air.Lock);
                Air(Segment(false,number+20000,1,TcpAck,500).data(),540,0x0800,false);
            }
            // The last one always arrives, and by then none waits.
            WaitFor([&]{ const auto n=numbers(); return !n.empty() && *std::max_element(n.begin(),n.end())==number; });
            WaitFor([&]{ return sends.PureAcks==200 && sends.Sent+sends.AckDropped==200 &&
                sends.AdvancePackets==200 && numbers().size()==sends.Sent; });
            const auto n=numbers();
            CHECK(sends.AckSeen==(merge?200u:0u));
            CHECK(std::set<ULONG>(n.begin(),n.end()).size()==n.size());
            if(!merge)CHECK(std::is_sorted(n.begin(),n.end()) && !sends.AckTaken);
            dropped+=sends.AckDropped;
        }
        CHECK(merge?dropped>1000:!dropped);
        // Duplicates all leave.
        clear();
        send(Segment(true,1,number+=2920,TcpAck));
        for(int i=0;i<4;++i)send(Segment(true,1,number,TcpAck));
        WaitFor([&]{ return numbers().size()==5; });
        WaitFor([&]{ return sends.PureAcks==5; });
        CHECK(numbers()==std::vector<ULONG>(5,number) && !sends.AckDropped);
        // The end of a message is acknowledged without the timer. Its length tells
        // it from frames of before that are still coming in.
        clear();
        {
            std::lock_guard<std::mutex> m(guard);
            received.clear();
        }
        {
            std::lock_guard<std::mutex> l(air.Lock);
            Air(Segment(false,number,1,TcpPush,510).data(),550,0x0800,false);
        }
        WaitFor([]{ return !received.empty() && received.back().size()==AIC_RX_HEADER+8+550; });
        send(Segment(true,1,number+=510,TcpAck));
        WaitFor([&]{ return numbers().size()==1; });
        WaitFor([]{ return sends.PureAcks==1; });
        CHECK(!sends.AckTaken && !sends.AckDropped);
        // At once, not through the queue: faster than the timer, as a rule.
        const auto now=[&](const std::vector<UCHAR> &p) {
            const auto f=Outgoing(p,0x0800,2);
            const AIC_PIECE piece={f.data(),(ULONG)f.size()};
            return AicDataSend(&w->Port->Path,&piece,1,0)!=0;
        };
        const auto waits=[&] {
            KIRQL irql;
            KeAcquireSpinLock(&w->Data.Lock,&irql);
            const bool held=aic_ack_wait(&w->Port->Path.Acks,0)!=AIC_ACK_IDLE;
            KeReleaseSpinLock(&w->Data.Lock,irql);
            return held;
        };
        // The bus takes nothing and the queue stops. What waits then leaves when
        // it goes on, or never when the link ends before that.
        for(bool ends:{false,true}) {
            for(int tries=0;;++tries) {
                CHECK(tries<1000);
                clear();
                fake_stall(firmware.DataOut,1);
                for(int i=0;i<28;++i)CHECK(now(std::vector<UCHAR>(1000)));
                CHECK(now(Segment(true,1,number+=2920,TcpAck)));
                if(merge)CHECK(now(std::vector<UCHAR>(1000)));
                CHECK(!now(std::vector<UCHAR>(1000)));
                // It will come again, so it must not be seen now.
                CHECK(!now(Segment(true,1,number+2920,TcpAck)));
                Pass(100);
                CHECK(numbers().empty());
                const bool held=waits();
                if(ends && held)Leave(w);
                fake_stall(firmware.DataOut,0);
                WaitFor([]{ return !fake_pending(firmware.DataOut); });
                if(held || !merge)break;
                WaitFor([&]{ return numbers().size()==1; });
            }
            if(ends)break;
            WaitFor([&]{ return numbers().size()==1; });
            WaitFor([&]{ return sends.Sent==29u+(merge!=0); });
            CHECK(sends.FlowStops==1 && sends.FlowMost==29);
            WaitFor([&]{ ULONG n=0; for(auto c:sends.Completed)n+=c; return n==29u+(merge!=0); });
        }
        if(merge) {
            clear();
            Join(w,false,2);
            CHECK(!waits());
            {
                std::lock_guard<std::mutex> l(air.Lock);
                Air(Segment(false,number,1,TcpAck,500).data(),540,0x0800,false);
            }
            Pass(40);
            CHECK(numbers().empty());
        }
        // The link ends at any moment.
        Setup([&]{ air.Race=true; });
        for(int i=0;i<10;++i) {
            for(int k=0;k<5;++k)CHECK(now(Segment(true,1,number+=2920,TcpAck)));
            Leave(w);
            Join(w,false,2);
            clear();
            Pass(40);
            CHECK(numbers().empty());
        }
        CHECK(!deviceFailed && !w->Session.Malformed);
        Destroy(w);
    }
}
/* ---- Wi-Fi Direct ---- */

struct CLOCK {
    std::atomic<bool> Stop{false};
    pthread_t Thread;
    CLOCK() { pthread_create(&Thread,nullptr,Clock,&Stop); }
    ~CLOCK()
    {
        Stop=true;
        pthread_join(Thread,nullptr);
    }
};
static const UINT8 wsc[]={221,9,0,0x50,0xf2,4,0x10,0x4a,0,1,0x10};
// The firmware hears of Bluetooth right after each start, if the setting asks for it.
static void TestCoexistence()
{
    {
        std::lock_guard<std::mutex> l(wire.Lock);
        wire.Frames.clear();
        wire.On=true;
    }
    bluetooth=true;
    auto w=Create();
    bluetooth=false;
    Up(w);
    CHECK(AicEngineOrder(w,AicOrderStop)==STATUS_SUCCESS);
    Up(w);
    Destroy(w);
    std::lock_guard<std::mutex> l(wire.Lock);
    wire.On=false;
    // Without the empty transfers that end one of whole packets.
    std::vector<std::string> frames;
    for(auto &f:wire.Frames)if(f.size()>=32)frames.push_back(f);
    int starts=0,requests=0;
    for(size_t i=0;i<frames.size();++i) {
        if(frames[i].compare(16,4,"0200")==0) {
            ++starts;
            CHECK(i+1<frames.size() && frames[i+1].compare(16,4,"6500")==0 &&
                frames[i+1].compare(32,6,"010001")==0);
        }
        requests+=frames[i].compare(16,4,"6500")==0;
    }
    CHECK(starts==2 && requests==2);
}
static AIC_WIFI *CreateDirectDevice()
{
    auto w=Create(AIC_MODE_HT|AIC_MODE_VHT,0,{0xa69c,0x8d81,0,FALSE,FALSE},true);
    Up(w);
    CHECK(AicDirectUsable(w) && AicCreateDirect(w,nullptr)==STATUS_SUCCESS && w->Direct.PortId==2);
    std::lock_guard<std::mutex> l(p2p.Lock);
    CHECK(p2p.Vifs==2 && !memcmp(p2p.Macs[2].data(),deviceMac,6) && !p2p.Macs[2][6]);
    w->GroupListenMs=100;
    return w;
}
static void Listen(AIC_WIFI *w,WDI_P2P_LISTEN_STATE state)
{
    auto r=Request(WDI_SET_P2P_LISTEN_STATE,2);
    r->Listen.ListenState=state;
    CHECK(Completed(Submit(w,r))==STATUS_SUCCESS);
}
static void Advertise(AIC_WIFI *w)
{
    static UINT8 name[]={'t','e','s','t'};
    auto r=Request(WDI_SET_ADVERTISEMENT_INFORMATION,2);
    auto &p=r->Advertise;
    p.Optional.AdditionalIEs_IsPresent=p.Optional.DeviceInformation_IsPresent=p.Optional.DeviceCapability_IsPresent=true;
    p.AdditionalIEs.Optional.AdditionalProbeResponseIEs_IsPresent=true;
    p.AdditionalIEs.Optional.AdditionalProbeRequestDefaultIEs_IsPresent=true;
    p.AdditionalIEs.AdditionalProbeResponseIEs.SimpleAssign(const_cast<UINT8 *>(wsc),sizeof(wsc));
    p.AdditionalIEs.AdditionalProbeRequestDefaultIEs.SimpleAssign(const_cast<UINT8 *>(wsc),sizeof(wsc));
    p.AdditionalIEs.Optional.AdditionalBeaconIEs_IsPresent=true;
    p.AdditionalIEs.AdditionalBeaconIEs.SimpleAssign(const_cast<UINT8 *>(wsc),sizeof(wsc));
    p.DeviceInformation.DeviceInfoParameters.ConfigurationMethods=0x188;
    p.DeviceInformation.DeviceInfoParameters.DeviceType={1,{0,0x50,0xf2,4},1};
    p.DeviceInformation.DeviceName.SimpleAssign(name,4);
    p.DeviceCapability.DeviceCapabilityBitmap=0x20;
    CHECK(Completed(Submit(w,r))==STATUS_SUCCESS);
}
static std::vector<UCHAR> PeerFrame(UCHAR type,const UCHAR *to,const std::vector<UCHAR> &body)
{
    std::vector<UCHAR> f={type,0,0,0};
    f.insert(f.end(),to,to+6);
    f.insert(f.end(),peerMac,peerMac+6);
    f.insert(f.end(),to,to+6);
    f.insert(f.end(),{0,0});
    f.insert(f.end(),body.begin(),body.end());
    return f;
}
// Again and again, until it has been heard and has had its effect.
template<class F> static void PeerInsists(USHORT frequency,const std::vector<UCHAR> &frame,F f)
{
    ULONGLONG again=0;
    WaitFor([&]{
        if(AicMilliseconds()>=again && PeerSends(frequency,frame))again=AicMilliseconds()+100;
        return f();
    });
}
static bool SentTo(UCHAR type,USHORT frequency,std::vector<UCHAR> *frame=nullptr)
{
    std::lock_guard<std::mutex> l(p2p.Lock);
    for(auto &f:p2p.Frames) {
        if(f.Bytes[0]!=type || f.Frequency!=frequency)continue;
        if(frame)*frame=f.Bytes;
        return true;
    }
    return false;
}
static aic_p2p_info Read(const std::vector<UCHAR> &frame)
{
    static UINT8 scratch[1024];
    aic_p2p_info info;
    CHECK(aic_p2p_get_action(&info,frame.data()+24,frame.size()-24,nullptr,nullptr,scratch,sizeof(scratch)));
    return info;
}
// The peer's side of a negotiation; channels: its list of them.
static std::vector<UCHAR> PeerRequest(std::vector<UCHAR> channels,UCHAR dialog)
{
    aic_p2p_info i={};
    UINT8 body[512];
    i.subtype=AIC_P2P_GO_REQUEST;
    i.dialog_token=dialog;
    i.present=1u<<AIC_P2P_CAPABILITY|1u<<AIC_P2P_GO_INTENT|1u<<AIC_P2P_CONFIG_TIMEOUT|1u<<AIC_P2P_LISTEN_CHANNEL|
        1u<<AIC_P2P_INTERFACE_ADDRESS|1u<<AIC_P2P_CHANNEL_LIST|1u<<AIC_P2P_DEVICE_INFO|1u<<AIC_P2P_OPERATING_CHANNEL;
    i.go_intent=15;
    i.listen=i.operating={{'X','X',4},81,6};
    i.channel_list=channels.data();
    i.channel_list_length=(uint16_t)channels.size();
    memcpy(i.device.address,peerMac,6);
    const size_t n=aic_p2p_put_action(body,sizeof(body),&i,wsc,sizeof(wsc));
    CHECK(n);
    return PeerFrame(0xd0,deviceMac,{body,body+n});
}
struct ANSWER { ACTION Frame; UINT8 Context[2]; };
static ACTION WaitAction(int type)
{
    ACTION a={};
    WaitFor([&]{
        for(auto &i:indications) {
            if(i.Id!=WDI_INDICATION_P2P_ACTION_FRAME_RECEIVED)continue;
            a=Body<ACTION>(i);
            CHECK(i.Port==2 && !i.Transaction);
            if(a.Type==type)return true;
        }
        return false;
    });
    return a;
}
static UINT32 Respond(AIC_WIFI *w,const ACTION &a,
    void (*change)(WDI_TASK_P2P_SEND_RESPONSE_ACTION_FRAME_PARAMETERS &)=nullptr)
{
    auto r=Request(WDI_TASK_P2P_SEND_RESPONSE_ACTION_FRAME,2);
    auto s=std::make_shared<ANSWER>();
    r->Store=s;
    s->Frame=a;
    s->Context[0]=(UINT8)a.Context;
    s->Context[1]=(UINT8)(a.Context>>8);
    auto &p=r->Answer;
    p.Optional.GONegotiationResponseInfo_IsPresent=p.Optional.VendorIEs_IsPresent=true;
    memcpy(p.ResponseParams.PeerDeviceAddress.Address,a.Peer,6);
    p.ResponseParams.DialogToken=a.Token;
    p.ResponseParams.SendTimeout=1000;
    p.ResponseParams.PostACKDwellTime=200;
    p.GONegotiationResponseInfo.ResponseParams.GOConfigTimeout=1000;
    memcpy(p.GONegotiationResponseInfo.ResponseParams.IntendedInterfaceAddress.Address,clientMac,6);
    p.PrecedingFrameInformation.FrameIEs.SimpleAssign(s->Frame.Bytes,a.Length);
    p.PrecedingFrameInformation.DeviceContext.SimpleAssign(s->Context,2);
    p.PrecedingFrameInformation.Optional.DeviceContext_IsPresent=true;
    p.VendorIEs.SimpleAssign(const_cast<UINT8 *>(wsc),sizeof(wsc));
    if(change)change(p);
    return Submit(w,r);
}
static UINT32 Ask(AIC_WIFI *w,UINT32 channel,UINT32 timeout,WDI_P2P_ACTION_FRAME_TYPE type=WDI_P2P_ACTION_FRAME_GO_NEGOTIATION_REQUEST)
{
    auto r=Request(WDI_TASK_P2P_SEND_REQUEST_ACTION_FRAME,2);
    auto &p=r->Ask;
    static UINT8 group[]={'D','I','R','E','C','T','-','x','y'};
    p.RequestParams.RequestFrameType=type;
    p.Optional.GONegotiationRequestInfo_IsPresent=p.Optional.InvitationRequestInfo_IsPresent=
        p.Optional.ProvisionDiscoveryRequestInfo_IsPresent=p.Optional.VendorIEs_IsPresent=true;
    memcpy(p.RequestParams.PeerDeviceAddress.Address,peerMac,6);
    p.RequestParams.DialogToken=9;
    p.RequestParams.SendTimeout=timeout;
    p.RequestParams.PostACKDwellTime=100;
    p.InvitationRequestInfo.GroupID.GroupSSID.SimpleAssign(group,9);
    p.DeviceDescriptor.ChannelInfo={channel,channel<15?WDI_BAND_ID_2400:WDI_BAND_ID_5000};
    p.VendorIEs.SimpleAssign(const_cast<UINT8 *>(wsc),sizeof(wsc));
    return Submit(w,r);
}
static UINT32 Discover(AIC_WIFI *w,WDI_P2P_DISCOVER_TYPE type,UINT8 rounds)
{
    auto r=Request(WDI_TASK_P2P_DISCOVER,2);
    r->Discover.DiscoverMode.DiscoveryType=type;
    r->Discover.DiscoverMode.ScanRepeatCount=rounds;
    return Submit(w,r);
}
static void Abort(AIC_WIFI *w,USHORT id,UINT32 task,USHORT port)
{
    auto a=Request(WDI_ABORT_TASK,port);
    a->Abort.CancelParameters={id,task};
    CHECK(Completed(Submit(w,a))==STATUS_SUCCESS);
}
static void Switch(AIC_WIFI *w,bool on)
{
    auto r=Request(WDI_TASK_SET_RADIO_STATE);
    r->Radio=on;
    CHECK(Ended(Submit(w,r))==NDIS_STATUS_SUCCESS);
}
static void WaitScans(int n) { WaitFor([&]{ return firmware.Scans>=n; }); }
static AIC_FRAME_VALUES LastFrame(const char *why)
{
    std::lock_guard<std::mutex> l(told.Lock);
    CHECK(!told.Requests.empty() && told.Requests.back().first==why);
    return told.Requests.back().second;
}
static std::vector<UCHAR> LastSent()
{
    std::lock_guard<std::mutex> l(p2p.Lock);
    CHECK(!p2p.Frames.empty());
    return p2p.Frames.back().Bytes;
}
// Answers with more or less in them than the one above. a: heard on 2437.
static void TestAnswers(AIC_WIFI *w,const ACTION &a)
{
    // The system asks for the token of its next request.
    for(UINT8 last=0,i=0;i<3;++i) {
        TOKEN t;
        auto r=Request(WDI_GET_NEXT_ACTION_FRAME_DIALOG_TOKEN,2);
        CHECK(Completed(Submit(w,r))==STATUS_SUCCESS && r->Reply.size()==sizeof(t));
        memcpy(&t,r->Reply.data(),sizeof(t));
        CHECK(t.Token==(UINT8)(last+1));
        last=t.Token;
    }
    using MESSAGE=WDI_TASK_P2P_SEND_RESPONSE_ACTION_FRAME_PARAMETERS;
    static UINT8 name[]={'D','I','R','E','C','T','-','a','b'};
    // To a provision discovery request: the system has nothing to add to it.
    const auto plain=[](MESSAGE &p) {
        p.ResponseParams.ResponseFrameType=WDI_P2P_ACTION_FRAME_PROVISION_DISCOVERY_RESPONSE;
        p.Optional.GONegotiationResponseInfo_IsPresent=false;
    };
    CHECK(Ended(Respond(w,a,plain))==NDIS_STATUS_SUCCESS);
    auto frame=LastSent();
    const UCHAR head[]={4,9,0x50,0x6f,0x9a,9,8,a.Token};
    CHECK(frame.size()==24+8+sizeof(wsc) && !memcmp(&frame[24],head,8) && !memcmp(&frame[32],wsc,sizeof(wsc)));
    CHECK(!memcmp(&frame[4],peerMac,6) && !memcmp(&frame[16],deviceMac,6));
    auto seen=LastFrame("taken");
    CHECK(seen.Type==7 && !seen.Code && seen.Parts==(AIC_FRAME_ELEMENTS|AIC_FRAME_CONTEXT) && seen.Frequency==2437);
    CHECK(seen.Elements==sizeof(wsc) && seen.Before==a.Length && !seen.Attributes);
    // Information without services, and no word where the request was heard.
    CHECK(Ended(Respond(w,a,[](MESSAGE &p) {
        p.ResponseParams.ResponseFrameType=WDI_P2P_ACTION_FRAME_PROVISION_DISCOVERY_RESPONSE;
        p.Optional.GONegotiationResponseInfo_IsPresent=false;
        p.Optional.ProvisionDiscoveryResponseInfo_IsPresent=true;
        p.PrecedingFrameInformation.Optional.DeviceContext_IsPresent=false;
    }))==NDIS_STATUS_SUCCESS);
    CHECK(LastSent()[24+6]==8);
    seen=LastFrame("taken");
    CHECK(seen.Parts==(AIC_FRAME_ELEMENTS|AIC_FRAME_PROVISION) && seen.Frequency==2437);
    CHECK(Completed(Respond(w,a,[](MESSAGE &p) {
        p.ResponseParams.ResponseFrameType=WDI_P2P_ACTION_FRAME_PROVISION_DISCOVERY_RESPONSE;
        p.Optional.ProvisionDiscoveryResponseInfo_IsPresent=true;
        p.ProvisionDiscoveryResponseInfo.Optional.ServiceAttributes_IsPresent=true;
    }))==STATUS_NOT_SUPPORTED);
    LastFrame("services");
    // The others cannot do without theirs.
    CHECK(Completed(Respond(w,a,[](MESSAGE &p) { p.Optional.GONegotiationResponseInfo_IsPresent=false; }))==
        STATUS_INVALID_PARAMETER);
    CHECK(LastFrame("no information").Type==WDI_P2P_ACTION_FRAME_GO_NEGOTIATION_RESPONSE);
    CHECK(Completed(Respond(w,a,[](MESSAGE &p) { p.ResponseParams.DialogToken=0; }))==STATUS_INVALID_PARAMETER);
    LastFrame("attributes missing or too long");
    // The owner names the group and its channel, in the answer and in the confirmation.
    CHECK(Ended(Respond(w,a,[](MESSAGE &p) {
        p.GONegotiationResponseInfo.Optional.GroupID_IsPresent=true;
        p.GONegotiationResponseInfo.GroupID.GroupSSID.SimpleAssign(name,9);
    }))==NDIS_STATUS_SUCCESS);
    frame=LastSent();
    auto info=Read(frame);
    CHECK(info.subtype==AIC_P2P_GO_RESPONSE && info.present&1u<<AIC_P2P_GROUP_ID && info.group.ssid.length==9);
    CHECK(info.present&1u<<AIC_P2P_OPERATING_CHANNEL && info.operating.operating_class==81 && info.operating.number==6);
    CHECK(Ended(Respond(w,a,[](MESSAGE &p) {
        p.ResponseParams.ResponseFrameType=WDI_P2P_ACTION_FRAME_GO_NEGOTIATION_CONFIRM;
        p.Optional.GONegotiationConfirmationInfo_IsPresent=true;
        p.GONegotiationConfirmationInfo.Optional.GroupID_IsPresent=true;
        p.GONegotiationConfirmationInfo.GroupID.GroupSSID.SimpleAssign(name,9);
    }))==NDIS_STATUS_SUCCESS);
    frame=LastSent();
    info=Read(frame);
    CHECK(info.subtype==AIC_P2P_GO_CONFIRMATION && info.operating.number==6 && info.group.ssid.length==9);
}
static void TestNoWep()
{
    CLOCK clock;
    auto w=Create();
    Up(w);
    const std::vector<UINT8> setup={221,9,0,0x50,0xf2,4,0x10,0x4a,0,1,0x10};
    for(auto cipher:{WDI_CIPHER_ALGO_WEP,WDI_CIPHER_ALGO_WEP40,WDI_CIPHER_ALGO_WEP104})NoWep(w,setup,cipher);
    // And it can join another one at once.
    Join(w,true,1);
    Leave(w);
    Destroy(w);
}
// While the device visits a channel, the station waits as long as that takes.
static void TestDirectAway()
{
    CLOCK clock;
    auto w=CreateDirectDevice();
    Join(w,true,2);
    { std::lock_guard<std::mutex> l(p2p.Lock); p2p.Context=4; }
    {
        std::lock_guard<std::mutex> l(told.Lock);
        told.Stays.clear();
    }
    const unsigned missed=dropped;
    Listen(w,WDI_P2P_LISTEN_STATE_HIGH_AVAILABILITY);
    // 500 ms each, and the way back is not reported. On a busy machine the message
    // may come after the stay.
    ULONGLONG away=0;
    for(int i=0;i<40 && away<700;++i) {
        WaitFor([&]{
            std::lock_guard<std::mutex> l(told.Lock);
            return !told.Stays.empty() && told.Stays.back().Report.event==AIC_P2P_STAY_BEGINS;
        });
        const unsigned late=resumed;
        const ULONGLONG left=AicMilliseconds();
        Reply(AIC_MM_CHANNEL_PRE_SWITCH_IND,{1});
        WaitFor([&]{ return resumed!=late; });
        away=AicMilliseconds()-left;
    }
    CHECK(away>=700);
    Listen(w,WDI_P2P_LISTEN_STATE_OFF);
    Reply(AIC_MM_CHANNEL_PRE_SWITCH_IND,{4});
    // The station is where no group of ours may be: not the channel to offer.
    { std::lock_guard<std::mutex> l(p2p.Lock); p2p.Listens=2412; }
    CHECK(Ended(Ask(w,1,2000))==NDIS_STATUS_SUCCESS && w->Port->Link.Frequency==5180);
    CHECK(Read(LastSent()).operating.number==6);
    // Where one may be, that is the wish, and the only channel if the peer has it, too.
    {
        const auto asked=[&](std::vector<UCHAR> channels,UCHAR token) {
            { std::lock_guard<std::mutex> l(p2p.Lock); p2p.Listens=2437; }
            Listen(w,WDI_P2P_LISTEN_STATE_HIGH_AVAILABILITY);
            Forget();
            PeerInsists(2437,PeerRequest(std::move(channels),token),[]{
                for(auto &i:indications)if(i.Id==WDI_INDICATION_P2P_ACTION_FRAME_RECEIVED)return true;
                return false;
            });
            const ACTION a=WaitAction(WDI_P2P_ACTION_FRAME_GO_NEGOTIATION_REQUEST);
            Listen(w,WDI_P2P_LISTEN_STATE_OFF);
            return a;
        };
        const auto listed=[](const aic_p2p_info &i) { return std::vector<UCHAR>(i.channel_list,i.channel_list+i.channel_list_length); };
        const std::vector<UCHAR> only={'X','X',4,115,1,36},common={'X','X',4,81,1,6,115,2,36,40},far={'X','X',4,81,1,6,115,1,40};
        const auto wish=[&]{
            { std::lock_guard<std::mutex> l(p2p.Lock); p2p.Listens=2412; }
            CHECK(Ended(Ask(w,1,2000))==NDIS_STATUS_SUCCESS);
            return Read(LastSent());
        };
        const auto answer=[&](const ACTION &a) {
            CHECK(Ended(Respond(w,a))==NDIS_STATUS_SUCCESS);
            return Read(LastSent());
        };
        w->GroupOnLink=2;
        auto i=wish();
        CHECK(i.operating.number==36 && i.operating.operating_class==115 && listed(i).size()>only.size());
        ACTION a=asked(common,81);
        CHECK(listed(answer(a))==only);
        i=wish();
        CHECK(i.operating.number==36 && listed(i)==only);
        a=asked(far,82);
        CHECK(listed(answer(a))==far);
        i=wish();
        CHECK(i.operating.number==36 && listed(i).size()>only.size());
        // Not without leave.
        w->GroupOnLink=0;
        a=asked(common,83);
        CHECK(listed(answer(a))==common);
        i=wish();
        CHECK(i.operating.number==6 && listed(i).size()>only.size());
    }
    // One in a scan is shorter.
    const unsigned late=resumed;
    const ULONGLONG again=AicMilliseconds();
    Reply(AIC_MM_CHANNEL_PRE_SWITCH_IND,{1});
    WaitFor([&]{ return resumed!=late; });
    CHECK(AicMilliseconds()-again>=300 && dropped==missed);
    { std::lock_guard<std::mutex> l(p2p.Lock); p2p.Context=0; }
    Listen(w,WDI_P2P_LISTEN_STATE_OFF);
    Leave(w);
    Destroy(w);
}
static void TestDirectDevice()
{
    CLOCK clock;
    auto w=CreateDirectDevice();
    // Found while it listens, and only as what it is.
    const auto probe=PeerFrame(0x40,(const UCHAR *)"\xff\xff\xff\xff\xff\xff",{0,7,'D','I','R','E','C','T','-',1,1,0x8c,
        221,9,0x50,0x6f,0x9a,9,2,2,0,0x25,0});
    Advertise(w);
    Listen(w,WDI_P2P_LISTEN_STATE_HIGH_AVAILABILITY);
    std::vector<UCHAR> frame;
    PeerInsists(2437,probe,[&]{ return SentTo(0x50,2437,&frame); });
    {
        UINT8 scratch[1024];
        aic_p2p_info info;
        CHECK(!memcmp(&frame[4],peerMac,6) && frame.size()>36+7+2);
        CHECK(aic_p2p_get_elements(&info,&frame[36],frame.size()-36,scratch,sizeof(scratch)));
        CHECK(info.device_capability==0x24 && info.device.config_methods==0x188);
        const UINT8 type[8]={0,1,0,0x50,0xf2,4,0,1};
        CHECK(!memcmp(info.device.type,type,8) && info.device.name_length==4 && !memcmp(info.device.address,deviceMac,6));
        CHECK(AicSetupElements(&frame[36],(ULONG)frame.size()-36));
    }
    // The peer asks; the answer needs three attempts.
    Setup([]{});
    PeerInsists(2437,PeerRequest({'X','X',4,81,2,1,6,115,1,40},77),[]{
        for(auto &i:indications)if(i.Id==WDI_INDICATION_P2P_ACTION_FRAME_RECEIVED)return true;
        return false;
    });
    ACTION a=WaitAction(WDI_P2P_ACTION_FRAME_GO_NEGOTIATION_REQUEST);
    CHECK(a.Token==77 && a.Context==2437 && !memcmp(a.Peer,peerMac,6));
    {
        std::lock_guard<std::mutex> l(told.Lock);
        const auto &h=told.Actions.back();
        CHECK(h.Subtype==AIC_P2P_GO_REQUEST && h.Token==77 && h.Frequency==2437 && !strcmp(h.To,"device") && !h.Result);
    }
    CHECK(Completed(Submit(w,Request(WDI_SET_LOCATION_PRIVACY,2)))==STATUS_SUCCESS);
    {
        std::lock_guard<std::mutex> l(p2p.Lock);
        p2p.Listens=2437;
        p2p.Unheard=2;
        p2p.Frames.clear();
    }
    UINT32 task=Respond(w,a);
    CHECK(Ended(task)==NDIS_STATUS_SUCCESS);
    {
        std::lock_guard<std::mutex> l(p2p.Lock);
        CHECK(p2p.Frames.size()>=3 && !p2p.Unheard);
        frame=p2p.Frames.back().Bytes;
    }
    auto info=Read(frame);
    const UINT8 common[]={'X','X',4,81,2,1,6,115,1,40};
    CHECK(info.subtype==AIC_P2P_GO_RESPONSE && info.dialog_token==77 && !info.status && info.go_timeout==100);
    CHECK(info.channel_list_length==sizeof(common) && !memcmp(info.channel_list,common,sizeof(common)));
    {
        std::lock_guard<std::mutex> l(guard);
        for(auto &i:indications) {
            if(i.Transaction!=task)continue;
            const auto sent=Body<ACTION>(i);
            CHECK(sent.Token==77 && sent.Length==frame.size()-32 && !memcmp(sent.Bytes,&frame[32],sent.Length));
        }
    }
    // Nothing in common: that is what the answer says.
    Forget();
    PeerInsists(2437,PeerRequest({'X','X',4,81,1,14},78),[]{
        for(auto &i:indications)if(i.Id==WDI_INDICATION_P2P_ACTION_FRAME_RECEIVED)return true;
        return false;
    });
    CHECK(Ended(Respond(w,WaitAction(WDI_P2P_ACTION_FRAME_GO_NEGOTIATION_REQUEST)))==NDIS_STATUS_SUCCESS);
    {
        std::lock_guard<std::mutex> l(p2p.Lock);
        frame=p2p.Frames.back().Bytes;
    }
    CHECK(Read(frame).status==7);
    TestAnswers(w,a);
    // We ask, on the peer's channel; it is there, then it is not.
    Listen(w,WDI_P2P_LISTEN_STATE_OFF);
    for(auto type:{WDI_P2P_ACTION_FRAME_GO_NEGOTIATION_REQUEST,WDI_P2P_ACTION_FRAME_INVITATION_REQUEST,
        WDI_P2P_ACTION_FRAME_PROVISION_DISCOVERY_REQUEST}) {
        {
            std::lock_guard<std::mutex> l(p2p.Lock);
            p2p.Listens=2412;
            p2p.Refusals=1;
        }
        CHECK(Ended(Ask(w,1,2000,type))==NDIS_STATUS_SUCCESS);
        std::lock_guard<std::mutex> l(p2p.Lock);
        CHECK(p2p.Frames.back().Frequency==2412 && Read(p2p.Frames.back().Bytes).dialog_token==9);
    }
    CHECK(Completed(Ask(w,14,500))==STATUS_NOT_SUPPORTED); // listening only
    task=Ask(w,11,400);
    CHECK(Completed(task)==STATUS_SUCCESS && Completed(Ask(w,11,400))==STATUS_DEVICE_BUSY);
    CHECK(Ended(task)==NDIS_STATUS_FAILURE);
    task=Ask(w,11,60000);
    CHECK(Completed(task)==STATUS_SUCCESS);
    Abort(w,WDI_TASK_P2P_SEND_REQUEST_ACTION_FRAME,task,2);
    CHECK(Ended(task)==ABORTED && Completed(Ask(w,11,400))==STATUS_DEVICE_BUSY); // the first one is still there
    CHECK(!deviceFailed);
    Destroy(w);
}
static void TestDirectSearch()
{
    CLOCK clock;
    auto w=CreateDirectDevice();
    Advertise(w);
    p2p.Near=true;
    CHECK(Ended(Discover(w,WDI_P2P_DISCOVER_TYPE_SCAN_ONLY,2))==NDIS_STATUS_SUCCESS);
    CHECK(firmware.Scans==2);
    {
        std::lock_guard<std::mutex> l(guard);
        int found=0;
        for(auto &i:indications) {
            if(i.Id!=WDI_INDICATION_BSS_ENTRY_LIST)continue;
            CHECK(i.Port==2 && i.Body.size()==sizeof(NETWORK) && !memcmp(i.Body.data(),peerMac,6));
            ++found;
        }
        CHECK(found==2);
    }
    {
        std::lock_guard<std::mutex> l(p2p.Lock);
        CHECK(p2p.Scan[366]==2 && p2p.Scan[369]==1);
        CHECK(std::search(p2p.ScanElements.begin(),p2p.ScanElements.end(),wsc,wsc+sizeof(wsc))!=p2p.ScanElements.end());
        CHECK(std::search(p2p.ScanElements.begin(),p2p.ScanElements.end(),(const UCHAR *)"\xdd\x11\x50\x6f\x9a\x09",
            (const UCHAR *)"\xdd\x11\x50\x6f\x9a\x09"+6)!=p2p.ScanElements.end());
    }
    // The station's scan goes first, and the search ends all the same.
    Forget();
    firmware.HoldScan=true;
    UINT32 search=Discover(w,WDI_P2P_DISCOVER_TYPE_FIND_ONLY,2);
    WaitScans(3);
    firmware.HoldScan=false;
    const UINT32 scan=Submit(w,Request(WDI_TASK_SCAN)),second=Submit(w,Request(WDI_TASK_SCAN));
    CHECK(Ended(scan)==NDIS_STATUS_SUCCESS);
    const NTSTATUS refused=Completed(second);
    CHECK(refused==STATUS_DEVICE_BUSY || NT_SUCCESS(refused));
    CHECK(Ended(search)==NDIS_STATUS_SUCCESS);
    {
        std::lock_guard<std::mutex> l(guard);
        size_t networks=0;
        for(auto &i:indications)
            if(i.Id==WDI_INDICATION_BSS_ENTRY_LIST && i.Port==1)networks+=i.Body.size()/sizeof(NETWORK);
        CHECK(networks>=40);
    }
    // Aborts: of the search, of a scan that still waits for it, by a reset, by
    // the radio.
    for(int how=0;how<4;++how) {
        firmware.HoldScan=true;
        const int before=firmware.Scans;
        search=Discover(w,WDI_P2P_DISCOVER_TYPE_AUTO,0);
        CHECK(Completed(search)==STATUS_SUCCESS);
        WaitScans(before+1);
        CHECK(Completed(Discover(w,WDI_P2P_DISCOVER_TYPE_AUTO,1))==STATUS_DEVICE_BUSY);
        if(how<2)Abort(w,WDI_TASK_P2P_DISCOVER,search,2);
        else if(how==2)CHECK(Ended(Submit(w,Request(WDI_TASK_DOT11_RESET,2)))==NDIS_STATUS_SUCCESS);
        else Switch(w,false);
        CHECK(Ended(search)==ABORTED);
    }
    CHECK(Completed(Discover(w,WDI_P2P_DISCOVER_TYPE_AUTO,1))==STATUS_INVALID_DEVICE_STATE);
    // Asked for without the radio, done with it.
    Listen(w,WDI_P2P_LISTEN_STATE_AUTOMATIC_AVAILABILITY);
    Switch(w,true);
    const auto listens=[]{
        std::lock_guard<std::mutex> l(p2p.Lock);
        return p2p.On && p2p.Frequency==2437;
    };
    WaitFor(listens);
    // A stop in the middle of a search; afterwards it is there again, and listens.
    for(int i=0;i<6;++i) {
        firmware.HoldScan=i%2;
        const int before=firmware.Scans;
        search=Discover(w,WDI_P2P_DISCOVER_TYPE_AUTO,0);
        if(i%3)WaitScans(before+1);
        CHECK(AicEngineOrder(w,AicOrderStop)==STATUS_SUCCESS && w->Phase==AicDown);
        if(NT_SUCCESS(Completed(search)))CHECK(Ended(search)==ABORTED);
        Up(w);
    }
    WaitFor(listens);
    CHECK(!deviceFailed);
    Destroy(w);
    // A firmware without room for it.
    w=Create(AIC_MODE_HT|AIC_MODE_VHT,0,{0xa69c,0x8d81,0,FALSE,FALSE},true);
    p2p.Refuse=2;
    Up(w);
    CHECK(!AicDirectUsable(w) && AicCreateDirect(w,nullptr)==STATUS_NOT_SUPPORTED);
    CHECK(Completed(Discover(w,WDI_P2P_DISCOVER_TYPE_AUTO,1))==STATUS_DEVICE_NOT_READY);
    CHECK(Ended(Submit(w,Request(WDI_TASK_SCAN)))==NDIS_STATUS_SUCCESS);
    CHECK(!deviceFailed);
    Destroy(w);
}
// Being found: listening goes on without any search, and says what it has seen.
static size_t ToldStays()
{
    std::lock_guard<std::mutex> l(told.Lock);
    return told.Stays.size();
}
// Until n more stays have ended, while somebody searches now and then.
static void FoundAgain(const std::vector<UCHAR> &probe,int n)
{
    size_t seen=ToldStays(),sent=0;
    int ended=0;
    bool open=false;
    ULONG answers=0,probes=0,all=0,acknowledged=0;
    ULONGLONG again=0;
    WaitFor([&]{
        if(AicMilliseconds()>=again && PeerSends(2437,probe)) {
            ++sent;
            again=AicMilliseconds()+120;
        }
        std::lock_guard<std::mutex> l(told.Lock);
        for(;seen<told.Stays.size();++seen) {
            const auto &s=told.Stays[seen];
            const auto &r=s.Report;
            CHECK(r.purpose==AIC_P2P_FOR_AVAILABILITY && r.frequency==2437 && !r.status && !r.mute && !s.Lost);
            CHECK(r.asked_ms==500 && r.there);
            all+=s.Probes;
            if(r.event==AIC_P2P_STAY_BEGINS) {
                // A frame may come before the message about the radio.
                CHECK(!open);
                open=true;
                continue;
            }
            CHECK(r.event==AIC_P2P_STAY_ENDED && r.answers<=r.probes && r.acknowledged+r.unacknowledged<=r.answers);
            ended+=open;
            open=false;
            answers+=r.answers;
            probes+=r.probes;
            acknowledged+=r.acknowledged;
        }
        return ended>=n;
    });
    CHECK(sent && probes && answers && all>=probes);
    CHECK((acknowledged!=0)==!p2p.Quiet);
}
static void TestDirectFound()
{
    CLOCK clock;
    auto w=CreateDirectDevice();
    // Some append a few bytes that are no element.
    const auto probe=PeerFrame(0x40,(const UCHAR *)"\xff\xff\xff\xff\xff\xff",{0,7,'D','I','R','E','C','T','-',1,1,0x8c,
        221,9,0x50,0x6f,0x9a,9,2,2,0,0x25,0, 0,0,0});
    Advertise(w);
    {
        std::lock_guard<std::mutex> l(told.Lock);
        CHECK(told.Elements["response"]==(AIC_P2P_HAS_WSC|AIC_P2P_HAS_P2P|AIC_P2P_HAS_CAPABILITY|AIC_P2P_HAS_DEVICE));
        told.Stays.clear();
        told.Searches.clear();
    }
    { std::lock_guard<std::mutex> l(p2p.Lock); p2p.Listens=2437; }
    Listen(w,WDI_P2P_LISTEN_STATE_HIGH_AVAILABILITY);
    FoundAgain(probe,8);
    // Any number may stand in the message about the radio.
    { std::lock_guard<std::mutex> l(p2p.Lock); p2p.Context=7; }
    FoundAgain(probe,4);
    // Nor does it depend on the reports of the firmware about our answers.
    { std::lock_guard<std::mutex> l(p2p.Lock); p2p.Quiet=true; }
    WaitFor([n=ToldStays()]{ return ToldStays()>=n+3; });
    FoundAgain(probe,8);
    // A search in between: devices first, then the groups. It listens then, too.
    { std::lock_guard<std::mutex> l(p2p.Lock); p2p.Near=true; p2p.Quiet=false; p2p.Searches.clear(); }
    CHECK(Ended(Discover(w,WDI_P2P_DISCOVER_TYPE_AUTO,1))==NDIS_STATUS_SUCCESS);
    {
        std::lock_guard<std::mutex> l(told.Lock);
        CHECK(told.Elements["request"]==(AIC_P2P_HAS_WSC|AIC_P2P_HAS_P2P|AIC_P2P_HAS_CAPABILITY|AIC_P2P_HAS_LISTEN));
        CHECK(told.Searches.size()>=3);
        for(size_t i=0;i<told.Searches.size();++i) {
            const auto &s=told.Searches[i];
            const bool last=i+1==told.Searches.size();
            CHECK(!s.Find==last && (s.Channels==3)==!last && s.Heard>s.Direct && s.Direct==1 && s.Devices==1 && s.Networks==1);
        }
        bool listened=false;
        for(auto &s:told.Stays)listened|=s.Report.purpose==AIC_P2P_FOR_DISCOVERY && s.Report.there;
        CHECK(listened);
        std::lock_guard<std::mutex> m(p2p.Lock);
        CHECK(p2p.Searches.size()==told.Searches.size() && (p2p.Searches[0]==std::vector<USHORT>{2412,2437,2462}));
        CHECK(p2p.Searches.back().size()>13);
    }
    // Back to being found alone.
    WaitFor([]{
        std::lock_guard<std::mutex> l(told.Lock);
        const auto &r=told.Stays.back().Report;
        return r.purpose==AIC_P2P_FOR_AVAILABILITY && r.event==AIC_P2P_STAY_ENDED;
    });
    FoundAgain(probe,3);
    // The message about the radio does not come: a frame shows that it is there.
    WaitFor([]{
        std::lock_guard<std::mutex> l(p2p.Lock);
        if(!p2p.Staying)p2p.Lost=true;
        return p2p.Lost;
    });
    const size_t before=ToldStays();
    PeerInsists(2437,probe,[&]{
        std::lock_guard<std::mutex> l(told.Lock);
        for(size_t i=before;i<told.Stays.size();++i)
            if(told.Stays[i].Report.implied && told.Stays[i].Report.answers)return true;
        return false;
    });
    CHECK(!deviceFailed);
    Destroy(w);
}
static UINT32 Mode(AIC_WIFI *w,UINT32 mode,USHORT port=3)
{
    auto r=Request(WDI_TASK_CHANGE_OPERATION_MODE,port);
    r->Mode.OperationMode=mode;
    return Submit(w,r);
}
static void WaitClient(bool there)
{
    WaitFor([&]{
        std::lock_guard<std::mutex> l(p2p.Lock);
        return (p2p.Macs.count(3)!=0)==there;
    });
}
static void TestGroup()
{
    CLOCK clock;
    auto w=CreateDirectDevice();
    NETADAPTER_INIT init={};
    init.Type=WIFI_ADAPTER_WIFI_DIRECT_ROLE;
    CHECK(AicCreateAdapter(w,&init)==STATUS_SUCCESS && w->Port[1].PortId==3);
    CHECK(Ended(Mode(w,WDI_OPERATION_MODE_P2P_DEVICE,2))==NDIS_STATUS_SUCCESS);
    CHECK(Completed(Mode(w,WDI_OPERATION_MODE_P2P_GO,1))==STATUS_NOT_SUPPORTED);
    CHECK(Ended(Mode(w,WDI_OPERATION_MODE_P2P_CLIENT))==NDIS_STATUS_SUCCESS);
    {
        std::lock_guard<std::mutex> l(p2p.Lock);
        CHECK(!memcmp(p2p.Macs.at(3).data(),clientMac,6) && p2p.Macs[3][6]==1);
    }
    CHECK(Ended(Mode(w,WDI_OPERATION_MODE_P2P_CLIENT))==NDIS_STATUS_SUCCESS); // as it is
    // The station has a link of its own all the time.
    Join(w,true,2);
    {
        GROUP group;
        // The setup: open, although the network is not.
        Forget();
        auto r=Connect(true,{1});
        auto s=std::static_pointer_cast<STORE>(r->Store);
        s->Auth=WDI_AUTH_ALGO_80211_OPEN;
        s->Unicast=WDI_CIPHER_ALGO_NONE;
        r->Connect.ConnectParameters.AssociationRequestVendorIE.SimpleAssign(const_cast<UINT8 *>(wsc),sizeof(wsc));
        r->Connect.ConnectParameters.Optional.AssociationRequestVendorIE_IsPresent=true;
        Forget();
        CHECK(Ended(Submit(w,r))==NDIS_STATUS_SUCCESS);
        CHECK(Count(WDI_INDICATION_P2P_GROUP_OPERATING_CHANNEL)==1); // before the end of the task
        Setup([]{
            CHECK(!air.Protected && AicSetupElements(air.Elements.data(),(ULONG)air.Elements.size()));
            UINT8 scratch[256];
            aic_p2p_info info;
            CHECK(aic_p2p_get_elements(&info,air.Elements.data(),air.Elements.size(),scratch,sizeof(scratch)));
            CHECK(!memcmp(info.device.address,deviceMac,6));
        });
        WaitFor([]{
            for(auto &i:indications) {
                if(i.Id!=WDI_INDICATION_P2P_GROUP_OPERATING_CHANNEL)continue;
                UINT32 v[2];
                memcpy(v,i.Body.data(),sizeof(v));
                CHECK(i.Port==3 && v[0]==81 && v[1]==6);
                return true;
            }
            return false;
        });
        CHECK(!memcmp(Leave(w).Bssid,"\x02\0\0\0\x01\x01",6));
        // The same when the system calls it WEP, but only for the setup.
        NoWep(w,{wsc,wsc+sizeof(wsc)},WDI_CIPHER_ALGO_WEP);
        for(auto cipher:{WDI_CIPHER_ALGO_WEP,WDI_CIPHER_ALGO_WEP40,WDI_CIPHER_ALGO_WEP104}) {
            r=Connect(true,{1});
            s=std::static_pointer_cast<STORE>(r->Store);
            s->Auth=WDI_AUTH_ALGO_80211_OPEN;
            s->Unicast=cipher;
            r->Connect.ConnectParameters.AssociationRequestVendorIE.SimpleAssign(const_cast<UINT8 *>(wsc),sizeof(wsc));
            r->Connect.ConnectParameters.Optional.AssociationRequestVendorIE_IsPresent=true;
            Forget();
            CHECK(Ended(Submit(w,r))==NDIS_STATUS_SUCCESS);
            CHECK(All<ASSOCIATION>(WDI_INDICATION_ASSOCIATION_RESULT).back().Cipher==cipher);
            Setup([]{ CHECK(!air.Protected); });
            Leave(w);
        }
        // And then for good.
        Join(w,true,1);
        Exchange(w,1,false);
        CHECK(Statistics(w).Peers==2);
    }
    Exchange(w,2,false); // the station's
    {
        GROUP group;
        // The owner sends us away. The station does not notice.
        Forget();
        Setup([]{ Farewell(3); });
        WaitFor([]{
            for(auto &i:indications)if(i.Id==WDI_INDICATION_DISASSOCIATION)return i.Port==3;
            return false;
        });
        // A scan of the station is in the way.
        firmware.HoldScan=true;
        const int before=firmware.Scans;
        auto scan=Request(WDI_TASK_SCAN,1);
        const UINT32 waits=Submit(w,scan);
        WaitScans(before+1);
        Join(w,true,1);
        CHECK(Ended(waits)==ABORTED);
        firmware.HoldScan=false;
        // Abort of an attempt; a scan is refused as long as it lasts.
        Leave(w);
        Setup([]{ air.Hold=true; });
        const UINT32 task=Submit(w,Connect(true,{1}));
        CHECK(Completed(task)==STATUS_SUCCESS);
        CHECK(Completed(Submit(w,Request(WDI_TASK_SCAN,1)))==STATUS_DEVICE_BUSY);
        Abort(w,WDI_TASK_CONNECT,task,3);
        CHECK(Ended(task)==ABORTED);
        Setup([]{ air.Hold=false; });
        Join(w,true,1);
    }
    // The interface goes with the mode, and with the link.
    CHECK(Ended(Mode(w,WDI_OPERATION_MODE_STA))==NDIS_STATUS_SUCCESS);
    WaitClient(false);
    CHECK(Ended(Mode(w,WDI_OPERATION_MODE_P2P_CLIENT))==NDIS_STATUS_SUCCESS);
    {
        GROUP group;
        CHECK(Ended(Submit(w,Connect(true,{1})))==NDIS_STATUS_SUCCESS);
    }
    // Power: both links end, and the interface comes back.
    CHECK(AicEngineOrder(w,AicOrderStop)==STATUS_SUCCESS && w->Phase==AicDown);
    Up(w);
    WaitClient(true);
    Join(w,true,2);
    // The adapter goes away.
    RemoveAdapter(&w->Port[1]);
    WaitClient(false);
    CHECK(Completed(Mode(w,WDI_OPERATION_MODE_P2P_CLIENT))==STATUS_NOT_SUPPORTED);
    // No room for it: only that is lost.
    CHECK(AicCreateAdapter(w,&init)==STATUS_SUCCESS);
    {
        std::lock_guard<std::mutex> l(p2p.Lock);
        p2p.Refuse=3;
    }
    CHECK(Ended(Mode(w,WDI_OPERATION_MODE_P2P_CLIENT))==NDIS_STATUS_FAILURE);
    Exchange(w,2,false);
    {
        std::lock_guard<std::mutex> l(p2p.Lock);
        p2p.Refuse=0;
        --p2p.Vifs;
    }
    CHECK(Ended(Mode(w,WDI_OPERATION_MODE_P2P_CLIENT))==NDIS_STATUS_SUCCESS);
    {
        GROUP group;
        CHECK(Ended(Submit(w,Connect(true,{1})))==NDIS_STATUS_SUCCESS);
    }
    // The bus breaks with everything in use.
    CHECK(!deviceFailed);
    Forget();
    const UINT32 search=Discover(w,WDI_P2P_DISCOVER_TYPE_AUTO,0);
    CHECK(Completed(search)==STATUS_SUCCESS);
    for(auto p:Pipes())fake_break(p,STATUS_UNSUCCESSFUL);
    WaitFor([]{ return deviceFailed!=0; });
    CHECK(Ended(search)!=NDIS_STATUS_SUCCESS && All<FAREWELL>(WDI_INDICATION_DISASSOCIATION).size()==2);
    Destroy(w);
}
static UINT8 groupName[]="DIRECT-test";
static std::shared_ptr<FAKE_REQUEST> StartGroup(UINT32 channel)
{
    static WDI_AUTH_ALGO psk[]={WDI_AUTH_ALGO_RSNA_PSK};
    static WDI_CIPHER_ALGO ccmp[]={WDI_CIPHER_ALGO_CCMP};
    auto r=Request(WDI_TASK_START_AP,3);
    r->Start.DesiredSSID.SimpleAssign(groupName,11);
    r->Start.AuthenticationAlgorithms.SimpleAssign(psk,1);
    r->Start.UnicastCipherAlgorithms.SimpleAssign(ccmp,1);
    r->Start.MulticastCipherAlgorithms.SimpleAssign(ccmp,1);
    r->Start.Optional.AdvertisedOperatingChannel_IsPresent=channel!=0;
    r->Start.AdvertisedOperatingChannel.ChannelNumber=channel;
    return r;
}
// The user has set a band for the hotspot, and the system insists on it.
static std::shared_ptr<FAKE_REQUEST> StartGroupIn(WDI_BAND_ID band,UINT32 channel=0)
{
    static WDI_AP_BAND_CHANNEL_LIST_CONTAINER bands[2];
    auto &named=bands[band==WDI_BAND_ID_5000];
    auto r=StartGroup(channel);
    named.BandID=band;
    r->Start.Optional.APBandChannelList_IsPresent=true;
    r->Start.APBandChannelList.SimpleAssign(&named,1);
    r->Start.StaticParameters.MustUseSpecifiedChannels=1;
    return r;
}
template<class F> static auto InCell(F f)
{
    std::lock_guard<std::mutex> l(cell.Lock);
    return f();
}
template<class F> static void WaitCell(F f) { WaitFor([&]{ return InCell(f); }); }
// Of the frames that came up, how many have this payload.
static size_t Came(const std::vector<UCHAR> &payload)
{
    std::lock_guard<std::mutex> l(guard);
    size_t n=0;
    for(auto &f:received)n+=f.size()==32+payload.size() && std::equal(payload.begin(),payload.end(),f.begin()+32);
    return n;
}
static std::vector<UCHAR> ToGuest(const UCHAR *to,const std::vector<UCHAR> &payload,unsigned type)
{
    std::vector<UCHAR> f={0x08,2,0,0};
    f.insert(f.end(),to,to+6);
    f.insert(f.end(),clientMac,clientMac+6);
    f.insert(f.end(),clientMac,clientMac+6);
    const UCHAR rest[10]={0,0,0xaa,0xaa,3,0,0,0,(UCHAR)(type>>8),(UCHAR)type};
    f.insert(f.end(),rest,rest+10);
    f.insert(f.end(),payload.begin(),payload.end());
    return f;
}
static UINT32 GuestKey(AIC_WIFI *w,int who,const UINT8 *bytes)
{
    auto r=Request(WDI_SET_ADD_CIPHER_KEYS,3);
    memcpy(r->KeyBytes,bytes,16);
    r->Keys={Key(true,0,r->KeyBytes)};
    r->Keys[0].Optional.PeerMacAddress_IsPresent=true;
    memcpy(r->Keys[0].PeerMacAddress.Address,cell.Guests[who].Mac,6);
    return Submit(w,r);
}
static UINT32 GroupKey(AIC_WIFI *w,UINT32 id,const UINT8 *bytes)
{
    auto r=Request(WDI_SET_ADD_CIPHER_KEYS,3);
    memcpy(r->KeyBytes,bytes,16);
    r->Keys={Key(false,id,r->KeyBytes)};
    return Submit(w,r);
}
static UINT32 Admit(AIC_WIFI *w,int who,bool accept,UINT16 reason=0)
{
    auto r=Request(WDI_TASK_SEND_AP_ASSOCIATION_RESPONSE,3);
    r->Admit.AssocResponseParameters={(UINT8)accept,reason};
    memcpy(r->Admit.IncomingRequestInfo.AssocRequestParams.PeerMacAddress.Address,cell.Guests[who].Mac,6);
    return Submit(w,r);
}
static void Knock(int who)
{
    Forget();
    InCell([&]{ GuestManagement(who,0xb0,{0,0,1,0,0,0}); });
    WaitFor([&]{
        for(auto &i:indications)
            if(i.Id==WDI_INDICATION_AP_ASSOCIATION_REQUEST_RECEIVED) {
                const auto c=Body<CALLER>(i);
                CHECK(i.Port==3 && !memcmp(c.Mac,cell.Guests[who].Mac,6) && !c.Again && c.Length==(who==1?66u:58u) && c.Bytes[0]==0x11);
                return true;
            }
        return false;
    });
}
// The log follows a key message to a guest from the bus to its end.
static void KeyTold(int who,int message,bool open)
{
    WaitFor([&]{
        std::lock_guard<std::mutex> l(told.Lock);
        const AIC_KEY_FRAME_VALUES *sent=nullptr;
        unsigned over=0,ends=0;
        for(auto &k:told.Keys)if(k.first=="submit" && k.second.Path==1 && k.second.Message==message)sent=&k.second;
        if(!sent)return false;
        for(auto &k:told.Keys) {
            if(k.second.Host!=sent->Host)continue;
            over+=k.first=="usb" && !k.second.Status && k.second.Path==1;
            ends+=k.first=="confirm" && k.second.Raw==9 && k.second.Message==message && k.second.Path==1;
        }
        if(!over || !ends)return false;
        CHECK(over==1 && ends==1 && sent->Host && !sent->Status);
        CHECK(sent->Interface==CELL_VIF && sent->Station==(ULONG)(GUEST_STATION+who) && (sent->PortOpen!=0)==open);
        CHECK(sent->Queue<4 && sent->Outstanding && sent->Outstanding<=sent->Limit);
        return true;
    });
}
static void Enter(AIC_WIFI *w,int who)
{
    Knock(who);
    const UINT32 answer=Admit(w,who,true);
    CHECK(Ended(answer)==NDIS_STATUS_SUCCESS);
    const auto a=All<ADMITTED>(WDI_INDICATION_SEND_AP_ASSOCIATION_RESPONSE_COMPLETE).back();
    CHECK(!memcmp(a.Mac,cell.Guests[who].Mac,6) && !a.Code && a.Psk && a.Rsn && a.Response>6);
    // Then the system hears about the link to it.
    WaitFor([]{ return indications.back().Id==WDI_INDICATION_LINK_STATE_CHANGE; });
    const auto link=All<LINKSTATE>(WDI_INDICATION_LINK_STATE_CHANGE).back();
    CHECK(!memcmp(link.Bssid,cell.Guests[who].Mac,6) && link.Rate && link.Rate==link.ReceiveRate && link.Quality==100);
    {
        std::lock_guard<std::mutex> l(told.Lock);
        told.Kept.clear();
        told.Entries.clear();
        told.Keys.clear();
    }
    const auto adapter=w->Port[1].Adapter;
    // Before the port is open, only key messages get through.
    Transmit(adapter,ToGuest(cell.Guests[who].Mac,{'e','a','r','l','y'},0x0800));
    // Which client, why.
    WaitFor([]{
        std::lock_guard<std::mutex> l(told.Lock);
        return !told.Kept.empty();
    });
    {
        std::lock_guard<std::mutex> l(told.Lock);
        const auto &k=told.Kept.front();
        CHECK(k.first=="refused" && k.second.Path==1 && k.second.Why==AIC_TX_PORT_CLOSED && k.second.EtherType==0x0800);
        CHECK(k.second.Clients && k.second.Linked && !k.second.ToAll);
        const auto &e=told.Entries.front();
        CHECK(e.EtherType==0x0800 && e.Known && e.Linked && !e.Ignored && !e.Parsed && !e.ToAll && (e.Queue!=0)==w->PeerQueues);
    }
    Transmit(adapter,ToGuest(cell.Guests[who].Mac,Eapol(0x008a,0),AIC_ETHERTYPE_EAPOL));
    WaitEapol(2);
    KeyTold(who,1,false);
    Transmit(adapter,ToGuest(cell.Guests[who].Mac,Eapol(0x13ca,56),AIC_ETHERTYPE_EAPOL));
    WaitEapol(4);
    KeyTold(who,3,false);
    CHECK(Completed(GuestKey(w,who,key1))==STATUS_SUCCESS);
    InCell([&]{
        CHECK(cell.Guests[who].Port);
        for(auto &f:cell.Guests[who].Frames)CHECK(f.size()!=5 || f[0]!=(UCHAR)'e');
    });
}
static UINT32 StopGroup(AIC_WIFI *w) { return Submit(w,Request(WDI_TASK_STOP_AP,3)); }
static void OperatingChannel(UINT32 channel,UINT32 reason)
{
    WaitFor([&]{
        for(auto &i:indications) {
            if(i.Id!=WDI_INDICATION_P2P_GROUP_OPERATING_CHANNEL)continue;
            UINT32 v[3];
            memcpy(v,i.Body.data(),sizeof(v));
            if(i.Port==3 && v[1]==channel && v[2]==reason)return true;
        }
        return false;
    });
}
// The log has what is on the air, but no name and no address.
static void OnAir(bool group,const char *name,size_t length)
{
    static const UCHAR p2p[]={0x50,0x6f,0x9a,9};
    std::lock_guard<std::mutex> l(told.Lock);
    bool beacon=false,response=false;
    for(auto &a:told.Air) {
        const auto &f=a.second;
        CHECK(f.size()>38 && f[0]==(a.first=="beacon"?0x80:0x50) && !f[36] && f[37]==length);
        CHECK(!AicSetupElements(&f[36],(ULONG)f.size()-36)==!group);
        for(int i=10;i<22;++i)CHECK(!f[i]);
        CHECK(std::search(f.begin(),f.end(),name,name+length)==f.end());
        CHECK((std::search(f.begin(),f.end(),p2p,p2p+4)!=f.end())==group);
        (a.first=="beacon"?beacon:response)=true;
    }
    CHECK(beacon && response);
    told.Air.clear();
    CHECK(told.ProbesWhen=="stopped");
}
static void TestOwner(bool peers)
{
    CLOCK clock;
    auto w=CreateDirectDevice();
    w->GroupLinkState=TRUE;
    w->PeerQueues=peers;
    w->GroupClearMs=300;
    NETADAPTER_INIT init={};
    init.Type=WIFI_ADAPTER_WIFI_DIRECT_ROLE;
    CHECK(AicCreateAdapter(w,&init)==STATUS_SUCCESS);
    const auto adapter=w->Port[1].Adapter;
    const std::vector<UCHAR> hello={'h','e','l','l','o'},secret={'s','e','c','r','e','t'},all={'a','l','l','!'};
    Advertise(w);
    CHECK(Completed(Submit(w,StartGroup(6)))==STATUS_INVALID_DEVICE_STATE); // the mode comes first
    CHECK(Ended(Mode(w,WDI_OPERATION_MODE_P2P_GO))==NDIS_STATUS_SUCCESS);
    CHECK(Completed(Admit(w,0,true))==STATUS_INVALID_DEVICE_STATE);
    CHECK(Ended(StopGroup(w))==NDIS_STATUS_SUCCESS); // nothing to stop

    // On request the firmware runs the hotspot as an ordinary AP, but not a group.
    static UINT8 hotspot[]="net DIRECT-";
    { std::lock_guard<std::mutex> l(told.Lock); told.Air.clear(); }
    w->PlainHotspot=TRUE;
    CHECK(Ended(Submit(w,StartGroup(6)))==NDIS_STATUS_SUCCESS && Ended(StopGroup(w))==NDIS_STATUS_SUCCESS);
    OnAir(true,(const char *)groupName,11);
    InCell([]{ cell.Plain=true; });
    for(UINT32 length:{11u,3u}) {
        auto own=StartGroup(6);
        own->Start.DesiredSSID.SimpleAssign(hotspot,length);
        CHECK(Ended(Submit(w,own))==NDIS_STATUS_SUCCESS && Ended(StopGroup(w))==NDIS_STATUS_SUCCESS);
        OnAir(false,(const char *)hotspot,length);
    }
    InCell([]{ cell.Plain=false; });
    w->PlainHotspot=FALSE;
    {
        auto own=StartGroup(6);
        own->Start.DesiredSSID.SimpleAssign(hotspot,11);
        CHECK(Ended(Submit(w,own))==NDIS_STATUS_SUCCESS && Ended(StopGroup(w))==NDIS_STATUS_SUCCESS);
    }
    Forget();

    CHECK(Ended(Submit(w,StartGroup(6)))==NDIS_STATUS_SUCCESS);
    CHECK(Count(WDI_INDICATION_P2P_GROUP_OPERATING_CHANNEL)==1); // before the end of the task
    CHECK(Completed(Submit(w,StartGroup(6)))==STATUS_DEVICE_BUSY);
    OperatingChannel(6,WDI_P2P_CHANNEL_INDICATE_REASON_NEW_CONNECTION);
    InCell([]{
        CHECK(cell.On && cell.Frequency==2437 && !cell.Width);
        const std::vector<UCHAR> &b=cell.Beacon;
        CHECK(AicSetupElements(&b[36],(ULONG)b.size()-36));
        UINT8 scratch[256];
        aic_p2p_info info;
        CHECK(aic_p2p_get_elements(&info,&b[36],b.size()-36,scratch,sizeof(scratch)));
        CHECK(info.group_capability&1 && !memcmp(info.device_id,deviceMac,6));
    });
    CloseQueues(adapter);
    OpenQueues(adapter);

    // The log counts the probe requests now and then.
    InCell([]{ GuestManagement(0,0x40,{0,0,1,4,0x02,0x0b,0x0c,0x18}); });
    WaitFor([]{
        std::lock_guard<std::mutex> l(told.Lock);
        return told.ProbesWhen=="running" && told.Heard==1 && told.Answered==1;
    });

    // One that is turned away, and one that is let in.
    Knock(1);
    CHECK(Ended(Admit(w,1,false,17))==NDIS_STATUS_FAILURE);
    CHECK(All<ADMITTED>(WDI_INDICATION_SEND_AP_ASSOCIATION_RESPONSE_COMPLETE).back().Code==17);
    Enter(w,0);
    // The end of a frame that nobody knows is told, and changes nothing.
    {
        const UCHAR c[12]={8,0,0x12,0,3,0,0,0,0xef,0xbe,0xad,0xde};
        fake_deliver(firmware.Answers,c,sizeof(c));
    }
    WaitFor([]{
        std::lock_guard<std::mutex> l(told.Lock);
        for(auto &k:told.Keys)if(k.first=="stray" && k.second.Host==0xdeadbeef && k.second.Raw==3 && k.second.Us)return true;
        return false;
    });
    CHECK(Completed(GroupKey(w,1,key2))==STATUS_SUCCESS);
    // The same keys again change nothing.
    CHECK(Completed(GuestKey(w,0,key1))==STATUS_SUCCESS && Completed(GroupKey(w,1,key2))==STATUS_SUCCESS);
    InCell([]{ CHECK(cell.Guests[0].Keys==1 && cell.GroupKeys==1); });
    Enter(w,1);

    // Data: to us, to a client, to all, and from one client to another.
    InCell([&]{ GuestData(0,server,hello,0x0800,true); });
    WaitFor([&]{ return !received.empty() && received.back().size()==37; });
    CHECK(Came(hello)==1);
    Transmit(adapter,ToGuest(cell.Guests[0].Mac,hello,0x0800));
    WaitCell([&]{ return cell.Guests[0].Frames.size()==1 && cell.Guests[0].Frames[0]==hello; });
    Transmit(adapter,ToGuest(everybody,all,0x0800));
    WaitCell([&]{ return cell.Broadcasts.size()==1 && cell.Broadcasts[0]==all; });
    InCell([&]{ GuestData(0,cell.Guests[1].Mac,secret,0x0800,true); });
    WaitCell([&]{ return cell.Guests[1].Frames.size()==1 && cell.Guests[1].Frames[0]==secret; });
    CHECK(!Came(secret));
    // One that the system gives up is counted.
    { std::lock_guard<std::mutex> l(told.Lock); told.Entries.clear(); }
    Transmit(adapter,{});
    WaitFor([]{
        std::lock_guard<std::mutex> l(told.Lock);
        for(auto &e:told.Entries)if(e.Ignored)return true;
        return false;
    });
    InCell([&]{ GuestData(0,everybody,all,0x0800,true); });
    WaitCell([&]{ return cell.Broadcasts.size()==2; });
    WaitFor([&]{ return received.back().size()==36; });
    CHECK(Came(all)==1);

    // A client that dozes gets its frames when it asks, the rest when it wakes.
    InCell([]{
        cell.Guests[0].Frames.clear();
        cell.Guests[0].Flags.clear();
    });
    Reply(AIC_MM_PS_CHANGE_IND,{GUEST_STATION,1});
    Pass(200);
    for(int i=0;i<3;++i)Transmit(adapter,ToGuest(cell.Guests[0].Mac,hello,0x0800));
    Transmit(adapter,ToGuest(cell.Guests[1].Mac,hello,0x0800));
    WaitCell([]{ return cell.Guests[1].Frames.size()==2; });
    Pass(200);
    InCell([]{ CHECK(cell.Guests[0].Frames.empty()); });
    Reply(AIC_MM_TRAFFIC_REQ_IND,{GUEST_STATION,1,0});
    WaitCell([]{ return cell.Guests[0].Frames.size()==1; });
    Pass(200);
    InCell([]{ CHECK(cell.Guests[0].Frames.size()==1); });
    Reply(AIC_MM_PS_CHANGE_IND,{GUEST_STATION,0});
    WaitCell([]{ return cell.Guests[0].Frames.size()==3; });

    // More frames than the store holds. The queue of one client waits; one for all
    // drops what is too much, and the other client gets its frames meanwhile.
    {
        const size_t many=peers?100:300,kept=peers?many:(size_t)AIC_HELD_FRAMES;
        size_t others=0;
        const auto numbered=[](size_t i) { return std::vector<UCHAR>{'n','u','m',(UCHAR)(i>>8),(UCHAR)i}; };
        InCell([&]{ cell.Guests[0].Frames.clear(); others=cell.Guests[1].Frames.size(); });
        { std::lock_guard<std::mutex> l(guard); groupFigures={}; }
        Reply(AIC_MM_PS_CHANGE_IND,{GUEST_STATION,1});
        Pass(200);
        for(size_t i=0;i<many;++i)Transmit(adapter,ToGuest(cell.Guests[0].Mac,numbered(i),0x0800));
        Transmit(adapter,ToGuest(cell.Guests[1].Mac,hello,0x0800));
        WaitCell([&]{ return cell.Guests[1].Frames.size()==others+1; });
        WaitFor([&]{
            const auto &h=groupFigures.Held;
            return groupFigures.Sends && (peers?h.Now==AIC_HELD_OWN && h.Back:h.Now==kept && h.Dropped==many-kept);
        });
        InCell([]{ CHECK(cell.Guests[0].Frames.empty()); });
        Reply(AIC_MM_PS_CHANGE_IND,{GUEST_STATION,0});
        // Awake: from here on none is dropped, however many follow while the rest leaves.
        WaitCell([]{ return !cell.Guests[0].Frames.empty(); });
        for(size_t i=0;i<many;++i)Transmit(adapter,ToGuest(cell.Guests[0].Mac,numbered(kept+i),0x0800));
        WaitCell([&]{ return cell.Guests[0].Frames.size()==kept+many; });
        InCell([&]{ for(size_t i=0;i<kept+many;++i)CHECK(cell.Guests[0].Frames[i]==numbered(i)); });
        // Nothing is left behind, and nothing waits any more.
        Transmit(adapter,ToGuest(cell.Guests[0].Mac,hello,0x0800));
        WaitCell([&]{ return cell.Guests[0].Frames.size()==kept+many+1 && cell.Guests[0].Frames.back()==hello; });
        WaitFor([]{ return !groupFigures.Held.Now && groupFigures.Clients; });
        std::lock_guard<std::mutex> l(guard);
        CHECK(groupFigures.Held.Dropped==many-kept && groupFigures.Held.Most==(peers?(ULONG)AIC_HELD_OWN:(ULONG)kept));
    }

    // New keys while the group runs.
    CHECK(Completed(GuestKey(w,0,key3))==STATUS_SUCCESS && Completed(GroupKey(w,2,key3))==STATUS_SUCCESS);
    InCell([]{ CHECK(cell.Guests[0].Keys==2 && cell.GroupKeys==2); });

    // The firmware is away now and then: the log tells how long, and no station minds.
    const unsigned before=dropped;
    Reply(AIC_MM_P2P_VIF_PS_CHANGE_IND,{CELL_VIF,1});
    Reply(AIC_MM_P2P_VIF_PS_CHANGE_IND,{CELL_VIF,0});
    Reply(AIC_MM_P2P_NOA_UPD_IND,{CELL_VIF,0,1,255,0x50,0xc3,0,0,0,0x90,1,0,4,3,2,1});
    WaitFor([]{
        std::lock_guard<std::mutex> l(told.Lock);
        return !told.Absences.empty();
    });
    {
        std::lock_guard<std::mutex> l(told.Lock);
        const aic_noa_update &u=told.Absences.back();
        CHECK(told.Absences.size()==1 && u.vif==CELL_VIF && u.type==1 && u.count==255);
        CHECK(u.duration_us==50000 && u.interval_us==102400 && u.start==0x01020304);
    }
    CHECK(dropped==before);

    // We send one away, and one goes.
    Forget();
    auto away=Request(WDI_TASK_DISCONNECT,3);
    away->Reason=8;
    memcpy(away->Peer.Address,cell.Guests[1].Mac,6);
    CHECK(Ended(Submit(w,away))==NDIS_STATUS_SUCCESS);
    WaitCell([]{ return cell.Guests[1].Farewell==8 && !cell.Guests[1].Known; });
    auto left=All<FAREWELL>(WDI_INDICATION_DISASSOCIATION);
    CHECK(left.size()==1 && !memcmp(left[0].Bssid,cell.Guests[1].Mac,6) &&
        left[0].Status==WDI_ASSOC_STATUS_DISASSOCIATED_BY_HOST);
    InCell([]{ GuestManagement(0,0xc0,{3,0}); });
    WaitFor([]{
        int n=0;
        for(auto &i:indications)n+=i.Id==WDI_INDICATION_DISASSOCIATION;
        return n==2;
    });
    left=All<FAREWELL>(WDI_INDICATION_DISASSOCIATION);
    CHECK(left[1].Status==WDI_ASSOC_STATUS_PEER_DEAUTHENTICATED && left[1].Reason==3);
    WaitCell([]{ return !cell.Guests[0].Known; });

    // A key that nobody is there for.
    CHECK(Completed(GuestKey(w,0,key1))==STATUS_INVALID_DEVICE_STATE);

    CHECK(Ended(StopGroup(w))==NDIS_STATUS_SUCCESS && !Count(WDI_INDICATION_STOP_AP));
    InCell([]{ CHECK(!cell.On && !cell.Added); });
    {
        std::lock_guard<std::mutex> l(told.Lock);
        CHECK(told.Skipped==1 && told.Packets>10 && told.Advances);
    }

    // The station joins a network elsewhere: the group follows.
    CHECK(Ended(Submit(w,StartGroup(1)))==NDIS_STATUS_SUCCESS);
    InCell([]{ CHECK(cell.On && cell.Frequency==2412); });
    Join(w,true,1);
    WaitCell([]{ return cell.Announced==5; });
    Reply(AIC_MM_CSA_FINISH_IND,{CELL_VIF,0,2,0});
    OperatingChannel(6,WDI_P2P_CHANNEL_INDICATE_REASON_ECSA_GO_INITIATED);
    CHECK(Ended(StopGroup(w))==NDIS_STATUS_SUCCESS);
    // Where the station is, unless the system insists on something else.
    CHECK(Ended(Submit(w,StartGroup(1)))==NDIS_STATUS_SUCCESS);
    InCell([]{ CHECK(cell.On && cell.Frequency==2437); });
    CHECK(Ended(StopGroup(w))==NDIS_STATUS_SUCCESS);
    auto here=StartGroup(1);
    here->Start.StaticParameters.MustUseSpecifiedChannels=1;
    CHECK(Ended(Submit(w,here))==NDIS_STATUS_SUCCESS);
    InCell([]{ CHECK(cell.On && cell.Frequency==2412); });
    CHECK(Ended(StopGroup(w))==NDIS_STATUS_SUCCESS);
    Leave(w);
    // At 5 GHz we only listen, whatever country it is: no group there.
    auto there=StartGroup(36);
    there->Start.StaticParameters.MustUseSpecifiedChannels=1;
    CHECK(Completed(Submit(w,there))==STATUS_NOT_SUPPORTED);
    // The group shares the channel of the station if the network's Country element
    // lists it, and leaves it with the station. 2: in any case.
    for(int how=0;how<4;++how) {
        w->GroupOnLink=how==3?2:1;
        country.clear();
        if(how==1)country={7,6,'S','G',4,36,4,12};
        if(how==2)country={7,6,'S','G',4,149,4,12};
        Join(w,true,2);
        country.clear();
        CHECK(Ended(Submit(w,StartGroup(0)))==NDIS_STATUS_SUCCESS);
        const bool shared=how%2;
        InCell([&]{ CHECK(cell.On && cell.Frequency==(shared?5180:2437) && (how!=1 || cell.Power==12)); });
        if(how==1) {
            // It leaves with the station and comes back with it.
            Leave(w);
            WaitCell([]{ return cell.Announced==5; });
            Reply(AIC_MM_CSA_FINISH_IND,{CELL_VIF,0,2,0});
            OperatingChannel(6,WDI_P2P_CHANNEL_INDICATE_REASON_ECSA_GO_INITIATED);
            country={7,6,'S','G',4,36,4,12};
            Join(w,true,2);
            country.clear();
            WaitCell([]{ return cell.Announced==5; });
            Reply(AIC_MM_CSA_FINISH_IND,{CELL_VIF,0,2,0});
            OperatingChannel(36,WDI_P2P_CHANNEL_INDICATE_REASON_ECSA_GO_INITIATED);
        }
        Leave(w);
        if(shared) {
            WaitCell([]{ return cell.Announced==5; });
            Reply(AIC_MM_CSA_FINISH_IND,{CELL_VIF,0,2,0});
            OperatingChannel(6,WDI_P2P_CHANNEL_INDICATE_REASON_ECSA_GO_INITIATED);
        }
        CHECK(Ended(StopGroup(w))==NDIS_STATUS_SUCCESS);
        there=StartGroup(36);
        there->Start.StaticParameters.MustUseSpecifiedChannels=1;
        CHECK(Completed(Submit(w,there))==STATUS_NOT_SUPPORTED);
    }
    // To the other band: who is not heard there is sent away, or before it everybody.
    for(const bool before:{false,true}) {
        w->GroupOnLink=2;
        w->GroupBandMove=before;
        Join(w,true,2);
        CHECK(Ended(Submit(w,StartGroup(0)))==NDIS_STATUS_SUCCESS);
        InCell([]{ CHECK(cell.On && cell.Frequency==5180); });
        Enter(w,0);
        Enter(w,1);
        Pass(6000); // they have been quiet for longer than that
        if(!before)InCell([]{ cell.Guests[0].Deaf=true; });
        Forget();
        Leave(w);
        if(before)WaitFor([&]{ return std::count_if(indications.begin(),indications.end(),
            [](auto &i){ return i.Id==WDI_INDICATION_DISASSOCIATION && i.Port==3; })==2; });
        WaitCell([]{ return cell.Announced==5; });
        Reply(AIC_MM_CSA_FINISH_IND,{CELL_VIF,0,2,0});
        OperatingChannel(6,WDI_P2P_CHANNEL_INDICATE_REASON_ECSA_GO_INITIATED);
        if(!before) {
            // The other one is there and has nothing to send.
            WaitCell([]{ return !cell.Guests[0].Known; });
            Pass(1000);
            InCell([]{ CHECK(cell.Guests[1].Known); cell.Guests[0].Deaf=false; });
            auto lost=All<FAREWELL>(WDI_INDICATION_DISASSOCIATION);
            // The station's own is there, too.
            std::erase_if(lost,[](auto &f){ return !!memcmp(f.Bssid,cell.Guests[0].Mac,6) && !!memcmp(f.Bssid,cell.Guests[1].Mac,6); });
            CHECK(lost.size()==1 && !memcmp(lost[0].Bssid,cell.Guests[0].Mac,6));
        } else {
            WaitCell([]{ return !cell.Guests[0].Known && !cell.Guests[1].Known; });
        }
        CHECK(Ended(StopGroup(w))==NDIS_STATUS_SUCCESS);
    }
    w->GroupBandMove=FALSE;
    // The system sends one away and ends the group right behind it. Each client is told
    // by itself, and the firmware keeps the entry of one that does not hear it for a while.
    CHECK(Ended(Submit(w,StartGroup(6)))==NDIS_STATUS_SUCCESS);
    Enter(w,0);
    Enter(w,1);
    Forget();
    InCell([]{
        for(auto &g:cell.Guests)g.ToldAt=g.GoneAt=g.Farewell=0;
        cell.Guests[0].Deaf=true;
    });
    {
        auto goodbye=Request(WDI_TASK_DISCONNECT,3);
        goodbye->Reason=0;
        memcpy(goodbye->Peer.Address,cell.Guests[1].Mac,6);
        CHECK(Completed(Submit(w,goodbye))==STATUS_SUCCESS);
    }
    const ULONGLONG since=AicMilliseconds();
    CHECK(Ended(StopGroup(w))==NDIS_STATUS_SUCCESS && !w->Owner.EndingAt);
    InCell([&]{
        CHECK(!cell.On && !cell.Added);
        for(auto &g:cell.Guests)CHECK(!g.Known && g.ToldAt && g.GoneAt>=g.ToldAt && g.Farewell==3);
        CHECK(cell.Guests[0].GoneAt>=since+AIC_AP_FAREWELL_MS);
        cell.Guests[0].Deaf=false;
    });
    CHECK(All<FAREWELL>(WDI_INDICATION_DISASSOCIATION).size()==2 && !Count(WDI_INDICATION_STOP_AP));
    // The device is about to listen elsewhere when the group ends: it comes back at once,
    // and listens again only when the clients have been told and the group is gone.
    CHECK(Ended(Submit(w,StartGroup(6)))==NDIS_STATUS_SUCCESS);
    Enter(w,0);
    Enter(w,1);
    InCell([]{ cell.Guests[0].Deaf=true; });
    p2p.Lasting=true;
    Listen(w,WDI_P2P_LISTEN_STATE_HIGH_AVAILABILITY);
    WaitFor([]{ std::lock_guard<std::mutex> l(p2p.Lock); return p2p.On; });
    {
        const int cancels=p2p.Cancels,stays=p2p.Stays;
        CHECK(Ended(StopGroup(w))==NDIS_STATUS_SUCCESS);
        CHECK(p2p.Cancels==cancels+1 && p2p.StaysThen==stays);
        WaitFor([&]{ return p2p.Stays>stays; });
    }
    p2p.Lasting=false;
    Listen(w,WDI_P2P_LISTEN_STATE_OFF);
    InCell([]{ cell.Guests[0].Deaf=false; });
    // The firmware refuses it: the usual channel, and no second attempt.
    Join(w,true,2);
    InCell([]{ cell.RefuseAt=5180; });
    for(int i=0;i<2;++i) {
        CHECK(Ended(Submit(w,StartGroup(0)))==NDIS_STATUS_SUCCESS);
        InCell([]{ CHECK(cell.On && cell.Frequency==2437); });
        CHECK(w->Owner.Barred && Ended(StopGroup(w))==NDIS_STATUS_SUCCESS);
    }
    w->Owner.Barred=FALSE;
    there=StartGroup(36);
    there->Start.StaticParameters.MustUseSpecifiedChannels=1;
    CHECK(Ended(Submit(w,there))==NDIS_STATUS_FAILURE);
    InCell([]{ cell.RefuseAt=0; });
    w->Owner.Barred=FALSE;
    Leave(w);
    // A channel with radar, whatever the element says.
    for(size_t i=0;i<w->ChannelCount;++i)
        if(w->Channels[i].frequency==5180)w->Channels[i].flags|=AIC_CHANNEL_RADAR;
    country={7,6,'S','G',4,36,4,12};
    Join(w,true,2);
    country.clear();
    CHECK(Ended(Submit(w,StartGroup(0)))==NDIS_STATUS_SUCCESS);
    InCell([]{ CHECK(cell.On && cell.Frequency==2437); });
    CHECK(Ended(StopGroup(w))==NDIS_STATUS_SUCCESS);
    Leave(w);
    for(size_t i=0;i<w->ChannelCount;++i)
        if(w->Channels[i].frequency==5180)w->Channels[i].flags=AIC_CHANNEL_PASSIVE;
    // The system insists on 2.4 GHz: the group stays there, with the station at 5 GHz
    // before it starts or only after that. Clients can enter.
    w->GroupOnLink=2;
    for(const bool first:{true,false}) {
        if(first)Join(w,true,2);
        CHECK(Ended(Submit(w,StartGroupIn(WDI_BAND_ID_2400)))==NDIS_STATUS_SUCCESS);
        if(!first)Join(w,true,2);
        Enter(w,0);
        InCell([]{ CHECK(cell.On && cell.Frequency==2437 && !cell.Announced); });
        Leave(w);
        CHECK(Ended(StopGroup(w))==NDIS_STATUS_SUCCESS);
    }
    // Within the band it follows, but not away from a single channel.
    for(const bool single:{false,true}) {
        auto start=single?StartGroup(1):StartGroupIn(WDI_BAND_ID_2400,1);
        start->Start.StaticParameters.MustUseSpecifiedChannels=1;
        CHECK(Ended(Submit(w,start))==NDIS_STATUS_SUCCESS);
        InCell([]{ CHECK(cell.On && cell.Frequency==2412); });
        Join(w,true,1);
        if(!single) {
            WaitCell([]{ return cell.Announced==5; });
            Reply(AIC_MM_CSA_FINISH_IND,{CELL_VIF,0,2,0});
            OperatingChannel(6,WDI_P2P_CHANNEL_INDICATE_REASON_ECSA_GO_INITIATED);
        } else {
            Enter(w,0);
            InCell([]{ CHECK(cell.Frequency==2412 && !cell.Announced); });
        }
        Leave(w);
        CHECK(Ended(StopGroup(w))==NDIS_STATUS_SUCCESS);
    }
    // 5 GHz, where it may only be with the station: without it the group goes on at
    // 2.4 GHz until the station is back.
    CHECK(Completed(Submit(w,StartGroupIn(WDI_BAND_ID_5000)))==STATUS_NOT_SUPPORTED);
    Join(w,true,2);
    CHECK(Ended(Submit(w,StartGroupIn(WDI_BAND_ID_5000)))==NDIS_STATUS_SUCCESS);
    InCell([]{ CHECK(cell.On && cell.Frequency==5180); });
    Leave(w);
    WaitCell([]{ return cell.Announced==5; });
    Reply(AIC_MM_CSA_FINISH_IND,{CELL_VIF,0,2,0});
    OperatingChannel(6,WDI_P2P_CHANNEL_INDICATE_REASON_ECSA_GO_INITIATED);
    Join(w,true,2);
    WaitCell([]{ return cell.Announced==5; });
    Reply(AIC_MM_CSA_FINISH_IND,{CELL_VIF,0,2,0});
    OperatingChannel(36,WDI_P2P_CHANNEL_INDICATE_REASON_ECSA_GO_INITIATED);
    CHECK(Ended(StopGroup(w))==NDIS_STATUS_SUCCESS);
    Leave(w);
    w->GroupOnLink=0;
    Join(w,true,2);
    CHECK(Ended(Submit(w,StartGroup(0)))==NDIS_STATUS_SUCCESS);
    InCell([]{ CHECK(cell.On && cell.Frequency==2437 && !cell.Announced); });
    CloseQueues(adapter);
    OpenQueues(adapter);
    Enter(w,0);
    Exchange(w,2,false); // the station's
    // The radio goes off: the system hears of it.
    Forget();
    Switch(w,false);
    CHECK(Count(WDI_INDICATION_STOP_AP)==1 && !InCell([]{ return cell.Added; }));
    CHECK(Completed(Submit(w,StartGroup(6)))==STATUS_INVALID_DEVICE_STATE);
    Switch(w,true);

    // The firmware does not want it; the system does not want it any more.
    InCell([]{ cell.Refuse=1; });
    CHECK(Ended(Submit(w,StartGroup(6)))==NDIS_STATUS_FAILURE);
    InCell([]{ cell.Refuse=0; });
    WaitCell([]{ return !cell.Added; });
    firmware.Holding=false;
    firmware.Held=AIC_APM_START_REQ;
    const UINT32 start=Submit(w,StartGroup(6));
    WaitFor([]{ return firmware.Holding.load(); });
    Abort(w,WDI_TASK_START_AP,start,3);
    firmware.Held=-1;
    Reply(AIC_APM_START_CFM,{0,CELL_VIF,2,CELL_GROUP});
    CHECK(Ended(start)==ABORTED);
    WaitCell([]{ return !cell.Added; });

    // Another mode ends the group, and so does a stop of the device.
    CHECK(Ended(Submit(w,StartGroup(6)))==NDIS_STATUS_SUCCESS);
    CHECK(Ended(Mode(w,WDI_OPERATION_MODE_P2P_CLIENT))==NDIS_STATUS_SUCCESS);
    InCell([]{ CHECK(!cell.Added); });
    CHECK(Ended(Mode(w,WDI_OPERATION_MODE_P2P_GO))==NDIS_STATUS_SUCCESS);
    CHECK(Ended(Submit(w,StartGroup(6)))==NDIS_STATUS_SUCCESS);
    Forget();
    CHECK(AicEngineOrder(w,AicOrderStop)==STATUS_SUCCESS && w->Phase==AicDown);
    CHECK(Count(WDI_INDICATION_STOP_AP)==1);
    Up(w);

    // The bus breaks under a group with a client.
    CHECK(Ended(Submit(w,StartGroup(6)))==NDIS_STATUS_SUCCESS);
    CloseQueues(adapter);
    OpenQueues(adapter);
    Enter(w,0);
    Forget();
    CHECK(!deviceFailed);
    for(auto p:Pipes())fake_break(p,STATUS_UNSUCCESSFUL);
    WaitFor([]{ return deviceFailed!=0; });
    CHECK(Count(WDI_INDICATION_STOP_AP)==1 && All<FAREWELL>(WDI_INDICATION_DISASSOCIATION).size()==1);
    Destroy(w);
}
static void Moved(UINT32 channel)
{
    WaitCell([]{ return cell.Announced==5; });
    Reply(AIC_MM_CSA_FINISH_IND,{CELL_VIF,0,2,0});
    OperatingChannel(channel,WDI_P2P_CHANNEL_INDICATE_REASON_ECSA_GO_INITIATED);
}
static void Starts(const std::vector<int> &frequencies)
{
    InCell([&]{ CHECK(cell.Starts==frequencies); });
}
// The request before the answer to which the test does something.
static void Hold(int id)
{
    firmware.Holding=false;
    firmware.Held=id;
}
static void WaitHeld()
{
    WaitFor([]{ return firmware.Holding.load(); });
    firmware.Held=-1;
}
// After a move to the other band a client stays that is there, however quiet it is, and one
// is sent away that has not come along, whatever it has sent before or sends elsewhere.
static void TestFollow()
{
    CLOCK clock;
    auto w=CreateDirectDevice();
    w->GroupLinkState=TRUE;
    w->GroupOnLink=2;
    w->GroupClearMs=0;
    NETADAPTER_INIT init={};
    init.Type=WIFI_ADAPTER_WIFI_DIRECT_ROLE;
    CHECK(AicCreateAdapter(w,&init)==STATUS_SUCCESS);
    const auto adapter=w->Port[1].Adapter;
    Advertise(w);
    CHECK(Ended(Mode(w,WDI_OPERATION_MODE_P2P_GO))==NDIS_STATUS_SUCCESS);
    // A group at 5 GHz with both guests, just before it moves to 2.4 GHz.
    const auto start=[&]{
        Join(w,true,2);
        CHECK(Ended(Submit(w,StartGroup(0)))==NDIS_STATUS_SUCCESS);
        InCell([]{ CHECK(cell.On && cell.Frequency==5180); });
        CloseQueues(adapter);
        OpenQueues(adapter);
        Enter(w,0);
        Enter(w,1);
        InCell([]{
            for(auto &g:cell.Guests) {
                g.Questions=g.Misses=0;
                g.Farewell=0;
                g.Frames.clear();
            }
        });
        Forget();
        std::lock_guard<std::mutex> l(waits.Lock);
        waits.Clients.clear();
    };
    const auto end=[&]{
        CHECK(Ended(StopGroup(w))==NDIS_STATUS_SUCCESS);
        InCell([]{
            for(auto &g:cell.Guests) {
                g.Deaf=false;
                g.Way=g.Tells;
            }
        });
    };
    // What the log says in the end about each of them.
    const auto verdict=[](int who,const char *what,ULONG least,ULONG most) {
        std::string said;
        ULONG questions=0;
        WaitFor([&]{
            std::lock_guard<std::mutex> l(waits.Lock);
            for(auto &c:waits.Clients)
                if(c.Station==(ULONG)(GUEST_STATION+who))said=c.What,questions=c.Questions;
            return !said.empty();
        });
        if(said!=what || questions<least || questions>most)
            fprintf(stderr,"guest %d: %s %u\n",who,said.c_str(),(unsigned)questions);
        CHECK(said==what && questions>=least && questions<=most);
    };
    const char *const there="client has followed, questions",*const gone="client has not followed, questions",
        *const mute="client gets nothing any more, questions",
        *const open="client stays, nothing proves that it is gone, questions";
    const auto stays=[](int who) {
        InCell([&]{ CHECK(cell.Guests[who].Known && !cell.Guests[who].Farewell); });
    };
    const auto leaves=[](int who) { WaitCell([&]{ return !cell.Guests[who].Known; }); };
    const auto set=[](int who,auto f) { InCell([&]{ f(cell.Guests[who]); }); };

    // Both are there and have nothing to send: one question each, and nothing after it.
    // The questions are not among the data that a client gets.
    start();
    Leave(w);
    Moved(6);
    verdict(0,there,1,1);
    verdict(1,there,1,1);
    Pass(12000);
    stays(0);
    stays(1);
    InCell([]{ for(auto &g:cell.Guests)CHECK(g.Questions==1 && g.Frames.empty()); });
    CHECK(!Count(WDI_INDICATION_STOP_AP) && !w->Owner.CheckAt);
    end();

    // One has not come along. Its last frame comes just before the move, and after it
    // something from its search for another network.
    start();
    set(0,[](auto &g){ g.Deaf=true; });
    Leave(w);
    WaitCell([]{ return cell.Announced==5; });
    InCell([]{ GuestManagement(0,0x48,{}); });
    Reply(AIC_MM_CSA_FINISH_IND,{CELL_VIF,0,2,0});
    OperatingChannel(6,WDI_P2P_CHANNEL_INDICATE_REASON_ECSA_GO_INITIATED);
    InCell([]{ GuestManagement(0,0x40,{0,0}); });
    verdict(0,gone,4,8);
    leaves(0);
    verdict(1,there,1,1);
    stays(1);
    {
        const auto lost=All<FAREWELL>(WDI_INDICATION_DISASSOCIATION);
        CHECK(std::count_if(lost.begin(),lost.end(),
            [](auto &f){ return !memcmp(f.Bssid,cell.Guests[0].Mac,6); })==1);
    }
    end();

    // It hears the second question only.
    start();
    set(0,[](auto &g){ g.Misses=1; });
    Leave(w);
    Moved(6);
    verdict(0,there,2,3);
    stays(0);
    end();

    // Both doze. One gets the question when it is back; nothing can be said about the other.
    start();
    Reply(AIC_MM_PS_CHANGE_IND,{GUEST_STATION,1});
    Reply(AIC_MM_PS_CHANGE_IND,{GUEST_STATION+1,1});
    Leave(w);
    Moved(6);
    Pass(7000);
    InCell([]{ CHECK(!cell.Guests[0].Questions); });
    Reply(AIC_MM_PS_CHANGE_IND,{GUEST_STATION,0});
    verdict(0,there,1,8);
    verdict(1,open,8,8);
    stays(0);
    stays(1);
    end();

    // The firmware does not report the questions: its figures decide.
    start();
    set(0,[](auto &g){ g.Way=g.Silent; });
    set(1,[](auto &g){ g.Way=g.Silent; g.Deaf=true; });
    Leave(w);
    Moved(6);
    verdict(0,there,1,8); // the figures may come right behind the first question
    verdict(1,gone,8,8);
    leaves(1);
    stays(0);
    end();

    // It reports that nobody has heard them, and counts otherwise. Or it keeps them, and
    // neither counts nor reports anything: that client has to come back.
    start();
    set(0,[](auto &g){ g.Way=g.Doubts; });
    set(1,[](auto &g){ g.Way=g.Keeps; });
    Leave(w);
    Moved(6);
    verdict(0,there,1,8); // the figures may come right behind the first question
    verdict(1,mute,8,8);
    leaves(1);
    stays(0);
    end();

    // The group goes back while it still looks for one. That one has never left.
    start();
    set(0,[](auto &g){ g.Deaf=true; });
    Leave(w);
    Moved(6);
    WaitCell([]{ return cell.Guests[0].Questions>=2; });
    Join(w,true,2);
    Moved(36);
    set(0,[](auto &g){ g.Deaf=false; });
    verdict(0,there,1,8);
    stays(0);
    end();
    Destroy(w);
}
// Which kinds of group the system gets. One that we do not have is refused, and never
// starts as something weaker.
static void TestGroupKinds()
{
    CLOCK clock;
    auto w=CreateDirectDevice();
    NETADAPTER_INIT init={};
    init.Type=WIFI_ADAPTER_WIFI_DIRECT_ROLE;
    CHECK(AicCreateAdapter(w,&init)==STATUS_SUCCESS);
    Advertise(w);
    CHECK(Ended(Mode(w,WDI_OPERATION_MODE_P2P_GO))==NDIS_STATUS_SUCCESS);
    InCell([]{ cell.Starts.clear(); });
    enum { NONE=0, OPEN=WDI_AUTH_ALGO_80211_OPEN, PSK=WDI_AUTH_ALGO_RSNA_PSK, SAE=WDI_AUTH_ALGO_WPA3_SAE };
    // Key management in the beacon: 2 PSK, 8 SAE. Protected frames: 0x80 possible, 0x40 required.
    static const struct {
        int First,Second;
        bool Named; // DirectSae
        bool Runs;
        UCHAR Akm[2],Protection;
    } kinds[]={
        {SAE,NONE,false,false,{},0},
        {SAE,PSK,false,false,{},0},
        {PSK,SAE,false,false,{},0},
        {OPEN,SAE,false,false,{},0},
        {PSK,NONE,false,true,{2,0},0},
        {PSK,NONE,true,true,{2,0},0},
        {SAE,PSK,true,true,{2,8},0x80},
        {PSK,SAE,true,true,{2,8},0x80},
        {SAE,NONE,true,true,{8,0},0xc0},
    };
    static WDI_CIPHER_ALGO wep[]={WDI_CIPHER_ALGO_WEP};
    const auto igtk=[&](UINT32 id) {
        auto r=Request(WDI_SET_ADD_CIPHER_KEYS,3);
        memcpy(r->KeyBytes,key2,16);
        WDI_SET_ADD_CIPHER_KEYS_CONTAINER k={};
        k.CipherKeyTypeInfo={WDI_CIPHER_KEY_TYPE_IGTK,WDI_CIPHER_ALGO_BIP};
        k.Optional.CipherKeyID_IsPresent=true;
        k.CipherKeyID.CipherKeyID=id;
        k.Optional.BIPKey_IsPresent=true;
        k.BIPKey.SimpleAssign(r->KeyBytes,16);
        r->Keys={k};
        return Completed(Submit(w,r));
    };
    for(auto &k:kinds) {
        WDI_AUTH_ALGO list[]={(WDI_AUTH_ALGO)k.First,(WDI_AUTH_ALGO)k.Second};
        const UINT32 count=k.Second==NONE?1:2;
        w->DirectSae=k.Named;
        auto r=StartGroup(6);
        r->Start.AuthenticationAlgorithms.SimpleAssign(list,count);
        if(!k.Runs) {
            CHECK(Completed(Submit(w,r))==STATUS_NOT_SUPPORTED);
            InCell([]{ CHECK(!cell.On && cell.Starts.empty()); });
            continue;
        }
        CHECK(Ended(Submit(w,r))==NDIS_STATUS_SUCCESS);
        InCell([&]{
            CHECK(cell.On && cell.Starts.size()==1);
            cell.Starts.clear();
            // The network's security, from the element in the beacon.
            const auto &b=cell.Beacon;
            size_t at=36;
            while(at+2<=b.size() && b[at]!=48)at+=2u+b[at+1];
            CHECK(at+2<=b.size() && at+2+b[at+1]<=b.size());
            const UCHAR *rsn=&b[at+2];
            const int suites=rsn[12];
            CHECK(b[at+1]>=16+4*suites && suites==(k.Akm[1]?2:1));
            bool seen[2]={};
            for(int i=0;i<suites;++i)
                for(int j=0;j<2;++j)seen[j]|=k.Akm[j] && rsn[14+4*i+3]==k.Akm[j];
            CHECK(seen[0] && seen[1]==(k.Akm[1]!=0) && (rsn[14+4*suites]&0xc0)==k.Protection);
            cell.GroupKeys=0;
        });
        // The key that signs is only for a group with WPA3.
        CHECK(Completed(GroupKey(w,1,key3))==STATUS_SUCCESS);
        CHECK(igtk(4)==(k.Protection?STATUS_SUCCESS:STATUS_INVALID_DEVICE_STATE));
        InCell([&]{
            CHECK(cell.GroupKeys==(k.Protection?2:1) && cell.LastGroupKey==(k.Protection?4:1));
        });
        CHECK(Ended(StopGroup(w))==NDIS_STATUS_SUCCESS);
    }
    // WPA2 or WPA3 without the cipher that they need, also beside an open one.
    for(const auto &k:{std::pair<int,int>{PSK,NONE},{OPEN,PSK},{SAE,PSK},{SAE,NONE}}) {
        WDI_AUTH_ALGO list[]={(WDI_AUTH_ALGO)k.first,(WDI_AUTH_ALGO)k.second};
        w->DirectSae=TRUE;
        auto r=StartGroup(6);
        r->Start.AuthenticationAlgorithms.SimpleAssign(list,k.second==NONE?1:2);
        r->Start.UnicastCipherAlgorithms.SimpleAssign(wep,1);
        CHECK(Completed(Submit(w,r))==STATUS_NOT_SUPPORTED);
    }
    InCell([]{ CHECK(!cell.On && cell.Starts.empty()); });
    w->DirectSae=FALSE;
    Destroy(w);
}
// A group that has started at 2.4 GHz must end there, or another one has to.
static void TestLodged()
{
    CLOCK clock;
    auto w=CreateDirectDevice();
    w->GroupLinkState=TRUE;
    w->GroupOnLink=2;
    w->GroupClearMs=300;
    NETADAPTER_INIT init={};
    init.Type=WIFI_ADAPTER_WIFI_DIRECT_ROLE;
    CHECK(AicCreateAdapter(w,&init)==STATUS_SUCCESS);
    const auto adapter=w->Port[1].Adapter;
    const std::vector<UCHAR> all={'a','l','l','!'};
    Advertise(w);
    CHECK(Ended(Mode(w,WDI_OPERATION_MODE_P2P_GO))==NDIS_STATUS_SUCCESS);
    const auto start=[&]{
        InCell([]{ cell.Starts.clear(); cell.GroupKeys=0; cell.Broadcasts.clear(); });
        CHECK(Ended(Submit(w,StartGroup(0)))==NDIS_STATUS_SUCCESS);
        CloseQueues(adapter);
        OpenQueues(adapter);
    };
    // One with a client that has moved to 5 GHz.
    const auto lodge=[&]{
        start();
        Enter(w,0);
        Join(w,true,2);
        Moved(36);
        Forget();
        Starts({2437});
    };
    const auto part=[&]{ Forget(); Leave(w); }; // without the farewells of clients
    const auto silent=[]{
        CHECK(!Count(WDI_INDICATION_STOP_AP));
        CHECK(!Count(WDI_INDICATION_AP_ASSOCIATION_REQUEST_RECEIVED));
    };

    // Without a client it starts again instead of moving. The system sees a move, and
    // its key is there again.
    start();
    CHECK(Completed(GroupKey(w,1,key2))==STATUS_SUCCESS);
    Join(w,true,2);
    OperatingChannel(36,WDI_P2P_CHANNEL_INDICATE_REASON_ECSA_GO_INITIATED);
    WaitCell([]{ return cell.GroupKeys==2; });
    Starts({2437,5180});
    InCell([]{ CHECK(cell.On && !cell.Announced); });
    silent();
    Enter(w,0);
    Transmit(adapter,ToGuest(everybody,all,0x0800));
    WaitCell([&]{ return cell.Broadcasts.size()==1 && cell.Broadcasts[0]==all; });
    CHECK(Ended(StopGroup(w))==NDIS_STATUS_SUCCESS);
    Starts({2437,5180});
    part();

    // With a client it moves. After the end another one starts and ends at 2.4 GHz.
    // Nobody can join it, the system hears nothing and gets its answer after that.
    lodge();
    w->GroupClearMs=2000;
    const size_t ends=Count(WDI_INDICATION_STOP_AP_COMPLETE);
    UINT32 stop=StopGroup(w);
    WaitCell([]{ return cell.On && cell.Starts.size()==2; });
    InCell([]{
        CHECK(cell.Starts[1]==2437 && !cell.Beacon[37]); // no name
        for(auto &g:cell.Guests)g.Farewell=0;
        GuestManagement(1,0xb0,{0,0,1,0,0,0});
    });
    Pass(500);
    InCell([]{ CHECK(cell.On && !cell.Guests[1].Known && !cell.Guests[1].Farewell); });
    CHECK(Count(WDI_INDICATION_STOP_AP_COMPLETE)==ends);
    CHECK(Completed(Submit(w,StartGroup(0)))==STATUS_DEVICE_BUSY);
    CHECK(Completed(GroupKey(w,1,key2))==STATUS_INVALID_DEVICE_STATE);
    CHECK(Ended(stop)==NDIS_STATUS_SUCCESS);
    silent();
    InCell([]{ CHECK(!cell.On && !cell.Added); });
    w->GroupClearMs=300;
    Exchange(w,2,false); // the station has kept its link
    // The next one starts on the channel of the link, and there is nothing to clear.
    start();
    CHECK(Ended(StopGroup(w))==NDIS_STATUS_SUCCESS);
    Starts({5180});
    part();

    // The radio goes off, or the group ends for another reason: only one end is told.
    // If the system asks for it in the meantime, that is the answer.
    for(const bool asked:{false,true}) {
        lodge();
        auto off=Request(WDI_TASK_SET_RADIO_STATE);
        off->Radio=false;
        const UINT32 radio=Submit(w,off);
        WaitCell([]{ return cell.On && cell.Starts.size()==2; });
        if(asked)CHECK(Ended(StopGroup(w))==NDIS_STATUS_SUCCESS);
        CHECK(Ended(radio)==NDIS_STATUS_SUCCESS);
        CHECK(Count(WDI_INDICATION_STOP_AP)==(asked?0u:1u) && !InCell([]{ return cell.Added; }));
        Switch(w,true);
    }

    // The clearing one is refused: no error, and it is made up for after the next group.
    lodge();
    InCell([]{ cell.Refuse=1; });
    CHECK(Ended(StopGroup(w))==NDIS_STATUS_SUCCESS);
    silent();
    InCell([]{ CHECK(!cell.On && !cell.Added); cell.Refuse=0; });
    start();
    Starts({5180});
    CHECK(Ended(StopGroup(w))==NDIS_STATUS_SUCCESS);
    Starts({5180,2437});
    start();
    CHECK(Ended(StopGroup(w))==NDIS_STATUS_SUCCESS);
    Starts({5180});
    part();

    // The device stops while the clearing one is on the air, and while it starts.
    for(const bool starting:{false,true}) {
        lodge();
        w->GroupClearMs=60000; // if nothing cut it short, the stop would fail at its deadline
        if(starting)Hold(AIC_APM_START_REQ);
        stop=StopGroup(w);
        if(starting)WaitHeld();
        else WaitCell([]{ return cell.On && cell.Starts.size()==2; });
        std::thread other([&]{ CHECK(AicEngineOrder(w,AicOrderStop)==STATUS_SUCCESS); });
        if(starting) {
            Pass(1000); // the engine has taken the order by then
            Reply(AIC_APM_START_CFM,{0,CELL_VIF,2,CELL_GROUP});
        }
        other.join();
        CHECK(w->Phase==AicDown);
        CHECK(Ended(stop)==NDIS_STATUS_SUCCESS && !InCell([]{ return cell.Added; }));
        w->GroupClearMs=300;
        Up(w);
    }

    // The firmware refuses the second start: the group goes on where it was, with its key.
    // If it refuses that as well, the group has ended.
    for(const bool lost:{false,true}) {
        start();
        CHECK(Completed(GroupKey(w,1,key2))==STATUS_SUCCESS);
        InCell([&]{ (lost?cell.Refuse:cell.RefuseAt)=lost?1:5180; });
        Join(w,true,2);
        if(lost)WaitFor([]{ return std::any_of(indications.begin(),indications.end(),
            [](auto &i){ return i.Id==WDI_INDICATION_STOP_AP; }); });
        else WaitCell([]{ return cell.GroupKeys==2; });
        Starts({2437,5180,2437});
        InCell([&]{ CHECK(cell.On==!lost && cell.Added==!lost); cell.Refuse=cell.RefuseAt=0; });
        CHECK(!Count(WDI_INDICATION_P2P_GROUP_OPERATING_CHANNEL) && w->Owner.Barred);
        CHECK(Ended(StopGroup(w))==NDIS_STATUS_SUCCESS);
        CHECK(Count(WDI_INDICATION_STOP_AP)==(lost?1u:0u));
        w->Owner.Barred=FALSE;
        part();
    }

    // While it starts again: a key is kept for it, and an end is the end.
    for(const bool ends:{false,true}) {
        start();
        Hold(AIC_APM_STOP_REQ);
        Forget();
        const UINT32 link=Submit(w,Connect(true,{2}));
        WaitHeld();
        if(ends)stop=StopGroup(w);
        else CHECK(Completed(GroupKey(w,1,key2))==STATUS_SUCCESS);
        InCell([]{ CHECK(!cell.GroupKeys); cell.On=false; });
        Pass(200);
        Reply(AIC_APM_STOP_REQ+1,{0,0,0,0});
        CHECK(Ended(link)==NDIS_STATUS_SUCCESS);
        Reopen(w->Port->Adapter);
        Handshake(w,2);
        if(!ends) {
            WaitCell([]{ return cell.GroupKeys==1; });
            stop=StopGroup(w);
        }
        CHECK(Ended(stop)==NDIS_STATUS_SUCCESS && !Count(WDI_INDICATION_STOP_AP));
        if(ends)Starts({2437});
        else Starts({2437,5180});
        part();
    }

    // The end comes during the move. That is no refusal of the new channel.
    start();
    Enter(w,0);
    Join(w,true,2);
    WaitCell([]{ return cell.Announced==5; });
    CHECK(Ended(StopGroup(w))==NDIS_STATUS_SUCCESS && !w->Owner.Barred);
    Starts({2437,2437});
    part();

    // For tests it can be turned off.
    w->GroupClearMs=0;
    start();
    Join(w,true,2);
    Moved(36);
    CHECK(Ended(StopGroup(w))==NDIS_STATUS_SUCCESS);
    Starts({2437});
    part();
    w->GroupClearMs=2000;

    // The bus breaks under the clearing one.
    lodge();
    stop=StopGroup(w);
    WaitCell([]{ return cell.On && cell.Starts.size()==2; });
    CHECK(!deviceFailed);
    for(auto p:Pipes())fake_break(p,STATUS_UNSUCCESSFUL);
    WaitFor([]{ return deviceFailed!=0; });
    CHECK(!Count(WDI_INDICATION_STOP_AP));
    Destroy(w);
}
// The station roams while a group with a client is on its channel, or on one of its own.
static void TestRoamGroup()
{
    CLOCK clock;
    auto w=CreateDirectDevice();
    w->GroupLinkState=TRUE;
    w->GroupOnLink=2;
    NETADAPTER_INIT init={};
    init.Type=WIFI_ADAPTER_WIFI_DIRECT_ROLE;
    CHECK(AicCreateAdapter(w,&init)==STATUS_SUCCESS);
    Advertise(w);
    CHECK(Ended(Mode(w,WDI_OPERATION_MODE_P2P_GO))==NDIS_STATUS_SUCCESS);
    // Time runs fast here: with the 2 s of the driver a slow test would exceed them.
    const ULONG patient=600000;
    const auto begin=[&](UCHAR from,ULONG wait) {
        w->GroupRoamMs=wait;
        Join(w,true,from);
        CHECK(Ended(Submit(w,StartGroup(0)))==NDIS_STATUS_SUCCESS);
        InCell([&]{ CHECK(cell.On && cell.Frequency==(from%2?2437:5180)); });
        CloseQueues(w->Port[1].Adapter);
        OpenQueues(w->Port[1].Adapter);
        Enter(w,0);
        InCell([]{ cell.Moves=0; });
        { std::lock_guard<std::mutex> l(waits.Lock); waits.Seen.clear(); }
        Forget();
    };
    const auto saw=[](std::vector<std::string> expected) {
        std::lock_guard<std::mutex> l(waits.Lock);
        std::vector<std::string> seen;
        for(auto &s:waits.Seen)seen.push_back(s.first);
        CHECK(seen==expected);
    };
    const auto waited=[](size_t events) {
        WaitFor([&]{ std::lock_guard<std::mutex> l(waits.Lock); return waits.Seen.size()==events; });
    };
    const std::string waiting="group waits for the roam, at most ms",over="group waited for the roam: ";
    const auto moves=[](int number,UINT32 channel) {
        WaitCell([&]{ return cell.Moves==number && cell.Announced==5; });
        Reply(AIC_MM_CSA_FINISH_IND,{CELL_VIF,0,2,0});
        OperatingChannel(channel,WDI_P2P_CHANNEL_INDICATE_REASON_ECSA_GO_INITIATED);
    };
    // Nothing more comes, and the client is still there.
    const auto rest=[&](int number) {
        Pass(3000);
        InCell([&]{ CHECK(cell.Moves==number && cell.On && cell.Guests[0].Known); });
        CHECK(Ended(StopGroup(w))==NDIS_STATUS_SUCCESS);
    };
    const auto keys=[&](UCHAR ap) {
        Reopen(w->Port->Adapter);
        Handshake(w,ap);
        WaitFor([&]{ return !Connecting(w); });
    };

    // Where it goes, who refuses, and what the group does: one move at most.
    const struct { UCHAR From; std::vector<UINT8> To,No; UINT32 Channel; } roams[]={
        {2,{4},{},0},       // the same channel
        {2,{10},{},149},    // another one in the band
        {2,{1},{},6},       // the other band
        {1,{2},{},36},
        {2,{10,1,4},{10,1},0}, // others refuse first
        {2,{4,1,10},{4,1},149},
        {2,{10,1},{10},6}};
    for(const auto &r:roams) {
        begin(r.From,patient);
        Setup([&]{ for(auto ap:r.No)air.Reject[ap]=17; });
        CHECK(Ended(Submit(w,Roam(true,r.To)))==NDIS_STATUS_SUCCESS);
        Setup([]{ air.Reject.clear(); });
        if(r.Channel)moves(1,r.Channel);
        keys(r.To[r.No.size()]);
        if(r.From%2)saw({});
        else saw({waiting,over+"joined"});
        rest(r.Channel?1:0);
        Forget();
        Leave(w);
    }
    // The access point asks to come back later.
    begin(2,patient);
    Setup([]{ air.Later=1; });
    CHECK(Ended(Submit(w,Roam(true,{4})))==NDIS_STATUS_SUCCESS);
    keys(4);
    saw({waiting,over+"joined"});
    rest(0);
    Forget();
    Leave(w);
    // Only the Country element of the new network says whether the group may stay.
    for(const bool named:{true,false}) {
        w->GroupOnLink=1;
        country={7,6,'S','G',4,36,4,12};
        begin(2,patient);
        if(!named)country.clear();
        CHECK(Ended(Submit(w,Roam(true,{4})))==NDIS_STATUS_SUCCESS);
        country.clear();
        if(!named)moves(1,6);
        keys(4);
        saw({waiting,over+"joined"});
        rest(named?0:1);
        Forget();
        Leave(w);
        w->GroupOnLink=2;
    }
    // Nobody takes the station: the usual channel, once.
    begin(2,patient);
    Setup([]{ air.Reject={{4,17},{10,17}}; });
    CHECK(Ended(Submit(w,Roam(true,{4,10})))==NDIS_STATUS_FAILURE);
    Setup([]{ air.Reject.clear(); });
    moves(1,6);
    saw({waiting,over+"failed"});
    rest(1);

    // The candidate says nothing. The system gives up, or ends the group.
    enum { Disconnect, Abandon, StopFirst };
    for(const int how:{Disconnect,Abandon,StopFirst}) {
        begin(2,patient);
        Setup([]{ air.Hold=true; });
        const UINT32 roam=Submit(w,Roam(true,{4}));
        waited(1);
        Setup([]{}); // the lock orders what follows
        WaitFor([]{ std::lock_guard<std::mutex> l(air.Lock); return air.Connecting; });
        Pass(5000);
        InCell([]{ CHECK(!cell.Moves); });
        if(how==StopFirst) {
            CHECK(Ended(StopGroup(w))==NDIS_STATUS_SUCCESS);
            waited(2);
            saw({waiting,over+"the group ends"});
            InCell([]{ CHECK(!cell.Moves && !cell.On); });
            Setup([]{ air.Hold=false; Associate(0); });
            CHECK(Ended(roam)==NDIS_STATUS_SUCCESS);
            keys(4);
            Forget();
            Leave(w);
            continue;
        }
        UINT32 other=0;
        if(how==Disconnect) {
            auto r=Request(WDI_TASK_DISCONNECT);
            r->Reason=3;
            other=Submit(w,r);
        } else {
            Abort(w,WDI_TASK_ROAM,roam,1);
        }
        CHECK(Ended(roam)==ABORTED);
        if(other)CHECK(Ended(other)==NDIS_STATUS_SUCCESS);
        moves(1,6);
        Setup([]{ air.Hold=false; });
        saw({waiting,over+"disconnect"});
        rest(1);
    }
    // It is silent for too long: the usual channel. What succeeds after that elsewhere is a
    // second move. Nothing waits again in the same roam.
    begin(2,2000);
    Setup([]{ air.Hold=true; });
    const UINT32 roam=Submit(w,Roam(true,{10}));
    moves(1,6);
    saw({waiting,over+"limit"});
    {
        std::lock_guard<std::mutex> l(waits.Lock);
        CHECK(waits.Seen[0].second<=2000 && waits.Seen[1].second>=1900);
    }
    Setup([]{ air.Hold=false; Associate(0); });
    CHECK(Ended(roam)==NDIS_STATUS_SUCCESS);
    moves(2,149);
    keys(10);
    saw({waiting,over+"limit"});
    rest(2);
    Forget();
    Leave(w);
    // Switched off, it goes at once, as without a roam.
    begin(2,0);
    Setup([]{ air.Hold=true; });
    const UINT32 away=Submit(w,Roam(true,{4}));
    moves(1,6);
    Setup([]{ air.Hold=false; Associate(0); });
    CHECK(Ended(away)==NDIS_STATUS_SUCCESS);
    moves(2,36);
    keys(4);
    rest(2);
    Forget();
    Leave(w);
    // An ordinary end of the link does not wait.
    for(const bool lost:{false,true}) {
        begin(2,patient);
        if(lost)Setup([]{ Farewell(8); });
        else Leave(w);
        moves(1,6);
        saw({});
        rest(1);
    }
    // The firmware is lost, or the device stops, while the group waits.
    for(const bool stop:{true,false}) {
        begin(2,patient);
        Setup([]{ air.Hold=true; });
        Submit(w,Roam(true,{4}));
        waited(1);
        if(stop) {
            CHECK(AicEngineOrder(w,AicOrderStop)==STATUS_SUCCESS && w->Phase==AicDown);
            CHECK(!w->Owner.Waiting);
            Setup([]{ air.Hold=false; });
            Up(w);
        } else {
            CHECK(!deviceFailed);
            for(auto p:Pipes())fake_break(p,STATUS_UNSUCCESSFUL);
            WaitFor([]{ return deviceFailed!=0; });
        }
    }
    Destroy(w);
}
// While a group is in use the device listens less than the system asks, but can be found.
static void TestShared()
{
    CLOCK clock;
    auto w=CreateDirectDevice();
    w->GroupLinkState=TRUE;
    w->GroupOnLink=2;
    NETADAPTER_INIT init={};
    init.Type=WIFI_ADAPTER_WIFI_DIRECT_ROLE;
    CHECK(AicCreateAdapter(w,&init)==STATUS_SUCCESS);
    // From now on each stay is that long; 0: there is none.
    const auto stays=[](int length) {
        Pass(600); // one under way ends
        const int before=p2p.Stays;
        if(length)WaitFor([&]{ return p2p.Stays>=before+2; });
        else Pass(5000);
        CHECK(length?p2p.Asked==length:p2p.Stays==before);
    };
    const auto leaves=[](int who) {
        InCell([&]{ GuestManagement(who,0xc0,{3,0}); });
        WaitCell([&]{ return !cell.Guests[who].Known; });
    };
    Advertise(w);
    CHECK(Ended(Mode(w,WDI_OPERATION_MODE_P2P_GO))==NDIS_STATUS_SUCCESS);
    Listen(w,WDI_P2P_LISTEN_STATE_HIGH_AVAILABILITY);
    CHECK(Ended(Submit(w,StartGroup(6)))==NDIS_STATUS_SUCCESS);
    CloseQueues(w->Port[1].Adapter);
    OpenQueues(w->Port[1].Adapter);
    stays(500); // nobody uses it yet
    // The long stay under way ends for the client.
    p2p.Lasting=true;
    WaitFor([]{ std::lock_guard<std::mutex> l(p2p.Lock); return p2p.On; });
    const int cancels=p2p.Cancels;
    Enter(w,0);
    WaitFor([&]{ return p2p.Cancels>cancels; });
    p2p.Lasting=false;
    stays(100);
    {
        // Not more often than every two seconds. A slow test only makes it less.
        const ULONGLONG since=AicMilliseconds();
        const int before=p2p.Stays;
        Pass(10000);
        const int now=p2p.Stays;
        CHECK((ULONGLONG)(now-before)<=(AicMilliseconds()-since)/2000+1);
    }
    // Who insists gets through to us, with nothing but these short stays.
    Forget();
    PeerInsists(2437,PeerRequest({'X','X',4,81,1,6},7),[]{
        for(auto &i:indications)if(i.Id==WDI_INDICATION_P2P_ACTION_FRAME_RECEIVED)return true;
        return false;
    });
    CHECK(p2p.Asked==100);
    // What the system sets while the client is there, with the right to ask for less.
    Listen(w,WDI_P2P_LISTEN_STATE_OFF);
    stays(0);
    Listen(w,WDI_P2P_LISTEN_STATE_HIGH_AVAILABILITY);
    stays(100);
    Listen(w,WDI_P2P_LISTEN_STATE_AUTOMATIC_AVAILABILITY);
    stays(100);
    Listen(w,WDI_P2P_LISTEN_STATE_PASSIVE_AVAILABILITY); // 300 ms of 10 s
    stays(300);
    Listen(w,WDI_P2P_LISTEN_STATE_HIGH_AVAILABILITY);
    // The station and a second client come and go.
    Join(w,true,1);
    stays(100);
    Enter(w,1);
    leaves(1);
    stays(100);
    Forget();
    Leave(w);
    stays(100);
    // Without a client there is time again, also beside the station's link.
    leaves(0);
    stays(500);
    Join(w,true,1);
    stays(500);
    Enter(w,0);
    stays(100);
    // The group ends with its client.
    CHECK(Ended(StopGroup(w))==NDIS_STATUS_SUCCESS);
    stays(500);
    // Not at all, or as the system asks.
    for(const ULONG listen:{0u,2000u}) {
        w->GroupListenMs=listen;
        CHECK(Ended(Submit(w,StartGroup(6)))==NDIS_STATUS_SUCCESS);
        Enter(w,0);
        stays(listen?500:0);
        CHECK(Ended(StopGroup(w))==NDIS_STATUS_SUCCESS);
        stays(500);
    }
    w->GroupListenMs=100;
    // As the client of another group.
    CHECK(Ended(Mode(w,WDI_OPERATION_MODE_P2P_CLIENT))==NDIS_STATUS_SUCCESS);
    stays(500);
    {
        GROUP group;
        Join(w,true,1);
        stays(100);
        Leave(w);
    }
    stays(500);
    Destroy(w);
}
// The system describes the device and a group by themselves, each through its port.
// Nothing of a group may be left in the device's answers after its end: who takes
// us for an owner tries to join and never negotiates.
static void SetCapability(AIC_WIFI *w,USHORT port,UINT8 group)
{
    auto r=Request(WDI_SET_ADVERTISEMENT_INFORMATION,port);
    r->Advertise.Optional.GroupOwnerCapability_IsPresent=true;
    r->Advertise.GroupOwnerCapability.GroupCapabilityBitmap=group;
    CHECK(Completed(Submit(w,r))==STATUS_SUCCESS);
}
static UINT8 AnsweredCapability()
{
    const auto probe=PeerFrame(0x40,(const UCHAR *)"\xff\xff\xff\xff\xff\xff",{0,7,'D','I','R','E','C','T','-',1,1,0x8c,
        221,9,0x50,0x6f,0x9a,9,2,2,0,0x25,0});
    std::vector<UCHAR> frame;
    { std::lock_guard<std::mutex> l(p2p.Lock); p2p.Frames.clear(); }
    PeerInsists(2437,probe,[&]{
        std::lock_guard<std::mutex> l(p2p.Lock);
        for(auto &f:p2p.Frames)if(f.Bytes[0]==0x50 && !memcmp(&f.Bytes[10],deviceMac,6))frame=f.Bytes;
        return !frame.empty();
    });
    UINT8 scratch[1024];
    aic_p2p_info info;
    CHECK(aic_p2p_get_elements(&info,&frame[36],frame.size()-36,scratch,sizeof(scratch)));
    CHECK(info.device.name_length==4 && !memcmp(info.device.address,deviceMac,6));
    return info.group_capability;
}
static void TestAdvertised()
{
    CLOCK clock;
    auto w=CreateDirectDevice();
    NETADAPTER_INIT init={};
    init.Type=WIFI_ADAPTER_WIFI_DIRECT_ROLE;
    CHECK(AicCreateAdapter(w,&init)==STATUS_SUCCESS);
    const USHORT port=w->Port[1].PortId;
    Advertise(w);
    SetCapability(w,2,0x20);
    Listen(w,WDI_P2P_LISTEN_STATE_HIGH_AVAILABILITY);
    CHECK(AnsweredCapability()==0x20);
    for(int round=0;round<2;++round) {
        CHECK(Ended(Mode(w,WDI_OPERATION_MODE_P2P_GO))==NDIS_STATUS_SUCCESS);
        SetCapability(w,port,0x0b);
        CHECK(AnsweredCapability()==0x20); // there is none yet
        CHECK(Ended(Submit(w,StartGroup(6)))==NDIS_STATUS_SUCCESS);
        CHECK(AnsweredCapability()==0x0b);
        InCell([]{
            UINT8 scratch[256];
            aic_p2p_info info;
            CHECK(aic_p2p_get_elements(&info,&cell.Beacon[36],cell.Beacon.size()-36,scratch,sizeof(scratch)));
            CHECK(info.group_capability==0x0b);
        });
        CHECK(Ended(StopGroup(w))==NDIS_STATUS_SUCCESS);
        CHECK(AnsweredCapability()==0x20);
    }
    // Not even when the system says so for the device.
    SetCapability(w,2,0x21);
    CHECK(AnsweredCapability()==0x20);
    Destroy(w);
}
/* ---- wake-on-WLAN: what driver.cpp does with the settings, and the framework ---- */

static bool Said(const std::string &what)
{
    std::lock_guard<std::mutex> l(guard);
    return std::count(standby.Steps.begin(),standby.Steps.end(),what)!=0;
}
static void WaitSaid(const std::string &what)
{
    WaitFor([&]{ return std::count(standby.Steps.begin(),standby.Steps.end(),what)!=0; });
}
static void WaitHeld(int held) { WaitFor([&]{ return standby.Held==held; }); }
static void Display(AIC_WIFI *w,bool on)
{
    InterlockedExchange(&w->Standby.DisplayOff,!on);
    KeSetEvent(&w->Wake,IO_NO_INCREMENT,FALSE);
}
static AIC_WIFI *CreateWake(ULONG mode,ULONG probe=0,const DEVICE &device={0xa69c,0x8d81,0,FALSE,FALSE},bool direct=false)
{
    auto w=Create(AIC_MODE_HT|AIC_MODE_VHT,0,device,direct);
    w->Standby.Mode=mode;
    w->Standby.Probe=probe;
    w->Standby.Ready=(mode&AIC_WAKE_ON)!=0;
    return w;
}
// The same as DisarmWifi.
static void Disarm(AIC_WIFI *w)
{
    InterlockedExchange(&w->Standby.Disarmed,TRUE);
    KeSetEvent(&w->Wake,IO_NO_INCREMENT,FALSE);
}
// From D0 to D3, as ArmWifi and LeaveWifi in driver.cpp. No transfer may be left.
static bool Down(AIC_WIFI *w,bool address=false)
{
    static const UCHAR host[4]={10,1,2,3};
    InterlockedExchange(&w->Standby.Disarmed,FALSE);
    if(address)memcpy(w->Standby.Host,host,4);
    else memset(w->Standby.Host,0,4);
    if(!NT_SUCCESS(AicEngineOrder(w,AicOrderArm))) {
        Disarm(w);
        return false;
    }
    CHECK(firmware.Narrowed);
    if(!NT_SUCCESS(AicEngineOrder(w,AicOrderSuspend)))return false;
    CHECK(w->Phase==AicSuspended);
    for(auto p:Pipes())CHECK(!fake_pending(p));
    return true;
}
static size_t Arrived()
{
    std::lock_guard<std::mutex> l(air.Lock);
    return air.Frames.size();
}
static void TestStandby()
{
    // Without the settings there is nothing of it.
    auto w=CreateWake(0);
    Up(w);
    Join(w,true,2);
    Display(w,false);
    Pass(10000);
    CHECK(!firmware.Wakes && !firmware.Words && !standby.Holds && !standby.Offered && !standby.Bitmaps && !Said("firmware asked"));
    CHECK(AicEngineOrder(w,AicOrderArm)==STATUS_DEVICE_BUSY);
    Exchange(w,2,false);
    Destroy(w);

    // Only the questions.
    for(const ULONG probe:{1u,2u}) {
        w=CreateWake(0,probe);
        Up(w);
        WaitSaid("firmware asked");
        CHECK(firmware.Wakes==1 && firmware.Words==(probe==2?3:0) && Said("wake message answered"));
        Display(w,false);
        Join(w,true,2);
        Exchange(w,2,false);
        CHECK(!standby.Holds && !standby.Offered && AicEngineOrder(w,AicOrderArm)==STATUS_DEVICE_BUSY);
        // Every start asks again.
        CHECK(AicEngineOrder(w,AicOrderStop)==STATUS_SUCCESS);
        Up(w);
        WaitFor([]{ return firmware.Wakes==2; });
        Destroy(w);
    }
    // The number of the message means something else there.
    w=CreateWake(AIC_WAKE_ON,2,{0x368b,0x8d91,0,FALSE,FALSE});
    Up(w);
    WaitSaid("chip cannot be asked!");
    Display(w,false);
    Pass(3000);
    CHECK(!firmware.Wakes && !firmware.Words && standby.Held==1);
    Destroy(w);
    // No answer to one of them: the others go on, and the device stays in D0.
    for(const int mute:{(int)AIC_MM_SET_VENDOR_HWCONFIG_REQ,(int)AIC_DBG_MEM_READ_REQ}) {
        w=CreateWake(AIC_WAKE_ON);
        firmware.Mute=mute;
        Up(w);
        Display(w,false);
        Join(w,true,2);
        WaitSaid("no answer!");
        Exchange(w,2,false);
        Pass(10000);
        CHECK(!deviceFailed && History().empty() && standby.Held==1 && firmware.Unanswered==1);
        CHECK(AicEngineOrder(w,AicOrderArm)==STATUS_DEVICE_BUSY);
        Destroy(w);
    }
    // Loaded without the setting, or something else in its place; and without that look.
    for(int how=0;how<5;++how) {
        w=CreateWake(how<4?AIC_WAKE_ON:AIC_WAKE_ON|AIC_WAKE_UNCHECKED);
        if(how==0 || how==4)firmware.Keep=0x00000900;
        if(how==1)firmware.Known=0;
        if(how==2)firmware.Config=0;
        if(how==3)firmware.Config=0x40000000;
        Up(w);
        Display(w,false);
        WaitSaid(how<4?"firmware asked!":"firmware asked");
        if(how<4)Pass(3000);
        else WaitHeld(0);
        CHECK(standby.Held==(how<4) && firmware.Words==(how==0?3:how==1?2:how<4?1:0));
        Destroy(w);
    }

    // Down and up; the link stays.
    {
        w=CreateWake(AIC_WAKE_ON);
        Up(w);
        CHECK(standby.Offered==1 && standby.Bitmaps==1 && standby.Arps==1);
        WaitSaid("firmware asked");
        CHECK(standby.Held==1 && AicEngineOrder(w,AicOrderArm)==STATUS_DEVICE_BUSY); // the display
        Join(w,true,2);
        Display(w,false);
        for(int i=1;i<=3;++i) {
            WaitHeld(0);
            CHECK(Down(w) && firmware.Wakes==1+i && firmware.Narrow==i);
            // Nothing is sent, however long it takes.
            const int commands=firmware.Commands;
            Setup([]{ air.Echo=false; air.Frames.clear(); });
            for(int k=0;k<5;++k)Transmit(w->Port->Adapter,Outgoing(std::vector<UCHAR>(200),0x0800,2));
            Pass(20000);
            CHECK(firmware.Commands==commands && !standby.Held && !Arrived());
            UINT32 task=0;
            if(i==2) {
                task=Submit(w,Request(WDI_SET_DEFAULT_KEY_ID));
                WaitHeld(1);
                CHECK(!requests.at(task)->Completed);
            }
            if(i==3) {
                Display(w,true);
                WaitHeld(1);
            }
            CHECK(firmware.Commands==commands);
            CHECK(AicEngineOrder(w,AicOrderStart)==STATUS_SUCCESS && w->Phase==AicUp);
            if(task)CHECK(Completed(task)==STATUS_SUCCESS);
            WaitFor([]{ return Arrived()==5; });
            // What has woken it, and the same for somebody else. The system hears of it once.
            std::vector<UCHAR> magic(28+102,2);
            std::fill(magic.begin()+28,magic.begin()+34,0xff);
            for(int k=0;k<16;++k)std::copy_n(w->Port->Identity.mac,6,magic.begin()+34+6*k);
            const int reported=standby.Reported;
            { std::lock_guard<std::mutex> l(guard); received.clear(); }
            for(int k=0;k<2;++k) {
                std::lock_guard<std::mutex> l(air.Lock);
                Air(magic.data(),magic.size(),0x0800,true);
                magic.back()^=1;
            }
            WaitFor([]{ return received.size()==2; }); // later than the log
            Exchange(w,2,false);
            CHECK(standby.Reported==reported); // only the D0 entry may
            AicStandbyReport(w);
            CHECK(standby.Reported==reported+1);
            AicStandbyReport(w);
            CHECK(standby.Reported==reported+1);
            std::lock_guard<std::mutex> l(guard);
            CHECK(standby.Woken.size()==4 && standby.Woken[0].Magic && !standby.Woken[1].Magic);
            CHECK(standby.Woken[0].EtherType==0x0800 && standby.Woken[0].Length==8+130 && !standby.Woken[0].ToAll);
            standby.Woken.clear();
        }
        CHECK(standby.Held==1 && !deviceFailed && History().empty());
        CHECK(All<FAREWELL>(WDI_INDICATION_DISASSOCIATION).empty());
        Destroy(w);
    }
    // The firmware answers ARP from Arm until the device is back, also when it never left.
    w=CreateWake(AIC_WAKE_ON);
    Up(w);
    Display(w,false);
    WaitHeld(0);
    CHECK(Down(w,true) && !firmware.ArpOn); // no link
    CHECK(AicEngineOrder(w,AicOrderStart)==STATUS_SUCCESS);
    const int before=standby.Reported;
    AicStandbyReport(w); // something else has woken it
    CHECK(standby.Reported==before);
    Disarm(w);
    WaitFor([]{ return !firmware.Narrowed; });
    Join(w,true,2);
    for(int i=1;i<=3;++i) {
        WaitHeld(0);
        if(i<3) {
            CHECK(Down(w,true) && firmware.ArpOn==i && firmware.ArpOff==i-1);
            CHECK(AicEngineOrder(w,AicOrderStart)==STATUS_SUCCESS);
        } else {
            InterlockedExchange(&w->Standby.Disarmed,FALSE);
            CHECK(AicEngineOrder(w,AicOrderArm)==STATUS_SUCCESS && firmware.ArpOn==i);
        }
        Pass(1000);
        CHECK(firmware.ArpOff==i-1 && firmware.Narrowed && firmware.Narrow==1+i && firmware.Wide==i);
        Disarm(w);
        WaitFor([&]{ return firmware.ArpOff==i; });
        CHECK(!firmware.Narrowed && firmware.Wide==1+i); // before ARP
        Exchange(w,2,false);
    }
    // An address that has gone in between.
    CHECK(Down(w,true) && AicEngineOrder(w,AicOrderStart)==STATUS_SUCCESS);
    CHECK(Down(w) && firmware.ArpOn==4 && firmware.ArpOff==4);
    CHECK(AicEngineOrder(w,AicOrderStart)==STATUS_SUCCESS);
    Disarm(w);
    Exchange(w,2,false);
    CHECK(firmware.ArpOff==4 && !deviceFailed && History().empty());
    // No answer to it: the device stays in D0.
    firmware.Mute=AIC_MM_SET_ARPOFFLOAD_REQ;
    WaitHeld(0);
    CHECK(!Down(w,true) && w->Phase==AicUp);
    WaitHeld(1);
    firmware.Mute=-1;
    Exchange(w,2,false);
    Destroy(w);
    // The same for the filter; what had been asked before is taken back.
    w=CreateWake(AIC_WAKE_ON);
    Up(w);
    Join(w,true,2);
    Display(w,false);
    WaitHeld(0);
    firmware.Mute=AIC_MM_SET_FILTER_REQ;
    CHECK(!Down(w,true) && w->Phase==AicUp && firmware.ArpOn==1);
    firmware.Mute=-1;
    WaitHeld(1);
    WaitFor([]{ return firmware.ArpOff==1; });
    CHECK(firmware.Wide==1 && !firmware.Narrow);
    Exchange(w,2,false);
    Destroy(w);

    // Without a link; the framework gives no reference at first.
    w=CreateWake(AIC_WAKE_ON);
    standby.Refuse=true;
    Up(w);
    WaitSaid("firmware asked");
    CHECK(!standby.Holds && AicEngineOrder(w,AicOrderArm)==STATUS_DEVICE_BUSY);
    standby.Refuse=false;
    Display(w,true);
    WaitHeld(1);
    Display(w,false);
    WaitHeld(0);
    CHECK(Down(w) && AicEngineOrder(w,AicOrderStart)==STATUS_SUCCESS);
    Join(w,true,2);
    Exchange(w,2,false);
    Destroy(w);

    // A scan keeps the device in D0. One that begins too late costs the station, as ever.
    w=CreateWake(AIC_WAKE_ON);
    Up(w);
    Display(w,false);
    WaitHeld(0);
    firmware.HoldScan=true;
    UINT32 scan=Submit(w,Request(WDI_TASK_SCAN));
    CHECK(Completed(scan)==STATUS_SUCCESS);
    WaitHeld(1);
    CHECK(AicEngineOrder(w,AicOrderArm)==STATUS_DEVICE_BUSY);
    auto cancel=Request(WDI_ABORT_TASK);
    cancel->Abort.CancelParameters={WDI_TASK_SCAN,scan};
    CHECK(Completed(Submit(w,cancel))==STATUS_SUCCESS && Ended(scan)==ABORTED);
    WaitHeld(0);
    CHECK(AicEngineOrder(w,AicOrderArm)==STATUS_SUCCESS);
    scan=Submit(w,Request(WDI_TASK_SCAN));
    CHECK(Completed(scan)==STATUS_SUCCESS);
    CHECK(AicEngineOrder(w,AicOrderSuspend)==STATUS_DEVICE_BUSY && w->Phase==AicUp && Said("scan!"));
    CHECK(AicEngineOrder(w,AicOrderStop)==STATUS_SUCCESS && w->Phase==AicDown && Ended(scan)==ABORTED);
    firmware.HoldScan=false;
    Up(w);
    Join(w,true,2);
    Exchange(w,2,false);
    Destroy(w);

    // No answer on the way down: the station is as it was, and there is no second try.
    for(const int mute:{(int)AIC_MM_SET_VENDOR_HWCONFIG_REQ,(int)AIC_MM_SET_FILTER_REQ}) {
        w=CreateWake(AIC_WAKE_ON);
        Up(w);
        Join(w,true,2);
        Display(w,false);
        WaitHeld(0);
        firmware.Mute=mute;
        CHECK(!Down(w) && w->Phase==AicUp);
        WaitHeld(1);
        firmware.Mute=-1;
        Exchange(w,2,false);
        CHECK(!deviceFailed && AicEngineOrder(w,AicOrderArm)==STATUS_DEVICE_BUSY);
        CHECK(All<FAREWELL>(WDI_INDICATION_DISASSOCIATION).empty());
        Destroy(w);
    }

    // The firmware has not survived: as if it had gone in D0. Or the end comes while it is
    // suspended.
    for(int how=0;how<5;++how) {
        w=CreateWake(AIC_WAKE_ON);
        Up(w);
        Join(w,true,2);
        Display(w,false);
        WaitHeld(0);
        CHECK(Down(w));
        if(how==0)firmware.Mute=AIC_MM_GET_STA_INFO_REQ;
        if(how==2)for(auto p:Pipes())fake_break(p,STATUS_DEVICE_NOT_CONNECTED);
        const NTSTATUS up=how<3?AicEngineOrder(w,AicOrderStart):STATUS_UNSUCCESSFUL;
        CHECK(how>1 || NT_SUCCESS(up));
        if(how==1)for(auto p:Pipes())fake_break(p,STATUS_DEVICE_NOT_CONNECTED);
        if(NT_SUCCESS(up))WaitFor([]{ return deviceFailed==1; });
        if(how==3) {
            CHECK(AicEngineOrder(w,AicOrderStop)==STATUS_SUCCESS && w->Phase==AicDead && !deviceFailed);
            CHECK(AicEngineOrder(w,AicOrderStart)==STATUS_DEVICE_HARDWARE_ERROR);
        }
        if(how==4)AicEngineOrder(w,AicOrderQuit);
        WaitFor([]{
            for(auto &i:indications)
                if(i.Id==WDI_INDICATION_DISASSOCIATION)return true;
            return false;
        });
        Destroy(w);
    }

    // A device that listens for others is quiet while the display is off, and a group keeps
    // the device in D0.
    {
        CLOCK clock;
        w=CreateWake(AIC_WAKE_ON,0,{0xa69c,0x8d81,0,FALSE,FALSE},true);
        Up(w);
        CHECK(AicCreateDirect(w,nullptr)==STATUS_SUCCESS);
        w->GroupListenMs=100;
        NETADAPTER_INIT init={};
        init.Type=WIFI_ADAPTER_WIFI_DIRECT_ROLE;
        CHECK(AicCreateAdapter(w,&init)==STATUS_SUCCESS && standby.Offered==1 && standby.Bitmaps==1);
        Listen(w,WDI_P2P_LISTEN_STATE_HIGH_AVAILABILITY);
        const auto stays=[] {
            const int before=p2p.Stays;
            Pass(5000);
            return p2p.Stays-before;
        };
        CHECK(stays());
        Display(w,false);
        WaitHeld(0);
        Pass(1000); // one under way ends
        CHECK(!stays());
        CHECK(Down(w));
        Display(w,true);
        WaitHeld(1);
        CHECK(!stays());
        CHECK(AicEngineOrder(w,AicOrderStart)==STATUS_SUCCESS && stays());
        Advertise(w);
        CHECK(Ended(Mode(w,WDI_OPERATION_MODE_P2P_GO))==NDIS_STATUS_SUCCESS);
        CHECK(Ended(Submit(w,StartGroup(6)))==NDIS_STATUS_SUCCESS);
        Display(w,false);
        Pass(3000);
        CHECK(standby.Held==1 && AicEngineOrder(w,AicOrderArm)==STATUS_DEVICE_BUSY);
        CHECK(Ended(StopGroup(w))==NDIS_STATUS_SUCCESS);
        WaitHeld(0);
        CHECK(Down(w) && AicEngineOrder(w,AicOrderStart)==STATUS_SUCCESS);
        Destroy(w);
    }

    // Anything at any time.
    w=CreateWake(AIC_WAKE_ON);
    Up(w);
    Join(w,true,2);
    Setup([]{ air.Echo=false; air.Frames.clear(); });
    int kept=0;
    for(int i=0;i<60;++i) {
        Display(w,i%7==3);
        if(i%3==0)Submit(w,Request(WDI_TASK_SCAN));
        if(i%4==1)Submit(w,Request(WDI_SET_DEFAULT_KEY_ID));
        Transmit(w->Port->Adapter,Outgoing(std::vector<UCHAR>(300),0x0800,2));
        if(i%5)Pass((ULONG)(i*97%160));
        if(!NT_SUCCESS(AicEngineOrder(w,AicOrderArm)))continue;
        if(!NT_SUCCESS(AicEngineOrder(w,AicOrderSuspend)))continue;
        ++kept;
        if(i%2)Pass(20);
        CHECK(AicEngineOrder(w,AicOrderStart)==STATUS_SUCCESS);
    }
    WaitFor([]{ return Arrived()==60; }); // none is lost
    CHECK(kept && !deviceFailed && All<FAREWELL>(WDI_INDICATION_DISASSOCIATION).empty());
    Exchange(w,2,false);
    Destroy(w);
}
// Says where every thread stands, if there is a debugger to ask.
static void TimeOver(int)
{
    static const char text[]="FAIL: the time is over\n";
    if(write(STDERR_FILENO,text,sizeof(text)-1)<0)_exit(142);
    static char id[16];
    snprintf(id,sizeof(id),"%d",(int)getpid());
    const pid_t child=fork();
    if(!child) {
        dup2(STDERR_FILENO,STDOUT_FILENO);
        execlp("gdb","gdb","-q","-batch","-p",id,"-ex","thread apply all bt 25",(char *)nullptr);
        _exit(1);
    }
    if(child>0)waitpid(child,nullptr,0);
    _exit(142);
}
int main()
{
    prctl(PR_SET_PTRACER,PR_SET_PTRACER_ANY,0,0,0);
    signal(SIGALRM,TimeOver);
    const char *limit=getenv("AIC_TEST_SECONDS");
    alarm(limit?atoi(limit):150);
    fake_init();
    TestStream();
    TestOrder();
    TestScan();
    TestNames();
    TestAbort();
    TestPower();
    for(auto what:{Lost::DataIn,Lost::MessageIn,Lost::MessageOut,Lost::All})
        for(bool scanning:{false,true})TestLost(what,scanning);
    TestSilence();
    TestRace();
    TestKnownStart();
    TestCoexistence();
    TestOpen();
    TestChips();
    TestCardWithoutFirmware();
    TestHe();
    TestNoWep();
    TestWpa2();
    TestAttempts();
    TestVanish();
    TestLinkEnds();
    TestRoam();
    TestRoamCut();
    TestWeak();
    TestLinkRace();
    TestMethods();
    TestRoamMethods();
    TestSae();
    TestManagement();
    TestLater();
    TestAcks();
    TestDirectDevice();
    TestDirectAway();
    TestDirectSearch();
    TestDirectFound();
    TestGroup();
    TestAdvertised();
    for(bool peers:{false,true})TestOwner(peers);
    TestFollow();
    TestGroupKinds();
    TestLodged();
    TestRoamGroup();
    TestShared();
    TestDeafCured();
    TestIncurable();
    TestCycle();
    TestUnanswered();
    TestStartFails();
    TestNotDeaf();
    TestDeafInterrupted();
    TestStandby();
    puts("PASS: stream order, terminators and stop; reordering against its timer; merged acknowledgements; scan, abort, reset, radio, power, lost bus, silence, races; open and WPA2 links, keys, data both ways, candidates, link ends; protected management frames, SAE, a confirm that is held up, SA Query, delays by the AP; Wi-Fi Direct: found, negotiation both ways, searches beside scans, a client beside the station, the owner with two clients; a deaf receiver: cured, incurable, false alarms, interrupted; wake-on-WLAN: questions, down and up, refusals, lost firmware");
    fflush(stdout);
    _exit(0); // the threads of the fake controller never end
}

/* SPDX-License-Identifier: GPL-2.0-or-later */
// WDI_TASK_CONNECT and WDI_TASK_DISCONNECT, the state of the link, and what the
// system hears about both.
#include "wifi.h"

enum {
    AIC_REASON_LEAVING = 3,
    AIC_REASON_INACTIVITY = 4,
    AIC_CAPABILITY_ESS = 0x0001,
    AIC_CAPABILITY_PRIVACY = 0x0010,
    AIC_CAPABILITIES_OURS = 0x0431, // ESS, privacy, short preamble, short slot
    AIC_LISTEN_INTERVAL = 5,        // only repeated to the system
    AIC_WATCH_MS = 4000,
    AIC_FIRST_WATCH_MS = 1000,
    AIC_SAMPLE_MS = 1000, // under load
    AIC_AWAY_MS = 300,              // longest visit to another channel in a scan
    AIC_AWAY_MARGIN_MS = 200,       // beyond a visit whose length is known
    AIC_CSA_MS = 5000,
    // An AP that says "later" means its SA Query, which takes a second.
    AIC_DELAY_MS = 1100,
    AIC_DELAYS = 2,
    AIC_SCAN_END_MS = 20, // between two looks at a scan that is about to end
    // dBm: a signal is weak from the one down, and good enough again from the other up.
    AIC_WEAK_DBM = -75,
    AIC_FAIR_DBM = -70,
    AIC_WEAK_MS = 8000, // for so long, before the system is asked for something better
    AIC_ASK_MS = 60000, // until it is asked again; twice as long each time
    AIC_ASK_MOST_MS = 480000,
    AIC_ASK_TEST_MS = 20000 // with RoamTest
};

static VOID Put16(UCHAR *p,ULONG v)
{
    p[0]=(UCHAR)v;
    p[1]=(UCHAR)(v>>8);
}
static WDI_BAND_ID Band(UINT16 frequency) { return frequency<5000?WDI_BAND_ID_2400:WDI_BAND_ID_5000; }
static WDI_PHY_TYPE Phy(UCHAR mode,UINT16 frequency)
{
    switch(mode) {
    case AIC_MODE_HE: return WDI_PHY_TYPE_HE;
    case AIC_MODE_VHT: return WDI_PHY_TYPE_VHT;
    case AIC_MODE_HT: return WDI_PHY_TYPE_HT;
    default: return frequency<5000?WDI_PHY_TYPE_ERP:WDI_PHY_TYPE_OFDM;
    }
}
static BOOLEAN Moved(ULONG rate,ULONG told)
{
    const ULONG high=max(rate,told);
    return high-min(rate,told)>high/4;
}

/* ---- indications ---- */

static WDI_ASSOC_STATUS AssociationStatus(int outcome)
{
    switch(outcome) {
    case AIC_STA_CONNECTED: return WDI_ASSOC_STATUS_SUCCESS;
    case AIC_STA_REJECTED: return WDI_ASSOC_STATUS_ASSOC_FAILED_BY_PEER;
    case AIC_STA_LOST: return WDI_ASSOC_STATUS_ASSOC_EXCHANGE_FAILURE;
    case AIC_STA_TIMEOUT: return WDI_ASSOC_STATUS_UNREACHABLE;
    case AIC_STA_ABORTED: return WDI_ASSOC_STATUS_ABORTED;
    default: return WDI_ASSOC_STATUS_FAILURE;
    }
}
static AIC_TASK PortOf(USHORT number,UINT32 ihv) { return {0,number,0,ihv}; }

static VOID IndicateAssociation(AIC_PORT *port)
{
    AIC_CONNECT_TASK &c=port->Connect;
    AIC_CANDIDATE &candidate=c.Candidates[c.Current];
    const BOOLEAN success=c.Outcome==AIC_STA_CONNECTED;
    WDI_INDICATION_ASSOCIATION_RESULT_LIST p;
    NDIS_STATUS status=p.AssociationResults.AllocateElements(1,0);
    if(status!=NDIS_STATUS_SUCCESS) {
        AicTraceFailure("association result",0,(ULONG)status);
        return;
    }
    auto &e=p.AssociationResults.pElements[0];
    auto &r=e.AssociationResultParameters;
    RtlCopyMemory(e.BSSID.Address,candidate.Bssid,6);
    r.AssociationStatus=!success && c.SaeStatus?c.SaeStatus:AssociationStatus(c.Outcome);
    r.StatusCode=success?0:c.Code;
    r.ReAssociation=FALSE;
    r.AuthAlgorithm=candidate.Sae?WDI_AUTH_ALGO_WPA3_SAE:c.Protected?WDI_AUTH_ALGO_RSNA_PSK:WDI_AUTH_ALGO_80211_OPEN;
    r.UnicastCipherAlgorithm=c.Protected?WDI_CIPHER_ALGO_CCMP:c.OpenCipher;
    r.MulticastDataCipherAlgorithm=r.UnicastCipherAlgorithm;
    r.MulticastMgmtCipherAlgorithm=candidate.Mfp?WDI_CIPHER_ALGO_BIP:WDI_CIPHER_ALGO_NONE;
    // The system opens the port itself, for open networks as well.
    r.PortAuthorized=FALSE;
    r.WMMQoSEnabled=success && port->Link.Qos;
    r.DSInfo=WDI_DS_UNKNOWN;
    r.BandID=Band(candidate.Frequency);
    r.IHVAssociationStatus=success?0:(UINT32)c.Outcome;
    if(success) {
        // The key handshake compares its RSN elements with these.
        e.AssociationRequestFrame.SimpleAssign(c.Request,c.RequestLength);
        e.Optional.AssociationRequestFrame_IsPresent=1;
        e.AssociationResponseFrame.SimpleAssign(c.Response,c.ResponseLength);
        e.Optional.AssociationResponseFrame_IsPresent=1;
        e.BeaconProbeResponse.SimpleAssign(candidate.Body,candidate.Length);
        e.Optional.BeaconProbeResponse_IsPresent=1;
    }
    // A refusal by the AP has to come with the frame that says so.
    if(candidate.Sae && port->Sae.AnswerLength && (success || r.AssociationStatus==WDI_ASSOC_STATUS_AUTH_FAILED_BY_PEER)) {
        e.AuthenticationResponseFrame.SimpleAssign(port->Sae.Answer,port->Sae.AnswerLength);
        e.Optional.AuthenticationResponseFrame_IsPresent=1;
    }
    WDI_PHY_TYPE phy=Phy(success?port->Link.Mode:0,candidate.Frequency);
    e.ActivePhyTypeList.SimpleAssign(&phy,1);
    UINT8 *tlv=nullptr;
    ULONG length=0;
    status=GenerateWdiIndicationAssociationResultFromIhv(&p,0,&port->Wifi->Tlv,&length,&tlv);
    if(status!=NDIS_STATUS_SUCCESS) {
        AicTraceFailure("association result",1,(ULONG)status);
        return;
    }
    AicIndicate(port->Wifi,WDI_INDICATION_ASSOCIATION_RESULT,&c.Task,FALSE,NDIS_STATUS_SUCCESS,tlv,length);
    FreeGenerated(tlv);
}
static VOID IndicateLink(AIC_PORT *port)
{
    static const UINT32 widths[]={20,40,80};
    AIC_LINK &l=port->Link;
    WDI_INDICATION_LINK_STATE_CHANGE_PARAMETERS p;
    WDI_LINK_INFO_CONTAINER link;
    auto &c=p.LinkStateChangeParameters;
    RtlCopyMemory(c.PeerMACAddress.Address,l.Bssid,6);
    // Until a frame has come the rates count as equal.
    c.TxLinkSpeed=l.Rate;
    c.RxLinkSpeed=l.ReceiveRate?l.ReceiveRate:l.Rate;
    c.LinkQuality=(UINT8)aic_link_quality(l.Rssi);
    link.LinkID=0;
    RtlCopyMemory(link.LocalLinkMACAddress.Address,port->Identity.mac,6);
    RtlCopyMemory(link.PeerLinkMACAddress.Address,l.Bssid,6);
    link.ChannelNumber=aic_channel_number(l.Frequency);
    link.BandId=Band(l.Frequency);
    link.RSSI=l.Rssi;
    link.Bandwidth=widths[min((ULONG)l.Width,(ULONG)ARRAYSIZE(widths)-1)];
    p.LinkInfo.SimpleAssign(&link,1);
    UINT8 *tlv=nullptr;
    ULONG length=0;
    const NDIS_STATUS status=GenerateWdiIndicationLinkStateChangeFromIhv(&p,0,&port->Wifi->Tlv,&length,&tlv);
    l.ToldRssi=l.Rssi;
    l.ToldRate=l.Rate;
    l.ToldReceiveRate=l.ReceiveRate;
    if(status!=NDIS_STATUS_SUCCESS) {
        AicTraceFailure("link state",0,(ULONG)status);
        return;
    }
    const AIC_TASK whom=PortOf(l.PortId,l.Ihv);
    AicIndicate(port->Wifi,WDI_INDICATION_LINK_STATE_CHANGE,&whom,FALSE,NDIS_STATUS_SUCCESS,tlv,length);
    FreeGenerated(tlv);
}
static VOID IndicateDisassociation(AIC_PORT *port)
{
    AIC_LINK &l=port->Link;
    WDI_INDICATION_DISASSOCIATION_PARAMETERS p;
    UCHAR frame[2];
    auto &d=p.DisconnectIndicationParameters;
    RtlCopyMemory(d.MacAddress.Address,l.Bssid,6);
    if(l.Local) {
        d.DisassociationWABIReason=port->Wifi->Phase==AicUp && !port->StationFailed?
            WDI_ASSOC_STATUS_DISASSOCIATED_BY_HOST:WDI_ASSOC_STATUS_DISASSOCIATE_BY_DEVICE_RESET;
    } else if(!l.Reason || l.Reason==AIC_REASON_INACTIVITY) {
        d.DisassociationWABIReason=WDI_ASSOC_STATUS_DISASSOCIATE_UNABLE_TO_MAINTAIN;
    } else {
        // The firmware does not tell the two kinds of farewell apart.
        d.DisassociationWABIReason=WDI_ASSOC_STATUS_PEER_DEAUTHENTICATED;
        Put16(frame,l.Reason);
        p.DeauthFrame.SimpleAssign(frame,sizeof(frame));
        p.Optional.DeauthFrame_IsPresent=1;
    }
    UINT8 *tlv=nullptr;
    ULONG length=0;
    const NDIS_STATUS status=GenerateWdiIndicationDisassociationFromIhv(&p,0,&port->Wifi->Tlv,&length,&tlv);
    if(status!=NDIS_STATUS_SUCCESS) {
        AicTraceFailure("disassociation",0,(ULONG)status);
        return;
    }
    const AIC_TASK whom=PortOf(l.PortId,l.Ihv);
    AicIndicate(port->Wifi,WDI_INDICATION_DISASSOCIATION,&whom,FALSE,NDIS_STATUS_SUCCESS,tlv,length);
    FreeGenerated(tlv);
}

/* ---- connect ---- */

template<class L,class V> static BOOLEAN Listed(const L &list,V value)
{
    for(UINT32 i=0;i<list.ElementCount;++i)
        if(list.pElements[i]==value)return TRUE;
    return FALSE;
}
template<class L> static BOOLEAN AddressListed(const L &list,const UCHAR *address,BOOLEAN wildcard)
{
    static const UCHAR any[6]={0xff,0xff,0xff,0xff,0xff,0xff};
    for(UINT32 i=0;i<list.ElementCount;++i) {
        const UCHAR *entry=list.pElements[i].Address;
        if(RtlCompareMemory(entry,address,6)==6 || (wildcard && RtlCompareMemory(entry,any,6)==6))return TRUE;
    }
    return FALSE;
}
// Whether the network, by its own beacon, takes the kind of connection asked
// for, and how. SAE comes first and needs protected management frames, which
// are used wherever both sides know them, or with OptionalPmf 0 only where the
// AP insists.
static BOOLEAN Suits(const AIC_CONNECT_TASK &c,const UCHAR *body,ULONG length,AIC_CANDIDATE *out)
{
    if(length<AIC_BSS_FIXED || length>AIC_BODY_MAX)return FALSE;
    size_t size;
    const uint8_t *elements=body+AIC_BSS_FIXED;
    const uint8_t *element=aic_element(elements,length-AIC_BSS_FIXED,AIC_ELEMENT_RSN,&size);
    out->Sae=out->Mfp=out->MfpRequired=out->H2e=FALSE;
    if(!c.Protected)return c.Setup || (!element && !(body[10]&AIC_CAPABILITY_PRIVACY));
    aic_rsn rsn;
    if(!element || !aic_rsn_get(element,size,&rsn) || !rsn.group_ccmp || !rsn.pairwise_ccmp)return FALSE;
    const BOOLEAN able=c.AllowMfp && rsn.mfp_capable && rsn.bip_cmac;
    out->Sae=c.AllowSae && rsn.sae && able;
    out->MfpRequired=out->Sae || rsn.mfp_required;
    out->Mfp=able && (c.OptionalMfp || out->MfpRequired);
    out->H2e=out->Sae && aic_rsnx_h2e(elements,length-AIC_BSS_FIXED);
    return (out->Sae || (c.AllowPsk && rsn.psk)) && (out->Mfp || !out->MfpRequired);
}
static UINT16 Frequency(const AIC_PORT *port,WDI_BAND_ID band,UINT32 number)
{
    for(size_t i=0;i<port->Wifi->ChannelCount;++i) {
        const aic_channel &channel=port->Wifi->Channels[i];
        if(!(channel.flags&AIC_CHANNEL_DISABLED) && Band(channel.frequency)==band &&
            aic_channel_number(channel.frequency)==number)return channel.frequency;
    }
    return 0;
}
template<class P> static VOID TakeCandidates(AIC_PORT *port,const P &p)
{
    AIC_CONNECT_TASK &c=port->Connect;
    const auto &wanted=p.ConnectParameters;
    const BOOLEAN any=!wanted.Optional.AllowedBSSIDs_IsPresent || !wanted.AllowedBSSIDs.ElementCount;
    for(UINT32 i=0;i<p.PreferredBSSEntryList.ElementCount && c.Count<AIC_CANDIDATES;++i) {
        const auto &bss=p.PreferredBSSEntryList.pElements[i];
        const UCHAR *body=nullptr;
        ULONG length=0;
        if(bss.Optional.ProbeResponseFrame_IsPresent && bss.ProbeResponseFrame.ElementCount) {
            body=bss.ProbeResponseFrame.pElements;
            length=bss.ProbeResponseFrame.ElementCount;
        } else if(bss.Optional.BeaconFrame_IsPresent) {
            body=bss.BeaconFrame.pElements;
            length=bss.BeaconFrame.ElementCount;
        }
        const UINT16 frequency=Frequency(port,bss.ChannelInfo.BandId,bss.ChannelInfo.ChannelNumber);
        auto &out=c.Candidates[c.Count];
        if(!body || !frequency || !Suits(c,body,length,&out) ||
            (!any && !AddressListed(wanted.AllowedBSSIDs,bss.BSSID.Address,TRUE)) ||
            (wanted.Optional.DisallowedBSSIDs_IsPresent &&
                AddressListed(wanted.DisallowedBSSIDs,bss.BSSID.Address,FALSE))) {
            AicTraceConnect("candidate skipped",c.Number,i,0,frequency,0);
            continue;
        }
        ++c.Count;
        RtlCopyMemory(out.Bssid,bss.BSSID.Address,6);
        out.Frequency=frequency;
        out.Length=(USHORT)length;
        RtlCopyMemory(out.Body,body,length);
    }
}
// Protected Setup needs no keys: whatever the system calls it, nothing is encrypted. A
// network with WEP is none that we can join, although our lists name the pair (caps.cpp).
template<class L> static BOOLEAN TakeOpenCipher(AIC_CONNECT_TASK &c,const L &wanted)
{
    static const WDI_CIPHER_ALGORITHM known[]={WDI_CIPHER_ALGO_NONE,WDI_CIPHER_ALGO_WEP,WDI_CIPHER_ALGO_WEP40,
        WDI_CIPHER_ALGO_WEP104};
    for(ULONG i=0;i<(c.Setup?ARRAYSIZE(known):1);++i) {
        if(!Listed(wanted,known[i]))continue;
        c.OpenCipher=known[i];
        return TRUE;
    }
    return FALSE;
}
template<class P> static VOID TakeVendor(AIC_CONNECT_TASK &c,const P &wanted)
{
    const auto &vendor=wanted.AssociationRequestVendorIE;
    if(!wanted.Optional.AssociationRequestVendorIE_IsPresent || !vendor.ElementCount)return;
    if(vendor.ElementCount>sizeof(c.Elements)-AIC_RSN_SIZE-AIC_RSNX_SIZE) {
        AicTraceStep("vendor elements left out",STATUS_BUFFER_TOO_SMALL,vendor.ElementCount);
        return;
    }
    RtlCopyMemory(c.Vendor,vendor.pElements,vendor.ElementCount);
    c.VendorLength=vendor.ElementCount;
    c.Setup=AicSetupElements(c.Vendor,c.VendorLength);
}
template<class P> static NTSTATUS TakeRequest(AIC_PORT *port,const P &p)
{
    AIC_CONNECT_TASK &c=port->Connect;
    const auto &wanted=p.ConnectParameters;
    const BOOLEAN ccmp=Listed(wanted.UnicastCipherAlgorithms,WDI_CIPHER_ALGO_CCMP) &&
        Listed(wanted.MulticastCipherAlgorithms,WDI_CIPHER_ALGO_CCMP);
    const BOOLEAN any=!wanted.Optional.RsnaAkmSuites_IsPresent;
    c.AllowPsk=ccmp && Listed(wanted.AuthenticationAlgorithms,WDI_AUTH_ALGO_RSNA_PSK) &&
        (any || Listed(wanted.RsnaAkmSuites,rsna_akm_psk));
    c.AllowMfp=port->Wifi->Security>=AicSecurityPmf && wanted.ConnectionSettings.MFPEnabled;
    c.OptionalMfp=port->Wifi->OptionalPmf;
    c.AllowSae=ccmp && c.AllowMfp && port->Wifi->Security>=AicSecurityWpa3 &&
        Listed(wanted.AuthenticationAlgorithms,WDI_AUTH_ALGO_WPA3_SAE) &&
        (any || Listed(wanted.RsnaAkmSuites,rsna_akm_sae_pmk256));
    c.Protected=c.AllowPsk || c.AllowSae;
    TakeVendor(c,wanted);
    AicTraceDirect("security asked for, cipher",STATUS_SUCCESS,
        wanted.AuthenticationAlgorithms.ElementCount?(ULONG)wanted.AuthenticationAlgorithms.pElements[0]:0,
        wanted.UnicastCipherAlgorithms.ElementCount?(ULONG)wanted.UnicastCipherAlgorithms.pElements[0]:0);
    if(!c.Protected && (!Listed(wanted.AuthenticationAlgorithms,WDI_AUTH_ALGO_80211_OPEN) ||
        !TakeOpenCipher(c,wanted.UnicastCipherAlgorithms))) {
        // There is no reason for this among those of an association, and none has begun:
        // the request itself fails.
        AicTraceStep("security that we do not have",STATUS_NOT_SUPPORTED,c.Setup);
        return STATUS_NOT_SUPPORTED;
    }
    if(!wanted.SSIDList.ElementCount)return STATUS_INVALID_PARAMETER;
    const auto &ssid=wanted.SSIDList.pElements[0];
    if(!ssid.ElementCount || ssid.ElementCount>AIC_SSID_MAX)return STATUS_INVALID_PARAMETER;
    c.Ssid.length=(uint8_t)ssid.ElementCount;
    RtlCopyMemory(c.Ssid.bytes,ssid.pElements,ssid.ElementCount);
    TakeCandidates(port,p);
    return c.Count?STATUS_SUCCESS:STATUS_NOT_SUPPORTED;
}
static VOID PutElements(AIC_PORT *port,const AIC_CANDIDATE &candidate)
{
    AIC_CONNECT_TASK &c=port->Connect;
    ULONG n=0;
    if(c.Protected) {
        aic_rsn_put(c.Elements,candidate.Sae,candidate.Mfp,candidate.MfpRequired);
        n=AIC_RSN_SIZE;
    }
    if(candidate.H2e) {
        aic_rsnx_put(c.Elements+n);
        n+=AIC_RSNX_SIZE;
    }
    RtlCopyMemory(c.Elements+n,c.Vendor,c.VendorLength);
    c.ElementsLength=n+c.VendorLength;
    if(port->Number==AicClientGroup)
        c.ElementsLength=AicDirectAssociation(port->Wifi,c.Elements,c.ElementsLength,sizeof(c.Elements));
}
// Starts an attempt with the current candidate or one after it.
static BOOLEAN Attempt(AIC_PORT *port)
{
    AIC_CONNECT_TASK &c=port->Connect;
    AIC_WIFI *w=port->Wifi;
    if(port->Number!=AicClientStation && AicScanActive(w)) {
        // The station ends its scans itself; for the other one we wait.
        if(!w->Scan.Done && !w->Scan.Aborted)aic_sta_abort_scan(w->Port->Station);
        w->Scan.Aborted=TRUE;
        c.RetryAt=AicMilliseconds()+AIC_SCAN_END_MS;
        return TRUE;
    }
    for(;c.Current<c.Count;++c.Current) {
        const auto &candidate=c.Candidates[c.Current];
        aic_sta_connect_request request={};
        request.ssid=c.Ssid;
        request.bssid=candidate.Bssid;
        request.frequency=candidate.Frequency;
        request.auth=candidate.Sae?(uint8_t)AIC_AUTH_SAE:(uint8_t)AIC_AUTH_OPEN;
        // Also when the AP only offers it: without the flag the firmware does not
        // protect its own action frames, and the AP then ignores those that set up
        // aggregation. The vendor's driver gets "required" from wpa_supplicant as
        // soon as the AP can protect.
        request.mfp=candidate.Mfp;
        PutElements(port,candidate);
        request.pairwise_cipher=c.Protected?(uint8_t)AIC_SUITE_CCMP:(uint8_t)AIC_SUITE_NONE;
        request.ies=c.ElementsLength?c.Elements:nullptr;
        request.ies_length=c.ElementsLength;
        c.Done=c.Again=FALSE;
        c.RetryAt=0;
        c.SaeStatus=WDI_ASSOC_STATUS_SUCCESS;
        AicDataExpect(&port->Path,port->Identity.mac,candidate.Bssid);
        AicTraceSecurity(c.Number,c.Current,candidate.Sae,candidate.Mfp,candidate.MfpRequired,candidate.H2e);
        AicTraceConnect("attempt",c.Number,c.Current,0,candidate.Frequency,
            (ULONG)(AicMilliseconds()-c.Started));
        const int result=aic_sta_connect(port->Station,&request);
        if(result==AIC_STA_OK)return TRUE;
        AicTraceFailure("connect",result,port->Station->state);
    }
    AicDataExpect(&port->Path,nullptr,nullptr);
    return FALSE;
}
// What a connect and a roam task have in common before they begin.
static NTSTATUS MayBegin(AIC_PORT *port,const WDI_MESSAGE_HEADER *header)
{
    const AIC_WIFI *w=port->Wifi;
    if(w->Phase!=AicUp || !AicPortUp(port,header->PortId))return STATUS_DEVICE_NOT_READY;
    if(!w->RadioOn)return STATUS_INVALID_DEVICE_STATE;
    return port->Connect.Task.Id || port->Disconnect.Id || w->Quiet.Id?STATUS_DEVICE_BUSY:STATUS_SUCCESS;
}
// P: the parameters of either; they are of two types with the same members.
template<class P> static NTSTATUS Take(AIC_PORT *port,PCSTR what,NDIS_STATUS parsed,const P &p)
{
    AIC_CONNECT_TASK &c=port->Connect;
    RtlZeroMemory(&c,sizeof(c));
    c.Number=++port->Wifi->ConnectNumber;
    c.Started=AicMilliseconds();
    NTSTATUS status=AicTlvStatus(parsed);
    if(NT_SUCCESS(status))status=TakeRequest(port,p);
    AicTraceConnect(what,c.Number,c.Count,c.Protected,p.PreferredBSSEntryList.ElementCount,0);
    return status;
}
VOID AicTaskConnect(AIC_PORT *port,WIFIREQUEST request,const WDI_MESSAGE_HEADER *header,UINT length)
{
    AIC_CONNECT_TASK &c=port->Connect;
    NTSTATUS status=MayBegin(port,header);
    if(NT_SUCCESS(status) && port->Link.Up)status=STATUS_DEVICE_BUSY;
    if(NT_SUCCESS(status)) {
        WDI_TASK_CONNECT_PARAMETERS p;
        const NDIS_STATUS parsed=ParseWdiTaskConnectToIhv(length-sizeof(*header),
            (const UINT8 *)(header+1),&port->Wifi->Tlv,&p);
        status=Take(port,p.ConnectParameters.ConnectionSettings.RoamRequest?"roam":"request",parsed,p);
        CleanupParsedWdiTaskConnectToIhv(&p);
    }
    if(NT_SUCCESS(status)) {
        c.Task=AicTaskOf(WDI_TASK_CONNECT,header);
        if(!Attempt(port)) {
            c.Task.Id=0;
            status=STATUS_DEVICE_BUSY;
        }
    }
    AicComplete(request,header,status,sizeof(*header));
}
static VOID CompleteTask(AIC_PORT *port,NDIS_STATUS status)
{
    AIC_CONNECT_TASK &c=port->Connect;
    if(AicPortUp(port,c.Task.PortId))
        AicIndicate(port->Wifi,c.Task.Id==WDI_TASK_ROAM?(USHORT)WDI_INDICATION_ROAM_COMPLETE:
            (USHORT)WDI_INDICATION_CONNECT_COMPLETE,&c.Task,TRUE,status,nullptr,0);
    AicTraceConnect("end",c.Number,c.Current,c.Outcome,c.Code,(ULONG)(AicMilliseconds()-c.Started));
    c.Task.Id=0;
}
// To another access point of the same network. The system hears first that the old link
// has ended, then what became of each attempt, then the end of the task. There may be
// only one association at a time, so the old one ends before the first attempt, and when
// all of them fail, there is none left; the system connects again by itself.
// When the system puts the access point first that we have, everything stays as it is,
// which is allowed. Further down in the list it is a way back.
VOID AicTaskRoam(AIC_PORT *port,WIFIREQUEST request,const WDI_MESSAGE_HEADER *header,UINT length)
{
    AIC_CONNECT_TASK &c=port->Connect;
    const AIC_LINK &l=port->Link;
    BOOLEAN stay=FALSE;
    NTSTATUS status=MayBegin(port,header);
    if(NT_SUCCESS(status)) {
        WDI_TASK_ROAM_PARAMETERS p;
        const NDIS_STATUS parsed=ParseWdiTaskRoamToIhv(length-sizeof(*header),
            (const UINT8 *)(header+1),&port->Wifi->Tlv,&p);
        if(parsed==NDIS_STATUS_SUCCESS) {
            const auto &why=p.ConnectParameters.ConnectionSettings;
            AicTraceStation(AIC_STA_LOG_INFO,"roam, reason and trigger",why.RoamNeededReason,(ULONG)why.RoamTrigger);
        }
        status=Take(port,"roam task",parsed,p);
        CleanupParsedWdiTaskRoamToIhv(&p);
    }
    if(NT_SUCCESS(status)) {
        c.Task=AicTaskOf(WDI_TASK_ROAM,header);
        stay=l.Up && !l.Lost && !l.Query.Deadline &&
            RtlCompareMemory(c.Candidates[0].Bssid,l.Bssid,sizeof(l.Bssid))==sizeof(l.Bssid);
        if(l.Up && !stay) {
            c.Leaving=TRUE;
            // Refused when the link is about to end anyway.
            const int result=l.Lost?AIC_STA_OK:aic_sta_disconnect(port->Station,AIC_REASON_LEAVING);
            if(result!=AIC_STA_OK)AicTraceStep("roam: the link ends already",STATUS_INVALID_DEVICE_STATE,port->Station->state);
        } else if(!stay && !Attempt(port)) {
            c.Task.Id=0;
            status=STATUS_DEVICE_BUSY;
        }
    }
    AicComplete(request,header,status,sizeof(*header));
    if(stay) {
        AicTraceConnect("stays",c.Number,0,0,l.Frequency,0);
        CompleteTask(port,NDIS_STATUS_SUCCESS);
    }
}
static VOID FinishConnect(AIC_PORT *port,NDIS_STATUS status)
{
    AicDataExpect(&port->Path,nullptr,nullptr);
    CompleteTask(port,status);
}
static VOID Continue(AIC_PORT *port)
{
    AIC_CONNECT_TASK &c=port->Connect;
    if(Attempt(port))return;
    c.Current=c.Count-1;
    FinishConnect(port,NDIS_STATUS_FAILURE);
}
// Whether the attempt goes on with the same AP, of which nobody is told.
static BOOLEAN Resume(AIC_PORT *port)
{
    AIC_CONNECT_TASK &c=port->Connect;
    AIC_CANDIDATE &candidate=c.Candidates[c.Current];
    if(c.Again) {
        Continue(port);
        return TRUE;
    }
    // The AP asks our previous self, with an SA Query, whether it is still there.
    if(c.Outcome!=AIC_STA_REJECTED || c.SaeStatus || c.Code!=AIC_STATUS_TRY_LATER ||
        candidate.Delays==AIC_DELAYS)return FALSE;
    ++candidate.Delays;
    c.RetryAt=AicMilliseconds()+AIC_DELAY_MS;
    AicTraceConnect("later",c.Number,c.Current,c.Outcome,c.Code,AIC_DELAY_MS);
    return TRUE;
}
static VOID FinishAttempt(AIC_PORT *port)
{
    AIC_CONNECT_TASK &c=port->Connect;
    c.Done=FALSE;
    const BOOLEAN aborted=c.Aborted || c.Outcome==AIC_STA_ABORTED;
    const BOOLEAN usable=!aborted && c.Outcome!=AIC_STA_DEAD && !port->StationFailed && port->Wifi->Phase==AicUp;
    if(c.Outcome!=AIC_STA_CONNECTED && usable && Resume(port))return;
    if(AicPortUp(port,c.Task.PortId))IndicateAssociation(port);
    if(c.Outcome==AIC_STA_CONNECTED) {
        if(AicPortUp(port,c.Task.PortId)) {
            IndicateLink(port);
            port->Link.Told=TRUE;
        }
        port->WatchAt=AicMilliseconds()+AIC_FIRST_WATCH_MS;
        // The channel of a group has to come before the end of the task.
        if(port->Number==AicClientGroup && port->Link.Told)AicDirectJoined(port);
        FinishConnect(port,NDIS_STATUS_SUCCESS);
        return;
    }
    if(usable) {
        ++c.Current;
        Continue(port);
        return;
    }
    FinishConnect(port,aborted?NDIS_STATUS_REQUEST_ABORTED:NDIS_STATUS_FAILURE);
}

/* ---- disconnect ---- */

BOOLEAN AicLinkIdle(const AIC_PORT *port) { return !port->Connect.Task.Id && !port->Link.Up; }

BOOLEAN AicEndLink(AIC_PORT *port,USHORT reason)
{
    if(AicLinkIdle(port))return FALSE;
    // No further candidate.
    port->Connect.Aborted=TRUE;
    if(port->Connect.RetryAt) {
        // The station is idle and has nothing to end.
        port->Connect.RetryAt=0;
        port->Connect.Outcome=AIC_STA_ABORTED;
        port->Connect.Done=TRUE;
        return TRUE;
    }
    // Refused when the link is about to end anyway.
    const int result=aic_sta_disconnect(port->Station,reason?reason:(USHORT)AIC_REASON_LEAVING);
    if(result!=AIC_STA_OK)AicTraceStep("disconnect not needed",STATUS_INVALID_DEVICE_STATE,port->Station->state);
    return TRUE;
}
VOID AicTaskDisconnect(AIC_PORT *port,WIFIREQUEST request,const WDI_MESSAGE_HEADER *header,UINT length)
{
    WDI_TASK_DISCONNECT_PARAMETERS p;
    const NDIS_STATUS parsed=ParseWdiTaskDisconnectToIhv(length-sizeof(*header),
        (const UINT8 *)(header+1),&port->Wifi->Tlv,&p);
    const USHORT reason=(USHORT)p.DisconnectParameters.Disassociation80211Reason;
    CleanupParsedWdiTaskDisconnectToIhv(&p);
    NTSTATUS status=AicTlvStatus(parsed);
    if(NT_SUCCESS(status)) {
        if(port->Wifi->Phase!=AicUp || !AicPortUp(port,header->PortId))status=STATUS_DEVICE_NOT_READY;
        else if(port->Disconnect.Id)status=STATUS_DEVICE_BUSY;
    }
    if(NT_SUCCESS(status)) {
        port->Disconnect=AicTaskOf(WDI_TASK_DISCONNECT,header);
        AicTraceConnect("disconnect",port->Wifi->ConnectNumber,0,0,reason,0);
        AicEndLink(port,reason);
    }
    AicComplete(request,header,status,sizeof(*header));
}
static VOID FinishLink(AIC_PORT *port)
{
    AIC_LINK &l=port->Link;
    AicTraceConnect(l.Local?"link ended":"link lost",port->Wifi->ConnectNumber,0,0,l.Reason,
        (ULONG)(AicMilliseconds()-l.Since));
    if(l.Told && AicPortUp(port,l.PortId))IndicateDisassociation(port);
    RtlSecureZeroMemory(&l,sizeof(l));
    port->WatchAt=port->LookAt=port->ResumeAt=0;
}
VOID AicSettleLink(AIC_PORT *port,BOOLEAN failed)
{
    AIC_CONNECT_TASK &c=port->Connect;
    if(failed) {
        AicSaeEnd(port);
        if(c.Task.Id && !c.Done && !c.Leaving) {
            c.RetryAt=0;
            c.Outcome=AIC_STA_DEAD;
            c.Done=TRUE;
        }
        if(port->Link.Up && !port->Link.Lost)AicDisconnected(port,0,TRUE);
    }
    if(c.Task.Id && c.Done)FinishAttempt(port);
    if(port->Link.Lost)FinishLink(port);
    if(c.Leaving && !port->Link.Up) {
        c.Leaving=FALSE;
        AicTraceConnect("left",c.Number,0,0,0,(ULONG)(AicMilliseconds()-c.Started));
        if(c.Aborted)FinishConnect(port,NDIS_STATUS_REQUEST_ABORTED);
        else if(failed || port->Wifi->Phase!=AicUp)FinishConnect(port,NDIS_STATUS_FAILURE);
        else Continue(port);
    }
    if(port->Disconnect.Id && AicLinkIdle(port)) {
        if(AicPortUp(port,port->Disconnect.PortId))
            AicIndicate(port->Wifi,WDI_INDICATION_DISCONNECT_COMPLETE,&port->Disconnect,TRUE,NDIS_STATUS_SUCCESS,
                nullptr,0);
        port->Disconnect.Id=0;
    }
}

/* ---- callbacks of the station ---- */

static VOID KeepFrames(AIC_CONNECT_TASK &c,const aic_connect_result *link)
{
    // The firmware hands over only the elements; the fixed fields in front of
    // them are put back.
    const UCHAR *body=c.Candidates[c.Current].Body;
    const ULONG capabilities=body[10]|(ULONG)body[11]<<8;
    Put16(c.Request,(capabilities&AIC_CAPABILITIES_OURS)|AIC_CAPABILITY_ESS);
    Put16(c.Request+2,AIC_LISTEN_INTERVAL);
    c.RequestLength=AIC_REQUEST_FIXED+(ULONG)link->request_length;
    RtlCopyMemory(c.Request+AIC_REQUEST_FIXED,link->request_ies,link->request_length);
    Put16(c.Response,capabilities);
    Put16(c.Response+2,0);
    Put16(c.Response+4,link->association_id|0xc000u);
    c.ResponseLength=AIC_RESPONSE_FIXED+(ULONG)link->response_length;
    RtlCopyMemory(c.Response+AIC_RESPONSE_FIXED,link->response_ies,link->response_length);
}
VOID AicConnectDone(AIC_PORT *port,const aic_sta_connect_report *report)
{
    AIC_CONNECT_TASK &c=port->Connect;
    c.Outcome=report->outcome;
    c.Code=report->status;
    c.Done=TRUE;
    AicSaeEnd(port);
    // The firmware only knows that we have given up.
    if(c.SaeStatus && c.Outcome==AIC_STA_REJECTED)c.Code=c.SaeCode;
    const BOOLEAN silent=c.SaeStatus?c.SaeStatus==WDI_ASSOC_STATUS_NO_AUTH_RESPONSE:report->status==1;
    AicTraceConnect("result",c.Number,c.Current,report->outcome,c.Code,
        (ULONG)(AicMilliseconds()-c.Started));
    // The firmware has got no answer to the authentication.
    if(report->outcome==AIC_STA_REJECTED && silent && port->Number==AicClientStation)AicSuspect(port->Wifi,"no answer");
    if(report->outcome!=AIC_STA_CONNECTED)return;
    AicRecoveryConnected(port->Wifi);
    const aic_connect_result *link=report->link;
    AIC_LINK &l=port->Link;
    // First of all: key messages may be waiting already.
    AicDataLinkUp(&port->Path,port->Identity.vif,port->Identity.mac,link);
    KeepFrames(c,link);
    RtlZeroMemory(&l,sizeof(l));
    l.Up=TRUE;
    l.PortId=c.Task.PortId;
    l.Ihv=c.Task.Ihv;
    RtlCopyMemory(l.Bssid,link->bssid,6);
    l.Frequency=link->frequency?link->frequency:c.Candidates[c.Current].Frequency;
    l.Width=link->width;
    l.Qos=link->qos;
    l.Mfp=c.Candidates[c.Current].Mfp;
    l.Protected=c.Protected;
    l.Mode=aic_link_mode(link->response_ies,link->response_length,l.Frequency>=5000,port->Wifi->Modes);
    l.Rate=aic_link_rate(l.Mode,l.Width);
    l.Rssi=-60; // until the firmware is asked, a second later
    l.Since=AicMilliseconds();
    size_t size;
    if(c.Protected && !aic_element(link->request_ies,link->request_length,AIC_ELEMENT_RSN,&size))
        AicTraceFailure("no RSN element in the request",0,(ULONG)link->request_length);
    AicTraceConnect("associated",c.Number,link->station,l.Mode,l.Frequency,l.Width);
    const AIC_CANDIDATE &candidate=c.Candidates[c.Current];
    if(candidate.Length>AIC_BSS_FIXED) {
        const uint8_t *country=aic_element(candidate.Body+AIC_BSS_FIXED,candidate.Length-AIC_BSS_FIXED,AIC_ELEMENT_COUNTRY,&size);
        if(country && size>=2) {
            AicTraceDirect("country of the network",STATUS_SUCCESS,(ULONG)country[0]<<8|country[1],
                aic_country_power(country,size,l.Frequency));
            if(size<=sizeof(l.Country)) {
                RtlCopyMemory(l.Country,country,size);
                l.CountryLength=(ULONG)size;
            }
        }
    }
    AicTraceModes(c.Number,l.Mode,l.Width,
        candidate.Length>AIC_BSS_FIXED?aic_he_elements(candidate.Body+AIC_BSS_FIXED,candidate.Length-AIC_BSS_FIXED):0,
        aic_he_elements(link->request_ies,link->request_length),
        aic_he_elements(link->response_ies,link->response_length));
}
VOID AicDisconnected(AIC_PORT *port,USHORT reason,BOOLEAN local)
{
    AIC_LINK &l=port->Link;
    if(!local) {
        AicLookAtBus(port->Wifi,"link lost");
        if(port->Number==AicClientStation)AicSuspect(port->Wifi,"link lost");
    }
    AicDataLinkDown(&port->Path);
    if(!l.Up)return;
    l.Lost=TRUE;
    // Our own farewell to an AP that did not answer the SA Query.
    l.Local=local && !l.Query.Failed;
    l.Reason=l.Query.Failed?l.Query.Reason:reason;
}
/* ---- a better access point ---- */

BOOLEAN AicRoamTest(const AIC_WIFI *w,const UCHAR *bssid)
{
    const AIC_LINK &l=w->Port->Link;
    return w->RoamTest && l.Up && RtlCompareMemory(l.Bssid,bssid,sizeof(l.Bssid))==sizeof(l.Bssid) &&
        AicMilliseconds()-l.Since>=w->RoamTest*1000ull;
}
// Asks the system to look for a better access point when the signal stays weak. It
// decides itself what comes of it: it scans, which costs the link some time, and may
// start a roam task. So the requests become rarer while nothing better is found.
static VOID AskForRoam(AIC_PORT *port)
{
    AIC_WIFI *w=port->Wifi;
    AIC_LINK &l=port->Link;
    if(port->Number!=AicClientStation || !l.Told)return;
    if(l.Rssi>=AIC_FAIR_DBM) {
        l.WeakSince=l.AskAt=0;
        l.AskWait=0;
        return;
    }
    if(l.Rssi>AIC_WEAK_DBM)return;
    const ULONGLONG now=AicMilliseconds();
    if(!l.WeakSince) {
        l.WeakSince=now;
        l.AskAt=now+AIC_WEAK_MS;
    }
    if(now<l.AskAt || port->Connect.Task.Id || port->Disconnect.Id || w->Quiet.Id || AicScanActive(w))return;
    l.AskWait=l.AskWait?min(2*l.AskWait,(ULONG)AIC_ASK_MOST_MS):(ULONG)AIC_ASK_MS;
    l.AskAt=now+(w->RoamTest?(ULONG)AIC_ASK_TEST_MS:l.AskWait);
    WDI_INDICATION_ROAMING_NEEDED_PARAMETERS p;
    p.RoamingReason=WDI_ASSOC_STATUS_ROAMING_LOW_LINK_QUALITY;
    UINT8 *tlv=nullptr;
    ULONG length=0;
    const NDIS_STATUS status=GenerateWdiIndicationRoamingNeededFromIhv(&p,0,&w->Tlv,&length,&tlv);
    if(status!=NDIS_STATUS_SUCCESS) {
        AicTraceFailure("roaming needed",0,(ULONG)status);
        return;
    }
    AicTraceStation(AIC_STA_LOG_INFO,"weak signal, a better access point is wanted",(ULONG)-l.Rssi,
        (ULONG)(now-l.WeakSince));
    const AIC_TASK whom=PortOf(l.PortId,l.Ihv);
    AicIndicate(w,WDI_INDICATION_ROAMING_NEEDED,&whom,FALSE,NDIS_STATUS_SUCCESS,tlv,length);
    FreeGenerated(tlv);
}
// Of a counter that may have started again.
static ULONG Since(ULONG now,ULONG before) { return now>=before?now-before:now; }
VOID AicStationInfo(AIC_PORT *port,const aic_station_info *info)
{
    AIC_LINK &l=port->Link;
    if(!info || !l.Up || l.Lost)return;
    if(info->rssi<0)l.Rssi=info->rssi;
    if(port->Number==AicClientStation && AicRoamTest(port->Wifi,l.Bssid))l.Rssi=min(l.Rssi,(LONG)AIC_TEST_DBM);
    if(info->tx_rate)l.Rate=info->tx_rate*100;
    aic_station_info received={};
    l.ReceiveRate=AicDataReceiveRate(&port->Path,&received);
    const AIC_LINK_VALUES values={info->rssi,info->tx_rate*100,info->tx_failed,info->ack_failed,
        info->ack_succeeded,info->channel_time,info->channel_busy,l.ReceiveRate,
        info->format,received.format,info->width,received.width};
    AicTraceLink(&values);
    AIC_SEND_VALUES sends;
    AicDataReadSends(&port->Path,&sends);
    AicTraceSend(0,&sends,Since(info->ack_succeeded,l.AckSucceeded),Since(info->ack_failed,l.AckFailed));
    l.AckSucceeded=info->ack_succeeded;
    l.AckFailed=info->ack_failed;
    AskForRoam(port);
    // The system hears of changes as often as without load.
    if(l.Sample)return;
    const LONG change=l.Rssi>l.ToldRssi?l.Rssi-l.ToldRssi:l.ToldRssi-l.Rssi;
    if(l.Told && (change>=5 || Moved(l.Rate,l.ToldRate) || Moved(l.ReceiveRate,l.ToldReceiveRate)))IndicateLink(port);
}
static VOID Pause(AIC_PORT *port,BOOLEAN paused,ULONG milliseconds)
{
    if(!port->Link.Up || port->Link.Lost)return;
    AicDataPause(&port->Path,paused);
    // Never wait forever for the message that ends it.
    port->ResumeAt=paused?AicMilliseconds()+milliseconds:0;
}
VOID AicLinkEvent(AIC_PORT *port,const aic_link_event *event)
{
    ULONG value=0;
    switch(event->type) {
    case AIC_LINK_SURVEY: {
        const auto &survey=event->u.survey;
        const ULONG busy=survey.time_ms?min(survey.busy_ms,survey.time_ms)*100/survey.time_ms:0;
        auto &scan=port->Wifi->Scan;
        if(!scan.Surveys++ || busy>scan.BusyPercent) {
            scan.BusyPercent=busy;
            scan.BusyFrequency=survey.frequency;
            scan.Noise=survey.noise;
        }
        return;
    }
    case AIC_LINK_CHANNEL_LEAVE:
        value=event->u.context;
        if(value==port->Station->link.context) {
            const ULONG stay=AicDirectStay(port->Wifi);
            Pause(port,TRUE,stay?stay+AIC_AWAY_MARGIN_MS:(ULONG)AIC_AWAY_MS);
        }
        break;
    case AIC_LINK_CHANNEL_ENTER:
        value=event->u.channel.context;
        if(value==port->Station->link.context && !event->u.channel.remain_on_channel)Pause(port,FALSE,0);
        break;
    case AIC_LINK_CSA_TRAFFIC:
        value=event->u.traffic_on;
        Pause(port,!event->u.traffic_on,AIC_CSA_MS);
        break;
    // Seen when the firmware may send aggregates for a priority; never on a link
    // whose AP ignores the request for a block ack agreement.
    case AIC_LINK_TX_CREDITS:
        ++port->Link.CreditUpdates;
        AicTraceStation(AIC_STA_LOG_INFO,"transmit credits",event->u.credits.tid,
            (UCHAR)event->u.credits.credits+4u);
        return;
    case AIC_LINK_CSA_FINISH: value=event->u.csa_status; break;
    case AIC_LINK_PACKET_LOSS: value=event->u.loss.packets; break;
    case AIC_LINK_RSSI: value=(ULONG)event->u.rssi.rssi; break;
    default: break;
    }
    AicTraceStation(AIC_STA_LOG_INFO,"link event",(ULONG)event->type,value);
}
VOID AicWatchLink(AIC_PORT *port)
{
    const ULONGLONG now=AicMilliseconds();
    if(port->ResumeAt && now>=port->ResumeAt) {
        port->ResumeAt=0;
        AicTraceStation(AIC_STA_LOG_WARNING,"sending resumed by timeout",0,0);
        Pause(port,FALSE,0);
    }
    if(port->Connect.RetryAt && now>=port->Connect.RetryAt)Continue(port);
    if(!port->WatchAt || now<port->WatchAt)return;
    port->WatchAt=now+AIC_SAMPLE_MS;
    if(now<port->LookAt) {
        // In between only the numbers of a busy link are asked for.
        if(AicDataBusy(&port->Path)) {
            port->Link.Sample=TRUE;
            aic_sta_query_station(port->Station);
        }
        return;
    }
    port->LookAt=now+AIC_WATCH_MS;
    port->Link.Sample=FALSE;
    AIC_DATA_COUNTERS count;
    ULONG reasons[AIC_RX_REASONS];
    AicDataRead(&port->Path,&count,reasons);
    AicTraceTraffic(&count,reasons);
    AicTraceAggregation(&count,port->Link.CreditUpdates);
    AicLookAtBus(port->Wifi,"connected");
    aic_sta_query_station(port->Station);
}

/* ---- statistics ---- */

VOID AicGetStatistics(AIC_PORT *port,WIFIREQUEST request,WDI_MESSAGE_HEADER *header,UINT capacity)
{
    WDI_GET_STATISTICS_PARAMETERS p;
    AIC_DATA_COUNTERS count;
    ULONG reasons[AIC_RX_REASONS];
    if(!AicPortUp(port,header->PortId)) {
        AicComplete(request,header,STATUS_DEVICE_NOT_READY,sizeof(*header));
        return;
    }
    // One entry for the AP, if there is one, and one for group frames.
    const UINT32 peers=port->Link.Up?2:1;
    NDIS_STATUS status=p.PeerMACStatistics.AllocateElements(peers,0);
    if(status==NDIS_STATUS_SUCCESS)status=p.PhyStatistics.AllocateElements(1,0);
    UINT8 *tlv=nullptr;
    ULONG length=0;
    if(status==NDIS_STATUS_SUCCESS) {
        AicDataRead(&port->Path,&count,reasons);
        for(UINT32 i=0;i<peers;++i) {
            auto &peer=p.PeerMACStatistics.pElements[i];
            if(i+1==peers) {
                RtlFillMemory(peer.MACAddress.Address,6,0xff);
                continue;
            }
            RtlCopyMemory(peer.MACAddress.Address,port->Link.Bssid,6);
            peer.TransmittedFrameCount=count.Sent;
            peer.ReceivedFrameCount=count.Received;
            peer.WEPExcludedCount=reasons[AIC_RX_PLAINTEXT];
            peer.CCMPReplays=reasons[AIC_RX_REPLAY];
            peer.CCMPDecryptErrors=reasons[AIC_RX_UNDECRYPTED];
            peer.DecryptFailureCount=reasons[AIC_RX_UNDECRYPTED];
            peer.DecryptSuccessCount=port->Link.HasKey[0]?count.Received:0;
        }
        auto &phy=p.PhyStatistics.pElements[0];
        phy.PhyType=Phy(port->Link.Mode,port->Link.Frequency);
        phy.TransmittedFrameCount=count.Sent;
        phy.FailedCount=count.SendFailed;
        phy.ReceivedFrameCount=count.Received;
        phy.FrameDuplicateCount=reasons[AIC_RX_DUPLICATE];
        phy.FCSErrorCount=reasons[AIC_RX_ERROR];
        status=GenerateWdiGetStatisticsFromIhv(&p,sizeof(*header),&port->Wifi->Tlv,&length,&tlv);
    }
    NTSTATUS result=AicTlvStatus(status);
    if(NT_SUCCESS(result) && (length<sizeof(*header) || length>capacity))result=STATUS_BUFFER_TOO_SMALL;
    // The header of the request stays.
    if(NT_SUCCESS(result))RtlCopyMemory(header+1,tlv+sizeof(*header),length-sizeof(*header));
    if(tlv)FreeGenerated(tlv);
    AicComplete(request,header,result,NT_SUCCESS(result)?length:(UINT)sizeof(*header));
}

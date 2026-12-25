/* SPDX-License-Identifier: GPL-2.0-or-later */
// Keys. The system gets its answer when the firmware uses the key and, after
// the first pairwise key, has opened the port, so that nothing it sends then is
// lost.
#include "wifi.h"

static BOOLEAN IsPairwise(int type,BOOLEAN hasPeer,const UCHAR *peer)
{
    return type==WDI_CIPHER_KEY_TYPE_PAIRWISE_KEY ||
        (type==WDI_CIPHER_KEY_TYPE_NONE && hasPeer && !(peer[0]&1));
}
static NTSTATUS StationStatus(int result)
{
    switch(result) {
    case AIC_STA_OK: return STATUS_SUCCESS;
    case AIC_STA_E_BUSY: return STATUS_DEVICE_BUSY;
    case AIC_STA_E_PARAMETER: return STATUS_INVALID_PARAMETER;
    default: return STATUS_INVALID_DEVICE_STATE;
    }
}
// [0]: pairwise, [1..4]: group keys, [5..6]: group management keys 4 and 5.
static UCHAR Slot(BOOLEAN pairwise,UINT32 id) { return pairwise?0:(UCHAR)(1+id); }
static NTSTATUS AddKey(AIC_PORT *port,AIC_KEY_REQUEST *waiting,const WDI_SET_ADD_CIPHER_KEYS_CONTAINER &e)
{
    AIC_LINK &l=port->Link;
    const auto &type=e.CipherKeyTypeInfo;
    if(port->Number==AicClientGroup && port->Wifi->Direct.Owner)return AicOwnerAddKey(port->Wifi,waiting,e);
    const BOOLEAN management=type.KeyType==WDI_CIPHER_KEY_TYPE_IGTK;
    const BOOLEAN pairwise=!management &&
        IsPairwise(type.KeyType,e.Optional.PeerMacAddress_IsPresent,e.PeerMacAddress.Address);
    const BOOLEAN group=!pairwise &&
        (type.KeyType==WDI_CIPHER_KEY_TYPE_GROUP_KEY || type.KeyType==WDI_CIPHER_KEY_TYPE_NONE);
    const UINT32 id=e.Optional.CipherKeyID_IsPresent?e.CipherKeyID.CipherKeyID:0;
    const auto &key=management?e.BIPKey:e.CCMPKey;
    if(!pairwise && !group && !management)return STATUS_NOT_SUPPORTED;
    if(management?type.CipherAlgorithm!=WDI_CIPHER_ALGO_BIP || !e.Optional.BIPKey_IsPresent:
        type.CipherAlgorithm!=WDI_CIPHER_ALGO_CCMP || !e.Optional.CCMPKey_IsPresent)return STATUS_NOT_SUPPORTED;
    if(key.ElementCount!=AIC_KEY_SIZE || (pairwise && id) || (group && id>3) || (management && id!=4 && id!=5))
        return STATUS_INVALID_PARAMETER;
    if(!l.Up || l.Lost || !l.Protected || (management && !l.Mfp))return STATUS_INVALID_DEVICE_STATE;
    const UCHAR slot=Slot(pairwise,id);
    if(l.HasKey[slot] && RtlCompareMemory(l.Keys[slot],key.pElements,AIC_KEY_SIZE)==AIC_KEY_SIZE) {
        AicTraceKey("known already",pairwise,(UCHAR)id,0,STATUS_SUCCESS);
        return STATUS_SUCCESS;
    }
    // A new pairwise key starts at 0. The firmware takes no number for a
    // management key, and checks the frames itself.
    const UINT64 last=group && e.Optional.ReceiveSequenceCount_IsPresent?
        aic_sequence_count(e.ReceiveSequenceCount.ReceiveSequenceCount):0;
    l.LastPacket[slot]=last;
    // The first key has to be known here before a frame can arrive with it. A
    // later one takes over when the firmware has it (AicKeyDone).
    const BOOLEAN first=!l.HasKey[slot];
    if(first && !management)AicDataSetKey(&port->Path,pairwise,(UCHAR)id,last);
    l.HasKey[slot]=first?1:2;
    RtlCopyMemory(l.Keys[slot],key.pElements,AIC_KEY_SIZE);
    ++waiting->Pending;
    int result=aic_sta_add_key(port->Station,(uint8_t)id,pairwise,
        management?(uint8_t)AIC_SUITE_BIP_CMAC:(uint8_t)AIC_SUITE_CCMP,key.pElements,AIC_KEY_SIZE);
    if(result!=AIC_STA_OK) {
        --waiting->Pending;
        l.HasKey[slot]=0;
    }
    AicTraceKey(first?"first":"next",pairwise,(UCHAR)id,last,StationStatus(result));
    if(result==AIC_STA_OK && pairwise && !port->Station->port_open) {
        ++waiting->Pending;
        result=aic_sta_open_port(port->Station,1);
        if(result!=AIC_STA_OK)--waiting->Pending;
    }
    return StationStatus(result);
}
VOID AicAddKeys(AIC_PORT *port,WIFIREQUEST request,const WDI_MESSAGE_HEADER *header,UINT length)
{
    AIC_KEY_REQUEST *waiting=nullptr;
    for(auto &r:port->KeyRequests) {
        if(!r.Request) {
            waiting=&r;
            break;
        }
    }
    if(!waiting) {
        AicComplete(request,header,STATUS_DEVICE_BUSY,sizeof(*header));
        return;
    }
    *waiting={};
    waiting->Request=request;
    waiting->Header=header;
    WDI_SET_ADD_CIPHER_KEYS_PARAMETERS p;
    const NDIS_STATUS parsed=ParseWdiSetAddCipherKeysToIhv(length-sizeof(*header),
        (const UINT8 *)(header+1),&port->Wifi->Tlv,&p);
    NTSTATUS status=AicTlvStatus(parsed);
    for(UINT32 i=0;NT_SUCCESS(status) && i<p.SetCipherKey.ElementCount;++i) {
        auto &e=p.SetCipherKey.pElements[i];
        status=AddKey(port,waiting,e);
        if(!NT_SUCCESS(status))AicTraceKey("refused",FALSE,(UCHAR)i,0,status);
        if(e.Optional.CCMPKey_IsPresent && e.CCMPKey.ElementCount)
            RtlSecureZeroMemory(e.CCMPKey.pElements,e.CCMPKey.ElementCount);
        if(e.Optional.BIPKey_IsPresent && e.BIPKey.ElementCount)
            RtlSecureZeroMemory(e.BIPKey.pElements,e.BIPKey.ElementCount);
    }
    CleanupParsedWdiSetAddCipherKeysToIhv(&p);
    if(!NT_SUCCESS(status))waiting->Status=status;
}
VOID AicDeleteKeys(AIC_PORT *port,WIFIREQUEST request,const WDI_MESSAGE_HEADER *header,UINT length)
{
    WDI_SET_DELETE_CIPHER_KEYS_PARAMETERS p;
    const NDIS_STATUS parsed=ParseWdiSetDeleteCipherKeysToIhv(length-sizeof(*header),
        (const UINT8 *)(header+1),&port->Wifi->Tlv,&p);
    // The firmware keeps its keys until they are replaced or the link ends, and
    // a key that is gone already is fine.
    for(UINT32 i=0;parsed==NDIS_STATUS_SUCCESS && i<p.CipherKeyInfo.ElementCount;++i) {
        const auto &e=p.CipherKeyInfo.pElements[i];
        AicTraceKey("delete",IsPairwise(e.CipherKeyTypeInfo.KeyType,e.Optional.PeerMacAddress_IsPresent,
            e.PeerMacAddress.Address),e.Optional.CipherKeyID_IsPresent?(UCHAR)e.CipherKeyID.CipherKeyID:0,
            0,STATUS_SUCCESS);
    }
    CleanupParsedWdiSetDeleteCipherKeysToIhv(&p);
    AicComplete(request,header,AicTlvStatus(parsed),sizeof(*header));
}
static VOID OneDone(AIC_PORT *port,NTSTATUS status)
{
    for(auto &r:port->KeyRequests) {
        if(!r.Request || !r.Pending)continue;
        --r.Pending;
        if(!NT_SUCCESS(status))r.Status=status;
        return;
    }
}
VOID AicKeyDone(AIC_PORT *port,UCHAR index,BOOLEAN pairwise,BOOLEAN ok)
{
    AIC_LINK &l=port->Link;
    const UCHAR slot=Slot(pairwise,index);
    if(slot>=AIC_KEY_SLOTS)return; // never asked for
    if(l.Up && ok && l.HasKey[slot]==2) {
        if(slot<=4)AicDataSetKey(&port->Path,pairwise,index,l.LastPacket[slot]);
        l.HasKey[slot]=1;
    }
    // Another try is not a repetition.
    if(!ok)l.HasKey[slot]=0;
    AicTraceKey("installed",pairwise,index,0,ok?STATUS_SUCCESS:STATUS_UNSUCCESSFUL);
    OneDone(port,ok?STATUS_SUCCESS:STATUS_UNSUCCESSFUL);
}
VOID AicPortDone(AIC_PORT *port,BOOLEAN open,BOOLEAN ok)
{
    if(ok)AicDataSetPort(&port->Path,open);
    AicTraceStep(open?"port open":"port closed",ok?STATUS_SUCCESS:STATUS_UNSUCCESSFUL,0);
    // The port of an open network opens without a request.
    if(port->Link.Protected)OneDone(port,ok?STATUS_SUCCESS:STATUS_UNSUCCESSFUL);
}
VOID AicSettleKeys(AIC_PORT *port,BOOLEAN failed)
{
    AIC_KEY_REQUEST left[AIC_KEY_REQUESTS]={};
    ULONG count=0;
    for(auto &r:port->KeyRequests) {
        if(!r.Request)continue;
        if(failed && r.Pending) {
            r.Pending=0;
            r.Status=STATUS_DEVICE_NOT_CONNECTED;
        }
        if(r.Pending)left[count++]=r;
        else AicComplete(r.Request,r.Header,r.Status,sizeof(*r.Header));
    }
    for(ULONG i=0;i<AIC_KEY_REQUESTS;++i)port->KeyRequests[i]=left[i];
}

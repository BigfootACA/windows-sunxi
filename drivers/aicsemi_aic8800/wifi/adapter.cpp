/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * The station's network adapter: moves frames between the rings of NetAdapterCx
 * and the data path (data.h). NetAdapterCx creates the queues with the
 * adapter. WiFiCx looks after the link state.
 */
#include "wifi.h"
#include <net/ieee8021q.h>
#include <net/virtualaddress.h>
#include <net/wifi/exemptionaction.h>

enum : ULONG { AIC_MTU = 1500, AIC_RECEIVE_SIZE = 4096, AIC_GROUPS = 32, AIC_FRAGMENTS = 16 };
// One stream, 80 MHz, MCS 9, short guard interval.
static const ULONG64 AIC_LINK_SPEED = 433300000;

struct AIC_ADAPTER { AIC_PORT *Port; };
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(AIC_ADAPTER,AdapterContext)
struct AIC_QUEUE {
    const NET_RING_COLLECTION *Rings;
    NET_EXTENSION VirtualAddress, Priority;
    AIC_PORT *Port;
    AIC_TRANSMIT *Transmit; // nullptr: this one receives
    BOOLEAN Told; // its first packet stays, and the log has heard of it
    ULONG Full; // whose frames have to leave before it goes on (AicDataSend)
};
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(AIC_QUEUE,QueueContext)

BOOLEAN AicPortUp(AIC_PORT *port,USHORT number)
{
    AIC_WIFI *w=port->Wifi;
    KIRQL irql;
    KeAcquireSpinLock(&w->Lock,&irql);
    const BOOLEAN up=port->Adapter && port->PortId==number;
    KeReleaseSpinLock(&w->Lock,irql);
    return up;
}

/* ---- queues ---- */

// Tells NetAdapterCx to advance a queue again. A DPC, because the reason may
// come up inside the very queue, or with the bus in the middle of something.
static KDEFERRED_ROUTINE KickQueues;
static VOID KickQueues(PKDPC dpc,PVOID context,PVOID a,PVOID b)
{
    auto w=(AIC_WIFI *)context;
    KIRQL irql;
    UNREFERENCED_PARAMETER(dpc);
    UNREFERENCED_PARAMETER(a);
    UNREFERENCED_PARAMETER(b);
    // The lock keeps the queues from going away.
    KeAcquireSpinLock(&w->Lock,&irql);
    for(auto &port:w->Port) {
        const BOOLEAN receive=port.ReceiveKick && port.ReceiveNotify && port.ReceiveQueue;
        const BOOLEAN transmit=port.TransmitKick;
        port.TransmitKick=port.ReceiveKick=FALSE;
        // Each time it is asked for, one notification.
        for(auto &t:port.Transmit) {
            if(!transmit || !t.Notify || !t.Queue)continue;
            t.Notify=FALSE;
            NetTxQueueNotifyMoreCompletedPacketsAvailable(t.Queue);
        }
        if(receive) {
            port.ReceiveNotify=FALSE;
            NetRxQueueNotifyMoreReceivedPacketsAvailable(port.ReceiveQueue);
        }
    }
    KeReleaseSpinLock(&w->Lock,irql);
}
static VOID Kick(PVOID owner,BOOLEAN transmit)
{
    auto port=(AIC_PORT *)owner;
    AIC_WIFI *w=port->Wifi;
    KIRQL irql;
    KeAcquireSpinLock(&w->Lock,&irql);
    (transmit?port->TransmitKick:port->ReceiveKick)=TRUE;
    KeReleaseSpinLock(&w->Lock,irql);
    KeInsertQueueDpc(&w->Kick,nullptr,nullptr);
}
VOID AicAdapterInit(AIC_WIFI *w)
{
    KeInitializeSpinLock(&w->Lock);
    KeInitializeDpc(&w->Kick,KickQueues,w);
    AicDataInit(&w->Data,&w->Wake,Kick);
    for(auto &port:w->Port)port.Wifi=w;
    w->Port->Number=AicClientStation;
    AicDataAddPath(&w->Data,&w->Port->Path,w->Port);
    w->Port[1].Number=AicClientGroup;
    if(w->Direct.Enabled)AicDataAddPath(&w->Data,&w->Port[1].Path,&w->Port[1]);
}
static VOID ReturnAll(const NET_RING_COLLECTION *rings,BOOLEAN ignore)
{
    auto packets=rings->Rings[NetRingTypePacket];
    auto fragments=rings->Rings[NetRingTypeFragment];
    if(ignore) {
        for(UINT32 i=packets->BeginIndex;i!=packets->EndIndex;i=NetRingIncrementIndex(packets,i))
            NetRingGetPacketAtIndex(packets,i)->Ignore=1;
    }
    packets->BeginIndex=packets->NextIndex=packets->EndIndex;
    fragments->BeginIndex=fragments->NextIndex=fragments->EndIndex;
}
static UCHAR *Address(const AIC_QUEUE *q,const NET_RING *fragments,UINT32 index)
{
    return (UCHAR *)NetExtensionGetFragmentVirtualAddress(&q->VirtualAddress,index)->VirtualAddress+
        NetRingGetFragmentAtIndex(fragments,index)->Offset;
}
static EVT_PACKET_QUEUE_ADVANCE TransmitAdvance;
static VOID TransmitAdvance(NETPACKETQUEUE queue)
{
    auto q=QueueContext(queue);
    auto packets=q->Rings->Rings[NetRingTypePacket];
    auto fragments=q->Rings->Rings[NetRingTypeFragment];
    AIC_PORT *port=q->Port;
    const BOOLEAN group=port->Number==AicClientGroup;
    ULONG sent=0;
    if(group)InterlockedIncrement(&port->Queues.Advances);
    // The first queue is for all, the others are for one client each.
    const BOOLEAN own=group && q->Transmit!=port->Transmit;
    q->Full=0;
    // A frame is copied to a transfer, so its packet can go back at once.
    while(packets->BeginIndex!=packets->EndIndex) {
        const UINT32 index=packets->BeginIndex;
        const NET_PACKET *packet=NetRingGetPacketAtIndex(packets,index);
        const UINT32 count=packet->FragmentCount;
        const BOOLEAN usable=!packet->Ignore && count && count<=AIC_FRAGMENTS;
        if(group && !q->Told)InterlockedIncrement(usable?&port->Queues.Packets:&port->Queues.Skipped);
        if(!usable && group)AicDataTellEntry(&port->Path,nullptr,count,packet->Ignore,(ULONG)(q->Transmit-port->Transmit));
        if(usable) {
            AIC_PIECE pieces[AIC_FRAGMENTS];
            UINT32 f=packet->FragmentIndex;
            for(UINT32 i=0;i<count;++i) {
                pieces[i].Data=Address(q,fragments,f);
                pieces[i].Length=(ULONG)NetRingGetFragmentAtIndex(fragments,f)->ValidLength;
                f=NetRingIncrementIndex(fragments,f);
            }
            const UCHAR priority=q->Priority.Enabled?
                (UCHAR)NetExtensionGetPacketIeee8021Q(&q->Priority,index)->PriorityCodePoint:(UCHAR)0;
            // Before anything can become of it.
            if(group && !q->Told)AicDataTellEntry(&port->Path,pieces,count,FALSE,(ULONG)(q->Transmit-port->Transmit));
            q->Told=TRUE;
            if(!AicDataSend(&port->Path,pieces,count,priority,own,group?&q->Full:nullptr))break;
            q->Told=FALSE;
            ++sent;
        }
        if(count)fragments->BeginIndex=NetRingAdvanceIndex(fragments,packet->FragmentIndex,count);
        packets->BeginIndex=NetRingIncrementIndex(packets,index);
    }
    packets->NextIndex=packets->BeginIndex;
    fragments->NextIndex=fragments->BeginIndex;
    if(sent)AicDataAdvanced(&port->Path,sent);
}
static EVT_PACKET_QUEUE_CANCEL TransmitCancel;
static VOID TransmitCancel(NETPACKETQUEUE queue) { ReturnAll(QueueContext(queue)->Rings,FALSE); }
static EVT_PACKET_QUEUE_ADVANCE ReceiveAdvance;
static VOID ReceiveAdvance(NETPACKETQUEUE queue)
{
    auto q=QueueContext(queue);
    auto packets=q->Rings->Rings[NetRingTypePacket];
    auto fragments=q->Rings->Rings[NetRingTypeFragment];
    while(packets->BeginIndex!=packets->EndIndex && fragments->BeginIndex!=fragments->EndIndex) {
        const UINT32 index=fragments->BeginIndex;
        auto fragment=NetRingGetFragmentAtIndex(fragments,index);
        fragment->Offset=0;
        const ULONG length=AicDataFetch(&q->Port->Path,Address(q,fragments,index),(ULONG)fragment->Capacity);
        if(!length)break;
        fragment->ValidLength=length;
        auto packet=NetRingGetPacketAtIndex(packets,packets->BeginIndex);
        packet->FragmentIndex=index;
        packet->FragmentCount=1;
        packet->Ignore=0;
        packet->Layout={};
        packet->Layout.Layer2Type=NetPacketLayer2TypeIeee80211;
        packet->Layout.Layer2HeaderLength=AIC_RX_HEADER;
        fragments->BeginIndex=NetRingIncrementIndex(fragments,index);
        packets->BeginIndex=NetRingIncrementIndex(packets,packets->BeginIndex);
    }
    packets->NextIndex=packets->BeginIndex;
    fragments->NextIndex=fragments->BeginIndex;
}
// A buffer that is not returned keeps the queue, and with it the device, from
// stopping.
static EVT_PACKET_QUEUE_CANCEL ReceiveCancel;
static VOID ReceiveCancel(NETPACKETQUEUE queue)
{
    auto q=QueueContext(queue);
    ReturnAll(q->Rings,TRUE);
    AicDataFlush(&q->Port->Path);
}
// What came between the last advance and this call is announced at once.
static VOID Arm(NETPACKETQUEUE queue,BOOLEAN enabled,BOOLEAN transmit)
{
    auto q=QueueContext(queue);
    AIC_PORT *port=q->Port;
    AIC_WIFI *w=port->Wifi;
    const auto packets=q->Rings->Rings[NetRingTypePacket];
    KIRQL irql;
    KeAcquireSpinLock(&w->Lock,&irql);
    (transmit?q->Transmit->Notify:port->ReceiveNotify)=enabled;
    KeReleaseSpinLock(&w->Lock,irql);
    if(enabled && packets->BeginIndex!=packets->EndIndex &&
        (transmit?AicDataCanSend(&port->Path) && !AicDataFull(&port->Path,q->Full):AicDataPending(&port->Path)))
        Kick(port,transmit);
}
static EVT_PACKET_QUEUE_SET_NOTIFICATION_ENABLED TransmitArm;
static VOID TransmitArm(NETPACKETQUEUE queue,BOOLEAN enabled) { Arm(queue,enabled,TRUE); }
static EVT_PACKET_QUEUE_SET_NOTIFICATION_ENABLED ReceiveArm;
static VOID ReceiveArm(NETPACKETQUEUE queue,BOOLEAN enabled) { Arm(queue,enabled,FALSE); }
static EVT_WDF_OBJECT_CONTEXT_CLEANUP QueueGone;
static VOID QueueGone(WDFOBJECT object)
{
    AIC_PORT *port=QueueContext(object)->Port;
    KIRQL irql;
    if(!port)return;
    AIC_WIFI *w=port->Wifi;
    KeAcquireSpinLock(&w->Lock,&irql);
    for(auto &t:port->Transmit)
        if(t.Queue==(NETPACKETQUEUE)object)t={};
    if(port->ReceiveQueue==(NETPACKETQUEUE)object) {
        port->ReceiveQueue=nullptr;
        port->ReceiveNotify=FALSE;
    }
    KeReleaseSpinLock(&w->Lock,irql);
}
static BOOLEAN Publish(AIC_PORT *port,NETPACKETQUEUE queue,BOOLEAN transmit)
{
    AIC_WIFI *w=port->Wifi;
    KIRQL irql;
    auto q=QueueContext(queue);
    BOOLEAN room=!transmit;
    q->Port=port;
    KeAcquireSpinLock(&w->Lock,&irql);
    if(!transmit) {
        port->ReceiveQueue=queue;
        port->ReceiveNotify=FALSE;
    }
    for(auto &t:port->Transmit) {
        if(room || t.Queue)continue;
        t={queue,FALSE};
        q->Transmit=&t;
        room=TRUE;
    }
    KeReleaseSpinLock(&w->Lock,irql);
    return room;
}
// For the log: value is the number of the port times 16, and of the queue.
static EVT_PACKET_QUEUE_START QueueStart;
static VOID QueueStart(NETPACKETQUEUE queue)
{
    auto q=QueueContext(queue);
    q->Told=FALSE;
    AicTraceStep(q->Transmit?"transmit queue started":"receive queue started",STATUS_SUCCESS,
        q->Port->Number*16+(q->Transmit?(ULONG)(q->Transmit-q->Port->Transmit):0));
}
static EVT_PACKET_QUEUE_STOP QueueStop;
static VOID QueueStop(NETPACKETQUEUE queue)
{
    auto q=QueueContext(queue);
    AicTraceStep(q->Transmit?"transmit queue stopped":"receive queue stopped",STATUS_SUCCESS,
        q->Port->Number*16+(q->Transmit?(ULONG)(q->Transmit-q->Port->Transmit):0));
}
static EVT_NET_ADAPTER_CREATE_TXQUEUE CreateTransmitQueue;
static NTSTATUS CreateTransmitQueue(NETADAPTER adapter,NETTXQUEUE_INIT *init)
{
    NET_PACKET_QUEUE_CONFIG config;
    NET_EXTENSION_QUERY query;
    WDF_OBJECT_ATTRIBUTES attributes;
    NETPACKETQUEUE queue;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes,AIC_QUEUE);
    attributes.EvtCleanupCallback=QueueGone;
    NET_PACKET_QUEUE_CONFIG_INIT(&config,TransmitAdvance,TransmitArm,TransmitCancel);
    config.EvtStart=QueueStart;
    config.EvtStop=QueueStop;
    const NTSTATUS status=NetTxQueueCreate(init,&attributes,&config,&queue);
    AicTraceStep("transmit queue",status,0);
    if(!NT_SUCCESS(status))return status;
    auto context=QueueContext(queue);
    context->Rings=NetTxQueueGetRingCollection(queue);
    NET_EXTENSION_QUERY_INIT(&query,NET_FRAGMENT_EXTENSION_VIRTUAL_ADDRESS_NAME,
        NET_FRAGMENT_EXTENSION_VIRTUAL_ADDRESS_VERSION_1,NetExtensionTypeFragment);
    NetTxQueueGetExtension(queue,&query,&context->VirtualAddress);
    NET_EXTENSION_QUERY_INIT(&query,NET_PACKET_EXTENSION_IEEE8021Q_NAME,
        NET_PACKET_EXTENSION_IEEE8021Q_VERSION_1,NetExtensionTypePacket);
    NetTxQueueGetExtension(queue,&query,&context->Priority);
    if(!context->VirtualAddress.Enabled)return STATUS_NOT_SUPPORTED;
    if(!Publish(AdapterContext(adapter)->Port,queue,TRUE))return STATUS_INSUFFICIENT_RESOURCES;
    return STATUS_SUCCESS;
}
static EVT_NET_ADAPTER_CREATE_RXQUEUE CreateReceiveQueue;
static NTSTATUS CreateReceiveQueue(NETADAPTER adapter,NETRXQUEUE_INIT *init)
{
    NET_PACKET_QUEUE_CONFIG config;
    NET_EXTENSION_QUERY query;
    WDF_OBJECT_ATTRIBUTES attributes;
    NETPACKETQUEUE queue;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes,AIC_QUEUE);
    attributes.EvtCleanupCallback=QueueGone;
    NET_PACKET_QUEUE_CONFIG_INIT(&config,ReceiveAdvance,ReceiveArm,ReceiveCancel);
    config.EvtStart=QueueStart;
    config.EvtStop=QueueStop;
    const NTSTATUS status=NetRxQueueCreate(init,&attributes,&config,&queue);
    AicTraceStep("receive queue",status,0);
    if(!NT_SUCCESS(status))return status;
    auto context=QueueContext(queue);
    context->Rings=NetRxQueueGetRingCollection(queue);
    NET_EXTENSION_QUERY_INIT(&query,NET_FRAGMENT_EXTENSION_VIRTUAL_ADDRESS_NAME,
        NET_FRAGMENT_EXTENSION_VIRTUAL_ADDRESS_VERSION_1,NetExtensionTypeFragment);
    NetRxQueueGetExtension(queue,&query,&context->VirtualAddress);
    if(!context->VirtualAddress.Enabled)return STATUS_NOT_SUPPORTED;
    Publish(AdapterContext(adapter)->Port,queue,FALSE);
    return STATUS_SUCCESS;
}

/* ---- adapter ---- */

static EVT_NET_ADAPTER_SET_RECEIVE_FILTER SetFilter;
static VOID SetFilter(NETADAPTER adapter,NETRECEIVEFILTER filter)
{
    // The system filters what it gets.
    UNREFERENCED_PARAMETER(adapter);
    UNREFERENCED_PARAMETER(filter);
}
static EVT_WDF_OBJECT_CONTEXT_CLEANUP AdapterGone;
static VOID AdapterGone(WDFOBJECT object)
{
    AIC_PORT *port=AdapterContext(object)->Port;
    KIRQL irql;
    if(!port)return;
    AIC_WIFI *w=port->Wifi;
    KeAcquireSpinLock(&w->Lock,&irql);
    if(port->Adapter==(NETADAPTER)object)port->Adapter=nullptr;
    KeReleaseSpinLock(&w->Lock,irql);
    if(port->Number==AicClientGroup) {
        InterlockedExchange(&w->Direct.AdapterGone,TRUE);
        KeSetEvent(&w->Wake,IO_NO_INCREMENT,FALSE);
    }
    AicTraceState("adapter","no adapter");
}
static VOID SetCapabilities(NETADAPTER adapter,const UCHAR *mac,ULONG queues)
{
    NET_ADAPTER_LINK_LAYER_CAPABILITIES link;
    NET_ADAPTER_TX_CAPABILITIES transmit;
    NET_ADAPTER_RX_CAPABILITIES receive;
    NET_ADAPTER_RECEIVE_FILTER_CAPABILITIES filter;
    NET_ADAPTER_LINK_LAYER_ADDRESS address;
    NET_ADAPTER_LINK_LAYER_CAPABILITIES_INIT(&link,AIC_LINK_SPEED,AIC_LINK_SPEED);
    NetAdapterSetLinkLayerCapabilities(adapter,&link);
    NetAdapterSetLinkLayerMtuSize(adapter,AIC_MTU);
    NET_ADAPTER_TX_CAPABILITIES_INIT(&transmit,queues);
    transmit.MaximumNumberOfFragments=AIC_FRAGMENTS;
    NET_ADAPTER_RX_CAPABILITIES_INIT_SYSTEM_MANAGED(&receive,AIC_RECEIVE_SIZE,1);
    NetAdapterSetDataPathCapabilities(adapter,&transmit,&receive);
    NET_ADAPTER_RECEIVE_FILTER_CAPABILITIES_INIT(&filter,SetFilter);
    filter.SupportedPacketFilters=NetPacketFilterFlagDirected|NetPacketFilterFlagMulticast|
        NetPacketFilterFlagAllMulticast|NetPacketFilterFlagBroadcast|NetPacketFilterFlagPromiscuous;
    filter.MaximumMulticastAddresses=AIC_GROUPS;
    NetAdapterSetReceiveFilterCapabilities(adapter,&filter);
    NET_ADAPTER_LINK_LAYER_ADDRESS_INIT(&address,AIC_ETH_ALEN,mac);
    NetAdapterSetPermanentLinkLayerAddress(adapter,&address);
    NetAdapterSetCurrentLinkLayerAddress(adapter,&address);
}
NTSTATUS AicCreateAdapter(WDFDEVICE device,NETADAPTER_INIT *init)
{
    auto w=WifiContext(device);
    const auto type=WifiAdapterInitGetType(init);
    AIC_PORT *port=type==WIFI_ADAPTER_WIFI_DIRECT_ROLE?&w->Port[1]:w->Port;
    NET_ADAPTER_DATAPATH_CALLBACKS callbacks;
    WDF_OBJECT_ATTRIBUTES attributes;
    NETADAPTER adapter;
    KIRQL irql;
    KeAcquireSpinLock(&w->Lock,&irql);
    const BOOLEAN taken=port->Adapter!=nullptr;
    KeReleaseSpinLock(&w->Lock,irql);
    NTSTATUS status=(port!=w->Port?!AicDirectUsable(w):type!=WIFI_ADAPTER_EXTENSIBLE_STATION)?STATUS_NOT_SUPPORTED:
        w->Phase!=AicUp?STATUS_DEVICE_NOT_READY:taken?STATUS_DEVICE_BUSY:STATUS_SUCCESS;
    AicTraceStep("adapter asked for",status,type);
    if(!NT_SUCCESS(status))return status;
    NET_ADAPTER_DATAPATH_CALLBACKS_INIT(&callbacks,CreateTransmitQueue,CreateReceiveQueue);
    NetAdapterInitSetDatapathCallbacks(init,&callbacks);
    // One queue for all, or one for each client and one for group frames.
    const UINT8 peers=port!=w->Port && w->PeerQueues?(UINT8)min((ULONG)AicOwnerClients(w),(ULONG)AIC_TRANSMIT_QUEUES-1):(UINT8)0;
    if(peers) {
        WIFI_ADAPTER_TX_DEMUX demux;
        WIFI_ADAPTER_TX_PEER_ADDRESS_DEMUX_INIT(&demux,peers);
        WifiAdapterInitAddTxDemux(init,&demux);
    }
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes,AIC_ADAPTER);
    attributes.EvtCleanupCallback=AdapterGone;
    status=NetAdapterCreate(init,&attributes,&adapter);
    AicTraceStep("adapter create",status,port->Number);
    AicTraceStep("queues for clients",STATUS_SUCCESS,peers);
    if(!NT_SUCCESS(status))return status;
    AdapterContext(adapter)->Port=port;
    status=WifiAdapterInitialize(adapter);
    AicTraceStep("adapter initialize",status,0);
    if(!NT_SUCCESS(status))return status;
    SetCapabilities(adapter,port->Identity.mac,1u+peers);
    if(port==w->Port && w->Standby.Ready) {
        // All that the firmware is known to have a message for.
        NET_ADAPTER_WAKE_MAGIC_PACKET_CAPABILITIES magic;
        NET_ADAPTER_WAKE_MAGIC_PACKET_CAPABILITIES_INIT(&magic);
        magic.MagicPacket=TRUE;
        NetAdapterWakeSetMagicPacketCapabilities(adapter,&magic);
        // The framework reports the adapter as able to idle in Modern Standby only with bitmap
        // patterns, and NDIS counts those only if the adapter answers ARP by itself; without
        // both the system never lets the device leave D0. The firmware answers for one
        // address, see standby.cpp. It has no message for a pattern, so PreviewPattern in
        // driver.cpp refuses each of them.
        NET_ADAPTER_POWER_OFFLOAD_ARP_CAPABILITIES arp;
        NET_ADAPTER_POWER_OFFLOAD_ARP_CAPABILITIES_INIT(&arp,1);
        NetAdapterPowerOffloadSetArpCapabilities(adapter,&arp);
        NET_ADAPTER_WAKE_BITMAP_CAPABILITIES bitmap;
        NET_ADAPTER_WAKE_BITMAP_CAPABILITIES_INIT(&bitmap);
        bitmap.BitmapPattern=TRUE;
        bitmap.MaximumPatternCount=32;
        bitmap.MaximumPatternSize=128;
        NetAdapterWakeSetBitmapCapabilities(adapter,&bitmap);
        AicTraceStandby("magic packet offered",STATUS_SUCCESS,0,0);
    }
    status=NetAdapterStart(adapter);
    if(NT_SUCCESS(status)) {
        const USHORT number=(USHORT)WifiAdapterGetPortId(adapter);
        KeAcquireSpinLock(&w->Lock,&irql);
        port->Adapter=adapter;
        port->PortId=number;
        KeReleaseSpinLock(&w->Lock,irql);
    }
    AicTraceStep("adapter start",status,port->PortId);
    return status;
}
// A magic packet has woken the system. The packet itself goes the usual way. Only from the
// D0 entry, see AicStandbyReport.
VOID AicAdapterMagic(AIC_PORT *port)
{
    AIC_WIFI *w=port->Wifi;
    NET_ADAPTER_WAKE_REASON_PACKET reason;
    KIRQL irql;
    KeAcquireSpinLock(&w->Lock,&irql);
    NETADAPTER adapter=port->Adapter;
    if(adapter)WdfObjectReference(adapter);
    KeReleaseSpinLock(&w->Lock,irql);
    AicTraceStandby("magic packet reported",adapter?STATUS_SUCCESS:STATUS_DEVICE_NOT_READY,0,0);
    if(!adapter)return;
    NET_ADAPTER_WAKE_REASON_MAGIC_PACKET_INIT(&reason);
    NetAdapterReportWakeReasonPacket(adapter,&reason);
    WdfObjectDereference(adapter);
}
// A client has come or gone. Only with a queue for each does the system want to
// know. Engine thread.
VOID AicAdapterPeer(AIC_PORT *port,const UCHAR *mac,BOOLEAN present)
{
    AIC_WIFI *w=port->Wifi;
    NET_EUI48_ADDRESS address;
    KIRQL irql;
    if(!w->PeerQueues)return;
    KeAcquireSpinLock(&w->Lock,&irql);
    NETADAPTER adapter=port->Adapter;
    if(adapter)WdfObjectReference(adapter);
    KeReleaseSpinLock(&w->Lock,irql);
    AicTraceDirect(present?"peer added":"peer removed",adapter?STATUS_SUCCESS:STATUS_DEVICE_NOT_READY,0,0);
    if(!adapter)return;
    RtlCopyMemory(&address,mac,sizeof(address));
    if(present)WifiAdapterAddPeer(adapter,&address);
    else WifiAdapterRemovePeer(adapter,&address);
    WdfObjectDereference(adapter);
}

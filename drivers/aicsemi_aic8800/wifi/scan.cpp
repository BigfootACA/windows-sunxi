/* SPDX-License-Identifier: GPL-2.0-or-later */
// WDI_TASK_SCAN: request, list of networks, completion.
#include "wifi.h"

VOID AicTakeChannels(const AIC_WIFI *w,const ArrayOfElements<WDI_SCAN_BAND_CHANNEL_LIST_CONTAINER> &list,
    UINT16 *frequencies,ULONG *count)
{
    for(UINT32 i=0;i<list.ElementCount;++i) {
        const auto &band=list.pElements[i];
        const int ours=band.BandID==WDI_BAND_ID_2400?AIC_BAND_2G4:
            band.BandID==WDI_BAND_ID_5000?AIC_BAND_5G:-1;
        for(UINT32 j=0;j<band.ChannelList.ElementCount;++j) {
            for(size_t k=0;k<w->ChannelCount && *count<AIC_SCAN_CHANNEL_MAX;++k) {
                const aic_channel *c=&w->Channels[k];
                if(c->band==ours && !(c->flags&AIC_CHANNEL_DISABLED) &&
                    aic_channel_number(c->frequency)==band.ChannelList.pElements[j])
                    frequencies[(*count)++]=c->frequency;
            }
        }
    }
}
static VOID TakeSsids(const WDI_SCAN_PARAMETERS *p,AIC_SCAN_REQUEST *r)
{
    if(p->ScanModeParameters.AllowedScanType==WDI_SCAN_TYPE_PASSIVE_ONLY)return;
    if(p->SSIDList.ElementCount>AIC_SCAN_NAMES)AicTraceFailure("names of the scan left out",0,p->SSIDList.ElementCount);
    for(UINT32 i=0;i<p->SSIDList.ElementCount && r->SsidCount<AIC_SCAN_NAMES;++i) {
        const auto &ssid=p->SSIDList.pElements[i];
        auto &out=r->Ssids[r->SsidCount++];
        out.length=(uint8_t)min(ssid.ElementCount,(UINT32)AIC_SSID_MAX);
        if(out.length)RtlCopyMemory(out.bytes,ssid.pElements,out.length);
    }
    // No name given: ask everybody (an empty name is the wildcard).
    if(!r->SsidCount)r->SsidCount=1;
}
static VOID TakeBssid(const WDI_SCAN_PARAMETERS *p,AIC_SCAN_REQUEST *r)
{
    UCHAR all=0xff,any=0;
    for(UCHAR byte:p->BSSID.Address) {
        all&=byte;
        any|=byte;
    }
    RtlCopyMemory(r->Bssid,p->BSSID.Address,sizeof(r->Bssid));
    r->OneBss=any && all!=0xff;
}
// One scan of the firmware, for the next of the names.
static int AskNext(AIC_WIFI *w)
{
    const AIC_SCAN_REQUEST &r=w->ScanRequest;
    aic_sta_scan_request scan={};
    const ULONG count=min(r.SsidCount-w->Scan.Asked,(ULONG)AIC_SCAN_SSID_MAX);
    // A list without any of our channels means all of them as well.
    scan.frequencies=r.FrequencyCount?r.Frequencies:nullptr;
    scan.frequency_count=r.FrequencyCount;
    scan.ssids=count?r.Ssids+w->Scan.Asked:nullptr;
    scan.ssid_count=count;
    scan.bssid=r.OneBss?r.Bssid:nullptr;
    // The firmware's own dwell times: one value would hold for active and
    // passive channels, and the active one is shorter than a beacon
    // interval.
    w->Scan.Asked+=count;
    return aic_sta_scan(w->Port->Station,&scan);
}
static NTSTATUS Begin(AIC_WIFI *w,const AIC_TASK *task,const AIC_SCAN_REQUEST &r)
{
    NTSTATUS status=STATUS_SUCCESS;
    w->ScanRequest=r;
    w->Scan={};
    w->Scan.Task=*task;
    w->Scan.OneBss=r.OneBss;
    RtlCopyMemory(w->Scan.Bssid,r.Bssid,sizeof(r.Bssid));
    w->Scan.Number=++w->ScanNumber;
    w->Scan.Channels=r.FrequencyCount;
    w->Scan.Ssids=r.SsidCount;
    w->Scan.Started=AicMilliseconds();
    aic_bss_reset(&w->Networks);
    const int result=AskNext(w);
    if(result!=AIC_STA_OK) {
        w->Scan={};
        status=result==AIC_STA_E_BUSY?STATUS_DEVICE_BUSY:
            result==AIC_STA_E_PARAMETER?STATUS_INVALID_PARAMETER:STATUS_DEVICE_NOT_READY;
    }
    AicTraceScan("begin",w->ScanNumber,r.FrequencyCount,r.SsidCount,0,0,status);
    return status;
}
VOID AicTaskScan(AIC_WIFI *w,WIFIREQUEST request,const WDI_MESSAGE_HEADER *header,UINT length)
{
    AIC_SCAN_REQUEST r={};
    WDI_SCAN_PARAMETERS p;
    const NDIS_STATUS parsed=ParseWdiTaskScanToIhv(length-sizeof(*header),
        (const UINT8 *)(header+1),&w->Tlv,&p);
    if(parsed==NDIS_STATUS_SUCCESS) {
        if(p.Optional.BandChannelList_IsPresent)
            AicTakeChannels(w,p.BandChannelList,r.Frequencies,&r.FrequencyCount);
        TakeSsids(&p,&r);
        TakeBssid(&p,&r);
    }
    CleanupParsedWdiTaskScanToIhv(&p);

    NTSTATUS status=AicTlvStatus(parsed);
    if(!NT_SUCCESS(status)) {
    } else if(w->Phase!=AicUp || !AicPortUp(w->Port,header->PortId)) {
        status=STATUS_DEVICE_NOT_READY;
    } else if(!w->RadioOn) {
        status=STATUS_INVALID_DEVICE_STATE;
    } else if((AicScanActive(w) && !w->Scan.Search) || w->Later.Task.Id || w->Quiet.Id ||
        w->Port[1].Connect.Task.Id) {
        status=STATUS_DEVICE_BUSY;
    } else if(w->Scan.Search) {
        // The search gives way; the device tries again.
        w->Later.Task=AicTaskOf(WDI_TASK_SCAN,header);
        w->Later.Request=r;
        if(!w->Scan.Done)aic_sta_abort_scan(w->Port->Station);
    } else {
        const AIC_TASK task=AicTaskOf(WDI_TASK_SCAN,header);
        status=Begin(w,&task,r);
    }
    AicComplete(request,header,status,sizeof(*header));
}

/* ---- results ---- */

static VOID IndicateNetworks(AIC_WIFI *w)
{
    WDI_INDICATION_BSS_ENTRY_LIST_PARAMETERS p;
    aic_bss_list *list=&w->Networks;
    if(!list->count)return;
    NDIS_STATUS status=p.DeviceDescriptor.AllocateElements((UINT32)list->count,0);
    if(status!=NDIS_STATUS_SUCCESS) {
        AicTraceFailure("list of networks",0,(ULONG)status);
        aic_bss_reset(list);
        return;
    }
    p.Optional.DeviceDescriptor_IsPresent=1;
    for(size_t i=0;i<list->count;++i) {
        const aic_bss *bss=&list->entries[i];
        auto &e=p.DeviceDescriptor.pElements[i];
        RtlCopyMemory(e.BSSID.Address,bss->bssid,sizeof(e.BSSID.Address));
        // The bodies stay in the list until the message has been built.
        if(bss->beacon_length) {
            e.BeaconFrame.SimpleAssign(list->bodies+bss->beacon,bss->beacon_length);
            e.Optional.BeaconFrame_IsPresent=1;
        }
        if(bss->response_length) {
            e.ProbeResponseFrame.SimpleAssign(list->bodies+bss->response,bss->response_length);
            e.Optional.ProbeResponseFrame_IsPresent=1;
        }
        const LONG rssi=AicRoamTest(w,bss->bssid)?min((LONG)bss->rssi,(LONG)AIC_TEST_DBM):bss->rssi;
        e.SignalInfo.RSSI=rssi;
        e.SignalInfo.LinkQuality=aic_link_quality(rssi);
        e.ChannelInfo.ChannelNumber=bss->channel;
        e.ChannelInfo.BandId=bss->band==AIC_BAND_2G4?WDI_BAND_ID_2400:WDI_BAND_ID_5000;
    }
    UINT8 *tlv=nullptr;
    ULONG length=0;
    status=GenerateWdiIndicationBssEntryListFromIhv(&p,0,&w->Tlv,&length,&tlv);
    if(status==NDIS_STATUS_SUCCESS) {
        AicIndicate(w,WDI_INDICATION_BSS_ENTRY_LIST,&w->Scan.Task,FALSE,NDIS_STATUS_SUCCESS,tlv,length);
        w->Scan.Networks+=(ULONG)list->count;
        FreeGenerated(tlv);
    } else {
        AicTraceFailure("list of networks",1,(ULONG)status);
    }
    aic_bss_reset(list);
}
// Called by the station for every beacon and probe response.
VOID AicScanEntry(AIC_WIFI *w,const aic_scan_result *entry)
{
    ++w->Scan.Heard;
    if(!w->Scan.Task.Id && !w->Scan.Search)return;
    if(w->Scan.Search) {
        const size_t before=AIC_BSS_HEADER+AIC_BSS_FIXED;
        const unsigned has=entry->frame_length>before?aic_p2p_look(entry->frame+before,entry->frame_length-before):0;
        if(has&AIC_P2P_HAS_P2P)++w->Scan.Direct;
        // A group has a longer name.
        if(has&AIC_P2P_HAS_P2P && has&AIC_P2P_HAS_NAME)++w->Scan.Devices;
        if(!AicDirectWanted(entry->frame,(ULONG)entry->frame_length))return;
    }
    if(w->Scan.OneBss && (entry->frame_length<AIC_BSS_HEADER ||
        RtlCompareMemory(entry->frame+16,w->Scan.Bssid,6)!=6))return;
    int stored=aic_bss_add(&w->Networks,entry,w->Channels,w->ChannelCount);
    if(!stored) {
        IndicateNetworks(w);
        stored=aic_bss_add(&w->Networks,entry,w->Channels,w->ChannelCount);
    }
    if(stored<1)AicTraceStep("scan result ignored",STATUS_DEVICE_DATA_ERROR,entry->frequency);
}
// The names that did not fit into the first scan. Its networks stay in the list.
static BOOLEAN AskAgain(AIC_WIFI *w)
{
    AIC_SCAN_TASK &scan=w->Scan;
    if(!scan.Task.Id || scan.Search || scan.Asked>=w->ScanRequest.SsidCount || scan.Result!=AIC_STA_SCAN_OK ||
        scan.Aborted || w->Quiet.Id || w->Phase!=AicUp || !AicPortUp(w->Port,scan.Task.PortId))return FALSE;
    scan.Done=FALSE;
    const int result=AskNext(w);
    AicTraceScan("more names",scan.Number,scan.Channels,scan.Asked,scan.Networks,
        (ULONG)(AicMilliseconds()-scan.Started),result==AIC_STA_OK?STATUS_SUCCESS:STATUS_UNSUCCESSFUL);
    if(result==AIC_STA_OK)return TRUE;
    scan.Done=TRUE;
    scan.Result=AIC_STA_SCAN_REFUSED;
    return FALSE;
}
// M4 of the scan. What has been heard counts, even when the scan was aborted.
VOID AicFinishScan(AIC_WIFI *w)
{
    AIC_SCAN_TASK &scan=w->Scan;
    if(AskAgain(w))return;
    const BOOLEAN search=scan.Search;
    if(search) {
        if(AicDirectPortUp(w,scan.Task.PortId))IndicateNetworks(w);
        ++w->Direct.Searches;
        const AIC_SEARCH_VALUES values={scan.Number,scan.Find,scan.Channels,(ULONG)(AicMilliseconds()-scan.Started),
            scan.Heard,scan.Direct,scan.Devices,scan.Networks};
        AicTraceSearch(&values,scan.Result==AIC_STA_SCAN_OK?STATUS_SUCCESS:STATUS_UNSUCCESSFUL);
        AicTraceScan("search",scan.Number,scan.Channels,scan.Ssids,scan.Networks,
            (ULONG)(AicMilliseconds()-scan.Started),scan.Result==AIC_STA_SCAN_OK?STATUS_SUCCESS:STATUS_UNSUCCESSFUL);
    } else if(scan.Task.Id) {
        const NDIS_STATUS status=scan.Result==AIC_STA_SCAN_OK?NDIS_STATUS_SUCCESS:
            scan.Result==AIC_STA_SCAN_ABORTED?NDIS_STATUS_REQUEST_ABORTED:NDIS_STATUS_FAILURE;
        if(AicPortUp(w->Port,scan.Task.PortId)) {
            IndicateNetworks(w);
            AicIndicate(w,WDI_INDICATION_SCAN_COMPLETE,&scan.Task,TRUE,status,nullptr,0);
        }
        AicTraceScan("end",scan.Number,scan.Channels,scan.Ssids,scan.Networks,
            (ULONG)(AicMilliseconds()-scan.Started),status);
    }
    else if(scan.Own)AicTraceScan("own",scan.Number,scan.Channels,scan.Ssids,scan.Heard,
        (ULONG)(AicMilliseconds()-scan.Started),scan.Result==AIC_STA_SCAN_OK?STATUS_SUCCESS:STATUS_UNSUCCESSFUL);
    if(scan.Surveys)AicTraceSurvey(scan.Surveys,scan.BusyFrequency,scan.Noise,scan.BusyPercent);
    AicRecoveryScanned(w,&scan);
    scan={};
    if(!search)return;
    const AIC_TASK later=w->Later.Task;
    if(later.Id) {
        const NTSTATUS status=Begin(w,&later,w->Later.Request);
        w->Later.Task.Id=0;
        if(!NT_SUCCESS(status) && AicPortUp(w->Port,later.PortId))
            AicIndicate(w,WDI_INDICATION_SCAN_COMPLETE,&later,TRUE,NDIS_STATUS_FAILURE,nullptr,0);
    }
    aic_p2p_search_done(w->Direct.Machine);
}
BOOLEAN AicScanActive(const AIC_WIFI *w) { return w->Scan.Task.Id || w->Scan.Own || w->Scan.Search; }
BOOLEAN AicScanSearch(AIC_WIFI *w,const uint16_t *frequencies,ULONG count)
{
    AIC_DIRECT &d=w->Direct;
    aic_sta_scan_request scan={};
    if(w->Phase!=AicUp || !w->RadioOn || w->Quiet.Id || AicScanActive(w) || w->Later.Task.Id ||
        w->Port->Connect.Task.Id || w->Port[1].Connect.Task.Id)return FALSE;
    scan.frequencies=frequencies;
    scan.frequency_count=count;
    scan.ssids=d.Ssids;
    scan.ssid_count=d.SsidCount;
    scan.ies=d.SearchElements;
    scan.ies_length=d.SearchLength;
    scan.other_vif=1;
    scan.vif=d.Machine->vif;
    scan.no_cck=1;
    w->Scan={};
    w->Scan.Search=TRUE;
    w->Scan.Task.PortId=d.PortId;
    w->Scan.Number=++w->ScanNumber;
    w->Scan.Find=d.Machine->discovery.what.find_ms && !d.Machine->discovery.scan_phase;
    w->Scan.Channels=count;
    w->Scan.Ssids=d.SsidCount;
    w->Scan.Started=AicMilliseconds();
    aic_bss_reset(&w->Networks);
    if(aic_sta_scan(w->Port->Station,&scan)==AIC_STA_OK)return TRUE;
    w->Scan={};
    return FALSE;
}
BOOLEAN AicScanOwn(AIC_WIFI *w)
{
    aic_ssid any={};
    aic_sta_scan_request request={};
    request.ssids=&any;
    request.ssid_count=1;
    w->Scan={};
    w->Scan.Own=TRUE;
    w->Scan.Number=++w->ScanNumber;
    w->Scan.Ssids=1;
    w->Scan.Started=AicMilliseconds();
    if(aic_sta_scan(w->Port->Station,&request)==AIC_STA_OK)return TRUE;
    w->Scan={};
    return FALSE;
}

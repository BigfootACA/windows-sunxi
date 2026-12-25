/* SPDX-License-Identifier: GPL-2.0-or-later */
// WDI requests except scan, connection and keys. All of this runs on the engine thread.
#include "wifi.h"

NTSTATUS AicTlvStatus(NDIS_STATUS status)
{
    if(status==NDIS_STATUS_SUCCESS)return STATUS_SUCCESS;
    if(status==NDIS_STATUS_BUFFER_TOO_SHORT)return STATUS_BUFFER_TOO_SMALL;
    // Some NDIS errors look like a success to NT_SUCCESS.
    return NT_SUCCESS(status)?STATUS_UNSUCCESSFUL:(NTSTATUS)status;
}
AIC_TASK AicTaskOf(USHORT id,const WDI_MESSAGE_HEADER *header)
{
    return {id,header->PortId,header->TransactionId,header->IhvSpecificId};
}
// M3. The request and header are gone afterwards.
VOID AicComplete(WIFIREQUEST request,const WDI_MESSAGE_HEADER *header,NTSTATUS status,UINT written)
{
    AicTraceCommand("end",WifiRequestGetMessageId(request),header->PortId,header->TransactionId,status,written);
    WifiRequestComplete(request,status,written);
}
VOID AicIndicate(AIC_WIFI *w,USHORT id,const AIC_TASK *task,BOOLEAN completion,NDIS_STATUS status,
    const UINT8 *tlv,ULONG length)
{
    WDF_OBJECT_ATTRIBUTES attributes;
    WDFMEMORY memory;
    PWDI_MESSAGE_HEADER header;
    const UINT32 transaction=completion?task->Transaction:WDI_TRANSACTION_ID_UNSOLICIT;
    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject=w->Device;
    const NTSTATUS result=WdfMemoryCreate(&attributes,NonPagedPoolNx,'iciA',sizeof(*header)+length,
        &memory,(PVOID *)&header);
    if(!NT_SUCCESS(result)) {
        AicTraceFailure("indication without memory",id,(ULONG)result);
        return;
    }
    RtlZeroMemory(header,sizeof(*header));
    header->PortId=task->PortId;
    header->Status=status;
    header->TransactionId=transaction;
    header->IhvSpecificId=task->Ihv;
    if(length)RtlCopyMemory(header+1,tlv,length);
    AicTraceIndication(id,task->PortId,transaction,status,length);
    // Copied during the call.
    WifiDeviceReceiveIndication(w->Device,id,memory);
    WdfObjectDelete(memory);
}

/* ---- tasks that need the station quiet ---- */

static VOID IndicateRadio(AIC_WIFI *w,const AIC_TASK *task)
{
    WDI_INDICATION_RADIO_STATUS_PARAMETERS p;
    UINT8 *tlv=nullptr;
    ULONG length=0;
    p.RadioState.HardwareState=TRUE; // there is no switch
    p.RadioState.SoftwareState=w->RadioOn;
    const NDIS_STATUS status=GenerateWdiIndicationRadioStatusFromIhv(&p,0,&w->Tlv,&length,&tlv);
    if(status!=NDIS_STATUS_SUCCESS) {
        AicTraceFailure("radio status",0,(ULONG)status);
        return;
    }
    AicIndicate(w,WDI_INDICATION_RADIO_STATUS,task,FALSE,NDIS_STATUS_SUCCESS,tlv,length);
    FreeGenerated(tlv);
}
// Scan and link have ended: M4 of the reset or the radio switch.
VOID AicFinishQuiet(AIC_WIFI *w)
{
    const AIC_TASK task=w->Quiet;
    w->Quiet.Id=0;
    const NDIS_STATUS status=w->Phase==AicUp?NDIS_STATUS_SUCCESS:NDIS_STATUS_FAILURE;
    if(task.Id==WDI_TASK_SET_RADIO_STATE) {
        if(w->RadioOn!=w->QuietRadioOn) {
            w->RadioOn=w->QuietRadioOn;
            AicTraceState(w->RadioOn?"radio off":"radio on",w->RadioOn?"radio on":"radio off");
            IndicateRadio(w,&task);
            AicDirectRadio(w);
        }
        AicIndicate(w,WDI_INDICATION_SET_RADIO_STATE_COMPLETE,&task,TRUE,status,nullptr,0);
    } else {
        AicIndicate(w,WDI_INDICATION_DOT11_RESET_COMPLETE,&task,TRUE,status,nullptr,0);
    }
}
BOOLEAN AicQuiet(const AIC_WIFI *w)
{
    if(w->QuietWho&AicQuietStation && ((AicScanActive(w) && !w->Scan.Search) || w->Later.Task.Id ||
        !AicLinkIdle(w->Port)))return FALSE;
    if(w->QuietWho&AicQuietClient && (!AicLinkIdle(&w->Port[1]) || !AicOwnerStopped(w)))return FALSE;
    return !(w->QuietWho&AicQuietDevice) || AicDirectIdle(w);
}
// Accepts a task that starts once running scans and links have ended. Their
// indications come first.
static VOID AcceptQuiet(AIC_WIFI *w,WIFIREQUEST request,const WDI_MESSAGE_HEADER *header,USHORT id,UCHAR who)
{
    NTSTATUS status=STATUS_SUCCESS;
    if(w->Phase!=AicUp)status=STATUS_DEVICE_NOT_READY;
    else if(w->Quiet.Id)status=STATUS_DEVICE_BUSY;
    if(NT_SUCCESS(status)) {
        w->Quiet=AicTaskOf(id,header);
        w->QuietWho=who;
        if(who&AicQuietStation) {
            if(AicScanActive(w) && !w->Scan.Search && !w->Scan.Done)aic_sta_abort_scan(w->Port->Station);
            AicEndLink(w->Port,0);
        }
        if(who&AicQuietClient) {
            AicEndLink(&w->Port[1],0);
            // Without the radio the system has to be told that the group ends.
            AicOwnerStop(w,id==WDI_TASK_DOT11_RESET);
        }
        if(who&AicQuietDevice)AicDirectQuiet(w,id==WDI_TASK_DOT11_RESET);
    }
    AicComplete(request,header,status,sizeof(*header));
}
static VOID TaskRadio(AIC_WIFI *w,WIFIREQUEST request,const WDI_MESSAGE_HEADER *header,UINT length)
{
    WDI_SET_RADIO_STATE_PARAMETERS p;
    const NDIS_STATUS parsed=ParseWdiTaskSetRadioStateToIhv(length-sizeof(*header),
        (const UINT8 *)(header+1),&w->Tlv,&p);
    const BOOLEAN on=p.SoftwareRadioState!=0;
    CleanupParsedWdiTaskSetRadioStateToIhv(&p);
    if(parsed!=NDIS_STATUS_SUCCESS) {
        AicComplete(request,header,AicTlvStatus(parsed),sizeof(*header));
        return;
    }
    if(!w->Quiet.Id)w->QuietRadioOn=on;
    AcceptQuiet(w,request,header,WDI_TASK_SET_RADIO_STATE,AicQuietStation|AicQuietClient|AicQuietDevice);
}
static VOID TaskReset(AIC_WIFI *w,WIFIREQUEST request,const WDI_MESSAGE_HEADER *header,UINT length)
{
    WDI_TASK_DOT11_RESET_PARAMETERS p;
    const NDIS_STATUS parsed=ParseWdiTaskDot11ResetToIhv(length-sizeof(*header),
        (const UINT8 *)(header+1),&w->Tlv,&p);
    CleanupParsedWdiTaskDot11ResetToIhv(&p);
    if(parsed!=NDIS_STATUS_SUCCESS) {
        AicComplete(request,header,AicTlvStatus(parsed),sizeof(*header));
        return;
    }
    const UCHAR who=AicPortUp(w->Port,header->PortId)?AicQuietStation:
        AicPortUp(&w->Port[1],header->PortId)?AicQuietClient:
        AicDirectPortUp(w,header->PortId)?AicQuietDevice:0;
    if(!who) {
        AicComplete(request,header,STATUS_DEVICE_NOT_READY,sizeof(*header));
        return;
    }
    AcceptQuiet(w,request,header,WDI_TASK_DOT11_RESET,who);
}

/* ---- properties ---- */

BOOLEAN AicSameTask(const AIC_TASK *task,ULONG id,UINT32 transaction)
{
    // Windows names the task by its bare message number; the documented form
    // is the full OID.
    return task->Id && transaction==task->Transaction &&
        (id==task->Id || id==(ULONG)WDI_DEFINE_OID(task->Id));
}
static VOID AbortTask(AIC_WIFI *w,WIFIREQUEST request,const WDI_MESSAGE_HEADER *header,UINT length)
{
    WDI_TASK_ABORT_PARAMETERS p;
    const NDIS_STATUS parsed=ParseWdiAbortTaskToIhv(length-sizeof(*header),
        (const UINT8 *)(header+1),&w->Tlv,&p);
    const ULONG id=p.CancelParameters.OriginalTaskOID;
    const UINT32 transaction=p.CancelParameters.OriginalTransactionId;
    CleanupParsedWdiAbortTaskToIhv(&p);
    if(parsed!=NDIS_STATUS_SUCCESS) {
        AicComplete(request,header,AicTlvStatus(parsed),sizeof(*header));
        return;
    }
    AIC_PORT *connecting=nullptr;
    for(auto &port:w->Port)
        if(!port.Connect.Done && AicSameTask(&port.Connect.Task,id,transaction))connecting=&port;
    if(!w->Scan.Done && AicSameTask(&w->Scan.Task,id,transaction)) {
        aic_sta_abort_scan(w->Port->Station);
    } else if(AicSameTask(&w->Later.Task,id,transaction)) {
        AicIndicate(w,WDI_INDICATION_SCAN_COMPLETE,&w->Later.Task,TRUE,NDIS_STATUS_REQUEST_ABORTED,nullptr,0);
        w->Later.Task.Id=0;
    } else if(connecting) {
        AicEndLink(connecting,0);
    } else if(!AicDirectAbort(w,id,transaction)) AicTraceStep("abort: no such task",STATUS_NOT_FOUND,id);
    // The task reports its end itself.
    AicComplete(request,header,STATUS_SUCCESS,sizeof(*header));
}
static VOID SetAdapterConfiguration(AIC_WIFI *w,WIFIREQUEST request,const WDI_MESSAGE_HEADER *header,UINT length)
{
    WDI_SET_FIRMWARE_CONFIGURATION_PARAMETERS p;
    const NDIS_STATUS parsed=ParseWdiSetAdapterConfigurationToIhv(length-sizeof(*header),
        (const UINT8 *)(header+1),&w->Tlv,&p);
    CleanupParsedWdiSetAdapterConfigurationToIhv(&p);
    // Nothing in it applies: the address is the fused one, and there is no
    // offloaded network list.
    AicComplete(request,header,AicTlvStatus(parsed),sizeof(*header));
}
VOID AicDispatch(AIC_WIFI *w,WIFIREQUEST request)
{
    UINT input=0,output=0;
    const USHORT id=WifiRequestGetMessageId(request);
    auto header=(WDI_MESSAGE_HEADER *)WifiRequestGetInOutBuffer(request,&input,&output);
    if(!header || input<sizeof(*header) || output<sizeof(*header)) {
        AicTraceCommand("end",id,0,0,STATUS_INVALID_PARAMETER,input);
        WifiRequestComplete(request,STATUS_INVALID_PARAMETER,0);
        return;
    }
    AicTraceCommand("begin",id,header->PortId,header->TransactionId,STATUS_SUCCESS,input);
    if(AicDirectDispatch(w,id,request,header,input) || AicOwnerDispatch(w,id,request,header,input))return;
    AIC_PORT *port=AicPortUp(&w->Port[1],header->PortId)?&w->Port[1]:w->Port;
    switch(id) {
    case WDI_SET_ADAPTER_CONFIGURATION:
        SetAdapterConfiguration(w,request,header,input);
        break;
    case WDI_TASK_SET_RADIO_STATE:
        TaskRadio(w,request,header,input);
        break;
    case WDI_TASK_DOT11_RESET:
        TaskReset(w,request,header,input);
        break;
    case WDI_TASK_SCAN:
        AicTaskScan(w,request,header,input);
        break;
    case WDI_TASK_CONNECT:
        AicTaskConnect(port,request,header,input);
        break;
    case WDI_TASK_ROAM:
        AicTaskRoam(port,request,header,input);
        break;
    case WDI_TASK_DISCONNECT:
        AicTaskDisconnect(port,request,header,input);
        break;
    case WDI_SET_ADD_CIPHER_KEYS:
        AicAddKeys(port,request,header,input);
        break;
    case WDI_SET_SAE_AUTH_PARAMS:
        AicSetSae(port,request,header,input);
        break;
    case WDI_SET_DELETE_CIPHER_KEYS:
        AicDeleteKeys(port,request,header,input);
        break;
    case WDI_GET_STATISTICS:
        AicGetStatistics(port,request,header,output);
        break;
    case WDI_ABORT_TASK:
        AbortTask(w,request,header,input);
        break;
    case WDI_SET_FLUSH_BSS_ENTRY:
        // The system keeps the list of networks; there is none here.
    case WDI_SET_RECEIVE_PACKET_FILTER:
    case WDI_SET_MULTICAST_LIST:
        // Every group frame goes up, and the system filters.
    case WDI_SET_PRIVACY_EXEMPTION_LIST:
        // The one exemption that is ever asked for, key messages before there
        // is a key, is what the firmware and core/aic_rx do anyway.
    case WDI_SET_DEFAULT_KEY_ID:
        // A station sends with its pairwise key only.
    case WDI_SET_LOCATION_PRIVACY:
        // Nothing here tells anybody where we are: no ranging, no other interface.
    case WDI_SET_CONNECTION_QUALITY:
        // A hint about the traffic to expect.
        AicComplete(request,header,STATUS_SUCCESS,sizeof(*header));
        break;
    default:
        AicComplete(request,header,STATUS_NOT_SUPPORTED,sizeof(*header));
        break;
    }
}

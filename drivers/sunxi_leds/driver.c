/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <ntddk.h>
#include <wdf.h>
#define RESHUB_USE_HELPER_ROUTINES
#include <reshub.h>
#include <gpio.h>
#include <initguid.h>
#include "leds.h"
#include "../../lib/sunxi_common/sunxi_common.h"
#include <ntstrsafe.h>

#define MAX_LEDS 16
typedef struct {
    CHAR Label[64];
    ULONG Resource, Mode, State;
    BOOLEAN ActiveLow;
    NTSTATUS Status;
    WDFIOTARGET Line;
} LED;
typedef struct {
    LED Leds[MAX_LEDS];
    ULONG Count;
    BOOLEAN Online;
    WDFWAITLOCK Lock;
    WDFTIMER Timer;
} BANK;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(BANK,Bank)

static NTSTATUS Parse(WDFDEVICE device)
{
    static const SUNXI_VARIANT variants[]={{"gpio-leds",NULL}};
    static const PCSTR keys[]={"sunxi,led-labels","sunxi,led-gpio-index","sunxi,led-active-low",
        "sunxi,led-default-state","sunxi,led-trigger"};
    BANK *b=Bank(device);
    const SUNXI_VARIANT *match;
    SUNXI_DSD dsd=NULL;
    SUNXI_ARG lists[5]={0}, item[5]={0};
    NTSTATUS status=SunxiEvaluateDsd(WdfDeviceWdmGetPhysicalDevice(device),&dsd);
    if(!NT_SUCCESS(status))return status;
    status=SunxiCheckInterface(dsd);
    if(NT_SUCCESS(status))status=SunxiMatchCompatible(dsd,variants,1,&match);
    for(ULONG k=0;NT_SUCCESS(status)&&k<5;++k)status=SunxiProperty(dsd,keys[k],&lists[k]);
    ULONG used=0;
    b->Count=0;
    for(ULONG i=0;NT_SUCCESS(status)&&i<=MAX_LEDS;++i) {
        BOOLEAN end=FALSE;
        for(ULONG k=0;k<5;++k) {
            status=SunxiElement(lists[k],i,&item[k]);
            if(k==0)end=status==STATUS_NO_MORE_ENTRIES;
            if(status==STATUS_NO_MORE_ENTRIES && end)status=STATUS_SUCCESS;
            else if(end || !NT_SUCCESS(status)) {status=STATUS_ACPI_INVALID_DATA;break;}
        }
        if(!NT_SUCCESS(status)||end)break;
        if(i==MAX_LEDS){status=STATUS_ACPI_INVALID_DATA;break;}
        const CHAR *label=NULL,*initial=NULL,*trigger=NULL;
        ULONGLONG index=0,low=0;
        status=SunxiString(item[0],&label);
        if(NT_SUCCESS(status))status=SunxiInteger(item[1],&index);
        if(NT_SUCCESS(status))status=SunxiInteger(item[2],&low);
        if(NT_SUCCESS(status))status=SunxiString(item[3],&initial);
        if(NT_SUCCESS(status))status=SunxiString(item[4],&trigger);
        if(!NT_SUCCESS(status))break;
        if(index>=MAX_LEDS || low>1 || !*label || strlen(label)>=64 || (used&(1u<<index))) {
            status=STATUS_ACPI_INVALID_DATA; break;
        }
        for(PCSTR p=label;*p;++p)if((UCHAR)*p<32 || (UCHAR)*p>126)status=STATUS_ACPI_INVALID_DATA;
        for(ULONG j=0;j<i;++j)if(!strcmp(label,b->Leds[j].Label))status=STATUS_ACPI_INVALID_DATA;
        if(!NT_SUCCESS(status))break;
        LED *l=&b->Leds[i];
        status=RtlStringCchCopyA(l->Label,RTL_NUMBER_OF(l->Label),label);
        if(!NT_SUCCESS(status))break;
        l->Resource=(ULONG)index; used|=1u<<index; l->ActiveLow=(BOOLEAN)low;
        if(!strcmp(initial,"keep"))l->Mode=SUNXI_LED_KEEP;
        else if(!strcmp(initial,"on"))l->Mode=SUNXI_LED_ON;
        else if(!strcmp(initial,"off"))l->Mode=SUNXI_LED_OFF;
        else {status=STATUS_ACPI_INVALID_DATA;break;}
        l->State=l->Mode==SUNXI_LED_KEEP?SUNXI_LED_UNKNOWN:l->Mode;
        if(!strcmp(trigger,"heartbeat"))l->Mode=SUNXI_LED_HEARTBEAT;
        else if(!strcmp(trigger,"default-on"))l->Mode=SUNXI_LED_ON;
        else if(strcmp(trigger,"none")){status=STATUS_ACPI_INVALID_DATA;break;}
        ++b->Count;
    }
    if(!b->Count || used!=(1u<<b->Count)-1)status=STATUS_ACPI_INVALID_DATA;
    ExFreePool(dsd);
    return status;
}

static VOID Close(BANK *b)
{
    for(ULONG i=0;i<b->Count;++i)if(b->Leds[i].Line) {
        WdfIoTargetClose(b->Leds[i].Line);WdfObjectDelete(b->Leds[i].Line);b->Leds[i].Line=NULL;
    }
}

EVT_WDF_DEVICE_PREPARE_HARDWARE Prepare;
NTSTATUS Prepare(WDFDEVICE device,WDFCMRESLIST raw,WDFCMRESLIST resources)
{
    BANK *b=Bank(device);
    UNREFERENCED_PARAMETER(raw);
    NTSTATUS status=Parse(device);
    if(!NT_SUCCESS(status))return status;
    if(!resources || WdfCmResourceListGetCount(resources)!=b->Count)return STATUS_DEVICE_CONFIGURATION_ERROR;
    ULONGLONG seen[MAX_LEDS]={0};
    for(ULONG i=0;i<b->Count;++i) {
        LED *l=&b->Leds[i];
        PCM_PARTIAL_RESOURCE_DESCRIPTOR r=WdfCmResourceListGetDescriptor(resources,l->Resource);
        if(!r || r->Type!=CmResourceTypeConnection || r->u.Connection.Class!=CM_RESOURCE_CONNECTION_CLASS_GPIO ||
            r->u.Connection.Type!=CM_RESOURCE_CONNECTION_TYPE_GPIO_IO){status=STATUS_DEVICE_CONFIGURATION_ERROR;break;}
        seen[i]=((ULONGLONG)r->u.Connection.IdHighPart<<32)|r->u.Connection.IdLowPart;
        for(ULONG j=0;j<i;++j)if(seen[i]==seen[j])status=STATUS_DEVICE_CONFIGURATION_ERROR;
        if(!NT_SUCCESS(status))break;
        DECLARE_UNICODE_STRING_SIZE(path,RESOURCE_HUB_PATH_SIZE);
        status=RESOURCE_HUB_CREATE_PATH_FROM_ID(&path,r->u.Connection.IdLowPart,r->u.Connection.IdHighPart);
        if(!NT_SUCCESS(status))break;
        WDFIOTARGET target;
        status=WdfIoTargetCreate(device,WDF_NO_OBJECT_ATTRIBUTES,&target);
        if(!NT_SUCCESS(status))break;
        WDF_IO_TARGET_OPEN_PARAMS open;
        WDF_IO_TARGET_OPEN_PARAMS_INIT_OPEN_BY_NAME(&open,&path,GENERIC_WRITE);
        status=WdfIoTargetOpen(target,&open);
        if(!NT_SUCCESS(status)){WdfObjectDelete(target);break;}
        l->Line=target;
    }
    if(!NT_SUCCESS(status))Close(b);
    return status;
}
EVT_WDF_DEVICE_RELEASE_HARDWARE Release;
NTSTATUS Release(WDFDEVICE d,WDFCMRESLIST r){UNREFERENCED_PARAMETER(r);Close(Bank(d));return STATUS_SUCCESS;}

static NTSTATUS Set(LED *l,ULONG state)
{
    UCHAR electrical=(UCHAR)(state^l->ActiveLow),echo=0;
    WDF_MEMORY_DESCRIPTOR in,out;
    ULONG_PTR bytes=0;
    WDF_REQUEST_SEND_OPTIONS opt;
    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&in,&electrical,1);
    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&out,&echo,1);
    WDF_REQUEST_SEND_OPTIONS_INIT(&opt,WDF_REQUEST_SEND_OPTION_TIMEOUT);
    WDF_REQUEST_SEND_OPTIONS_SET_TIMEOUT(&opt,WDF_REL_TIMEOUT_IN_MS(250));
    NTSTATUS status=WdfIoTargetSendIoctlSynchronously(l->Line,NULL,IOCTL_GPIO_WRITE_PINS,&in,&out,&opt,&bytes);
    if(NT_SUCCESS(status)&&bytes!=1)status=STATUS_DEVICE_DATA_ERROR;
    l->State=NT_SUCCESS(status)?state:SUNXI_LED_UNKNOWN;
    l->Status=status;
    return status;
}

EVT_WDF_TIMER Tick;
VOID Tick(WDFTIMER t)
{
    BANK *b=Bank((WDFDEVICE)WdfTimerGetParentObject(t));
    WdfWaitLockAcquire(b->Lock,NULL);
    if(b->Online) {
        BOOLEAN again=FALSE;
        for(ULONG i=0;i<b->Count;++i) {
            LED *l=&b->Leds[i];
            if(l->Mode==SUNXI_LED_HEARTBEAT && NT_SUCCESS(l->Status) &&
                NT_SUCCESS(Set(l,l->State==SUNXI_LED_ON?SUNXI_LED_OFF:SUNXI_LED_ON)))again=TRUE;
        }
        if(again)WdfTimerStart(t,WDF_REL_TIMEOUT_IN_MS(500));
    }
    WdfWaitLockRelease(b->Lock);
}

EVT_WDF_DEVICE_D0_ENTRY Enter;
NTSTATUS Enter(WDFDEVICE d,WDF_POWER_DEVICE_STATE prev)
{
    UNREFERENCED_PARAMETER(prev);
    BANK *b=Bank(d);
    WdfWaitLockAcquire(b->Lock,NULL);
    NTSTATUS status=STATUS_SUCCESS;
    BOOLEAN beat=FALSE;
    for(ULONG i=0;i<b->Count && NT_SUCCESS(status);++i) {
        LED *l=&b->Leds[i];
        if(l->Mode==SUNXI_LED_KEEP){l->State=SUNXI_LED_UNKNOWN;continue;}
        ULONG state=l->Mode==SUNXI_LED_HEARTBEAT?(l->State!=SUNXI_LED_OFF):l->Mode;
        status=Set(l,state);
        if(l->Mode==SUNXI_LED_HEARTBEAT)beat=TRUE;
    }
    b->Online=NT_SUCCESS(status);
    if(b->Online && beat)WdfTimerStart(b->Timer,WDF_REL_TIMEOUT_IN_MS(500));
    WdfWaitLockRelease(b->Lock);
    return status;
}
EVT_WDF_DEVICE_D0_EXIT Leave;
NTSTATUS Leave(WDFDEVICE d,WDF_POWER_DEVICE_STATE next)
{
    UNREFERENCED_PARAMETER(next);
    BANK *b=Bank(d);
    WdfWaitLockAcquire(b->Lock,NULL);b->Online=FALSE;WdfWaitLockRelease(b->Lock);
    WdfTimerStop(b->Timer,TRUE);
    return STATUS_SUCCESS;
}

EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL Control;
VOID Control(WDFQUEUE q,WDFREQUEST req,size_t outLen,size_t inLen,ULONG code)
{
    BANK *b=Bank(WdfIoQueueGetDevice(q));
    if(code!=IOCTL_SUNXI_LED_QUERY && code!=IOCTL_SUNXI_LED_SET){WdfRequestComplete(req,STATUS_INVALID_DEVICE_REQUEST);return;}
    BOOLEAN query=code==IOCTL_SUNXI_LED_QUERY;
    if(inLen!=(query?sizeof(SUNXI_LED_QUERY):sizeof(SUNXI_LED_SET)) ||
        (query && outLen<sizeof(SUNXI_LED_INFO))){WdfRequestComplete(req,STATUS_INFO_LENGTH_MISMATCH);return;}
    SUNXI_LED_QUERY *p;
    NTSTATUS status=WdfRequestRetrieveInputBuffer(req,inLen,(PVOID *)&p,NULL);
    if(!NT_SUCCESS(status)){WdfRequestComplete(req,status);return;}
    ULONG idx=p->Index;
    if(p->Version!=1 || idx>=b->Count){WdfRequestComplete(req,STATUS_INVALID_PARAMETER);return;}
    ULONG_PTR bytes=0;
    WdfWaitLockAcquire(b->Lock,NULL);
    LED *l=&b->Leds[idx];
    if(!b->Online)status=STATUS_DEVICE_NOT_READY;
    else if(query) {
        SUNXI_LED_INFO *info;
        status=WdfRequestRetrieveOutputBuffer(req,sizeof(*info),(PVOID *)&info,NULL);
        if(NT_SUCCESS(status)){
            RtlZeroMemory(info,sizeof(*info));
            info->Version=1;info->Index=idx;info->Count=b->Count;info->Mode=l->Mode;
            info->LogicalState=l->State;info->LastStatus=l->Status;
            RtlCopyMemory(info->Label,l->Label,sizeof(info->Label));bytes=sizeof(*info);
        }
    } else {
        ULONG mode=((SUNXI_LED_SET *)p)->Mode;
        if(mode>SUNXI_LED_KEEP)status=STATUS_INVALID_PARAMETER;
        else if(mode==SUNXI_LED_KEEP){l->Mode=mode;l->Status=STATUS_SUCCESS;}
        else {
            status=Set(l,mode==SUNXI_LED_HEARTBEAT?SUNXI_LED_ON:mode);
            if(NT_SUCCESS(status)){l->Mode=mode;if(mode==SUNXI_LED_HEARTBEAT)WdfTimerStart(b->Timer,WDF_REL_TIMEOUT_IN_MS(500));}
        }
    }
    WdfWaitLockRelease(b->Lock);
    WdfRequestCompleteWithInformation(req,status,bytes);
}

EVT_WDF_DRIVER_DEVICE_ADD Add;
NTSTATUS Add(WDFDRIVER driver,PWDFDEVICE_INIT init)
{
    UNREFERENCED_PARAMETER(driver);
    WDF_PNPPOWER_EVENT_CALLBACKS p;
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&p);
    p.EvtDevicePrepareHardware=Prepare;p.EvtDeviceReleaseHardware=Release;p.EvtDeviceD0Entry=Enter;p.EvtDeviceD0Exit=Leave;
    WdfDeviceInitSetPnpPowerEventCallbacks(init,&p);
    WDF_OBJECT_ATTRIBUTES a;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&a,BANK);a.ExecutionLevel=WdfExecutionLevelPassive;
    WDFDEVICE d;
    NTSTATUS s=WdfDeviceCreate(&init,&a,&d);
    if(!NT_SUCCESS(s))return s;
    WDF_OBJECT_ATTRIBUTES_INIT(&a);a.ParentObject=d;
    s=WdfWaitLockCreate(&a,&Bank(d)->Lock);
    if(!NT_SUCCESS(s))return s;
    WDF_TIMER_CONFIG t;
    WDF_TIMER_CONFIG_INIT(&t,Tick);t.AutomaticSerialization=FALSE;a.ExecutionLevel=WdfExecutionLevelPassive;
    s=WdfTimerCreate(&t,&a,&Bank(d)->Timer);
    if(!NT_SUCCESS(s))return s;
    WDF_IO_QUEUE_CONFIG q;
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&q,WdfIoQueueDispatchSequential);q.EvtIoDeviceControl=Control;
    s=WdfIoQueueCreate(d,&q,WDF_NO_OBJECT_ATTRIBUTES,NULL);
    if(!NT_SUCCESS(s))return s;
    return WdfDeviceCreateDeviceInterface(d,&GUID_DEVINTERFACE_SUNXI_LEDS,NULL);
}
DRIVER_INITIALIZE DriverEntry;
NTSTATUS DriverEntry(PDRIVER_OBJECT o,PUNICODE_STRING path)
{
    WDF_DRIVER_CONFIG c;WDF_DRIVER_CONFIG_INIT(&c,Add);
    return WdfDriverCreate(o,path,WDF_NO_OBJECT_ATTRIBUTES,&c,WDF_NO_HANDLE);
}

/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <ntifs.h>
#include <wdf.h>
#include <hidport.h>
#include <initguid.h>
#include <devpkey.h>
#include "../../lib/sunxi_common/sunxi_common.h"
#include "../sunxi_axp_pmic/sunxi_axp_pek_interface.h"

// Generic Desktop / System Control / System Power Down, one bit plus padding.
static const UCHAR ReportDescriptor[]={5,1,9,0x80,0xa1,1,0x85,1,9,0x81,0x15,0,0x25,1,0x75,1,0x95,1,0x81,2,0x75,7,0x95,1,0x81,3,0xc0};
static const HID_DESCRIPTOR Descriptor={sizeof(HID_DESCRIPTOR),HID_HID_DESCRIPTOR_TYPE,0x0111,0,1,{{HID_REPORT_DESCRIPTOR_TYPE,sizeof(ReportDescriptor)}}};
typedef struct {
WDFQUEUE Reads;
    WDFTIMER Retry;
    WDFWORKITEM Connect,Drain;
    WDFSPINLOCK Lock;
    WDFWAITLOCK ConnectLock,DrainLock;
    PVOID Notify;
    WDFIOTARGET Provider;
    SUNXI_PEK_TOKEN Token;
    WCHAR Parent[512];
    UNICODE_STRING Path;
    UCHAR Events[64];
    ULONG Head,Count;
    BOOLEAN Pressed,Online,Stopping,CommittedPressed;
} PEK;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(PEK,Pek)
static NTSTATUS Property(PDEVICE_OBJECT pdo,const DEVPROPKEY *key,WCHAR *buffer,ULONG size)
{
    DEVPROPTYPE type;
    ULONG used;
    NTSTATUS s=IoGetDevicePropertyData(pdo,key,LOCALE_NEUTRAL,0,size,buffer,&used,&type);
    if (!NT_SUCCESS(s)) return s;
    if (type!=DEVPROP_TYPE_STRING || used<2*sizeof(WCHAR) || used>size || used%sizeof(WCHAR) ||
        buffer[used/sizeof(WCHAR)-1]!=0 || wcslen(buffer)+1!=used/sizeof(WCHAR)) return STATUS_DATA_ERROR;
    return STATUS_SUCCESS;
}
static VOID Edge(PVOID ctx,BOOLEAN pressed)
{
    PEK *p=ctx;
    WdfSpinLockAcquire(p->Lock);
    if (p->Online && p->Pressed!=pressed) {
        p->Pressed=pressed;
        if (p->Count==RTL_NUMBER_OF(p->Events)) {
            // Drop the oldest full press/release pair, preserving alternation.
            p->Head=(p->Head+2)%RTL_NUMBER_OF(p->Events);
            p->Count-=2;
        }
        p->Events[(p->Head+p->Count)%RTL_NUMBER_OF(p->Events)]=pressed;
        ++p->Count;
        WdfWorkItemEnqueue(p->Drain);
    }
    WdfSpinLockRelease(p->Lock);
}
EVT_WDF_WORKITEM Drain;
static VOID DrainReads(WDFWORKITEM work)
{
    PEK *p=Pek((WDFDEVICE)WdfWorkItemGetParentObject(work));
    WDFREQUEST request;
    UCHAR *out;
    NTSTATUS s;
    for (;;) {
        WdfSpinLockAcquire(p->Lock);
        if (!p->Count) { WdfSpinLockRelease(p->Lock); return; }
        WdfSpinLockRelease(p->Lock);
        s=WdfIoQueueRetrieveNextRequest(p->Reads,&request);
        if (!NT_SUCCESS(s)) return;
        s=WdfRequestRetrieveOutputBuffer(request,2,(PVOID *)&out,NULL);
        if (NT_SUCCESS(s)) {
            WdfSpinLockAcquire(p->Lock);
            out[0]=1;
            out[1]=p->Events[p->Head];
            p->CommittedPressed=(out[1]!=0);
            p->Head=(p->Head+1)%RTL_NUMBER_OF(p->Events);
            --p->Count;
            WdfSpinLockRelease(p->Lock);
        }
        WdfRequestCompleteWithInformation(request,s,NT_SUCCESS(s)?2:0);
    }
}
VOID Drain(WDFWORKITEM work)
{
    PEK *p=Pek((WDFDEVICE)WdfWorkItemGetParentObject(work));
    WdfWaitLockAcquire(p->DrainLock,NULL);
    DrainReads(work);
    WdfWaitLockRelease(p->DrainLock);
}
static NTSTATUS Copy(WDFREQUEST request,const VOID *src,SIZE_T size)
{
    PVOID dest;
    NTSTATUS s=WdfRequestRetrieveOutputBuffer(request,size,&dest,NULL);
    if (NT_SUCCESS(s)) { RtlCopyMemory(dest,src,size); WdfRequestSetInformation(request,size); }
    return s;
}
EVT_WDF_IO_QUEUE_IO_INTERNAL_DEVICE_CONTROL Control;
VOID Control(WDFQUEUE queue,WDFREQUEST request,size_t out,size_t in,ULONG code)
{
    PEK *p=Pek(WdfIoQueueGetDevice(queue));
    HID_DEVICE_ATTRIBUTES a={0};
    NTSTATUS s=STATUS_NOT_SUPPORTED;
    UNREFERENCED_PARAMETER(out); UNREFERENCED_PARAMETER(in);
    switch (code) {
    case IOCTL_HID_GET_DEVICE_DESCRIPTOR: s=Copy(request,&Descriptor,sizeof(Descriptor));break;
    case IOCTL_HID_GET_REPORT_DESCRIPTOR:s=Copy(request,ReportDescriptor,sizeof(ReportDescriptor));break;
    case IOCTL_HID_GET_DEVICE_ATTRIBUTES:
        a.Size=sizeof(a);a.VersionNumber=1;
        s=Copy(request,&a,sizeof(a));break;
    case IOCTL_HID_READ_REPORT:
        s=WdfRequestForwardToIoQueue(request,p->Reads);
        if (NT_SUCCESS(s)) { WdfWorkItemEnqueue(p->Drain);return; }
        break;
    case IOCTL_HID_ACTIVATE_DEVICE: case IOCTL_HID_DEACTIVATE_DEVICE:s=STATUS_SUCCESS;break;
    }
    WdfRequestComplete(request,s);
}
static VOID Close(PEK *p)
{
    WDF_MEMORY_DESCRIPTOR input;
    if (!p->Provider) return;
    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&input,&p->Token,sizeof(p->Token));
    (void)WdfIoTargetSendInternalIoctlSynchronously(p->Provider,NULL,IOCTL_SUNXI_PEK_UNSUBSCRIBE,&input,NULL,NULL,NULL);
    WdfIoTargetClose(p->Provider);
    WdfObjectDelete(p->Provider);
    p->Provider=NULL;
    RtlFreeUnicodeString(&p->Path);
    Edge(p,FALSE);
}
static NTSTATUS Attach(WDFDEVICE dev,PCWSTR path)
{
    PEK *p=Pek(dev);
    WDF_IO_TARGET_OPEN_PARAMS open;
    WDF_OBJECT_ATTRIBUTES attrs;
    WDFIOTARGET target;
    WDF_MEMORY_DESCRIPTOR in,out;
    UNICODE_STRING name;
    WCHAR id[512];
    SUNXI_PEK_SUBSCRIPTION sub={Edge,p};
    ULONG_PTR written=0;
    NTSTATUS s;
    WDF_OBJECT_ATTRIBUTES_INIT(&attrs);
    attrs.ParentObject=dev;
    s=WdfIoTargetCreate(dev,&attrs,&target);
    if (!NT_SUCCESS(s)) return s;
    RtlInitUnicodeString(&name,path);
    WDF_IO_TARGET_OPEN_PARAMS_INIT_OPEN_BY_NAME(&open,&name,GENERIC_READ|GENERIC_WRITE);
    open.ShareAccess=FILE_SHARE_READ|FILE_SHARE_WRITE;
    s=WdfIoTargetOpen(target,&open);
    if (NT_SUCCESS(s)) {
        PDEVICE_OBJECT base=IoGetDeviceAttachmentBaseRef(WdfIoTargetWdmGetTargetDeviceObject(target));
        s=Property(base,&DEVPKEY_Device_InstanceId,id,sizeof(id));
        ObDereferenceObject(base);
        if (NT_SUCCESS(s) && _wcsicmp(id,p->Parent)!=0) s=STATUS_NO_MATCH;
        if (NT_SUCCESS(s))
            s=RtlDuplicateUnicodeString(RTL_DUPLICATE_UNICODE_STRING_NULL_TERMINATE,&name,&p->Path);
        if (NT_SUCCESS(s)) {
            WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&in,&sub,sizeof(sub));
            WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&out,&p->Token,sizeof(p->Token));
            s=WdfIoTargetSendInternalIoctlSynchronously(target,NULL,IOCTL_SUNXI_PEK_SUBSCRIBE,&in,&out,NULL,&written);
            if (NT_SUCCESS(s) && written!=sizeof(p->Token)) s=STATUS_DATA_ERROR;
        }
        if (!NT_SUCCESS(s)) {
            RtlFreeUnicodeString(&p->Path);
            WdfIoTargetClose(target);
        }
    }
    if (NT_SUCCESS(s)) p->Provider=target;
    if (!NT_SUCCESS(s)) WdfObjectDelete(target);
    return s;
}
EVT_WDF_WORKITEM Connect;
static VOID Refresh(WDFWORKITEM work)
{
    WDFDEVICE dev=(WDFDEVICE)WdfWorkItemGetParentObject(work);
    PEK *p=Pek(dev);
    PWSTR names,cur;
    NTSTATUS s=IoGetDeviceInterfaces(&GUID_DEVINTERFACE_SUNXI_AXP_PEK_PROVIDER,NULL,0,&names);
    if (!NT_SUCCESS(s)) return;
    if (p->Provider) {
        BOOLEAN found=FALSE;
        for(cur=names;*cur;cur+=wcslen(cur)+1) {
            UNICODE_STRING n;
            RtlInitUnicodeString(&n,cur);
            if (RtlEqualUnicodeString(&p->Path,&n,TRUE)) {found=TRUE;break;}
        }
        if (!found) Close(p);
    }
    for(cur=names;!p->Provider && *cur;cur+=wcslen(cur)+1) (void)Attach(dev,cur);
    ExFreePool(names);
}
VOID Connect(WDFWORKITEM work)
{
    PEK *p=Pek((WDFDEVICE)WdfWorkItemGetParentObject(work));
    WdfWaitLockAcquire(p->ConnectLock,NULL);
    Refresh(work);
    WdfSpinLockAcquire(p->Lock);
    if (!p->Stopping && p->Online && !p->Provider) WdfTimerStart(p->Retry,WDF_REL_TIMEOUT_IN_MS(1000));
    WdfSpinLockRelease(p->Lock);
    WdfWaitLockRelease(p->ConnectLock);
}
EVT_WDF_TIMER Retry;
VOID Retry(WDFTIMER timer)
{
    PEK *p=Pek((WDFDEVICE)WdfTimerGetParentObject(timer));
    WdfWorkItemEnqueue(p->Connect);
}
static NTSTATUS Notify(PVOID event,PVOID ctx)
{
    UNREFERENCED_PARAMETER(event);
    WdfWorkItemEnqueue(((PEK *)ctx)->Connect);
    return STATUS_SUCCESS;
}
EVT_WDF_DEVICE_PREPARE_HARDWARE Prepare;
NTSTATUS Prepare(WDFDEVICE dev,WDFCMRESLIST raw,WDFCMRESLIST translated)
{
    PEK *p=Pek(dev);
    PDEVICE_OBJECT pdo=WdfDeviceWdmGetPhysicalDevice(dev);
    SUNXI_DSD dsd;
    const SUNXI_VARIANT variants[]={{"x-powers,axp2101-pek",NULL}};
    const SUNXI_VARIANT *match=NULL;
    NTSTATUS s;
    UNREFERENCED_PARAMETER(raw);UNREFERENCED_PARAMETER(translated);
    s=SunxiEvaluateDsd(pdo,&dsd);
    if (!NT_SUCCESS(s)) return s;
    s=SunxiCheckInterface(dsd);
    if (NT_SUCCESS(s)) s=SunxiMatchCompatible(dsd,variants,RTL_NUMBER_OF(variants),&match);
    if (NT_SUCCESS(s)) SunxiLogBinding(match->Compatible,1);
    ExFreePool(dsd);
    if (!NT_SUCCESS(s)) return s;
    return Property(pdo,&DEVPKEY_Device_Parent,p->Parent,sizeof(p->Parent));
}
EVT_WDF_DEVICE_D0_ENTRY Start;
NTSTATUS Start(WDFDEVICE dev,WDF_POWER_DEVICE_STATE previous)
{
    PEK *p=Pek(dev);
    NTSTATUS s;
    UNREFERENCED_PARAMETER(previous);
    WdfSpinLockAcquire(p->Lock);p->Stopping=FALSE;p->Online=TRUE;WdfSpinLockRelease(p->Lock);
    s=IoRegisterPlugPlayNotification(EventCategoryDeviceInterfaceChange,
        PNPNOTIFY_DEVICE_INTERFACE_INCLUDE_EXISTING_INTERFACES,
        (PVOID)&GUID_DEVINTERFACE_SUNXI_AXP_PEK_PROVIDER,
        WdfDriverWdmGetDriverObject(WdfDeviceGetDriver(dev)),Notify,p,&p->Notify);
    if (NT_SUCCESS(s)) WdfWorkItemEnqueue(p->Connect);
    return s;
}
EVT_WDF_DEVICE_D0_EXIT Stop;
NTSTATUS Stop(WDFDEVICE dev,WDF_POWER_DEVICE_STATE next)
{
    PEK *p=Pek(dev);
    UNREFERENCED_PARAMETER(next);
    if(p->Notify) {IoUnregisterPlugPlayNotificationEx(p->Notify);p->Notify=NULL;}
    WdfSpinLockAcquire(p->Lock);p->Stopping=TRUE;WdfSpinLockRelease(p->Lock);
    WdfTimerStop(p->Retry,TRUE);
    WdfWorkItemFlush(p->Connect);
    Close(p);
    WdfWaitLockAcquire(p->DrainLock,NULL);
    WdfSpinLockAcquire(p->Lock);
    p->Online=FALSE;
    p->Head=0;p->Count=0;
    BOOLEAN needNeutral=p->CommittedPressed;
    if (needNeutral) {p->Events[0]=FALSE;p->Count=1;}
    p->Pressed=FALSE;
    WdfSpinLockRelease(p->Lock);
    WdfWaitLockRelease(p->DrainLock);
    if (needNeutral) WdfWorkItemEnqueue(p->Drain);
    WdfWorkItemFlush(p->Drain);
    return STATUS_SUCCESS;
}
EVT_WDF_DRIVER_DEVICE_ADD AddDevice;
NTSTATUS AddDevice(WDFDRIVER driver,PWDFDEVICE_INIT init)
{
    WDFDEVICE dev;
    WDF_OBJECT_ATTRIBUTES a;
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_IO_QUEUE_CONFIG q;
    WDF_WORKITEM_CONFIG wc;
    WDF_TIMER_CONFIG tc;
    PEK *p;
    NTSTATUS s;
    UNREFERENCED_PARAMETER(driver);
    WdfFdoInitSetFilter(init);
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware=Prepare;
    pnp.EvtDeviceD0Entry=Start;
    pnp.EvtDeviceD0Exit=Stop;
    WdfDeviceInitSetPnpPowerEventCallbacks(init,&pnp);
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&a,PEK);
    s=WdfDeviceCreate(&init,&a,&dev);
    if(!NT_SUCCESS(s))return s;
    p=Pek(dev);
    WDF_OBJECT_ATTRIBUTES_INIT(&a);a.ParentObject=dev;
    s=WdfSpinLockCreate(&a,&p->Lock);
    if(!NT_SUCCESS(s))return s;
    s=WdfWaitLockCreate(&a,&p->ConnectLock);
    if(!NT_SUCCESS(s))return s;
    s=WdfWaitLockCreate(&a,&p->DrainLock);
    if(!NT_SUCCESS(s))return s;
    WDF_TIMER_CONFIG_INIT(&tc,Retry);tc.AutomaticSerialization=FALSE;
    s=WdfTimerCreate(&tc,&a,&p->Retry);
    if(!NT_SUCCESS(s))return s;
    WDF_WORKITEM_CONFIG_INIT(&wc,Connect);wc.AutomaticSerialization=FALSE;
    s=WdfWorkItemCreate(&wc,&a,&p->Connect);
    if(!NT_SUCCESS(s))return s;
    WDF_WORKITEM_CONFIG_INIT(&wc,Drain);wc.AutomaticSerialization=FALSE;
    s=WdfWorkItemCreate(&wc,&a,&p->Drain);
    if(!NT_SUCCESS(s))return s;
    WDF_IO_QUEUE_CONFIG_INIT(&q,WdfIoQueueDispatchManual);q.PowerManaged=WdfFalse;
    s=WdfIoQueueCreate(dev,&q,WDF_NO_OBJECT_ATTRIBUTES,&p->Reads);
    if(!NT_SUCCESS(s))return s;
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&q,WdfIoQueueDispatchParallel);
    q.EvtIoInternalDeviceControl=Control;
    return WdfIoQueueCreate(dev,&q,WDF_NO_OBJECT_ATTRIBUTES,WDF_NO_HANDLE);
}
EVT_WDF_DRIVER_UNLOAD Unload;
VOID Unload(WDFDRIVER driver){UNREFERENCED_PARAMETER(driver);SunxiLogUnregister();}
DRIVER_INITIALIZE DriverEntry;
NTSTATUS DriverEntry(PDRIVER_OBJECT object,PUNICODE_STRING path)
{
    WDF_DRIVER_CONFIG c;
    NTSTATUS s=SunxiLogRegister();
    if(!NT_SUCCESS(s))return s;
    WDF_DRIVER_CONFIG_INIT(&c,AddDevice);c.EvtDriverUnload=Unload;
    s=WdfDriverCreate(object,path,WDF_NO_OBJECT_ATTRIBUTES,&c,WDF_NO_HANDLE);
    if(!NT_SUCCESS(s))SunxiLogUnregister();
    return s;
}

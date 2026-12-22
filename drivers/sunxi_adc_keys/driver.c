/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <ntddk.h>
#include <wdf.h>
#include <hidport.h>
#include "../../lib/sunxi_common/sunxi_common.h"
// Separate top-level Consumer Control and Keyboard collections.
static const UCHAR ReportDescriptor[]={
  5,12,9,1,0xa1,1,0x85,1,0x15,0,0x25,1,0x75,1,0x95,4,
  9,0xe9,9,0xea,9,0x40,0x0a,0x23,2,0x81,2,0x95,4,0x81,3,0xc0,
  5,1,9,6,0xa1,1,0x85,2,5,7,9,0x28,0x15,0,0x25,1,0x75,1,0x95,1,
  0x81,2,0x95,7,0x81,3,0xc0};
static const HID_DESCRIPTOR Descriptor={sizeof(HID_DESCRIPTOR),HID_HID_DESCRIPTOR_TYPE,0x0111,0,1,{{HID_REPORT_DESCRIPTOR_TYPE,sizeof(ReportDescriptor)}}};
typedef struct { ULONG Low,High,Center; UCHAR Id,Bits; } KEY;
typedef struct {
    KEY Keys[5]; ULONG N,Hyst,Idle,Debounce,Stable,Candidate,Held;
    ULONGLONG Last;
    PULONG Reg; ULONG Length;
    WDFQUEUE Reads; WDFWORKITEM Drain; WDFWAITLOCK DrainLock; WDFSPINLOCK Lock;
    BOOLEAN Online; UCHAR Events[64][2]; ULONG Head,Count;
    UCHAR Reported[3]; // Last successfully submitted report bytes, indexed by HID report ID.
} ADC;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(ADC,Adc)
static NTSTATUS Number(SUNXI_ARG a,ULONG *v){
    ULONGLONG n=0;NTSTATUS s=SunxiInteger(a,&n);
    if(!NT_SUCCESS(s)||n>MAXULONG)return STATUS_ACPI_INVALID_DATA;
    *v=(ULONG)n;return STATUS_SUCCESS;
}
static NTSTATUS Scalar(SUNXI_DSD d,PCSTR name,ULONG *v){
    SUNXI_ARG arg=NULL; NTSTATUS s=SunxiProperty(d,name,&arg);
    return NT_SUCCESS(s)?Number(arg,v):s;
}
static NTSTATUS Config(ADC *p,SUNXI_DSD d){
    static const SUNXI_VARIANT variants[]={{"allwinner,keyboard_1350mv",NULL}};
    static const PCSTR names[]={"sunxi,key-microvolt","sunxi,key-min-microvolt","sunxi,key-max-microvolt","sunxi,key-usage-pages","sunxi,key-usages"};
    static const ULONG usages[]={233,234,64,40,547};
    SUNXI_ARG arrays[5]={0};const SUNXI_VARIANT *match;ULONG val=0,seen=0;
    NTSTATUS s=SunxiCheckInterface(d);
    if(!NT_SUCCESS(s))return s;
    s=SunxiMatchCompatible(d,variants,1,&match);
    if(!NT_SUCCESS(s))return s;
    if(!NT_SUCCESS(Scalar(d,"sunxi,adc-channel",&val))||val ||
       !NT_SUCCESS(Scalar(d,"sunxi,reference-microvolt",&val))||val!=1350000 ||
       !NT_SUCCESS(Scalar(d,"sunxi,idle-min-microvolt",&p->Idle))||p->Idle>1328906 ||
       !NT_SUCCESS(Scalar(d,"sunxi,hysteresis-microvolt",&p->Hyst))||p->Hyst>=p->Idle ||
       !NT_SUCCESS(Scalar(d,"sunxi,debounce-samples",&p->Debounce))||p->Debounce<2||p->Debounce>32)
        return STATUS_ACPI_INVALID_DATA;
    for(ULONG j=0;j<5;j++)if(!NT_SUCCESS(SunxiProperty(d,names[j],&arrays[j])))return STATUS_ACPI_INVALID_DATA;
    p->N=0;
    for(ULONG i=0;i<=5;i++){
        ULONG values[5]={0},missing=0,k;SUNXI_ARG a;
        for(ULONG j=0;j<5;j++){
            s=SunxiElement(arrays[j],i,&a);
            if(s==STATUS_NO_MORE_ENTRIES){missing++;continue;}
            if(!NT_SUCCESS(s)||!NT_SUCCESS(Number(a,&values[j])))return STATUS_ACPI_INVALID_DATA;
        }
        if(missing==5 && i)break;
        if(missing||i==5)return STATUS_ACPI_INVALID_DATA;
        KEY *key=&p->Keys[i];
        key->Center=values[0];key->Low=values[1];key->High=values[2];
        if(key->Low>key->Center||key->Center>key->High||key->High>=p->Idle-p->Hyst ||
           (i && key->Low<=p->Keys[i-1].High+2*p->Hyst))return STATUS_ACPI_INVALID_DATA;
        for(k=0;k<5;k++)if(values[3]==(k==3?7u:12u)&&values[4]==usages[k])break;
        if(k==5||(seen&(1u<<k)))return STATUS_ACPI_INVALID_DATA;
        seen|=1u<<k;key->Id=(k==3)?2:1;key->Bits=(UCHAR)(k==4?8:1u<<(k%3));p->N++;
    }
    return STATUS_SUCCESS;
}
static VOID QueueState(ADC *p,UCHAR id,UCHAR bits){
    if(p->Count>=62){
        p->Head=0;p->Count=2;
        p->Events[0][0]=1;p->Events[0][1]=0;p->Events[1][0]=2;p->Events[1][1]=0;
    }
    ULONG at=(p->Head+p->Count)%64;
    p->Events[at][0]=id;p->Events[at][1]=bits;p->Count++;WdfWorkItemEnqueue(p->Drain);
}
static VOID Change(ADC *p,ULONG held){
    if(p->Held==held)return;
    if(p->Held)QueueState(p,p->Keys[p->Held-1].Id,0);
    p->Held=held;
    if(held)QueueState(p,p->Keys[held-1].Id,p->Keys[held-1].Bits);
}
static VOID Sample(ADC *p,ULONG raw,ULONGLONG now){
    ULONG uv,index=0;
    if(raw>63){p->Stable=0;return;}
    uv=raw*1350000/64;
    if(now-p->Last>80000)p->Stable=0; // More than two nominal 250-Hz periods.
    p->Last=now;
    if(p->Held){
        KEY *k=&p->Keys[p->Held-1];
        if(uv+p->Hyst>=k->Low && uv<=k->High+p->Hyst){p->Stable=0;return;}
    }
    for(ULONG i=0;i<p->N;i++)if(uv>=p->Keys[i].Low && uv<=p->Keys[i].High){index=i+1;break;}
    if(!index && uv<p->Idle){p->Stable=0;return;}
    if(index!=p->Candidate){p->Candidate=index;p->Stable=0;}
    if(p->Stable<p->Debounce)p->Stable++;
    if(p->Stable==p->Debounce)Change(p,index);
}
EVT_WDF_WORKITEM Drain;
static VOID DrainReads(WDFWORKITEM work)
{
    ADC *p=Adc((WDFDEVICE)WdfWorkItemGetParentObject(work));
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
            out[0]=p->Events[p->Head][0];
            out[1]=p->Events[p->Head][1];
            if (p->Events[p->Head][0] < RTL_NUMBER_OF(p->Reported))
                p->Reported[p->Events[p->Head][0]]=p->Events[p->Head][1];
            p->Head=(p->Head+1)%RTL_NUMBER_OF(p->Events);
            --p->Count;
            WdfSpinLockRelease(p->Lock);
        }
        WdfRequestCompleteWithInformation(request,s,NT_SUCCESS(s)?2:0);
    }
}
VOID Drain(WDFWORKITEM work)
{
    ADC *p=Adc((WDFDEVICE)WdfWorkItemGetParentObject(work));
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
    ADC *p=Adc(WdfIoQueueGetDevice(queue));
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
EVT_WDF_INTERRUPT_ISR Interrupt;
BOOLEAN Interrupt(WDFINTERRUPT irq,ULONG message){
    ADC *p=Adc(WdfInterruptGetDevice(irq));
    ULONG bits;
    UNREFERENCED_PARAMETER(message);
    WdfSpinLockAcquire(p->Lock);
    if(!p->Online){WdfSpinLockRelease(p->Lock);return FALSE;}
    bits=READ_REGISTER_ULONG(p->Reg+2)&0x11;
    if(bits){
        ULONG data=(bits&1)?READ_REGISTER_ULONG(p->Reg+3):0;
        WRITE_REGISTER_ULONG(p->Reg+2,bits);
        if(bits&16){Change(p,0);p->Stable=0;}
        else Sample(p,data,KeQueryInterruptTime());
    }
    WdfSpinLockRelease(p->Lock);return bits!=0;
}
EVT_WDF_DEVICE_PREPARE_HARDWARE Prepare;
NTSTATUS Prepare(WDFDEVICE dev,WDFCMRESLIST raw,WDFCMRESLIST translated){
    ADC *p=Adc(dev);SUNXI_DSD d; PCM_PARTIAL_RESOURCE_DESCRIPTOR m=NULL;
    NTSTATUS s;ULONG irqs=0;UNREFERENCED_PARAMETER(raw);
    s=SunxiEvaluateDsd(WdfDeviceWdmGetPhysicalDevice(dev),&d);
    if(!NT_SUCCESS(s))return s;
    s=Config(p,d);ExFreePool(d);if(!NT_SUCCESS(s))return s;
    for(ULONG i=0;i<WdfCmResourceListGetCount(translated);i++){
        PCM_PARTIAL_RESOURCE_DESCRIPTOR r=WdfCmResourceListGetDescriptor(translated,i);
        if(!r)return STATUS_DEVICE_CONFIGURATION_ERROR;
        if(r->Type==CmResourceTypeMemory){if(m||irqs)return STATUS_DEVICE_CONFIGURATION_ERROR;m=r;}
        if(r->Type==CmResourceTypeInterrupt){if(r->ShareDisposition!=CmResourceShareDeviceExclusive || (r->Flags&CM_RESOURCE_INTERRUPT_LATCHED))return STATUS_DEVICE_CONFIGURATION_ERROR;irqs++;}
    }
    if(!m||m->u.Memory.Length<0x14||irqs!=1)return STATUS_DEVICE_CONFIGURATION_ERROR;
    p->Length=m->u.Memory.Length;p->Reg=MmMapIoSpaceEx(m->u.Memory.Start,p->Length,PAGE_READWRITE|PAGE_NOCACHE);
    return p->Reg?STATUS_SUCCESS:STATUS_INSUFFICIENT_RESOURCES;
}
EVT_WDF_DEVICE_RELEASE_HARDWARE Release;
NTSTATUS Release(WDFDEVICE dev,WDFCMRESLIST t){
    ADC *p=Adc(dev);UNREFERENCED_PARAMETER(t);
    if(p->Reg){MmUnmapIoSpace(p->Reg,p->Length);p->Reg=NULL;}return STATUS_SUCCESS;
}
EVT_WDF_DEVICE_D0_ENTRY Start;
NTSTATUS Start(WDFDEVICE dev,WDF_POWER_DEVICE_STATE prev){
    ADC *p=Adc(dev);UNREFERENCED_PARAMETER(prev);
    WdfSpinLockAcquire(p->Lock);
    WRITE_REGISTER_ULONG(p->Reg+1,0);
    WRITE_REGISTER_ULONG(p->Reg+2,0x11);
    WRITE_REGISTER_ULONG(p->Reg,(2u<<22)|0x41);
    p->Stable=0;p->Online=TRUE;WRITE_REGISTER_ULONG(p->Reg+1,0x11);
    WdfSpinLockRelease(p->Lock);return STATUS_SUCCESS;
}
EVT_WDF_DEVICE_D0_EXIT Stop;
NTSTATUS Stop(WDFDEVICE dev,WDF_POWER_DEVICE_STATE next){
    ADC *p=Adc(dev);UNREFERENCED_PARAMETER(next);
    WdfWaitLockAcquire(p->DrainLock,NULL);
    WdfSpinLockAcquire(p->Lock);p->Online=FALSE;
    WRITE_REGISTER_ULONG(p->Reg+1,0);WRITE_REGISTER_ULONG(p->Reg,0);
    WRITE_REGISTER_ULONG(p->Reg+2,0x11);
    Change(p,0);p->Stable=0;
    p->Head=0;p->Count=0;
    for(ULONG id=1;id<RTL_NUMBER_OF(p->Reported);id++){
        if(p->Reported[id]){
            p->Events[p->Count][0]=(UCHAR)id;
            p->Events[p->Count][1]=0;
            ++p->Count;
        }
    }
    WdfSpinLockRelease(p->Lock);
    WdfWaitLockRelease(p->DrainLock);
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
    WDF_INTERRUPT_CONFIG ic; WDFINTERRUPT irq;
    ADC *p;
    NTSTATUS s;
    UNREFERENCED_PARAMETER(driver);
    WdfFdoInitSetFilter(init);
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware=Prepare;
    pnp.EvtDeviceReleaseHardware=Release;
    pnp.EvtDeviceD0Entry=Start;
    pnp.EvtDeviceD0Exit=Stop;
    WdfDeviceInitSetPnpPowerEventCallbacks(init,&pnp);
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&a,ADC);
    s=WdfDeviceCreate(&init,&a,&dev);
    if(!NT_SUCCESS(s))return s;
    p=Adc(dev);
    WDF_OBJECT_ATTRIBUTES_INIT(&a);a.ParentObject=dev;
    s=WdfSpinLockCreate(&a,&p->Lock);
    if(!NT_SUCCESS(s))return s;
    s=WdfWaitLockCreate(&a,&p->DrainLock);
    if(!NT_SUCCESS(s))return s;
    WDF_INTERRUPT_CONFIG_INIT(&ic,Interrupt,NULL);ic.PassiveHandling=TRUE;
    s=WdfInterruptCreate(dev,&ic,WDF_NO_OBJECT_ATTRIBUTES,&irq);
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

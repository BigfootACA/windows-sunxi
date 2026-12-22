/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <ntddk.h>
#include <wdf.h>
#define RESHUB_USE_HELPER_ROUTINES
#include <reshub.h>
#include <gpio.h>
#include <initguid.h>
#include "power.h"
#include "sunxi_wlan_ioctl.h"
#define SUNXI_WLAN_KERNEL
#include "policy.h"
#include "../../lib/sunxi_common/sunxi_common.h"
#include <string.h>

C_ASSERT((unsigned)SunxiWlanWifi == WlanWifi && (unsigned)SunxiWlanBluetooth == WlanBluetooth);

typedef struct {
    WDFIOTARGET Lines[WlanLineCount];
    KMUTEX Gate;
    WLAN_POLICY Policy;
    BOOLEAN InD0;
    BOOLEAN Powered;
    volatile LONG Cycling;
    volatile LONG Stopping;
} WLAN;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(WLAN,Wlan)

static NTSTATUS CheckFirmware(WDFDEVICE device)
{
    static const SUNXI_VARIANT variants[]={{"radxa,usb-wlan-power-sequencer-v1",NULL}};
    const SUNXI_VARIANT *match=NULL;
    SUNXI_DSD dsd;
    SUNXI_ARG arg=NULL;
    PCSTR bus=NULL;
    NTSTATUS s=SunxiEvaluateDsd(WdfDeviceWdmGetPhysicalDevice(device),&dsd);
    if(!NT_SUCCESS(s))return s;
    s=SunxiCheckInterface(dsd);
    if(NT_SUCCESS(s))s=SunxiMatchCompatible(dsd,variants,RTL_NUMBER_OF(variants),&match);
    if(NT_SUCCESS(s))s=SunxiProperty(dsd,"sunxi,wlan-bus",&arg);
    if(NT_SUCCESS(s))s=SunxiString(arg,&bus);
    if(NT_SUCCESS(s) && strcmp(bus,"usb"))s=STATUS_NOT_SUPPORTED;
    if(NT_SUCCESS(s))SunxiLogBinding(match->Compatible,1);
    ExFreePool(dsd);
    return s;
}
static NTSTATUS OpenLine(WDFDEVICE dev,PCM_PARTIAL_RESOURCE_DESCRIPTOR desc,WDFIOTARGET *line)
{
    DECLARE_UNICODE_STRING_SIZE(path,RESOURCE_HUB_PATH_SIZE);
    WDF_IO_TARGET_OPEN_PARAMS open;
    WDFIOTARGET target;
    NTSTATUS s=RESOURCE_HUB_CREATE_PATH_FROM_ID(&path,desc->u.Connection.IdLowPart,desc->u.Connection.IdHighPart);
    if(!NT_SUCCESS(s))return s;
    s=WdfIoTargetCreate(dev,WDF_NO_OBJECT_ATTRIBUTES,&target);
    if(!NT_SUCCESS(s))return s;
    WDF_IO_TARGET_OPEN_PARAMS_INIT_OPEN_BY_NAME(&open,&path,GENERIC_WRITE);
    s=WdfIoTargetOpen(target,&open);
    if(NT_SUCCESS(s))*line=target;
    else WdfObjectDelete(target);
    return s;
}
static VOID ReleaseLines(WLAN *w)
{
    ULONG i;
    for(i=0;i<WlanLineCount;++i) {
        if(w->Lines[i]) {
            WdfIoTargetClose(w->Lines[i]);
            WdfObjectDelete(w->Lines[i]);
            w->Lines[i]=NULL;
        }
    }
}
EVT_WDF_DEVICE_PREPARE_HARDWARE Prepare;
NTSTATUS Prepare(WDFDEVICE dev,WDFCMRESLIST raw,WDFCMRESLIST translated)
{
    WLAN *w=Wlan(dev);
    PCM_PARTIAL_RESOURCE_DESCRIPTOR lines[WlanLineCount];
    ULONG i;
    NTSTATUS s=CheckFirmware(dev);
    UNREFERENCED_PARAMETER(raw);
    if(!NT_SUCCESS(s))return s;
    if(SunxiResource(translated,CmResourceTypeConnection,CM_RESOURCE_CONNECTION_CLASS_GPIO,WlanLineCount))
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    for(i=0;i<WlanLineCount;++i) {
        lines[i]=SunxiResource(translated,CmResourceTypeConnection,CM_RESOURCE_CONNECTION_CLASS_GPIO,i);
        if(!lines[i] || lines[i]->u.Connection.Type!=CM_RESOURCE_CONNECTION_TYPE_GPIO_IO)
            return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    if(lines[0]->u.Connection.IdLowPart==lines[1]->u.Connection.IdLowPart &&
       lines[0]->u.Connection.IdHighPart==lines[1]->u.Connection.IdHighPart)return STATUS_DEVICE_CONFIGURATION_ERROR;
    for(i=0;i<WlanLineCount;++i) {
        s=OpenLine(dev,lines[i],&w->Lines[i]);
        if(!NT_SUCCESS(s)){ReleaseLines(w);return s;}
    }
    return STATUS_SUCCESS;
}
// Hold Gate across the complete sequence. The relative kernel-mode timeout is
// a hardware settling interval; execution never polls or spins.
static NTSTATUS Settle(WDFIOTARGET target,UCHAR asserted)
{
    WDF_MEMORY_DESCRIPTOR input,output;
    WDF_REQUEST_SEND_OPTIONS options;
    UCHAR result=0;
    ULONG_PTR actual=0;
    LARGE_INTEGER dwell;
    NTSTATUS s;
    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&input,&asserted,sizeof(asserted));
    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&output,&result,sizeof(result));
    WDF_REQUEST_SEND_OPTIONS_INIT(&options,WDF_REQUEST_SEND_OPTION_TIMEOUT);
    WDF_REQUEST_SEND_OPTIONS_SET_TIMEOUT(&options,WDF_REL_TIMEOUT_IN_MS(1000));
    s=WdfIoTargetSendIoctlSynchronously(target,NULL,IOCTL_GPIO_WRITE_PINS,&input,&output,&options,&actual);
    if(s==STATUS_TIMEOUT)return STATUS_IO_TIMEOUT;
    if(!NT_SUCCESS(s))return s;
    if(actual!=1)return STATUS_DEVICE_DATA_ERROR;
    dwell.QuadPart=-10000; // 1 ms in 100 ns units.
    return KeDelayExecutionThread(KernelMode,FALSE,&dwell);
}
static WLAN_IO_STATUS WriteLine(void *context, unsigned line, WLAN_BOOL asserted)
{
    WLAN *w = context;
    return Settle(w->Lines[line], asserted ? 1 : 0);
}

static WLAN_BOOL Cancelled(void *context)
{
    WLAN *w = context;
    return InterlockedCompareExchange(&w->Stopping, 0, 0) != 0;
}

static NTSTATUS PolicyStatus(WLAN_RESULT result)
{
    switch (result) {
    case WlanOk: return STATUS_SUCCESS;
    case WlanInvalid: return STATUS_INVALID_PARAMETER;
    case WlanBusy: return STATUS_DEVICE_BUSY;
    case WlanBlocked: return STATUS_ACCESS_DENIED;
    case WlanExhausted: return STATUS_INTEGER_OVERFLOW;
    default: return STATUS_INTERNAL_ERROR;
    }
}

typedef enum {
    EnrollFunction, WithdrawFunction, AcquireVote, ReleaseVote, SetQuiesced, SetRfkill
} WLAN_CONTROL;

static NTSTATUS Control(PVOID context, WLAN_CONTROL operation, ULONGLONG registration,
    ULONGLONG argument, ULONGLONG *output)
{
    WLAN *w;
    WLAN_RESULT result;
    WLAN_ID id = 0;
    if (KeGetCurrentIrql() != PASSIVE_LEVEL) return STATUS_INVALID_DEVICE_STATE;
    if (output) *output = 0;
    w = Wlan((WDFDEVICE)context);
    (void)KeWaitForSingleObject(&w->Gate, Executive, KernelMode, FALSE, NULL);
    if (Cancelled(w) || !w->InD0 || !w->Powered) {
        KeReleaseMutex(&w->Gate, FALSE);
        return STATUS_DEVICE_NOT_READY;
    }
    switch (operation) {
    case EnrollFunction:
        result = WlanEnroll(&w->Policy, (unsigned)argument, &id);
        break;
    case WithdrawFunction:
        result = WlanWithdraw(&w->Policy, registration);
        break;
    case AcquireVote:
        result = WlanAcquire(&w->Policy, registration, &id);
        break;
    case ReleaseVote:
        result = WlanRelease(&w->Policy, registration, argument);
        break;
    case SetQuiesced:
        result = WlanSetQuiesced(&w->Policy, registration, argument != 0);
        break;
    case SetRfkill:
        result = WlanSetRfkill(&w->Policy, registration, argument != 0);
        break;
    default:
        result = WlanInvalid;
        break;
    }
    KeReleaseMutex(&w->Gate, FALSE);
    if (output) *output = id;
    return PolicyStatus(result);
}

static NTSTATUS Enroll(PVOID context, SUNXI_WLAN_FUNCTION function, ULONGLONG *registration)
{
    if (!registration) return STATUS_INVALID_PARAMETER;
    return Control(context, EnrollFunction, 0, (ULONG)function, registration);
}

static NTSTATUS Withdraw(PVOID context, ULONGLONG registration)
{
    return Control(context, WithdrawFunction, registration, 0, NULL);
}

static NTSTATUS Acquire(PVOID context, ULONGLONG registration, ULONGLONG *vote)
{
    if (!vote) return STATUS_INVALID_PARAMETER;
    return Control(context, AcquireVote, registration, 0, vote);
}

static NTSTATUS ReleaseActivity(PVOID context, ULONGLONG registration, ULONGLONG vote)
{
    return Control(context, ReleaseVote, registration, vote, NULL);
}

static NTSTATUS Quiesce(PVOID context, ULONGLONG registration, BOOLEAN quiesced)
{
    return Control(context, SetQuiesced, registration, quiesced, NULL);
}

static NTSTATUS Rfkill(PVOID context, ULONGLONG registration, BOOLEAN blocked)
{
    return Control(context, SetRfkill, registration, blocked, NULL);
}

static NTSTATUS CycleCommon(PVOID context, WLAN_BOOL legacy, ULONGLONG registration)
{
    WLAN *w;
    NTSTATUS status;
    WLAN_IO_STATUS recovery;
    if (KeGetCurrentIrql() != PASSIVE_LEVEL) return STATUS_INVALID_DEVICE_STATE;
    w = Wlan((WDFDEVICE)context);
    if (InterlockedCompareExchange(&w->Cycling, 1, 0)) return STATUS_DEVICE_BUSY;
    (void)KeWaitForSingleObject(&w->Gate, Executive, KernelMode, FALSE, NULL);
    if (Cancelled(w) || !w->InD0 || !w->Powered) {
        status = STATUS_DEVICE_NOT_READY;
    } else {
        status = PolicyStatus(WlanMayCycle(&w->Policy, legacy, registration));
        if (NT_SUCCESS(status)) {
            // The old USB transport can disappear after the first GPIO write.
            WlanInvalidate(&w->Policy);
            status = WlanCyclePower(w, WriteLine, Cancelled, STATUS_CANCELLED, &recovery);
            w->Powered = recovery >= 0;
            TraceLoggingWrite(SunxiTrace, "WlanPowerCycle",
                TraceLoggingNTStatus(status, "Status"),
                TraceLoggingNTStatus(recovery, "RestoreStatus"));
        }
    }
    KeReleaseMutex(&w->Gate, FALSE);
    InterlockedExchange(&w->Cycling, 0);
    return status;
}

static NTSTATUS Cycle(PVOID context)
{
    return CycleCommon(context, TRUE, 0);
}

static NTSTATUS CycleV2(PVOID context, ULONGLONG registration)
{
    return CycleCommon(context, FALSE, registration);
}

// User-mode recovery (sunxi_wlan_ioctl.h): the legacy cycle, for function
// drivers we do not own that never enroll (the A7Z's third-party aicwlan
// loses the AP and only a module power cycle brings the radio back).
EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL IoControl;
VOID IoControl(WDFQUEUE queue, WDFREQUEST request, size_t outLength, size_t inLength, ULONG code)
{
    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    UNREFERENCED_PARAMETER(outLength);
    UNREFERENCED_PARAMETER(inLength);
    if (code == IOCTL_SUNXI_WLAN_POWER_CYCLE) {
        status = CycleCommon(WdfIoQueueGetDevice(queue), TRUE, 0);
        TraceLoggingWrite(SunxiTrace, "WlanPowerCycleRequest",
            TraceLoggingNTStatus(status, "Status"));
    }
    WdfRequestComplete(request, status);
}
EVT_WDF_DEVICE_D0_ENTRY Enter;
NTSTATUS Enter(WDFDEVICE dev,WDF_POWER_DEVICE_STATE prev)
{
    WLAN *w=Wlan(dev);
    NTSTATUS s;
    UNREFERENCED_PARAMETER(prev);
    (void)KeWaitForSingleObject(&w->Gate,Executive,KernelMode,FALSE,NULL);
    InterlockedExchange(&w->Stopping, 0);
    s=WlanAssertPower(w, WriteLine);
    w->Powered=NT_SUCCESS(s);
    if (NT_SUCCESS(s) && Cancelled(w)) s=STATUS_CANCELLED;
    w->InD0=NT_SUCCESS(s);
    KeReleaseMutex(&w->Gate,FALSE);
    return s;
}
EVT_WDF_DEVICE_D0_EXIT Leave;
NTSTATUS Leave(WDFDEVICE dev,WDF_POWER_DEVICE_STATE next)
{
    WLAN *w=Wlan(dev);
    UNREFERENCED_PARAMETER(next);
    InterlockedExchange(&w->Stopping, 1);
    (void)KeWaitForSingleObject(&w->Gate,Executive,KernelMode,FALSE,NULL);
    w->InD0=FALSE;
    WlanInvalidate(&w->Policy);
    KeReleaseMutex(&w->Gate,FALSE);
    return STATUS_SUCCESS;
}
EVT_WDF_DEVICE_SURPRISE_REMOVAL Surprise;
VOID Surprise(WDFDEVICE dev)
{
    InterlockedExchange(&Wlan(dev)->Stopping, 1);
}

EVT_WDF_DEVICE_RELEASE_HARDWARE Release;
NTSTATUS Release(WDFDEVICE dev,WDFCMRESLIST resources)
{
    WLAN *w=Wlan(dev);
    UNREFERENCED_PARAMETER(resources);
    InterlockedExchange(&w->Stopping, 1);
    (void)KeWaitForSingleObject(&w->Gate,Executive,KernelMode,FALSE,NULL);
    w->InD0=FALSE;
    w->Powered=FALSE;
    WlanInvalidate(&w->Policy);
    ReleaseLines(w);
    KeReleaseMutex(&w->Gate,FALSE);
    return STATUS_SUCCESS;
}
static VOID Reference(PVOID dev){WdfObjectReference(dev);}
static VOID Dereference(PVOID dev){WdfObjectDereference(dev);}
EVT_WDF_DRIVER_DEVICE_ADD Add;
NTSTATUS Add(WDFDRIVER driver,PWDFDEVICE_INIT init)
{
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_OBJECT_ATTRIBUTES a;
    WDF_QUERY_INTERFACE_CONFIG q;
    WDF_IO_QUEUE_CONFIG queue;
    SUNXI_WLAN_POWER_INTERFACE iface={0};
    SUNXI_WLAN_POWER_INTERFACE_V2 ifaceV2={0};
    WDFDEVICE dev;
    NTSTATUS s;
    UNREFERENCED_PARAMETER(driver);
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware=Prepare;
    pnp.EvtDeviceReleaseHardware=Release;
    pnp.EvtDeviceD0Entry=Enter;
    pnp.EvtDeviceD0Exit=Leave;
    pnp.EvtDeviceSurpriseRemoval=Surprise;
    WdfDeviceInitSetPnpPowerEventCallbacks(init,&pnp);
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&a,WLAN);
    a.ExecutionLevel=WdfExecutionLevelPassive;
    s=WdfDeviceCreate(&init,&a,&dev);
    if(!NT_SUCCESS(s))return s;
    KeInitializeMutex(&Wlan(dev)->Gate,0);
    iface.Header.Size=sizeof(iface);
    iface.Header.Version=1;
    iface.Header.Context=dev;
    iface.Header.InterfaceReference=Reference;
    iface.Header.InterfaceDereference=Dereference;
    iface.PowerCycle=Cycle;
    WDF_QUERY_INTERFACE_CONFIG_INIT(&q,(PINTERFACE)&iface,&GUID_SUNXI_WLAN_POWER_INTERFACE,NULL);
    s=WdfDeviceAddQueryInterface(dev,&q);
    if(!NT_SUCCESS(s))return s;
    ifaceV2.Header=iface.Header;
    ifaceV2.Header.Size=sizeof(ifaceV2);
    ifaceV2.Header.Version=2;
    ifaceV2.Enroll=Enroll;
    ifaceV2.Withdraw=Withdraw;
    ifaceV2.Acquire=Acquire;
    ifaceV2.Release=ReleaseActivity;
    ifaceV2.SetQuiesced=Quiesce;
    ifaceV2.SetRfkill=Rfkill;
    ifaceV2.PowerCycle=CycleV2;
    WDF_QUERY_INTERFACE_CONFIG_INIT(&q,(PINTERFACE)&ifaceV2,&GUID_SUNXI_WLAN_POWER_INTERFACE_V2,NULL);
    s=WdfDeviceAddQueryInterface(dev,&q);
    if(!NT_SUCCESS(s))return s;
    // Sequential, passive (inherits the device's execution level): one cycle at a time.
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&queue,WdfIoQueueDispatchSequential);
    queue.EvtIoDeviceControl=IoControl;
    s=WdfIoQueueCreate(dev,&queue,WDF_NO_OBJECT_ATTRIBUTES,NULL);
    if(!NT_SUCCESS(s))return s;
    return WdfDeviceCreateDeviceInterface(dev,&GUID_DEVINTERFACE_SUNXI_WLAN_POWER_PROVIDER,NULL);
}
EVT_WDF_DRIVER_UNLOAD Unload;
VOID Unload(WDFDRIVER driver){UNREFERENCED_PARAMETER(driver);SunxiLogUnregister();}
DRIVER_INITIALIZE DriverEntry;
NTSTATUS DriverEntry(PDRIVER_OBJECT object,PUNICODE_STRING path)
{
    WDF_DRIVER_CONFIG config;
    NTSTATUS s=SunxiLogRegister();
    if(!NT_SUCCESS(s))return s;
    WDF_DRIVER_CONFIG_INIT(&config,Add);
    config.EvtDriverUnload=Unload;
    s=WdfDriverCreate(object,path,WDF_NO_OBJECT_ATTRIBUTES,&config,WDF_NO_HANDLE);
    if(!NT_SUCCESS(s))SunxiLogUnregister();
    return s;
}

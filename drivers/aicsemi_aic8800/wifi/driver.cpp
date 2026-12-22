/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <ntddk.h>
#include <wdf.h>
#include <netadaptercx.h>
#include <wificx.h>
#include "session.h"
#include "policy.h"

struct AIC_WIFI {
    AIC_USB Bus;
    AIC_SESSION Session;
    const AIC_PROFILE *Profile;
    BOOLEAN Started;
    UCHAR Mac[6];
    ULONG LmacVersion;
    ULONG Features;
    UCHAR MaxInterfaces;
};
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(AIC_WIFI,WifiContext)

static ULONG ReadLe32(const UCHAR *p)
{
    return p[0] | ((ULONG)p[1]<<8) | ((ULONG)p[2]<<16) | ((ULONG)p[3]<<24);
}

static NTSTATUS QueryIdentity(AIC_WIFI *w)
{
    UCHAR out[32]={};
    ULONG n=0;
    NTSTATUS st=AicExchange(&w->Session,4,0,nullptr,0,5,out,sizeof(out),&n);
    if(!NT_SUCCESS(st))return st;
    if(n<27 || !ReadLe32(out) || !out[26])return STATUS_DEVICE_PROTOCOL_ERROR;
    w->LmacVersion=ReadLe32(out);w->Features=ReadLe32(out+20);w->MaxInterfaces=out[26];
    const UCHAR efuse[]={1,0,0,0};
    st=AicExchange(&w->Session,115,0,efuse,sizeof(efuse),116,w->Mac,6,&n);
    if(!NT_SUCCESS(st))return st;
    if(n!=6 || (w->Mac[0]&1) || !(w->Mac[0]|w->Mac[1]|w->Mac[2]|w->Mac[3]|w->Mac[4]|w->Mac[5]))
        return STATUS_DEVICE_PROTOCOL_ERROR;
    w->Profile=AicSelectProfile(w->Mac,w->LmacVersion);
    return STATUS_SUCCESS;
}
EVT_WDF_DEVICE_PREPARE_HARDWARE PrepareWifi;
NTSTATUS PrepareWifi(WDFDEVICE dev,WDFCMRESLIST raw,WDFCMRESLIST translated)
{
    UNREFERENCED_PARAMETER(raw);UNREFERENCED_PARAMETER(translated);
    return AicUsbOpen(dev,0x8d81,&WifiContext(dev)->Bus);
}
EVT_WDF_DEVICE_RELEASE_HARDWARE ReleaseWifi;
NTSTATUS ReleaseWifi(WDFDEVICE dev,WDFCMRESLIST translated)
{
    UNREFERENCED_PARAMETER(translated);
    AicUsbClose(&WifiContext(dev)->Bus);
    return STATUS_SUCCESS;
}
EVT_WDF_DEVICE_D0_ENTRY EnterWifi;
NTSTATUS EnterWifi(WDFDEVICE dev,WDF_POWER_DEVICE_STATE previous)
{
    UNREFERENCED_PARAMETER(previous);
    AIC_WIFI *wifi=WifiContext(dev);
    NTSTATUS status=AicSessionStart(&wifi->Session,&wifi->Bus,wifi,nullptr);
    if(!NT_SUCCESS(status))return status;
    status=QueryIdentity(wifi);
    if(!NT_SUCCESS(status)){AicSessionStop(&wifi->Session);return status;}
    wifi->Started=TRUE;
    return STATUS_SUCCESS;
}
EVT_WDF_DEVICE_D0_EXIT LeaveWifi;
NTSTATUS LeaveWifi(WDFDEVICE dev,WDF_POWER_DEVICE_STATE next)
{
    UNREFERENCED_PARAMETER(next);
    auto w=WifiContext(dev);
    if(w->Started) {AicSessionStop(&w->Session);w->Started=FALSE;}
    w->Profile=nullptr;
    return STATUS_SUCCESS;
}
EVT_WIFI_DEVICE_SEND_COMMAND Command;
VOID Command(WDFDEVICE dev,WIFIREQUEST request)
{
    UNREFERENCED_PARAMETER(dev);
    UINT input=0,output=0;
    auto header=(PWDI_MESSAGE_HEADER)WifiRequestGetInOutBuffer(request,&input,&output);
    NTSTATUS status=STATUS_NOT_SUPPORTED;
    if(!header || input<sizeof(*header) || output<sizeof(*header)) {
        WifiRequestSetBytesNeeded(request,sizeof(WDI_MESSAGE_HEADER));
        WifiRequestComplete(request,STATUS_BUFFER_TOO_SMALL,0);
        return;
    }
    header->Status=status;
    WifiRequestComplete(request,status,sizeof(*header));
}
EVT_WIFI_DEVICE_CREATE_ADAPTER CreateStation;
NTSTATUS CreateStation(WDFDEVICE dev,NETADAPTER_INIT *init)
{
    UNREFERENCED_PARAMETER(dev);
    if(WifiAdapterInitGetType(init)!=WIFI_ADAPTER_EXTENSIBLE_STATION)return STATUS_NOT_SUPPORTED;
    // The port may be published only after firmware supplies an address and
    // regulatory capabilities. A version response alone cannot start a station.
    return STATUS_DEVICE_NOT_READY;
}
EVT_WIFI_DEVICE_CREATE_WIFIDIRECTDEVICE CreateDirect;
NTSTATUS CreateDirect(WDFDEVICE dev,WIFIDIRECT_DEVICE_INIT *init)
{
    UNREFERENCED_PARAMETER(dev);UNREFERENCED_PARAMETER(init);
    return STATUS_NOT_SUPPORTED;
}
EVT_WDF_DRIVER_DEVICE_ADD AddWifi;
NTSTATUS AddWifi(WDFDRIVER driver,PWDFDEVICE_INIT init)
{
    UNREFERENCED_PARAMETER(driver);
    NTSTATUS status=NetDeviceInitConfig(init);
    if(!NT_SUCCESS(status))return status;
    status=WifiDeviceInitConfig(init);
    if(!NT_SUCCESS(status))return status;
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware=PrepareWifi;
    pnp.EvtDeviceReleaseHardware=ReleaseWifi;
    pnp.EvtDeviceD0Entry=EnterWifi;
    pnp.EvtDeviceD0Exit=LeaveWifi;
    WdfDeviceInitSetPnpPowerEventCallbacks(init,&pnp);
    WDF_OBJECT_ATTRIBUTES attributes;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes,AIC_WIFI);
    WDFDEVICE dev;
    status=WdfDeviceCreate(&init,&attributes,&dev);
    if(!NT_SUCCESS(status))return status;
    WIFI_DEVICE_CONFIG config;
    WIFI_DEVICE_CONFIG_INIT(&config,WDI_VERSION_LATEST,Command,CreateStation,CreateDirect);
    return WifiDeviceInitialize(dev,&config);
}
extern "C" DRIVER_INITIALIZE DriverEntry;
extern "C" NTSTATUS DriverEntry(PDRIVER_OBJECT object,PUNICODE_STRING path)
{
    WDF_DRIVER_CONFIG config;
    WDF_DRIVER_CONFIG_INIT(&config,AddWifi);
    return WdfDriverCreate(object,path,WDF_NO_OBJECT_ATTRIBUTES,&config,WDF_NO_HANDLE);
}

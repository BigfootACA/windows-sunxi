/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <ntddk.h>
#include <wdf.h>
#include "sunxi_common.h"
#include "resources.h"

static NTSTATUS ReadInteger(SUNXI_DSD dsd, PCSTR name, ULONG *result)
{
    SUNXI_ARG arg;
    ULONGLONG value=0;
    NTSTATUS status=SunxiProperty(dsd,name,&arg);
    if (NT_SUCCESS(status)) status=SunxiInteger(arg,&value);
    if (!NT_SUCCESS(status)) return status;
    if (value>MAXULONG) return STATUS_DEVICE_CONFIGURATION_ERROR;
    *result=(ULONG)value;
    return STATUS_SUCCESS;
}

NTSTATUS UartPrepareResources(WDFDEVICE device,WDFCMRESLIST raw,WDFCMRESLIST translated,UART_RESOURCES *out)
{
    SUNXI_DSD dsd;
    ULONG owner=0,shift=0,width=0,depth=0,hz=0,flow=0;
    NTSTATUS status;
    PCM_PARTIAL_RESOURCE_DESCRIPTOR mem=NULL,bus=NULL;
    ULONG irqs=0;
    status=SunxiEvaluateDsd(WdfDeviceWdmGetPhysicalDevice(device),&dsd);
    if (!NT_SUCCESS(status)) return status;
    status=ReadInteger(dsd,"sunxi,sercx2-owned",&owner);
    if (NT_SUCCESS(status) && owner!=1) status=STATUS_ACCESS_DENIED;
    if (NT_SUCCESS(status)) status=SunxiCheckInterface(dsd);
    if (NT_SUCCESS(status)) status=ReadInteger(dsd,"reg-shift",&shift);
    if (NT_SUCCESS(status)) status=ReadInteger(dsd,"reg-io-width",&width);
    if (NT_SUCCESS(status)) status=ReadInteger(dsd,"fifo-size",&depth);
    if (NT_SUCCESS(status)) status=ReadInteger(dsd,"sunxi,input-clock-hz",&hz);
    if (NT_SUCCESS(status)) {
        SUNXI_ARG arg;
        NTSTATUS found=SunxiProperty(dsd,"uart-has-rtscts",&arg);
        if (NT_SUCCESS(found)) status=ReadInteger(dsd,"uart-has-rtscts",&flow);
    }
    ExFreePool(dsd);
    if (!NT_SUCCESS(status)) return status;
    if (shift!=2 || width!=4 || !depth || depth>256 || !hz || flow>1 ||
        WdfCmResourceListGetCount(raw)!=WdfCmResourceListGetCount(translated))
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    for (ULONG i=0;i<WdfCmResourceListGetCount(translated);i++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR r=WdfCmResourceListGetDescriptor(translated,i);
        if (!r) return STATUS_DEVICE_CONFIGURATION_ERROR;
        if (r->Type==CmResourceTypeMemory) {
            if (mem || irqs) return STATUS_DEVICE_CONFIGURATION_ERROR;
            mem=r; bus=WdfCmResourceListGetDescriptor(raw,i);
        }
        if (r->Type==CmResourceTypeInterrupt) irqs++;
    }
    if (!mem || !bus || bus->Type!=CmResourceTypeMemory || irqs!=1 ||
        mem->u.Memory.Length<0x80 || mem->u.Memory.Length!=bus->u.Memory.Length)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    status=UartCheckSpcr(bus->u.Memory.Start,mem->u.Memory.Start,mem->u.Memory.Length);
    if (!NT_SUCCESS(status)) return status;
    out->Length=mem->u.Memory.Length;
    out->Base=MmMapIoSpaceEx(mem->u.Memory.Start,out->Length,PAGE_READWRITE|PAGE_NOCACHE);
    if (!out->Base) return STATUS_INSUFFICIENT_RESOURCES;
    out->Clock=hz; out->Depth=depth; out->Flow=(BOOLEAN)flow;
    return STATUS_SUCCESS;
}

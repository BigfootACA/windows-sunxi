/* SPDX-License-Identifier: GPL-2.0-or-later */
// Loads the firmware of a chip that waits in its boot ROM. While a firmware file
// is missing or is not the right one, the device stays started and the files are
// looked at every few seconds, so that they only have to be copied into the
// folder of firmware.h.
#include "entry.h"
#include "firmware.h"
#include <TraceLoggingProvider.h>
enum { BOOT_LOOK_SECONDS = 3, BOOT_RETRIES = 3 };
typedef struct {
    AIC_USB Bus;
    BOOLEAN Attempted;
    volatile LONG Leaving; // D0
    WDFTIMER Timer;        // while files are missing, and between retries
    ULONG Retries;         // since the last start, after a bus error
    AIC_FIRMWARE_LIST Missing;
} BOOT_CONTEXT;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(BOOT_CONTEXT,BootContext)
EVT_WDF_DEVICE_PREPARE_HARDWARE BootPrepare;
EVT_WDF_DEVICE_RELEASE_HARDWARE BootRelease;
EVT_WDF_DEVICE_D0_ENTRY BootEnter;
EVT_WDF_DEVICE_D0_EXIT BootLeave;
EVT_WDF_TIMER BootLook;
TRACELOGGING_DEFINE_PROVIDER(BootTrace,"Aic8800Boot",
    // {4963009d-9eaa-4da1-878f-70183cef27a2}
    (0x4963009d,0x9eaa,0x4da1,0x87,0x8f,0x70,0x18,0x3c,0xef,0x27,0xa2));

NTSTATUS BootPrepare(WDFDEVICE device,WDFCMRESLIST raw,WDFCMRESLIST translated)
{
    UNREFERENCED_PARAMETER(raw);
    UNREFERENCED_PARAMETER(translated);
    return AicUsbOpen(device,0,&BootContext(device)->Bus);
}
NTSTATUS BootRelease(WDFDEVICE device,WDFCMRESLIST translated)
{
    UNREFERENCED_PARAMETER(translated);
    AicUsbClose(&BootContext(device)->Bus);
    return STATUS_SUCCESS;
}
// While loading is not selected, only show that the ROM answers.
static NTSTATUS BootIdentify(AIC_USB *bus)
{
    ULONG address = 0x40500000, received = 0, consumed = 0, echoed = 0, identity = 0;
    AIC_EVENT event = {0};
    UCHAR *buffer;
    NTSTATUS status;
    buffer = ExAllocatePool2(POOL_FLAG_NON_PAGED,4096,'bUiA');
    if (!buffer) return STATUS_INSUFFICIENT_RESOURCES;
    status = AicUsbCommand(bus,0x400,1,&address,sizeof(address));
    if (NT_SUCCESS(status)) status = AicUsbRead(bus,TRUE,buffer,4096,&received);
    if (NT_SUCCESS(status)) status = AicParseEvent(buffer,received,&event,&consumed);
    if (NT_SUCCESS(status)) {
        if (event.Id != 0x401 || event.Length != 8)
            status = STATUS_DEVICE_PROTOCOL_ERROR;
        else {
            RtlCopyMemory(&echoed,event.Payload,4);
            if (echoed != address) status = STATUS_DEVICE_PROTOCOL_ERROR;
            else RtlCopyMemory(&identity,event.Payload + 4,4);
        }
    }
    ExFreePool(buffer);
    if (NT_SUCCESS(status))
        DbgPrintEx(DPFLTR_IHVNETWORK_ID,DPFLTR_INFO_LEVEL,
            "aic8800: ROM identity %08lx; firmware loading is not selected\n",identity);
    return status;
}
static VOID BootWait(BOOT_CONTEXT *context)
{
    if (!context->Leaving) WdfTimerStart(context->Timer,WDF_REL_TIMEOUT_IN_SEC(BOOT_LOOK_SECONDS));
}
static VOID BootReport(const BOOT_CONTEXT *context)
{
    for (ULONG i = 0; i < context->Missing.Count; i++) {
        if (!context->Missing.Files[i].Changed) continue;
        TraceLoggingWrite(BootTrace,"FirmwareFile",
            TraceLoggingString(AicFirmwareBus(context->Missing.Bus),"folder"),
            TraceLoggingString(context->Missing.Files[i].File->name,"file"),
            TraceLoggingString(AicFirmwareState(context->Missing.Files[i].Status),"state"),
            TraceLoggingNTStatus(context->Missing.Files[i].Status,"status"));
    }
}
// Success also means that the device waits for its files.
static NTSTATUS BootStart(WDFDEVICE device)
{
    BOOT_CONTEXT *context = BootContext(device);
    const NTSTATUS status = AicBootLoad(device,&context->Bus,&context->Attempted,&context->Missing);
    TraceLoggingWrite(BootTrace,"Load",
        TraceLoggingNTStatus(status,"status"),
        TraceLoggingBoolean(context->Attempted,"chipChanged"),
        TraceLoggingUInt32(context->Missing.Count,"filesNeeded"));
    if (!context->Missing.Count) return status;
    BootReport(context);
    BootWait(context);
    return STATUS_SUCCESS;
}
// PASSIVE_LEVEL. Nothing is sent to the chip before every file is good.
VOID BootLook(WDFTIMER timer)
{
    WDFDEVICE device = WdfTimerGetParentObject(timer);
    BOOT_CONTEXT *context = BootContext(device);
    BOOLEAN complete;
    if (context->Leaving) return;
    complete = AicFirmwareCheck(device,&context->Missing);
    BootReport(context);
    if (!complete) {
        BootWait(context);
        return;
    }
    if (NT_SUCCESS(BootStart(device)) || context->Leaving) return;
    // As long as nothing was loaded, the chip can simply be asked again. A
    // half-loaded one needs a reset first, which a restart does not give it.
    if (!context->Attempted && context->Retries < BOOT_RETRIES) {
        context->Retries++;
        BootWait(context);
    } else WdfDeviceSetFailed(device,WdfDeviceFailedNoRestart);
}
NTSTATUS BootEnter(WDFDEVICE device,WDF_POWER_DEVICE_STATE previous)
{
    BOOT_CONTEXT *context = BootContext(device);
    BOOLEAN selected;
    NTSTATUS status;
    UNREFERENCED_PARAMETER(previous);
    if (context->Attempted) return STATUS_DEVICE_NOT_READY;
    status = AicBootSelected(device,&selected);
    if (!NT_SUCCESS(status)) return status;
    InterlockedExchange(&context->Leaving,FALSE);
    context->Retries = 0;
    return selected ? BootStart(device) : BootIdentify(&context->Bus);
}
NTSTATUS BootLeave(WDFDEVICE device,WDF_POWER_DEVICE_STATE next)
{
    BOOT_CONTEXT *context = BootContext(device);
    UNREFERENCED_PARAMETER(next);
    InterlockedExchange(&context->Leaving,TRUE);
    // Each call waits for a running look. That one may have started the timer
    // again just before it could see Leaving; the second call ends this.
    WdfTimerStop(context->Timer,TRUE);
    WdfTimerStop(context->Timer,TRUE);
    return STATUS_SUCCESS;
}
NTSTATUS BootAdd(WDFDRIVER driver,PWDFDEVICE_INIT init)
{
    WDFDEVICE device;
    WDF_OBJECT_ATTRIBUTES attr;
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_TIMER_CONFIG timer;
    NTSTATUS status;
    UNREFERENCED_PARAMETER(driver);
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = BootPrepare;
    pnp.EvtDeviceReleaseHardware = BootRelease;
    pnp.EvtDeviceD0Entry = BootEnter;
    pnp.EvtDeviceD0Exit = BootLeave;
    WdfDeviceInitSetPnpPowerEventCallbacks(init,&pnp);
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr,BOOT_CONTEXT);
    attr.ExecutionLevel = WdfExecutionLevelPassive;
    status = WdfDeviceCreate(&init,&attr,&device);
    if (!NT_SUCCESS(status)) return status;
    WDF_TIMER_CONFIG_INIT(&timer,BootLook);
    timer.AutomaticSerialization = FALSE;
    WDF_OBJECT_ATTRIBUTES_INIT(&attr);
    attr.ParentObject = device;
    attr.ExecutionLevel = WdfExecutionLevelPassive;
    return WdfTimerCreate(&timer,&attr,&BootContext(device)->Timer);
}
VOID BootEvents(BOOLEAN on)
{
    if (on) TraceLoggingRegister(BootTrace);
    else TraceLoggingUnregister(BootTrace);
}

/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "pep.h"
#include "dmc.h"
#include "feature_policy.h"
#include "ppm.h"
#include "gpu.h"
#include "g2d_clock.h"
#include "ve_clock.h"
#include "npu_clock.h"
#include <ntiologc.h>
VOID PepStartFailure(PDEVICE_OBJECT device, ULONG step, NTSTATUS status, const ULONG shape[4])
{
    DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
        "sunxi_pep: START step=%lu status=%08lx count=%lu length=%lu type=%lu dataLength=%lu\n",
        step, (ULONG)status, shape[0], shape[1], shape[2], shape[3]);
    const UCHAR packetBytes = (UCHAR)(FIELD_OFFSET(IO_ERROR_LOG_PACKET, DumpData) + 6 * sizeof(ULONG));
    C_ASSERT(FIELD_OFFSET(IO_ERROR_LOG_PACKET, DumpData) + 6 * sizeof(ULONG) <= ERROR_LOG_MAXIMUM_SIZE);
    PIO_ERROR_LOG_PACKET packet = IoAllocateErrorLogEntry(device, packetBytes);
    if (!packet) return;
    RtlZeroMemory(packet, packetBytes);
    packet->ErrorCode = IO_ERR_DRIVER_ERROR;
    packet->FinalStatus = status;
    packet->MajorFunctionCode = IRP_MJ_PNP;
    packet->UniqueErrorValue = step;
    packet->DumpDataSize = 6 * sizeof(ULONG);
    packet->DumpData[0] = step;
    packet->DumpData[1] = (ULONG)status;
    RtlCopyMemory(packet->DumpData + 2, shape, 4 * sizeof(ULONG));
    IoWriteErrorLogEntry(packet);
}
typedef struct {
    PDEVICE_OBJECT Lower;
    PDEVICE_OBJECT Pdo;
    IO_REMOVE_LOCK Lock;
    BOOLEAN Registered;
    BOOLEAN Started;
    BOOLEAN SurpriseRemoved;
} EXTENSION;
static NTSTATUS Finish(PIRP irp,NTSTATUS status)
{
    irp->IoStatus.Status=status;
    IoCompleteRequest(irp,IO_NO_INCREMENT);
    return status;
}
static IO_COMPLETION_ROUTINE ReleaseIrp;
static NTSTATUS ReleaseIrp(PDEVICE_OBJECT device,PIRP irp,PVOID context)
{
    EXTENSION *e=context;
    UNREFERENCED_PARAMETER(device);
    if(!e)return STATUS_CONTINUE_COMPLETION;
    if(irp->PendingReturned)IoMarkIrpPending(irp);
    IoReleaseRemoveLock(&e->Lock,irp);
    return STATUS_CONTINUE_COMPLETION;
}
static NTSTATUS ForwardLocked(EXTENSION *e,PIRP irp,BOOLEAN power)
{
    IoCopyCurrentIrpStackLocationToNext(irp);
    IoSetCompletionRoutine(irp,ReleaseIrp,e,TRUE,TRUE,TRUE);
    if(power)return PoCallDriver(e->Lower,irp);
    return IoCallDriver(e->Lower,irp);
}
_Dispatch_type_(IRP_MJ_SYSTEM_CONTROL)
static DRIVER_DISPATCH SystemControl;
static NTSTATUS SystemControl(PDEVICE_OBJECT device,PIRP irp)
{
    EXTENSION *e=device->DeviceExtension;
    NTSTATUS status=IoAcquireRemoveLock(&e->Lock,irp);
    if(!NT_SUCCESS(status))return Finish(irp,status);
    return ForwardLocked(e,irp,FALSE);
}
_Dispatch_type_(IRP_MJ_POWER)
static DRIVER_DISPATCH Power;
static NTSTATUS Power(PDEVICE_OBJECT device,PIRP irp)
{
    EXTENSION *e=device->DeviceExtension;
    NTSTATUS status=IoAcquireRemoveLock(&e->Lock,irp);
    PoStartNextPowerIrp(irp);
    if(!NT_SUCCESS(status))return Finish(irp,status);
    return ForwardLocked(e,irp,TRUE);
}
_Dispatch_type_(IRP_MJ_PNP)
static DRIVER_DISPATCH Pnp;
static NTSTATUS Pnp(PDEVICE_OBJECT device,PIRP irp)
{
    EXTENSION *e=device->DeviceExtension;
    PIO_STACK_LOCATION stack=IoGetCurrentIrpStackLocation(irp);
    UCHAR minor=stack->MinorFunction;
    NTSTATUS status=IoAcquireRemoveLock(&e->Lock,irp);
    if(!NT_SUCCESS(status))return Finish(irp,status);
    switch(minor) {
    case IRP_MN_START_DEVICE:
        if(!IoForwardIrpSynchronously(e->Lower,irp))status=STATUS_UNSUCCESSFUL;
        else status=irp->IoStatus.Status;
        if (!NT_SUCCESS(status)) {
            const ULONG empty[4]={0};
            PepStartFailure(device,1,status,empty);
        }
        if (NT_SUCCESS(status)) {
            PCM_RESOURCE_LIST raw = stack->Parameters.StartDevice.AllocatedResources;
            PCM_RESOURCE_LIST translated = stack->Parameters.StartDevice.AllocatedResourcesTranslated;
            if (e->SurpriseRemoved) {
                status = STATUS_DELETE_PENDING;
            } else if (e->Registered) {
                status = RestartPep(raw, translated);
                if (NT_SUCCESS(status))
                    e->Started = TRUE;
            } else {
                status = StartPep(device, e->Pdo, raw, translated, &e->Registered);
                if (NT_SUCCESS(status))
                    e->Started = TRUE;
            }
        }
        IoReleaseRemoveLock(&e->Lock,irp);
        return Finish(irp,status);
    case IRP_MN_QUERY_STOP_DEVICE:
    case IRP_MN_QUERY_REMOVE_DEVICE:
        if(e->Started) {
            status=CanQuiescePep();
            if(!NT_SUCCESS(status)) {
                IoReleaseRemoveLock(&e->Lock,irp);
                return Finish(irp,status);
            }
        }
        return ForwardLocked(e,irp,FALSE);
    case IRP_MN_QUERY_INTERFACE:
        /* GUID_SUNXI_GPU_POWER_INTERFACE is answered here; anything else goes down. */
        status = GpuQueryInterface(stack);
        if (status == STATUS_NOT_SUPPORTED)
            status = G2dClockQueryInterface(stack);   /* GUID_SUNXI_G2D_CLOCK_INTERFACE */
        if (status == STATUS_NOT_SUPPORTED) status = PepVeClockQuery(stack);
        if (status == STATUS_NOT_SUPPORTED) status = PepNpuClockQuery(stack);
        if (status == STATUS_NOT_SUPPORTED)
            return ForwardLocked(e,irp,FALSE);
        IoReleaseRemoveLock(&e->Lock,irp);
        return Finish(irp,status);
    case IRP_MN_STOP_DEVICE:
        if(e->Started) {
            (void)QuiescePep(FALSE,TRUE);
            e->Started = FALSE;
        }
        return ForwardLocked(e,irp,FALSE);
    case IRP_MN_SURPRISE_REMOVAL:
        e->SurpriseRemoved = TRUE;
        if(e->Started) {
            (void)QuiescePep(TRUE,TRUE);
            e->Started = FALSE;
        }
        return ForwardLocked(e,irp,FALSE);
    case IRP_MN_REMOVE_DEVICE:
        if (e->Started && !e->SurpriseRemoved) {
            (void)QuiescePep(FALSE, TRUE);
            e->Started = FALSE;
        }
        IoReleaseRemoveLockAndWait(&e->Lock,irp);
        IoUnregisterShutdownNotification(device);
        irp->IoStatus.Status=STATUS_SUCCESS;
        IoSkipCurrentIrpStackLocation(irp);
        status=IoCallDriver(e->Lower,irp);
        IoDetachDevice(e->Lower);
        IoDeleteDevice(device);
        return status;
    default:
        return ForwardLocked(e,irp,FALSE);
    }
}
/* IoGetDeviceObjectPointer (sunxi_gpu discovering GUID_SUNXI_GPU_POWER_INTERFACE)
   opens the PEP0 stack before it sends IRP_MN_QUERY_INTERFACE: accept the handle. */
_Dispatch_type_(IRP_MJ_CREATE)
_Dispatch_type_(IRP_MJ_CLOSE)
_Dispatch_type_(IRP_MJ_CLEANUP)
static DRIVER_DISPATCH CreateClose;
static NTSTATUS CreateClose(PDEVICE_OBJECT device,PIRP irp)
{
    UNREFERENCED_PARAMETER(device);
    irp->IoStatus.Information=0;
    return Finish(irp,STATUS_SUCCESS);
}
_Dispatch_type_(IRP_MJ_SHUTDOWN)
static DRIVER_DISPATCH Shutdown;
static NTSTATUS Shutdown(PDEVICE_OBJECT device,PIRP irp)
{
    EXTENSION *e=device->DeviceExtension;
    NTSTATUS status=IoAcquireRemoveLock(&e->Lock,irp);
    if(!NT_SUCCESS(status))return Finish(irp,STATUS_SUCCESS);
    /* A leased GPU is revoked (consumer callback first) and powered down. */
    GpuDetachResources(FALSE);
    G2dClockDetach();
    DmcDetach(FALSE);
    PpmShutdown();
    IoReleaseRemoveLock(&e->Lock,irp);
    return Finish(irp,STATUS_SUCCESS);
}
static DRIVER_ADD_DEVICE Add;
static NTSTATUS Add(PDRIVER_OBJECT driver,PDEVICE_OBJECT pdo)
{
    PDEVICE_OBJECT fdo;
    EXTENSION *e;
    NTSTATUS status=IoCreateDevice(driver,sizeof(*e),NULL,FILE_DEVICE_UNKNOWN,
        FILE_DEVICE_SECURE_OPEN,FALSE,&fdo);
    if(!NT_SUCCESS(status))return status;
    e=fdo->DeviceExtension;
    e->Pdo=pdo;
    IoInitializeRemoveLock(&e->Lock,'lpxS',0,0);
    status=IoAttachDeviceToDeviceStackSafe(fdo,pdo,&e->Lower);
    if(!NT_SUCCESS(status)){IoDeleteDevice(fdo);return status;}
    // CPU rails back to the boot voltage before the firmware takes the clusters again.
    (void)IoRegisterShutdownNotification(fdo);
    fdo->Flags |= DO_POWER_PAGABLE;
    fdo->Flags &= ~DO_DEVICE_INITIALIZING;
    return STATUS_SUCCESS;
}
DRIVER_INITIALIZE DriverEntry;
NTSTATUS DriverEntry(PDRIVER_OBJECT driver,PUNICODE_STRING path)
{
    UNREFERENCED_PARAMETER(path);
    PepInitializeFeaturePolicy(driver);
    PepInitialize();
    PpmSetDriver(driver);
    GpuInitialize();
    G2dClockInitialize();
    DmcInitialize();
    driver->MajorFunction[IRP_MJ_SYSTEM_CONTROL]=SystemControl;
    driver->MajorFunction[IRP_MJ_POWER]=Power;
    driver->MajorFunction[IRP_MJ_PNP]=Pnp;
    driver->MajorFunction[IRP_MJ_SHUTDOWN]=Shutdown;
    driver->MajorFunction[IRP_MJ_CREATE]=CreateClose;
    driver->MajorFunction[IRP_MJ_CLOSE]=CreateClose;
    driver->MajorFunction[IRP_MJ_CLEANUP]=CreateClose;
    driver->DriverExtension->AddDevice=Add;
    // PoFx has no plug-in unregister API. Image and callback table stay until reboot.
    driver->DriverUnload=NULL;
    return STATUS_SUCCESS;
}

/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <ntddk.h>
#include <wdf.h>
#define RESHUB_USE_HELPER_ROUTINES
#include <reshub.h>
#include <spb.h>
#include "../../lib/sunxi_common/sunxi_common.h"
#include <initguid.h>
#include <devpkey.h>
#include "sunxi_axp_pek_interface.h"
#include "sunxi_regulator_interface.h"
typedef struct { PCSTR Node; UCHAR EnableReg, EnableMask, VoltageReg, Mask, Last, Curve; } RAIL;
typedef struct { const RAIL *Table; ULONG Count; UCHAR Id, Enable, Status, Press, Release; BOOLEAN DualPhase; UCHAR Banks; } CHIP;
typedef struct {PCSTR Name, Supply; ULONG Minimum, Maximum, Parent; BOOLEAN Protected, GraphKnown, Faulted;} BOARD_RAIL;

typedef struct {
    WDFWAITLOCK Lock;
    WDFIOTARGET Bus;
    WDFINTERRUPT Irq;
    PULONG Nmi;
    SUNXI_DSD Dsd;
    UCHAR SavedEnable;
    const CHIP *Chip;
    BOOLEAN SlaveDcdc2;
    BOARD_RAIL Rails[40];
    struct {ULONGLONG Token; PDEVICE_OBJECT Consumer; ULONG Rail, Rights, Uv; BOOLEAN On;} Claims[64];
    ULONGLONG NextClaim;
    BOOLEAN EnabledHere[40], LegacyHold[40];
    WDFFILEOBJECT Owner;
    SUNXI_PEK_SUBSCRIPTION Subscription;
    ULONGLONG Generation;
    BOOLEAN Online;
} PMIC;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(PMIC, PmicContext)

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD PmicAdd;
EVT_WDF_DEVICE_FILE_CREATE PmicOpen;
EVT_WDF_FILE_CLEANUP PmicCleanup;
EVT_WDF_IO_QUEUE_IO_INTERNAL_DEVICE_CONTROL PmicControl;

static VOID ClearSubscription(PMIC *p)
{
    p->Owner = NULL;
    RtlZeroMemory(&p->Subscription, sizeof(p->Subscription));
}

VOID PmicOpen(WDFDEVICE device, WDFREQUEST request, WDFFILEOBJECT file)
{
    UNREFERENCED_PARAMETER(device);
    UNREFERENCED_PARAMETER(file);
    WdfRequestComplete(request, WdfRequestGetRequestorMode(request) == KernelMode ?
                       STATUS_SUCCESS : STATUS_ACCESS_DENIED);
}

VOID PmicCleanup(WDFFILEOBJECT file)
{
    PMIC *p = PmicContext(WdfFileObjectGetDevice(file));
    WdfWaitLockAcquire(p->Lock, NULL);
    if (p->Owner == file) ClearSubscription(p);
    WdfWaitLockRelease(p->Lock);
}

// Callback delivery holds Lock so unregister and file cleanup drain the callback.
VOID PmicNotify(WDFDEVICE device, BOOLEAN pressed)
{
    PMIC *p = PmicContext(device);
    WdfWaitLockAcquire(p->Lock, NULL);
    if (p->Online && p->Owner) p->Subscription.Callback(p->Subscription.Context, pressed);
    WdfWaitLockRelease(p->Lock);
}

VOID PmicControl(WDFQUEUE queue, WDFREQUEST request, size_t outputSize,
                 size_t inputSize, ULONG code)
{
    PMIC *p = PmicContext(WdfIoQueueGetDevice(queue));
    WDFFILEOBJECT file = WdfRequestGetFileObject(request);
    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    ULONG_PTR written = 0;
    SUNXI_PEK_SUBSCRIPTION *input;
    SUNXI_PEK_TOKEN *token;
    UNREFERENCED_PARAMETER(outputSize);
    UNREFERENCED_PARAMETER(inputSize);
    WdfWaitLockAcquire(p->Lock, NULL);
    if (!file || WdfRequestGetRequestorMode(request) != KernelMode) status = STATUS_ACCESS_DENIED;
    else if (code == IOCTL_SUNXI_PEK_SUBSCRIBE) {
        SUNXI_PEK_SUBSCRIPTION copy;
        status = WdfRequestRetrieveInputBuffer(request, sizeof(copy), (PVOID *)&input, NULL);
        if (NT_SUCCESS(status)) {
            copy = *input;
            status = WdfRequestRetrieveOutputBuffer(request, sizeof(*token), (PVOID *)&token, NULL);
            if (NT_SUCCESS(status)) {
                if (!p->Online) status = STATUS_DEVICE_NOT_READY;
                else if (!copy.Callback) status = STATUS_INVALID_PARAMETER;
                else if (p->Owner) status = STATUS_DEVICE_BUSY;
                else {
                    p->Owner = file;
                    p->Subscription = copy;
                    token->Value = ++p->Generation;
                    written = sizeof(*token);
                }
            }
        }
    } else if (code == IOCTL_SUNXI_PEK_UNSUBSCRIBE) {
        status = WdfRequestRetrieveInputBuffer(request, sizeof(*token), (PVOID *)&token, NULL);
        if (NT_SUCCESS(status)) {
            if (p->Owner == file && token->Value == p->Generation) ClearSubscription(p);
            else status = STATUS_NOT_FOUND;
        }
    }
    WdfWaitLockRelease(p->Lock);
    WdfRequestCompleteWithInformation(request, status, written);
}

#include "hardware.inc"

NTSTATUS PmicAdd(WDFDRIVER driver, PWDFDEVICE_INIT init)
{
    WDF_OBJECT_ATTRIBUTES attributes;
    WDF_FILEOBJECT_CONFIG files;
    WDF_IO_QUEUE_CONFIG queue;
    WDFDEVICE device;
    NTSTATUS status;
    UNREFERENCED_PARAMETER(driver);
    WDF_PNPPOWER_EVENT_CALLBACKS power;
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&power);
    power.EvtDevicePrepareHardware = PmicPrepare;
    power.EvtDeviceReleaseHardware = PmicRelease;
    WdfDeviceInitSetPnpPowerEventCallbacks(init, &power);
    WDF_FILEOBJECT_CONFIG_INIT(&files, PmicOpen, WDF_NO_EVENT_CALLBACK, PmicCleanup);
    WdfDeviceInitSetFileObjectConfig(init, &files, WDF_NO_OBJECT_ATTRIBUTES);
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, PMIC);
    attributes.ExecutionLevel = WdfExecutionLevelPassive;
    status = WdfDeviceCreate(&init, &attributes, &device);
    if (!NT_SUCCESS(status)) return status;
    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = device;
    status = WdfWaitLockCreate(&attributes, &PmicContext(device)->Lock);
    if (!NT_SUCCESS(status)) return status;
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&queue, WdfIoQueueDispatchParallel);
    queue.EvtIoInternalDeviceControl = PmicControl;
    status = WdfIoQueueCreate(device, &queue, WDF_NO_OBJECT_ATTRIBUTES, NULL);
    if (!NT_SUCCESS(status)) return status;
    status = RegisterRegulators(device);
    if (!NT_SUCCESS(status)) return status;
    return WdfDeviceCreateDeviceInterface(device, &GUID_DEVINTERFACE_SUNXI_AXP_PEK_PROVIDER, NULL);
}

NTSTATUS DriverEntry(PDRIVER_OBJECT driver, PUNICODE_STRING registry)
{
    WDF_DRIVER_CONFIG config;
    WDF_DRIVER_CONFIG_INIT(&config, PmicAdd);
    return WdfDriverCreate(driver, registry, WDF_NO_OBJECT_ATTRIBUTES, &config, WDF_NO_HANDLE);
}

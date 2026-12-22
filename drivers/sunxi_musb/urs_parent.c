/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * URS 1.0 Dual-Role OTG Parent personality for sunxi_musb.sys (ACPI\RADXA340).
 *
 * Monitors Allwinner USB0 ISCR ID/VBUS events, switches PHY/OTG routing via
 * EvtUrsSetRole, splits MUSB MMIO/IRQ resources to Host and Function child PDOs,
 * and exposes IOCTL_SUNXI_MUSB_QUERY_ROLE / IOCTL_SUNXI_MUSB_SET_ROLE.
 */
#include <ntddk.h>
#include <wdf.h>
#include <UrsCx.h>
#include "../../lib/sunxi_common/sunxi_common.h"
#include "musb_drv.h"

typedef struct _MUSB_URS_CTX {
    WDFDEVICE       Device;
    WDFINTERRUPT    Interrupt;
    SUNXI_MUSB_MMIO Mmio;
    URS_ROLE        CurrentRole;
    volatile LONG   RoleSwitches;
    BOOLEAN         Mapped;
} MUSB_URS_CTX;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(MUSB_URS_CTX, MusbUrsCtx)

static EVT_WDF_INTERRUPT_ISR UrsMusbIsr;
static EVT_WDF_INTERRUPT_DPC UrsMusbDpc;
static EVT_URS_DEVICE_FILTER_RESOURCE_REQUIREMENTS UrsMusbFilterResources;
static EVT_URS_SET_ROLE UrsMusbSetRole;
static EVT_WDF_DEVICE_PREPARE_HARDWARE UrsMusbPrepare;
static EVT_WDF_DEVICE_RELEASE_HARDWARE UrsMusbRelease;
static EVT_WDF_DEVICE_D0_ENTRY UrsMusbD0Entry;
static EVT_WDF_DEVICE_D0_EXIT UrsMusbD0Exit;
static EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL UrsMusbIoControl;

static BOOLEAN UrsMusbIsr(_In_ WDFINTERRUPT Interrupt, _In_ ULONG MessageID)
{
    UNREFERENCED_PARAMETER(MessageID);
    MUSB_URS_CTX *u = MusbUrsCtx(WdfInterruptGetDevice(Interrupt));
    if (!u || !u->Mapped) return FALSE;

    SUNXI_MUSB_HW_IO io = MusbMakeIo(&u->Mmio);
    if (SunxiMusbHwAckIscr(&io) == 0u) return FALSE;
    WdfInterruptQueueDpcForIsr(Interrupt);
    return TRUE;
}

static VOID UrsMusbDpc(_In_ WDFINTERRUPT Interrupt, _In_ WDFOBJECT AssociatedObject)
{
    UNREFERENCED_PARAMETER(Interrupt);
    MUSB_URS_CTX *u = MusbUrsCtx(AssociatedObject);
    if (!u || !u->Mapped) return;

    SUNXI_MUSB_HW_IO io = MusbMakeIo(&u->Mmio);
    SUNXI_MUSB_ROLE_STATUS rs;
    SunxiMusbHwSenseRole(&io, &rs);

    if (rs.DetectedRole == SunxiMusbRoleHost) {
        UrsReportHardwareEvent(u->Device, UrsHardwareEventIdGround);
    } else if (rs.DetectedRole == SunxiMusbRoleDevice) {
        UrsReportHardwareEvent(u->Device, UrsHardwareEventIdFloat);
    } else {
        UrsReportHardwareEvent(u->Device, UrsHardwareEventDetach);
    }
}

static NTSTATUS UrsMusbFilterResources(
    _In_ WDFDEVICE Device,
    _In_ WDFIORESREQLIST IoResourceRequirementsList,
    _In_ URSIORESLIST HostRoleResources,
    _In_ URSIORESLIST FunctionRoleResources)
{
    UNREFERENCED_PARAMETER(Device);
    if (!IoResourceRequirementsList || WdfIoResourceRequirementsListGetCount(IoResourceRequirementsList) == 0u) {
        return STATUS_SUCCESS;
    }

    WDFIORESLIST list = WdfIoResourceRequirementsListGetIoResList(IoResourceRequirementsList, 0u);
    ULONG count = WdfIoResourceListGetCount(list);
    for (ULONG i = 0u; i < count; ++i) {
        PIO_RESOURCE_DESCRIPTOR desc = WdfIoResourceListGetDescriptor(list, i);
        if (!desc) continue;
        if (desc->Type == CmResourceTypeMemory || desc->Type == CmResourceTypeInterrupt) {
            NTSTATUS st = UrsIoResourceListAppendDescriptor(HostRoleResources, desc);
            if (!NT_SUCCESS(st)) return st;
            st = UrsIoResourceListAppendDescriptor(FunctionRoleResources, desc);
            if (!NT_SUCCESS(st)) return st;
        }
    }
    return STATUS_SUCCESS;
}

static NTSTATUS UrsMusbSetRole(_In_ WDFDEVICE Device, _In_ URS_ROLE Role)
{
    MUSB_URS_CTX *u = MusbUrsCtx(Device);
    if (!u) return STATUS_INVALID_DEVICE_STATE;

    if (u->Mapped) {
        SUNXI_MUSB_HW_IO io = MusbMakeIo(&u->Mmio);
        if (Role == UrsRoleHost) {
            SunxiMusbHwSetRole(&io, SunxiMusbRoleHost, true);
        } else if (Role == UrsRoleFunction) {
            SunxiMusbHwSetRole(&io, SunxiMusbRoleDevice, true);
        } else {
            SunxiMusbHwSetRole(&io, SunxiMusbRoleNone, false);
        }
    }

    u->CurrentRole = Role;
    InterlockedIncrement(&u->RoleSwitches);
    return STATUS_SUCCESS;
}

static NTSTATUS UrsMusbPrepare(_In_ WDFDEVICE Device, _In_ WDFCMRESLIST Raw, _In_ WDFCMRESLIST Translated)
{
    UNREFERENCED_PARAMETER(Raw);
    MUSB_URS_CTX *u = MusbUrsCtx(Device);
    PCM_PARTIAL_RESOURCE_DESCRIPTOR mem = SunxiResource(Translated, CmResourceTypeMemory, 0, 0);
    if (mem && mem->u.Memory.Length >= SUNXI_MUSB_MIN_MMIO_BYTES) {
        u->Mmio.Regs = (PUCHAR)MmMapIoSpaceEx(mem->u.Memory.Start, mem->u.Memory.Length, PAGE_READWRITE | PAGE_NOCACHE);
        if (!u->Mmio.Regs) return STATUS_INSUFFICIENT_RESOURCES;
        u->Mmio.RegBytes = mem->u.Memory.Length;
        u->Mapped = TRUE;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS UrsMusbRelease(_In_ WDFDEVICE Device, _In_ WDFCMRESLIST Translated)
{
    UNREFERENCED_PARAMETER(Translated);
    MUSB_URS_CTX *u = MusbUrsCtx(Device);
    if (u->Mapped && u->Mmio.Regs) {
        SUNXI_MUSB_HW_IO io = MusbMakeIo(&u->Mmio);
        SunxiMusbHwQuiesce(&io);
        MmUnmapIoSpace(u->Mmio.Regs, u->Mmio.RegBytes);
        u->Mmio.Regs = NULL;
        u->Mmio.RegBytes = 0u;
        u->Mapped = FALSE;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS UrsMusbD0Entry(_In_ WDFDEVICE Device, _In_ WDF_POWER_DEVICE_STATE Prev)
{
    UNREFERENCED_PARAMETER(Prev);
    MUSB_URS_CTX *u = MusbUrsCtx(Device);
    if (u->Mapped) {
        SUNXI_MUSB_HW_IO io = MusbMakeIo(&u->Mmio);
        SUNXI_MUSB_ROLE_STATUS rs;
        SunxiMusbHwSenseRole(&io, &rs);
        if (rs.DetectedRole == SunxiMusbRoleHost) {
            UrsReportHardwareEvent(Device, UrsHardwareEventIdGround);
        } else if (rs.DetectedRole == SunxiMusbRoleDevice) {
            UrsReportHardwareEvent(Device, UrsHardwareEventIdFloat);
        } else {
            UrsReportHardwareEvent(Device, UrsHardwareEventDetach);
        }
    }
    return STATUS_SUCCESS;
}

static NTSTATUS UrsMusbD0Exit(_In_ WDFDEVICE Device, _In_ WDF_POWER_DEVICE_STATE Target)
{
    UNREFERENCED_PARAMETER(Target);
    MUSB_URS_CTX *u = MusbUrsCtx(Device);
    UrsReportHardwareEvent(Device, UrsHardwareEventDetach);
    if (u->Mapped) {
        SUNXI_MUSB_HW_IO io = MusbMakeIo(&u->Mmio);
        SunxiMusbHwQuiesce(&io);
    }
    return STATUS_SUCCESS;
}

static VOID UrsMusbIoControl(
    _In_ WDFQUEUE Queue,
    _In_ WDFREQUEST Request,
    _In_ size_t OutputBufferLength,
    _In_ size_t InputBufferLength,
    _In_ ULONG IoControlCode)
{
    UNREFERENCED_PARAMETER(OutputBufferLength);
    UNREFERENCED_PARAMETER(InputBufferLength);
    MUSB_URS_CTX *u = MusbUrsCtx(WdfIoQueueGetDevice(Queue));
    NTSTATUS st = STATUS_INVALID_DEVICE_REQUEST;
    SIZE_T info = 0u;

    if (IoControlCode == IOCTL_SUNXI_MUSB_QUERY_ROLE) {
        SUNXI_MUSB_ROLE_INFO_OUT *out = NULL;
        st = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out), (PVOID *)&out, NULL);
        if (NT_SUCCESS(st)) {
            RtlZeroMemory(out, sizeof(*out));
            out->CurrentRole = (ULONG)u->CurrentRole;
            out->RoleSwitches = (ULONG)InterlockedCompareExchange(&u->RoleSwitches, 0, 0);
            if (u->Mapped) {
                SUNXI_MUSB_HW_IO io = MusbMakeIo(&u->Mmio);
                SUNXI_MUSB_ROLE_STATUS rs;
                SunxiMusbHwSenseRole(&io, &rs);
                out->DetectedRole = (ULONG)rs.DetectedRole;
                out->RawIscr = rs.RawIscr;
                out->IdGrounded = rs.IdGrounded ? 1u : 0u;
                out->VbusValid = rs.VbusValid ? 1u : 0u;
            }
            info = sizeof(*out);
        }
    } else if (IoControlCode == IOCTL_SUNXI_MUSB_SET_ROLE) {
        ULONG *roleIn = NULL;
        st = WdfRequestRetrieveInputBuffer(Request, sizeof(*roleIn), (PVOID *)&roleIn, NULL);
        if (NT_SUCCESS(st)) {
            if (*roleIn == (ULONG)SunxiMusbRoleHost) {
                UrsReportHardwareEvent(u->Device, UrsHardwareEventIdGround);
            } else if (*roleIn == (ULONG)SunxiMusbRoleDevice) {
                UrsReportHardwareEvent(u->Device, UrsHardwareEventIdFloat);
            } else if (*roleIn == (ULONG)SunxiMusbRoleNone) {
                UrsReportHardwareEvent(u->Device, UrsHardwareEventDetach);
            } else {
                st = STATUS_INVALID_PARAMETER;
            }
        }
    }

    WdfRequestCompleteWithInformation(Request, st, info);
}

NTSTATUS MusbAddUrsDualRole(_In_ WDFDRIVER Driver, _Inout_ PWDFDEVICE_INIT DeviceInit)
{
    UNREFERENCED_PARAMETER(Driver);

    NTSTATUS st = UrsDeviceInitInitialize(DeviceInit);
    if (!NT_SUCCESS(st)) return st;

    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = UrsMusbPrepare;
    pnp.EvtDeviceReleaseHardware = UrsMusbRelease;
    pnp.EvtDeviceD0Entry = UrsMusbD0Entry;
    pnp.EvtDeviceD0Exit = UrsMusbD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnp);

    WDF_OBJECT_ATTRIBUTES attr;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, MUSB_URS_CTX);
    WDFDEVICE device = NULL;
    st = WdfDeviceCreate(&DeviceInit, &attr, &device);
    if (!NT_SUCCESS(st)) return st;

    MUSB_URS_CTX *u = MusbUrsCtx(device);
    RtlZeroMemory(u, sizeof(*u));
    u->Device = device;
    u->CurrentRole = UrsRoleNone;

    URS_CONFIG ucfg;
    URS_CONFIG_INIT(&ucfg, UrsHostInterfaceTypeOther, UrsMusbFilterResources);
    ucfg.EvtUrsSetRole = UrsMusbSetRole;
    st = UrsDeviceInitialize(device, &ucfg);
    if (!NT_SUCCESS(st)) return st;

    UrsSetHardwareEventSupport(device, TRUE);

    WDF_INTERRUPT_CONFIG icfg;
    WDF_INTERRUPT_CONFIG_INIT(&icfg, UrsMusbIsr, UrsMusbDpc);
    (void)WdfInterruptCreate(device, &icfg, WDF_NO_OBJECT_ATTRIBUTES, &u->Interrupt);

    WDF_IO_QUEUE_CONFIG qcfg;
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&qcfg, WdfIoQueueDispatchSequential);
    qcfg.EvtIoDeviceControl = UrsMusbIoControl;
    st = WdfIoQueueCreate(device, &qcfg, WDF_NO_OBJECT_ATTRIBUTES, WDF_NO_HANDLE);
    if (!NT_SUCCESS(st)) return st;

    return WdfDeviceCreateDeviceInterface(device, &GUID_DEVINTERFACE_SUNXI_MUSB_OTG, NULL);
}

/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <ntddk.h>
#include <initguid.h>
#include <wdf.h>
#include <Urscx.h>
#include "role_model.h"

/* {E330B101-3300-4E12-8B33-557200000330} */
DEFINE_GUID(GUID_DEVINTERFACE_SUNXI_USB_ROLE,
    0xe330b101, 0x3300, 0x4e12, 0x8b, 0x33, 0x55, 0x72, 0x00, 0x00, 0x03, 0x30);

#define FILE_DEVICE_SUNXI_URS          0x802Du
#define IOCTL_SUNXI_USB_ROLE_QUERY     CTL_CODE(FILE_DEVICE_SUNXI_URS, 0x800, METHOD_BUFFERED, FILE_READ_ACCESS)
#define IOCTL_SUNXI_USB_ROLE_OVERRIDE  CTL_CODE(FILE_DEVICE_SUNXI_URS, 0x801, METHOD_BUFFERED, FILE_WRITE_ACCESS)

typedef struct _SUNXI_USB_ROLE_STATUS_OUT {
    ULONG CurrentRole; /* 0=None, 1=Host, 2=Function */
    ULONG RawIscr;
    ULONG IdPinHigh;
    ULONG VbusValid;
    ULONG RoleChanges;
} SUNXI_USB_ROLE_STATUS_OUT;

/* Allwinner sun60iw2 USB0 PHY OTG control register (offset 0x00 in PHY/OTG window) */
#define SUNXI_USB_ISCR                 0x000u
#define SUNXI_USB_ISCR_VBUS_CHANGE     (1u << 6)
#define SUNXI_USB_ISCR_ID_CHANGE       (1u << 5)
#define SUNXI_USB_ISCR_DPDM_CHANGE     (1u << 4)
#define SUNXI_USB_ISCR_IRQ_MASK        (SUNXI_USB_ISCR_VBUS_CHANGE | SUNXI_USB_ISCR_ID_CHANGE | SUNXI_USB_ISCR_DPDM_CHANGE)
#define SUNXI_USB_ISCR_FORCE_ID_SHIFT  14u
#define SUNXI_USB_ISCR_FORCE_ID_MASK   (0x3u << 14)
#define SUNXI_USB_ISCR_FORCE_ID_LOW    (0x2u << 14) /* Host */
#define SUNXI_USB_ISCR_FORCE_ID_HIGH   (0x3u << 14) /* Device */
#define SUNXI_USB_ISCR_FORCE_VBUS_SHIFT 12u
#define SUNXI_USB_ISCR_FORCE_VBUS_MASK (0x3u << 12)
#define SUNXI_USB_ISCR_FORCE_VBUS_LOW  (0x2u << 12)
#define SUNXI_USB_ISCR_FORCE_VBUS_HIGH (0x3u << 12)
#define SUNXI_USB_ISCR_DPDM_PULLUP_EN  (1u << 16)
#define SUNXI_USB_ISCR_ID_PULLUP_EN    (1u << 17)
#define SUNXI_USB_ISCR_VBUS_VALID_SRC  (0x3u << 10)
#define SUNXI_USB_ISCR_ID_STAT         (1u << 31) /* 0=Ground(Host), 1=Float(Device) */
#define SUNXI_USB_ISCR_VBUS_STAT       (1u << 30) /* 1=VBUS valid */

typedef struct _SUNXI_ROLE_CTX {
    WDFDEVICE Device;
    WDFINTERRUPT Interrupt;
    PUCHAR Regs;
    SIZE_T RegBytes;
    struct role_state State;
    struct role_contract Contract;
    URS_ROLE CurrentUrsRole;
    volatile LONG RoleChanges;
    BOOLEAN Mapped;
} SUNXI_ROLE_CTX;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(SUNXI_ROLE_CTX, RoleCtx)

static bool RoleSourceCb(void *ctx, bool on)
{
    SUNXI_ROLE_CTX *r = (SUNXI_ROLE_CTX *)ctx;
    if (!r || !r->Mapped || !r->Regs) return true;
    ULONG v = READ_REGISTER_ULONG((volatile ULONG *)(r->Regs + SUNXI_USB_ISCR));
    v &= ~(SUNXI_USB_ISCR_FORCE_VBUS_MASK | SUNXI_USB_ISCR_IRQ_MASK);
    v |= on ? SUNXI_USB_ISCR_FORCE_VBUS_HIGH : SUNXI_USB_ISCR_FORCE_VBUS_LOW;
    WRITE_REGISTER_ULONG((volatile ULONG *)(r->Regs + SUNXI_USB_ISCR), v);
    return true;
}

static bool RoleSwitchCb(void *ctx, enum role target)
{
    SUNXI_ROLE_CTX *r = (SUNXI_ROLE_CTX *)ctx;
    if (!r || !r->Mapped || !r->Regs) return true;
    ULONG v = READ_REGISTER_ULONG((volatile ULONG *)(r->Regs + SUNXI_USB_ISCR));
    v &= ~(SUNXI_USB_ISCR_FORCE_ID_MASK | SUNXI_USB_ISCR_FORCE_VBUS_MASK | SUNXI_USB_ISCR_IRQ_MASK);
    if (target == ROLE_HOST) {
        v |= SUNXI_USB_ISCR_FORCE_ID_LOW | SUNXI_USB_ISCR_FORCE_VBUS_HIGH |
             SUNXI_USB_ISCR_DPDM_PULLUP_EN | SUNXI_USB_ISCR_ID_PULLUP_EN;
    } else if (target == ROLE_DEVICE) {
        v |= SUNXI_USB_ISCR_FORCE_ID_HIGH | SUNXI_USB_ISCR_FORCE_VBUS_HIGH |
             SUNXI_USB_ISCR_DPDM_PULLUP_EN | SUNXI_USB_ISCR_ID_PULLUP_EN;
    } else {
        v |= SUNXI_USB_ISCR_FORCE_ID_HIGH | SUNXI_USB_ISCR_FORCE_VBUS_LOW;
    }
    WRITE_REGISTER_ULONG((volatile ULONG *)(r->Regs + SUNXI_USB_ISCR), v);
    return true;
}

static bool RoleConfirmCb(void *ctx, enum role target)
{
    SUNXI_ROLE_CTX *r = (SUNXI_ROLE_CTX *)ctx;
    if (!r || !r->Mapped || !r->Regs) return true;
    ULONG v = READ_REGISTER_ULONG((volatile ULONG *)(r->Regs + SUNXI_USB_ISCR));
    if (target == ROLE_HOST) {
        return (v & SUNXI_USB_ISCR_FORCE_ID_MASK) == SUNXI_USB_ISCR_FORCE_ID_LOW;
    }
    if (target == ROLE_DEVICE) {
        return (v & SUNXI_USB_ISCR_FORCE_ID_MASK) == SUNXI_USB_ISCR_FORCE_ID_HIGH;
    }
    return true;
}

static EVT_WDF_INTERRUPT_ISR RoleIsr;
static EVT_WDF_INTERRUPT_DPC RoleDpc;

static BOOLEAN RoleIsr(_In_ WDFINTERRUPT Interrupt, _In_ ULONG MessageID)
{
    UNREFERENCED_PARAMETER(MessageID);
    SUNXI_ROLE_CTX *r = RoleCtx(WdfInterruptGetDevice(Interrupt));
    if (!r || !r->Mapped || !r->Regs) return FALSE;
    ULONG v = READ_REGISTER_ULONG((volatile ULONG *)(r->Regs + SUNXI_USB_ISCR));
    if ((v & SUNXI_USB_ISCR_IRQ_MASK) == 0u) return FALSE;
    WRITE_REGISTER_ULONG((volatile ULONG *)(r->Regs + SUNXI_USB_ISCR), v); /* W1C change flags */
    WdfInterruptQueueDpcForIsr(Interrupt);
    return TRUE;
}

static VOID RoleDpc(_In_ WDFINTERRUPT Interrupt, _In_ WDFOBJECT AssociatedObject)
{
    UNREFERENCED_PARAMETER(Interrupt);
    SUNXI_ROLE_CTX *r = RoleCtx(AssociatedObject);
    if (!r || !r->Mapped || !r->Regs) return;
    ULONG v = READ_REGISTER_ULONG((volatile ULONG *)(r->Regs + SUNXI_USB_ISCR));
    if ((v & SUNXI_USB_ISCR_ID_STAT) == 0u) {
        UrsReportHardwareEvent(r->Device, UrsHardwareEventIdGround);
    } else if (v & SUNXI_USB_ISCR_VBUS_STAT) {
        UrsReportHardwareEvent(r->Device, UrsHardwareEventIdFloat);
    } else {
        UrsReportHardwareEvent(r->Device, UrsHardwareEventNone);
    }
}

static EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL RoleIoControl;

static VOID RoleIoControl(
    _In_ WDFQUEUE Queue,
    _In_ WDFREQUEST Request,
    _In_ size_t OutputBufferLength,
    _In_ size_t InputBufferLength,
    _In_ ULONG IoControlCode)
{
    UNREFERENCED_PARAMETER(OutputBufferLength);
    UNREFERENCED_PARAMETER(InputBufferLength);
    SUNXI_ROLE_CTX *r = RoleCtx(WdfIoQueueGetDevice(Queue));
    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    SIZE_T info = 0u;

    if (IoControlCode == IOCTL_SUNXI_USB_ROLE_QUERY) {
        SUNXI_USB_ROLE_STATUS_OUT *out = NULL;
        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out), (PVOID *)&out, NULL);
        if (NT_SUCCESS(status)) {
            ULONG raw = (r->Mapped && r->Regs)
                ? READ_REGISTER_ULONG((volatile ULONG *)(r->Regs + SUNXI_USB_ISCR)) : 0u;
            out->CurrentRole = (ULONG)r->CurrentUrsRole;
            out->RawIscr = raw;
            out->IdPinHigh = (raw & SUNXI_USB_ISCR_ID_STAT) ? 1u : 0u;
            out->VbusValid = (raw & SUNXI_USB_ISCR_VBUS_STAT) ? 1u : 0u;
            out->RoleChanges = (ULONG)InterlockedCompareExchange(&r->RoleChanges, 0, 0);
            info = sizeof(*out);
        }
    } else if (IoControlCode == IOCTL_SUNXI_USB_ROLE_OVERRIDE) {
        PULONG desired = NULL;
        status = WdfRequestRetrieveInputBuffer(Request, sizeof(ULONG), (PVOID *)&desired, NULL);
        if (NT_SUCCESS(status)) {
            if (*desired == 1u) {
                UrsReportHardwareEvent(r->Device, UrsHardwareEventIdGround);
            } else if (*desired == 2u) {
                UrsReportHardwareEvent(r->Device, UrsHardwareEventIdFloat);
            } else if (*desired == 0u) {
                UrsReportHardwareEvent(r->Device, UrsHardwareEventNone);
            } else {
                status = STATUS_INVALID_PARAMETER;
            }
        }
    }

    WdfRequestCompleteWithInformation(Request, status, info);
}

DRIVER_INITIALIZE DriverEntry;
static EVT_WDF_DRIVER_DEVICE_ADD RoleAdd;
static EVT_WDF_DEVICE_PREPARE_HARDWARE RolePrepare;
static EVT_WDF_DEVICE_RELEASE_HARDWARE RoleRelease;
static EVT_WDF_DEVICE_D0_ENTRY RoleD0Entry;
static EVT_WDF_DEVICE_D0_EXIT RoleD0Exit;
static EVT_URS_SET_ROLE RoleSet;
static EVT_URS_DEVICE_FILTER_RESOURCE_REQUIREMENTS RoleFilter;

_Use_decl_annotations_
static NTSTATUS RoleFilter(
    WDFDEVICE device,
    WDFIORESREQLIST requirements,
    URSIORESLIST host,
    URSIORESLIST function)
{
    UNREFERENCED_PARAMETER(device);
    if (!requirements || WdfIoResourceRequirementsListGetCount(requirements) == 0u) {
        return STATUS_SUCCESS;
    }

    WDFIORESLIST resList = WdfIoResourceRequirementsListGetIoResList(requirements, 0);
    ULONG count = WdfIoResourceListGetCount(resList);
    ULONG memIdx = 0u;
    ULONG irqIdx = 0u;

    for (ULONG i = 0; i < count; ++i) {
        PIO_RESOURCE_DESCRIPTOR desc = WdfIoResourceListGetDescriptor(resList, i);
        if (!desc) continue;
        if (desc->Type == CmResourceTypeMemory) {
            if (memIdx == 0u) {
                NTSTATUS st = UrsIoResourceListAppendDescriptor(host, desc);
                if (!NT_SUCCESS(st)) return st;
            } else if (memIdx == 1u) {
                NTSTATUS st = UrsIoResourceListAppendDescriptor(function, desc);
                if (!NT_SUCCESS(st)) return st;
            }
            ++memIdx;
        } else if (desc->Type == CmResourceTypeInterrupt) {
            if (irqIdx == 0u) {
                NTSTATUS st = UrsIoResourceListAppendDescriptor(host, desc);
                if (!NT_SUCCESS(st)) return st;
            } else if (irqIdx == 1u) {
                NTSTATUS st = UrsIoResourceListAppendDescriptor(function, desc);
                if (!NT_SUCCESS(st)) return st;
            }
            ++irqIdx;
        }
    }
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS RoleSet(WDFDEVICE device, URS_ROLE role)
{
    SUNXI_ROLE_CTX *r = RoleCtx(device);
    enum role target = ROLE_DETACHED;
    if (role == UrsRoleHost) target = ROLE_HOST;
    else if (role == UrsRoleFunction) target = ROLE_DEVICE;
    else if (role == UrsRoleNone) target = ROLE_DETACHED;
    else return STATUS_INVALID_PARAMETER;

    struct role_io io = { r, RoleSourceCb, RoleSwitchCb, RoleConfirmCb };
    if (!role_transition(&r->State, &r->Contract, &io, target)) {
        return STATUS_DEVICE_NOT_READY;
    }
    r->CurrentUrsRole = role;
    InterlockedIncrement(&r->RoleChanges);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS RolePrepare(WDFDEVICE device, WDFCMRESLIST raw, WDFCMRESLIST translated)
{
    UNREFERENCED_PARAMETER(raw);
    SUNXI_ROLE_CTX *r = RoleCtx(device);
    ULONG count = translated ? WdfCmResourceListGetCount(translated) : 0u;
    PCM_PARTIAL_RESOURCE_DESCRIPTOR phyMem = NULL;

    for (ULONG i = 0; i < count; ++i) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR d = WdfCmResourceListGetDescriptor(translated, i);
        if (d && d->Type == CmResourceTypeMemory && d->u.Memory.Length >= 4u) {
            phyMem = d;
        }
    }

    if (phyMem) {
        r->Regs = (PUCHAR)MmMapIoSpaceEx(phyMem->u.Memory.Start, phyMem->u.Memory.Length, PAGE_READWRITE | PAGE_NOCACHE);
        if (!r->Regs) return STATUS_INSUFFICIENT_RESOURCES;
        r->RegBytes = phyMem->u.Memory.Length;
        r->Mapped = TRUE;
    }

    r->Contract.released = true;
    r->Contract.id_valid = true;
    r->Contract.vbus_owned = true;
    r->Contract.external_vbus_absent = true;
    r->Contract.dbg_reserved = false;
    r->Contract.tcpc_owned = false;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS RoleRelease(WDFDEVICE device, WDFCMRESLIST translated)
{
    UNREFERENCED_PARAMETER(translated);
    SUNXI_ROLE_CTX *r = RoleCtx(device);
    if (r->Mapped && r->Regs) {
        MmUnmapIoSpace(r->Regs, r->RegBytes);
        r->Regs = NULL;
        r->RegBytes = 0u;
        r->Mapped = FALSE;
    }
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS RoleD0Entry(WDFDEVICE device, WDF_POWER_DEVICE_STATE previous)
{
    UNREFERENCED_PARAMETER(previous);
    SUNXI_ROLE_CTX *r = RoleCtx(device);
    if (r->Mapped && r->Regs) {
        ULONG v = READ_REGISTER_ULONG((volatile ULONG *)(r->Regs + SUNXI_USB_ISCR));
        if ((v & SUNXI_USB_ISCR_ID_STAT) != 0u && (v & SUNXI_USB_ISCR_VBUS_STAT) != 0u) {
            UrsReportHardwareEvent(device, UrsHardwareEventIdFloat);
            r->CurrentUrsRole = UrsRoleFunction;
            return STATUS_SUCCESS;
        }
    }
    UrsReportHardwareEvent(device, UrsHardwareEventIdGround);
    r->CurrentUrsRole = UrsRoleHost;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS RoleD0Exit(WDFDEVICE device, WDF_POWER_DEVICE_STATE target)
{
    UNREFERENCED_PARAMETER(target);
    SUNXI_ROLE_CTX *r = RoleCtx(device);
    if (r->Mapped && r->Regs) {
        struct role_io io = { r, RoleSourceCb, RoleSwitchCb, RoleConfirmCb };
        (void)role_transition(&r->State, &r->Contract, &io, ROLE_DETACHED);
    }
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS RoleAdd(WDFDRIVER driver, PWDFDEVICE_INIT init)
{
    WDF_PNPPOWER_EVENT_CALLBACKS callbacks;
    WDF_OBJECT_ATTRIBUTES attributes;
    WDFDEVICE device;
    URS_CONFIG config;
    NTSTATUS status;
    UNREFERENCED_PARAMETER(driver);

    status = UrsDeviceInitInitialize(init);
    if (!NT_SUCCESS(status)) return status;

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&callbacks);
    callbacks.EvtDevicePrepareHardware = RolePrepare;
    callbacks.EvtDeviceReleaseHardware = RoleRelease;
    callbacks.EvtDeviceD0Entry = RoleD0Entry;
    callbacks.EvtDeviceD0Exit = RoleD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(init, &callbacks);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, SUNXI_ROLE_CTX);
    status = WdfDeviceCreate(&init, &attributes, &device);
    if (!NT_SUCCESS(status)) return status;

    SUNXI_ROLE_CTX *r = RoleCtx(device);
    RtlZeroMemory(r, sizeof(*r));
    r->Device = device;

    WDF_INTERRUPT_CONFIG icfg;
    WDF_INTERRUPT_CONFIG_INIT(&icfg, RoleIsr, RoleDpc);
    (void)WdfInterruptCreate(device, &icfg, WDF_NO_OBJECT_ATTRIBUTES, &r->Interrupt);

    WDF_IO_QUEUE_CONFIG qcfg;
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&qcfg, WdfIoQueueDispatchSequential);
    qcfg.EvtIoDeviceControl = RoleIoControl;
    (void)WdfIoQueueCreate(device, &qcfg, WDF_NO_OBJECT_ATTRIBUTES, WDF_NO_HANDLE);
    (void)WdfDeviceCreateDeviceInterface(device, &GUID_DEVINTERFACE_SUNXI_USB_ROLE, NULL);

    URS_CONFIG_INIT(&config, UrsHostInterfaceTypeXhci, RoleFilter);
    config.EvtUrsSetRole = RoleSet;
    return UrsDeviceInitialize(device, &config);
}

NTSTATUS DriverEntry(PDRIVER_OBJECT driver, PUNICODE_STRING path)
{
    WDF_DRIVER_CONFIG config;
    WDF_DRIVER_CONFIG_INIT(&config, RoleAdd);
    return WdfDriverCreate(driver, path, WDF_NO_OBJECT_ATTRIBUTES, &config, WDF_NO_HANDLE);
}

/* SPDX-License-Identifier: MIT */
#include "Driver.h"
#include "sunxi_dp_alt_interface.h"   /* after initguid.h (Driver.h): GUID storage lives here only */
#include "DpAlt.h"

namespace {

constexpr USHORT kSvidDisplayPort = 0xFF01u;
constexpr ULONG kMaxCallbacks = 2u;

struct DPALT_CALLBACK {
    PFN_SUNXI_DP_ALT_CALLBACK Callback;
    PVOID Context;
};

struct DPALT_CONTEXT {
    WDFSPINLOCK StateLock;          /* State, Cc2, Entered: any IRQL <= DISPATCH */
    SUNXI_DP_ALT_STATE State;
    BOOLEAN Cc2;
    BOOLEAN Entered;                /* DisplayPort mode entered (SVID 0xFF01) */
    WDFWAITLOCK CallbackLock;       /* passive: Callbacks, and held while they run */
    DPALT_CALLBACK Callbacks[kMaxCallbacks];
    WDFWORKITEM Notify;
};

} // namespace

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(DPALT_CONTEXT, DpAltGetContext)

namespace {

VOID SafeStateLocked(DPALT_CONTEXT *c)
{
    c->State.Orientation = SunxiDpAltOrientationNone;
    c->State.PinAssignment = SunxiDpAltPinNone;
    c->State.HpdHigh = FALSE;
    c->State.HpdIrq = FALSE;
    c->State.MultiFunction = FALSE;
}

SUNXI_DP_ALT_ORIENTATION OrientationLocked(const DPALT_CONTEXT *c)
{
    return c->Cc2 ? SunxiDpAltOrientationReverse : SunxiDpAltOrientationNormal;
}

/* We are the DisplayPort source (DFP_D); UFP_D and the legacy A/B assignments are not driven. */
SUNXI_DP_ALT_PIN_ASSIGNMENT MapPin(UCMTCPCI_PORT_CONTROLLER_DISPLAYPORT_PIN_ASSIGNMENT p)
{
    switch (p) {
    case UcmTcpciPortControllerDFPDPinAssignmentC: return SunxiDpAltPinC;
    case UcmTcpciPortControllerDFPDPinAssignmentD: return SunxiDpAltPinD;
    case UcmTcpciPortControllerDFPDPinAssignmentE: return SunxiDpAltPinE;
    case UcmTcpciPortControllerDFPDPinAssignmentF: return SunxiDpAltPinF;
    default: return SunxiDpAltPinNone;
    }
}

BOOLEAN IsMultiFunction(SUNXI_DP_ALT_PIN_ASSIGNMENT p)
{
    return p == SunxiDpAltPinD || p == SunxiDpAltPinF;
}

EVT_WDF_WORKITEM DpAltNotifyWork;
VOID DpAltNotifyWork(_In_ WDFWORKITEM WorkItem)
{
    WDFDEVICE device = (WDFDEVICE)WdfWorkItemGetParentObject(WorkItem);
    DPALT_CONTEXT *c = DpAltGetContext(device);

    WdfWaitLockAcquire(c->CallbackLock, nullptr);
    WdfSpinLockAcquire(c->StateLock);
    SUNXI_DP_ALT_STATE snap = c->State;
    WdfSpinLockRelease(c->StateLock);
    for (ULONG i = 0u; i < kMaxCallbacks; ++i) {
        if (c->Callbacks[i].Callback) c->Callbacks[i].Callback(c->Callbacks[i].Context, &snap);
    }
    WdfWaitLockRelease(c->CallbackLock);
}

VOID Changed(DPALT_CONTEXT *c)
{
    WdfWorkItemEnqueue(c->Notify);
}

NTSTATUS IfGetState(_In_ PVOID Context, _Out_ SUNXI_DP_ALT_STATE *State)
{
    if (!Context || !State) return STATUS_INVALID_PARAMETER;
    DPALT_CONTEXT *c = DpAltGetContext(static_cast<WDFDEVICE>(Context));
    WdfSpinLockAcquire(c->StateLock);
    *State = c->State;
    WdfSpinLockRelease(c->StateLock);
    return STATUS_SUCCESS;
}

NTSTATUS IfRegisterCallback(_In_ PVOID Context, _In_ PFN_SUNXI_DP_ALT_CALLBACK Callback, _In_ PVOID CallbackContext)
{
    if (!Context || !Callback || KeGetCurrentIrql() != PASSIVE_LEVEL) return STATUS_INVALID_PARAMETER;
    DPALT_CONTEXT *c = DpAltGetContext(static_cast<WDFDEVICE>(Context));
    NTSTATUS s = STATUS_INSUFFICIENT_RESOURCES;
    WdfWaitLockAcquire(c->CallbackLock, nullptr);
    for (ULONG i = 0u; i < kMaxCallbacks; ++i) {
        if (!c->Callbacks[i].Callback) {
            c->Callbacks[i].Callback = Callback;
            c->Callbacks[i].Context = CallbackContext;
            s = STATUS_SUCCESS;
            break;
        }
    }
    WdfWaitLockRelease(c->CallbackLock);
    /* The new consumer gets the current state once, like every later change. */
    if (NT_SUCCESS(s)) Changed(c);
    return s;
}

/* Returns once no call of this callback is running (CallbackLock is held around them). */
VOID IfUnregisterCallback(_In_ PVOID Context, _In_ PFN_SUNXI_DP_ALT_CALLBACK Callback, _In_ PVOID CallbackContext)
{
    if (!Context || KeGetCurrentIrql() != PASSIVE_LEVEL) return;
    DPALT_CONTEXT *c = DpAltGetContext(static_cast<WDFDEVICE>(Context));
    WdfWaitLockAcquire(c->CallbackLock, nullptr);
    for (ULONG i = 0u; i < kMaxCallbacks; ++i) {
        if (c->Callbacks[i].Callback == Callback && c->Callbacks[i].Context == CallbackContext) {
            c->Callbacks[i].Callback = nullptr;
            c->Callbacks[i].Context = nullptr;
        }
    }
    WdfWaitLockRelease(c->CallbackLock);
}

} // namespace

NTSTATUS DpAltCreate(_In_ WDFDEVICE Device)
{
    WDF_OBJECT_ATTRIBUTES attr;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, DPALT_CONTEXT);
    DPALT_CONTEXT *c = nullptr;
    NTSTATUS s = WdfObjectAllocateContext(Device, &attr, reinterpret_cast<PVOID*>(&c));
    if (!NT_SUCCESS(s)) return s;
    RtlZeroMemory(c, sizeof(*c));
    c->State.Size = sizeof(c->State);
    SafeStateLocked(c);

    WDF_OBJECT_ATTRIBUTES_INIT(&attr);
    attr.ParentObject = Device;
    s = WdfSpinLockCreate(&attr, &c->StateLock);
    if (!NT_SUCCESS(s)) return s;
    s = WdfWaitLockCreate(&attr, &c->CallbackLock);
    if (!NT_SUCCESS(s)) return s;

    WDF_WORKITEM_CONFIG wcfg;
    WDF_WORKITEM_CONFIG_INIT(&wcfg, DpAltNotifyWork);
    WDF_OBJECT_ATTRIBUTES_INIT(&attr);
    attr.ParentObject = Device;
    s = WdfWorkItemCreate(&wcfg, &attr, &c->Notify);
    if (!NT_SUCCESS(s)) return s;

    SUNXI_DP_ALT_INTERFACE iface;
    RtlZeroMemory(&iface, sizeof(iface));
    iface.Header.Size = sizeof(iface);
    iface.Header.Version = SUNXI_DP_ALT_INTERFACE_VERSION;
    iface.Header.Context = Device;
    iface.Header.InterfaceReference = WdfDeviceInterfaceReferenceNoOp;
    iface.Header.InterfaceDereference = WdfDeviceInterfaceDereferenceNoOp;
    iface.GetState = IfGetState;
    iface.RegisterCallback = IfRegisterCallback;
    iface.UnregisterCallback = IfUnregisterCallback;
    WDF_QUERY_INTERFACE_CONFIG qcfg;
    WDF_QUERY_INTERFACE_CONFIG_INIT(&qcfg, reinterpret_cast<PINTERFACE>(&iface), &GUID_SUNXI_DP_ALT_INTERFACE, nullptr);
    s = WdfDeviceAddQueryInterface(Device, &qcfg);
    if (!NT_SUCCESS(s)) return s;
    /* The display driver finds the provider by this device interface (dp_alt.cxx). */
    return WdfDeviceCreateDeviceInterface(Device, &GUID_SUNXI_DP_ALT_INTERFACE, nullptr);
}

VOID DpAltSetPlugOrientation(_In_ WDFDEVICE Device, _In_ BOOLEAN Cc2)
{
    DPALT_CONTEXT *c = DpAltGetContext(Device);
    BOOLEAN changed = FALSE;
    WdfSpinLockAcquire(c->StateLock);
    if (c->Cc2 != Cc2) {
        c->Cc2 = Cc2;
        if (c->Entered) {
            c->State.Orientation = OrientationLocked(c);
            changed = TRUE;
        }
    }
    WdfSpinLockRelease(c->StateLock);
    if (changed) Changed(c);
}

BOOLEAN DpAltIsIoctl(_In_ ULONG IoControlCode)
{
    switch (IoControlCode) {
    case IOCTL_UCMTCPCI_PORT_CONTROLLER_ALTERNATE_MODE_ENTERED:
    case IOCTL_UCMTCPCI_PORT_CONTROLLER_ALTERNATE_MODE_EXITED:
    case IOCTL_UCMTCPCI_PORT_CONTROLLER_DISPLAYPORT_CONFIGURED:
    case IOCTL_UCMTCPCI_PORT_CONTROLLER_DISPLAYPORT_HPD_STATUS_CHANGED:
    case IOCTL_UCMTCPCI_PORT_CONTROLLER_DISPLAYPORT_DISPLAY_OUT_STATUS_CHANGED:
        return TRUE;
    default:
        return FALSE;
    }
}

VOID DpAltHandleIoctl(_In_ WDFREQUEST Request, _In_ WDFDEVICE Device, _In_ ULONG IoControlCode)
{
    DPALT_CONTEXT *c = DpAltGetContext(Device);
    NTSTATUS s = STATUS_SUCCESS;
    BOOLEAN changed = FALSE;
    PVOID in = nullptr;
    size_t need = 0u;
    switch (IoControlCode) {
    case IOCTL_UCMTCPCI_PORT_CONTROLLER_ALTERNATE_MODE_ENTERED:
        need = sizeof(UCMTCPCI_PORT_CONTROLLER_ALTERNATE_MODE_ENTERED_IN_PARAMS); break;
    case IOCTL_UCMTCPCI_PORT_CONTROLLER_ALTERNATE_MODE_EXITED:
        need = sizeof(UCMTCPCI_PORT_CONTROLLER_ALTERNATE_MODE_EXITED_IN_PARAMS); break;
    case IOCTL_UCMTCPCI_PORT_CONTROLLER_DISPLAYPORT_CONFIGURED:
        need = sizeof(UCMTCPCI_PORT_CONTROLLER_DISPLAYPORT_CONFIGURED_IN_PARAMS); break;
    case IOCTL_UCMTCPCI_PORT_CONTROLLER_DISPLAYPORT_HPD_STATUS_CHANGED:
        need = sizeof(UCMTCPCI_PORT_CONTROLLER_DISPLAYPORT_HPD_STATUS_CHANGED_IN_PARAMS); break;
    default:
        need = sizeof(UCMTCPCI_PORT_CONTROLLER_DISPLAYPORT_DISPLAY_OUT_STATUS_CHANGED_IN_PARAMS); break;
    }
    s = WdfRequestRetrieveInputBuffer(Request, need, &in, nullptr);
    if (NT_SUCCESS(s)) {
        WdfSpinLockAcquire(c->StateLock);
        switch (IoControlCode) {
        case IOCTL_UCMTCPCI_PORT_CONTROLLER_ALTERNATE_MODE_ENTERED: {
            auto *p = static_cast<PUCMTCPCI_PORT_CONTROLLER_ALTERNATE_MODE_ENTERED_IN_PARAMS>(in);
            if (p->SVID == kSvidDisplayPort && !c->Entered) {
                /* Lanes stay in the safe state until DP Configure names a pin assignment. */
                c->Entered = TRUE;
                c->State.Orientation = OrientationLocked(c);
                c->State.PinAssignment = SunxiDpAltPinNone;
                changed = TRUE;
            }
            break;
        }
        case IOCTL_UCMTCPCI_PORT_CONTROLLER_ALTERNATE_MODE_EXITED: {
            auto *p = static_cast<PUCMTCPCI_PORT_CONTROLLER_ALTERNATE_MODE_EXITED_IN_PARAMS>(in);
            if (p->SVID == kSvidDisplayPort && c->Entered) {
                c->Entered = FALSE;
                SafeStateLocked(c);
                changed = TRUE;
            }
            break;
        }
        case IOCTL_UCMTCPCI_PORT_CONTROLLER_DISPLAYPORT_CONFIGURED: {
            auto *p = static_cast<PUCMTCPCI_PORT_CONTROLLER_DISPLAYPORT_CONFIGURED_IN_PARAMS>(in);
            c->Entered = TRUE;
            c->State.Orientation = OrientationLocked(c);
            c->State.PinAssignment = MapPin(p->PinAssignment);
            c->State.MultiFunction = IsMultiFunction(c->State.PinAssignment);
            changed = TRUE;
            break;
        }
        case IOCTL_UCMTCPCI_PORT_CONTROLLER_DISPLAYPORT_HPD_STATUS_CHANGED: {
            auto *p = static_cast<PUCMTCPCI_PORT_CONTROLLER_DISPLAYPORT_HPD_STATUS_CHANGED_IN_PARAMS>(in);
            const BOOLEAN high = (p->HPDStatus == UcmTcpciPortControllerHPDStatusHigh);
            if (c->State.HpdHigh != high) {
                c->State.HpdHigh = high;
                changed = TRUE;
            }
            break;
        }
        default: {
            auto *p = static_cast<PUCMTCPCI_PORT_CONTROLLER_DISPLAYPORT_DISPLAY_OUT_STATUS_CHANGED_IN_PARAMS>(in);
            if (p->DisplayOutStatus == UcmTcpciPortControllerDisplayOutStatusOn) {
                c->Entered = TRUE;
                c->State.Orientation = OrientationLocked(c);
                c->State.PinAssignment = MapPin(p->PinAssignment);
                c->State.MultiFunction = IsMultiFunction(c->State.PinAssignment);
            } else {
                c->State.PinAssignment = SunxiDpAltPinNone;
                c->State.MultiFunction = FALSE;
                c->State.HpdHigh = FALSE;
            }
            changed = TRUE;
            break;
        }
        }
        WdfSpinLockRelease(c->StateLock);
    }
    DeviceGetContext(Device)->IncomingRequest = WDF_NO_HANDLE;
    WdfRequestComplete(Request, s);
    if (changed) Changed(c);
}

VOID DpAltReset(_In_ WDFDEVICE Device)
{
    DPALT_CONTEXT *c = DpAltGetContext(Device);
    BOOLEAN changed;
    WdfSpinLockAcquire(c->StateLock);
    changed = c->Entered || c->State.PinAssignment != SunxiDpAltPinNone || c->State.HpdHigh;
    c->Entered = FALSE;
    SafeStateLocked(c);
    WdfSpinLockRelease(c->StateLock);
    if (changed) Changed(c);
}

/* SPDX-License-Identifier: MIT */
#include "Driver.h"
#include "sunxi_dp_alt_interface.h"   /* after initguid.h (Driver.h): GUID storage lives here only */
#include "DpAlt.h"

namespace {

static_assert(static_cast<int>(SunxiDpAltOrientationNone) == static_cast<int>(DpAltOrientationNone), "orientation ABI");
static_assert(static_cast<int>(SunxiDpAltOrientationNormal) == static_cast<int>(DpAltOrientationNormal), "orientation ABI");
static_assert(static_cast<int>(SunxiDpAltOrientationReverse) == static_cast<int>(DpAltOrientationReverse), "orientation ABI");
static_assert(static_cast<int>(SunxiDpAltPinNone) == static_cast<int>(DpAltPinNone), "pin ABI");
static_assert(static_cast<int>(SunxiDpAltPinC) == static_cast<int>(DpAltPinC), "pin ABI");
static_assert(static_cast<int>(SunxiDpAltPinD) == static_cast<int>(DpAltPinD), "pin ABI");
static_assert(static_cast<int>(SunxiDpAltPinE) == static_cast<int>(DpAltPinE), "pin ABI");
static_assert(static_cast<int>(SunxiDpAltPinF) == static_cast<int>(DpAltPinF), "pin ABI");

struct DPALT_CONTEXT {
    WDFSPINLOCK StateLock;          /* Sm: any IRQL <= DISPATCH */
    DPALT_STATE_MACHINE Sm;
    WDFWAITLOCK CallbackLock;       /* passive: CbTable, and held while callbacks run */
    DPALT_CB_TABLE CbTable;
    WDFWORKITEM Notify;
};

} // namespace

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(DPALT_CONTEXT, DpAltGetContext)

namespace {

VOID ExportStateLocked(const DPALT_CONTEXT *c, _Out_ SUNXI_DP_ALT_STATE *out)
{
    RtlZeroMemory(out, sizeof(*out));
    out->Size = sizeof(*out);
    out->Orientation = static_cast<SUNXI_DP_ALT_ORIENTATION>(c->Sm.State.Orientation);
    out->PinAssignment = static_cast<SUNXI_DP_ALT_PIN_ASSIGNMENT>(c->Sm.State.PinAssignment);
    out->HpdHigh = c->Sm.State.HpdHigh ? TRUE : FALSE;
    out->HpdIrq = c->Sm.State.HpdIrq ? TRUE : FALSE;
    out->MultiFunction = c->Sm.State.MultiFunction ? TRUE : FALSE;
}

/* We are the DisplayPort source (DFP_D); UFP_D and the legacy A/B assignments are not driven. */
DPALT_PIN MapPin(UCMTCPCI_PORT_CONTROLLER_DISPLAYPORT_PIN_ASSIGNMENT p)
{
    switch (p) {
    case UcmTcpciPortControllerDFPDPinAssignmentC: return DpAltPinC;
    case UcmTcpciPortControllerDFPDPinAssignmentD: return DpAltPinD;
    case UcmTcpciPortControllerDFPDPinAssignmentE: return DpAltPinE;
    case UcmTcpciPortControllerDFPDPinAssignmentF: return DpAltPinF;
    default: return DpAltPinNone;
    }
}

EVT_WDF_WORKITEM DpAltNotifyWork;
VOID DpAltNotifyWork(_In_ WDFWORKITEM WorkItem)
{
    WDFDEVICE device = (WDFDEVICE)WdfWorkItemGetParentObject(WorkItem);
    DPALT_CONTEXT *c = DpAltGetContext(device);

    WdfWaitLockAcquire(c->CallbackLock, nullptr);
    SUNXI_DP_ALT_STATE snap;
    WdfSpinLockAcquire(c->StateLock);
    ExportStateLocked(c, &snap);
    WdfSpinLockRelease(c->StateLock);
    for (ULONG i = 0u; i < DPALT_MAX_CALLBACKS; ++i) {
        auto cb = reinterpret_cast<PFN_SUNXI_DP_ALT_CALLBACK>(c->CbTable.Slots[i].Callback);
        if (cb) cb(c->CbTable.Slots[i].Context, &snap);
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
    ExportStateLocked(c, State);
    WdfSpinLockRelease(c->StateLock);
    return STATUS_SUCCESS;
}

NTSTATUS IfRegisterCallback(_In_ PVOID Context, _In_ PFN_SUNXI_DP_ALT_CALLBACK Callback, _In_ PVOID CallbackContext)
{
    if (!Context || !Callback || KeGetCurrentIrql() != PASSIVE_LEVEL) return STATUS_INVALID_PARAMETER;
    DPALT_CONTEXT *c = DpAltGetContext(static_cast<WDFDEVICE>(Context));
    NTSTATUS s = STATUS_INSUFFICIENT_RESOURCES;
    WdfWaitLockAcquire(c->CallbackLock, nullptr);
    switch (DpAltCbRegister(&c->CbTable, reinterpret_cast<void*>(Callback), CallbackContext)) {
    case DpAltCbOk:
        s = STATUS_SUCCESS;
        break;
    case DpAltCbDuplicate:
        s = STATUS_OBJECT_NAME_COLLISION;
        break;
    case DpAltCbFull:
        s = STATUS_INSUFFICIENT_RESOURCES;
        break;
    default:
        s = STATUS_INVALID_PARAMETER;
        break;
    }
    WdfWaitLockRelease(c->CallbackLock);
    /* The new consumer gets the current state once, like every later change. */
    if (NT_SUCCESS(s)) Changed(c);
    return s;
}

/* Returns once no call of this callback is running (CallbackLock is held around them). */
VOID IfUnregisterCallback(_In_ PVOID Context, _In_ PFN_SUNXI_DP_ALT_CALLBACK Callback, _In_ PVOID CallbackContext)
{
    if (!Context || !Callback || KeGetCurrentIrql() != PASSIVE_LEVEL) return;
    DPALT_CONTEXT *c = DpAltGetContext(static_cast<WDFDEVICE>(Context));
    WdfWaitLockAcquire(c->CallbackLock, nullptr);
    (void)DpAltCbUnregister(&c->CbTable, reinterpret_cast<void*>(Callback), CallbackContext);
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
    DpAltSmInit(&c->Sm);
    DpAltCbInit(&c->CbTable);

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
    changed = DpAltSmSetPlugOrientation(&c->Sm, Cc2 ? 1 : 0) ? TRUE : FALSE;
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
            changed = DpAltSmAltModeEntered(&c->Sm, p->SVID) ? TRUE : FALSE;
            break;
        }
        case IOCTL_UCMTCPCI_PORT_CONTROLLER_ALTERNATE_MODE_EXITED: {
            auto *p = static_cast<PUCMTCPCI_PORT_CONTROLLER_ALTERNATE_MODE_EXITED_IN_PARAMS>(in);
            changed = DpAltSmAltModeExited(&c->Sm, p->SVID) ? TRUE : FALSE;
            break;
        }
        case IOCTL_UCMTCPCI_PORT_CONTROLLER_DISPLAYPORT_CONFIGURED: {
            auto *p = static_cast<PUCMTCPCI_PORT_CONTROLLER_DISPLAYPORT_CONFIGURED_IN_PARAMS>(in);
            changed = DpAltSmDisplayPortConfigured(&c->Sm, MapPin(p->PinAssignment)) ? TRUE : FALSE;
            break;
        }
        case IOCTL_UCMTCPCI_PORT_CONTROLLER_DISPLAYPORT_HPD_STATUS_CHANGED: {
            auto *p = static_cast<PUCMTCPCI_PORT_CONTROLLER_DISPLAYPORT_HPD_STATUS_CHANGED_IN_PARAMS>(in);
            const int high = (p->HPDStatus == UcmTcpciPortControllerHPDStatusHigh) ? 1 : 0;
            changed = DpAltSmHpdStatusChanged(&c->Sm, high) ? TRUE : FALSE;
            break;
        }
        default: {
            auto *p = static_cast<PUCMTCPCI_PORT_CONTROLLER_DISPLAYPORT_DISPLAY_OUT_STATUS_CHANGED_IN_PARAMS>(in);
            const int on = (p->DisplayOutStatus == UcmTcpciPortControllerDisplayOutStatusOn) ? 1 : 0;
            changed = DpAltSmDisplayOutStatusChanged(&c->Sm, on, MapPin(p->PinAssignment)) ? TRUE : FALSE;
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
    changed = DpAltSmReset(&c->Sm) ? TRUE : FALSE;
    WdfSpinLockRelease(c->StateLock);
    if (changed) Changed(c);
}

VOID DpAltFlush(_In_ WDFDEVICE Device)
{
    PAGED_CODE();
    DPALT_CONTEXT *c = DpAltGetContext(Device);
    if (c && c->Notify) {
        WdfWorkItemFlush(c->Notify);
    }
}

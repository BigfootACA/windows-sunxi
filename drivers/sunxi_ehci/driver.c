/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * sunxi_ehci: UCX host controller driver for the Allwinner EHCI (USB1 on
 * the A733, ACPI RADXA321). The inbox usbehci uses interlocked operations
 * on its schedule memory, which faults on the uncached common buffer a
 * non-coherent (_CCA 0) device gets, and with _CCA 1 the controller does not
 * see its cached writes. This driver keeps every QH / qTD / bounce buffer in
 * uncached common buffers and touches them with plain loads and stores.
 *
 * Model (same shape as sunxi_ohci): one QH per endpoint, one transfer in
 * flight per endpoint (sequential WDF queue), data through a per-endpoint
 * bounce buffer, longer transfers in bounce-sized chunks. Full / low speed
 * devices on a root port are handed to the OHCI companion (sunxi_ohci).
 */
#include "ehci_internal.h"

/* Bring-up trace: ETW provider WindowsSunxi.Driver, event "EhciLog", field "Message". IRQL <= DISPATCH. */
void EhciLog(_Printf_format_string_ const char *format, ...)
{
    if (!TraceLoggingProviderEnabled(SunxiTrace, 0, 0)) return;
    char buffer[200];
    va_list args;
    va_start(args, format);
    (void)RtlStringCbVPrintfA(buffer, sizeof(buffer), format, args);
    va_end(args);
    TraceLoggingWrite(SunxiTrace, "EhciLog", TraceLoggingString(buffer, "Message"));
}

/* --- MMIO --- */
uint32_t EhciMmioRead32(void *ctx, uint32_t off)
{
    EHCI_CONTROLLER *c = (EHCI_CONTROLLER *)ctx;
    if (!c || !c->Regs || off + 4u > c->RegBytes) return 0u;
    return READ_REGISTER_ULONG((volatile ULONG *)(c->Regs + off));
}

void EhciMmioWrite32(void *ctx, uint32_t off, uint32_t val)
{
    EHCI_CONTROLLER *c = (EHCI_CONTROLLER *)ctx;
    if (!c || !c->Regs || off + 4u > c->RegBytes) return;
    WRITE_REGISTER_ULONG((volatile ULONG *)(c->Regs + off), val);
}

static void EhciDelayUs(void *ctx, uint32_t us)
{
    UNREFERENCED_PARAMETER(ctx);
    KeStallExecutionProcessor(us);
}

static EHCI_HW_IO MakeEhciIo(EHCI_CONTROLLER *c)
{
    EHCI_HW_IO io = { c, EhciMmioRead32, EhciMmioWrite32, EhciDelayUs };
    return io;
}

PVOID EhciResolveVa(PVOID buf, PMDL mdl)
{
    if (buf) return buf;
    if (mdl) return MmGetSystemAddressForMdlSafe(mdl, NormalPagePriority | MdlMappingNoExecute);
    return NULL;
}

PURB EhciRequestUrb(WDFREQUEST Request)
{
    WDF_REQUEST_PARAMETERS p;
    WDF_REQUEST_PARAMETERS_INIT(&p);
    WdfRequestGetParameters(Request, &p);
    return (PURB)p.Parameters.Others.Arg1;
}

/* --- Root hub change reporting --- */
static ULONG EhciPortChangeMask(EHCI_CONTROLLER *c)
{
    ULONG mask = 0u;
    for (ULONG p = 0; p < c->NumPorts; ++p) {
        uint32_t ps = OpRead(c, EHCI_OP_PORTSC(p));
        if ((ps & EHCI_PORT_RWC) || c->SoftChange[p]) mask |= 1u << (p + 1u);
    }
    return mask;
}

static VOID EhciCompleteRhIrp(WDFREQUEST req, ULONG mask)
{
    WDF_REQUEST_PARAMETERS params;
    WDF_REQUEST_PARAMETERS_INIT(&params);
    WdfRequestGetParameters(req, &params);
    PURB urb = (PURB)params.Parameters.Others.Arg1;
    if (urb) {
        PUCHAR va = (PUCHAR)EhciResolveVa(urb->UrbBulkOrInterruptTransfer.TransferBuffer,
                                          urb->UrbBulkOrInterruptTransfer.TransferBufferMDL);
        ULONG len = urb->UrbBulkOrInterruptTransfer.TransferBufferLength;
        if (va && len >= 1) {
            va[0] = (UCHAR)(mask & 0xFFu);
            if (len >= 2) va[1] = (UCHAR)((mask >> 8) & 0xFFu);
            urb->UrbBulkOrInterruptTransfer.TransferBufferLength = len >= 2 ? 2 : 1;
            urb->UrbHeader.Status = USBD_STATUS_SUCCESS;
        }
    }
    WdfRequestComplete(req, STATUS_SUCCESS);
}

/*
 * The parked root hub interrupt transfer must be cancelable: UsbHub3 cancels
 * it and waits before the controller leaves D0 (shutdown, suspend), so a
 * request only completed from D0Exit deadlocks shutdown.
 */
static EVT_WDF_REQUEST_CANCEL EhciRhCancel;

static VOID EhciRhCancel(_In_ WDFREQUEST Request)
{
    EHCI_CONTROLLER *c = EhciCtrlRef(Request)->Ctrl;
    KIRQL irql;
    KeAcquireSpinLock(&c->Lock, &irql);
    if (c->PendingRhIrp == Request) c->PendingRhIrp = NULL;
    KeReleaseSpinLock(&c->Lock, irql);
    WdfRequestComplete(Request, STATUS_CANCELLED);
}

/* Take the parked root hub request off the controller; NULL if none or the cancel routine owns it. */
static WDFREQUEST EhciTakeRhIrp(EHCI_CONTROLLER *c)
{
    WDFREQUEST req;
    KIRQL irql;
    KeAcquireSpinLock(&c->Lock, &irql);
    req = c->PendingRhIrp;
    c->PendingRhIrp = NULL;
    KeReleaseSpinLock(&c->Lock, irql);
    if (req && WdfRequestUnmarkCancelable(req) == STATUS_CANCELLED) req = NULL;
    return req;
}

/* Any IRQL <= DISPATCH. Completes the pending root hub interrupt transfer if a port changed. */
VOID EhciRhNotify(EHCI_CONTROLLER *c)
{
    ULONG mask = EhciPortChangeMask(c);
    if (!mask) return;
    WDFREQUEST req = EhciTakeRhIrp(c);
    if (req) EhciCompleteRhIrp(req, mask);
}

/* --- Root hub --- */
static EVT_UCX_ROOTHUB_GET_INFO EhciRhGetInfo;
static EVT_UCX_ROOTHUB_GET_20PORT_INFO EhciRhGet20PortInfo;
static EVT_UCX_ROOTHUB_GET_30PORT_INFO EhciRhGet30PortInfo;
static EVT_UCX_ROOTHUB_CONTROL_URB EhciRhClearHubFeature;
static EVT_UCX_ROOTHUB_CONTROL_URB EhciRhClearPortFeature;
static EVT_UCX_ROOTHUB_CONTROL_URB EhciRhGetHubStatus;
static EVT_UCX_ROOTHUB_CONTROL_URB EhciRhGetPortStatus;
static EVT_UCX_ROOTHUB_CONTROL_URB EhciRhSetHubFeature;
static EVT_UCX_ROOTHUB_CONTROL_URB EhciRhSetPortFeature;
static EVT_UCX_ROOTHUB_CONTROL_URB EhciRhGetPortErrorCount;
static EVT_UCX_ROOTHUB_INTERRUPT_TX EhciRhInterruptTx;
static EVT_WDF_TIMER EhciPortTimer;

static VOID EhciRhGetInfo(_In_ UCXROOTHUB Rh, _In_ WDFREQUEST Request)
{
    EHCI_CONTROLLER *c = EhciCtrlRef(Rh)->Ctrl;
    WDF_REQUEST_PARAMETERS p;
    WDF_REQUEST_PARAMETERS_INIT(&p);
    WdfRequestGetParameters(Request, &p);
    PROOTHUB_INFO info = (PROOTHUB_INFO)p.Parameters.Others.Arg1;
    if (info && info->Size >= sizeof(ROOTHUB_INFO)) {
        info->ControllerType = ControllerTypeSoftXhci;
        info->NumberOf20Ports = (USHORT)c->NumPorts;
        info->NumberOf30Ports = 0;
        info->MaxU1ExitLatency = 0;
        info->MaxU2ExitLatency = 0;
    }
    WdfRequestComplete(Request, STATUS_SUCCESS);
}

static VOID EhciRhGet20PortInfo(_In_ UCXROOTHUB Rh, _In_ WDFREQUEST Request)
{
    EHCI_CONTROLLER *c = EhciCtrlRef(Rh)->Ctrl;
    WDF_REQUEST_PARAMETERS p;
    WDF_REQUEST_PARAMETERS_INIT(&p);
    WdfRequestGetParameters(Request, &p);
    PROOTHUB_20PORTS_INFO info = (PROOTHUB_20PORTS_INFO)p.Parameters.Others.Arg1;
    if (info && info->PortInfoArray) {
        for (USHORT i = 0; i < info->NumberOfPorts && i < c->NumPorts; ++i) {
            info->PortInfoArray[i]->PortNumber = (USHORT)(i + 1u);
            info->PortInfoArray[i]->Removable = TriStateUnknown;
            info->PortInfoArray[i]->IntegratedHubImplemented = TriStateFalse;
            info->PortInfoArray[i]->DebugCapable = TriStateFalse;
            info->PortInfoArray[i]->ControllerUsb20HardwareLpmFlags.AsUchar = 0;
        }
    }
    WdfRequestComplete(Request, STATUS_SUCCESS);
}

static VOID EhciRhGet30PortInfo(_In_ UCXROOTHUB Rh, _In_ WDFREQUEST Request)
{
    UNREFERENCED_PARAMETER(Rh);
    WdfRequestComplete(Request, STATUS_SUCCESS);
}

static VOID EhciRhGetHubStatus(_In_ UCXROOTHUB Rh, _In_ WDFREQUEST Request)
{
    UNREFERENCED_PARAMETER(Rh);
    PURB urb = EhciRequestUrb(Request);
    if (urb) {
        PVOID va = EhciResolveVa(urb->UrbControlTransferEx.TransferBuffer, urb->UrbControlTransferEx.TransferBufferMDL);
        if (va && urb->UrbControlTransferEx.TransferBufferLength >= 4) {
            RtlZeroMemory(va, 4);
            urb->UrbHeader.Status = USBD_STATUS_SUCCESS;
        }
    }
    WdfRequestComplete(Request, STATUS_SUCCESS);
}

static VOID EhciRhGetPortStatus(_In_ UCXROOTHUB Rh, _In_ WDFREQUEST Request)
{
    EHCI_CONTROLLER *c = EhciCtrlRef(Rh)->Ctrl;
    PURB urb = EhciRequestUrb(Request);
    PVOID va = urb ? EhciResolveVa(urb->UrbControlTransferEx.TransferBuffer, urb->UrbControlTransferEx.TransferBufferMDL) : NULL;
    if (!urb || !va || urb->UrbControlTransferEx.TransferBufferLength < 4) {
        WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return;
    }
    USHORT port = *(PUSHORT)&urb->UrbControlTransferEx.SetupPacket[4];
    if (port == 0 || port > c->NumPorts) {
        WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return;
    }
    *(PULONG)va = EhciHubPortStatus(OpRead(c, EHCI_OP_PORTSC(port - 1u)), c->Ppc != FALSE, c->SoftChange[port - 1u]);
    urb->UrbHeader.Status = USBD_STATUS_SUCCESS;
    WdfRequestComplete(Request, STATUS_SUCCESS);
}

/* Full / low speed: give the port to the companion OHCI (EHCI 4.2.2). */
static VOID EhciHandOff(EHCI_CONTROLLER *c, ULONG p, uint32_t ps)
{
    EhciLog("SUNXI_EHCI: port %lu PORTSC 0x%08x: not high speed, handed to the companion\n", p + 1u, ps);
    OpWrite(c, EHCI_OP_PORTSC(p), EhciPortWrite(ps, EHCI_PORT_OWNER, 0u));
}

static VOID EhciRhSetPortFeature(_In_ UCXROOTHUB Rh, _In_ WDFREQUEST Request)
{
    EHCI_CONTROLLER *c = EhciCtrlRef(Rh)->Ctrl;
    PURB urb = EhciRequestUrb(Request);
    USHORT feature = *(PUSHORT)&urb->UrbControlTransferEx.SetupPacket[2];
    USHORT port = *(PUSHORT)&urb->UrbControlTransferEx.SetupPacket[4];
    if (port >= 1u && port <= c->NumPorts) {
        ULONG p = port - 1u;
        uint32_t ps = OpRead(c, EHCI_OP_PORTSC(p));
        switch (feature) {
        case HUB_PORT_SUSPEND:
            if (ps & EHCI_PORT_PE) OpWrite(c, EHCI_OP_PORTSC(p), EhciPortWrite(ps, EHCI_PORT_SUSP, 0u));
            break;
        case HUB_PORT_RESET:
            if ((ps & (EHCI_PORT_CCS | EHCI_PORT_PE)) == EHCI_PORT_CCS &&
                (ps & EHCI_PORT_LS_MASK) == EHCI_PORT_LS_K) {
                /* Low speed: no reset here; report it finished with nothing attached. */
                EhciHandOff(c, p, ps);
                c->SoftChange[p] |= SOFT_C_RESET;
                EhciRhNotify(c);
                break;
            }
            c->PortOp[p] = PortOpReset;
            OpWrite(c, EHCI_OP_PORTSC(p), EhciPortWrite(ps, EHCI_PORT_PR, EHCI_PORT_PE));
            WdfTimerStart(c->PortTimer[p], WDF_REL_TIMEOUT_IN_MS(EHCI_RESET_MS));
            break;
        case HUB_PORT_POWER:
            if (c->Ppc) OpWrite(c, EHCI_OP_PORTSC(p), EhciPortWrite(ps, EHCI_PORT_PP, 0u));
            break;
        default:
            break;
        }
    }
    urb->UrbHeader.Status = USBD_STATUS_SUCCESS;
    WdfRequestComplete(Request, STATUS_SUCCESS);
}

static VOID EhciRhClearPortFeature(_In_ UCXROOTHUB Rh, _In_ WDFREQUEST Request)
{
    EHCI_CONTROLLER *c = EhciCtrlRef(Rh)->Ctrl;
    PURB urb = EhciRequestUrb(Request);
    USHORT feature = *(PUSHORT)&urb->UrbControlTransferEx.SetupPacket[2];
    USHORT port = *(PUSHORT)&urb->UrbControlTransferEx.SetupPacket[4];
    if (port >= 1u && port <= c->NumPorts) {
        ULONG p = port - 1u;
        uint32_t ps = OpRead(c, EHCI_OP_PORTSC(p));
        uint32_t reg = EHCI_OP_PORTSC(p);
        switch (feature) {
        case HUB_PORT_ENABLE:         OpWrite(c, reg, EhciPortWrite(ps, 0u, EHCI_PORT_PE)); break;
        case HUB_PORT_SUSPEND:
            if (ps & EHCI_PORT_SUSP) {
                c->PortOp[p] = PortOpResume;
                OpWrite(c, reg, EhciPortWrite(ps, EHCI_PORT_FPR, 0u));
                WdfTimerStart(c->PortTimer[p], WDF_REL_TIMEOUT_IN_MS(EHCI_RESUME_MS));
            }
            break;
        case HUB_PORT_POWER:          if (c->Ppc) OpWrite(c, reg, EhciPortWrite(ps, 0u, EHCI_PORT_PP)); break;
        case HUB_C_PORT_CONNECTION:   OpWrite(c, reg, EhciPortWrite(ps, EHCI_PORT_CSC, 0u)); break;
        case HUB_C_PORT_ENABLE:       OpWrite(c, reg, EhciPortWrite(ps, EHCI_PORT_PEC, 0u)); break;
        case HUB_C_PORT_OVER_CURRENT: OpWrite(c, reg, EhciPortWrite(ps, EHCI_PORT_OCC, 0u)); break;
        case HUB_C_PORT_SUSPEND:      c->SoftChange[p] &= ~SOFT_C_SUSPEND; break;
        case HUB_C_PORT_RESET:        c->SoftChange[p] &= ~SOFT_C_RESET; break;
        default: break;
        }
    }
    urb->UrbHeader.Status = USBD_STATUS_SUCCESS;
    WdfRequestComplete(Request, STATUS_SUCCESS);
}

/*
 * DISPATCH_LEVEL. Reset: software ends the 50 ms reset (EHCI 2.3.9), the
 * controller enables the port within 2 ms if the device is high speed;
 * otherwise the port goes to the companion. Resume: end the 20 ms K state.
 */
static VOID EhciPortTimer(_In_ WDFTIMER Timer)
{
    EHCI_TIMER_CTX *t = EhciTimerCtx(Timer);
    EHCI_CONTROLLER *c = t->Ctrl;
    ULONG p = t->Port;
    uint32_t reg = EHCI_OP_PORTSC(p);
    uint32_t ps = OpRead(c, reg);

    if (c->PortOp[p] == PortOpReset) {
        OpWrite(c, reg, EhciPortWrite(ps, 0u, EHCI_PORT_PR));
        for (ULONG i = 0; i < 400u; ++i) {
            ps = OpRead(c, reg);
            if (!(ps & EHCI_PORT_PR) && (ps & EHCI_PORT_PE || i >= 200u)) break;
            KeStallExecutionProcessor(10);
        }
        if ((ps & EHCI_PORT_CCS) && !(ps & EHCI_PORT_PE)) EhciHandOff(c, p, ps);
        else EhciLog("SUNXI_EHCI: port %lu reset done, PORTSC 0x%08x\n", p + 1u, ps);
        c->SoftChange[p] |= SOFT_C_RESET;
    } else if (c->PortOp[p] == PortOpResume) {
        OpWrite(c, reg, EhciPortWrite(ps, 0u, EHCI_PORT_FPR));
        c->SoftChange[p] |= SOFT_C_SUSPEND;
    }
    c->PortOp[p] = PortOpNone;
    EhciRhNotify(c);
}

static VOID EhciRhClearHubFeature(_In_ UCXROOTHUB Rh, _In_ WDFREQUEST Request)
{
    UNREFERENCED_PARAMETER(Rh);
    WdfRequestComplete(Request, STATUS_SUCCESS);
}

static VOID EhciRhSetHubFeature(_In_ UCXROOTHUB Rh, _In_ WDFREQUEST Request)
{
    UNREFERENCED_PARAMETER(Rh);
    WdfRequestComplete(Request, STATUS_SUCCESS);
}

static VOID EhciRhGetPortErrorCount(_In_ UCXROOTHUB Rh, _In_ WDFREQUEST Request)
{
    UNREFERENCED_PARAMETER(Rh);
    WdfRequestComplete(Request, STATUS_NOT_SUPPORTED);
}

static VOID EhciRhInterruptTx(_In_ UCXROOTHUB Rh, _In_ WDFREQUEST Request)
{
    EHCI_CONTROLLER *c = EhciCtrlRef(Rh)->Ctrl;
    ULONG mask = EhciPortChangeMask(c);
    if (mask) {
        EhciCompleteRhIrp(Request, mask);
        return;
    }
    WDF_OBJECT_ATTRIBUTES attr;
    EHCI_CTRL_REF *ref = NULL;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, EHCI_CTRL_REF);
    NTSTATUS st = WdfObjectAllocateContext(Request, &attr, (PVOID *)&ref);
    if ((!NT_SUCCESS(st) && st != STATUS_OBJECT_NAME_EXISTS) || !ref) {
        WdfRequestComplete(Request, STATUS_INSUFFICIENT_RESOURCES);
        return;
    }
    ref->Ctrl = c;
    KIRQL irql;
    KeAcquireSpinLock(&c->Lock, &irql);
    if (c->PendingRhIrp) {
        KeReleaseSpinLock(&c->Lock, irql);
        WdfRequestComplete(Request, STATUS_DEVICE_BUSY);
        return;
    }
    /* Under the lock: EhciTakeRhIrp only unmarks a request it found here. */
    st = WdfRequestMarkCancelableEx(Request, EhciRhCancel);
    if (!NT_SUCCESS(st)) {
        KeReleaseSpinLock(&c->Lock, irql);
        WdfRequestComplete(Request, st);
        return;
    }
    c->PendingRhIrp = Request;
    KeReleaseSpinLock(&c->Lock, irql);
    /* A change that landed between the check and the store. */
    EhciRhNotify(c);
}

/* --- Controller callbacks --- */
static EVT_UCX_CONTROLLER_QUERY_USB_CAPABILITY EhciQueryCapability;
static EVT_UCX_CONTROLLER_RESET EhciControllerReset;
static EVT_UCX_CONTROLLER_GET_CURRENT_FRAMENUMBER EhciGetFrameNumber;

static NTSTATUS EhciQueryCapability(
    _In_ UCXCONTROLLER UcxController, _In_ PGUID CapabilityType, _In_ ULONG OutputBufferLength,
    _Out_writes_bytes_opt_(OutputBufferLength) PVOID OutputBuffer, _Out_ PULONG ResultLength)
{
    UNREFERENCED_PARAMETER(UcxController);
    UNREFERENCED_PARAMETER(CapabilityType);
    UNREFERENCED_PARAMETER(OutputBufferLength);
    UNREFERENCED_PARAMETER(OutputBuffer);
    if (ResultLength) *ResultLength = 0;
    return STATUS_NOT_SUPPORTED;
}

/* Rebuild the hardware view of the schedules and run (EHCI 4.1). */
static BOOLEAN EhciHwStart(EHCI_CONTROLLER *c)
{
    EHCI_HW_IO io = MakeEhciIo(c);
    if (!EhciHwReset(&io, c->OpBase)) return FALSE;

    KIRQL irql;
    KeAcquireSpinLock(&c->Lock, &irql);
    EHCI_QH *head = c->AsyncHead;
    RtlZeroMemory(head, sizeof(*head));
    head->EpChar = EHCI_QH_HEAD | (EHCI_QH_EPS_HIGH << 12);
    head->Next = EHCI_LINK_T;
    head->AltNext = EHCI_LINK_T;
    head->Token = EHCI_TD_HALTED;
    EhciRebuildAsyncLocked(c);
    EhciRebuildPeriodicLocked(c);
    KeReleaseSpinLock(&c->Lock, irql);

    if (EhciMmioRead32(c, EHCI_CAP_HCCPARAMS) & EHCI_HCC_64BIT) OpWrite(c, EHCI_OP_CTRLDSSEGMENT, 0u);
    OpWrite(c, EHCI_OP_PERIODICLISTBASE, c->PoolPa);
    OpWrite(c, EHCI_OP_ASYNCLISTADDR, c->AsyncHeadPa);
    OpWrite(c, EHCI_OP_USBINTR, EHCI_INTR_ENABLE);
    OpWrite(c, EHCI_OP_USBCMD, EHCI_CMD_ITC_1 | EHCI_CMD_ASE | EHCI_CMD_PSE | EHCI_CMD_RS);
    OpWrite(c, EHCI_OP_CONFIGFLAG, 1u);     /* every port to EHCI; full / low speed handed back */
    (void)OpRead(c, EHCI_OP_USBCMD);
    for (ULONG p = 0; p < c->NumPorts; ++p) {
        uint32_t ps = OpRead(c, EHCI_OP_PORTSC(p));
        if (c->Ppc && !(ps & EHCI_PORT_PP)) OpWrite(c, EHCI_OP_PORTSC(p), EhciPortWrite(ps, EHCI_PORT_PP, 0u));
    }
    c->Running = TRUE;
    EhciLog("SUNXI_EHCI: running, %lu ports, USBSTS 0x%08x PORTSC1 0x%08x\n", c->NumPorts,
            OpRead(c, EHCI_OP_USBSTS), OpRead(c, EHCI_OP_PORTSC(0)));
    return TRUE;
}

/* Stop and return the ports to the companion. */
static VOID EhciHwStop(EHCI_CONTROLLER *c)
{
    c->Running = FALSE;
    if (!c->Regs) return;
    EHCI_HW_IO io = MakeEhciIo(c);
    (void)EhciHwReset(&io, c->OpBase);
    OpWrite(c, EHCI_OP_CONFIGFLAG, 0u);
}

static VOID EhciControllerReset(_In_ UCXCONTROLLER UcxController)
{
    EHCI_CONTROLLER *c = EhciCtrlRef(UcxController)->Ctrl;
    EhciHwStop(c);
    (void)EhciHwStart(c);
    UCX_CONTROLLER_RESET_COMPLETE_INFO info;
    UCX_CONTROLLER_RESET_COMPLETE_INFO_INIT(&info, UcxControllerStateLost, TRUE);
    UcxControllerResetComplete(UcxController, &info);
}

static NTSTATUS EhciGetFrameNumber(_In_ UCXCONTROLLER UcxController, _Out_ PULONG FrameNumber)
{
    EHCI_CONTROLLER *c = EhciCtrlRef(UcxController)->Ctrl;
    if (!FrameNumber) return STATUS_INVALID_PARAMETER;
    *FrameNumber = (OpRead(c, EHCI_OP_FRINDEX) >> 3) & 0x7FFu;
    return STATUS_SUCCESS;
}

/* --- PnP / power --- */
static EVT_WDF_DEVICE_PREPARE_HARDWARE EhciPrepare;
static EVT_WDF_DEVICE_RELEASE_HARDWARE EhciRelease;
static EVT_WDF_DEVICE_D0_ENTRY EhciD0Entry;
static EVT_WDF_DEVICE_D0_EXIT EhciD0Exit;

static NTSTATUS EhciPrepare(_In_ WDFDEVICE Device, _In_ WDFCMRESLIST Raw, _In_ WDFCMRESLIST Translated)
{
    UNREFERENCED_PARAMETER(Raw);
    EHCI_CONTROLLER *c = EhciCtrl(Device);
    PCM_PARTIAL_RESOURCE_DESCRIPTOR mem = SunxiResource(Translated, CmResourceTypeMemory, 0, 0);
    if (!mem || mem->u.Memory.Length < EHCI_MIN_MMIO_BYTES) return STATUS_DEVICE_CONFIGURATION_ERROR;

    c->Regs = (PUCHAR)MmMapIoSpaceEx(mem->u.Memory.Start, mem->u.Memory.Length, PAGE_READWRITE | PAGE_NOCACHE);
    if (!c->Regs) return STATUS_INSUFFICIENT_RESOURCES;
    c->RegBytes = mem->u.Memory.Length;

    uint32_t cap = EhciMmioRead32(c, EHCI_CAP_CAPLENGTH);
    uint32_t hcs = EhciMmioRead32(c, EHCI_CAP_HCSPARAMS);
    c->OpBase = cap & 0xFFu;
    c->NumPorts = EHCI_HCS_N_PORTS(hcs);
    c->Ppc = (hcs & EHCI_HCS_PPC) != 0u;
    EhciLog("SUNXI_EHCI: HCIVERSION 0x%04x CAPLENGTH 0x%02x HCSPARAMS 0x%08x HCCPARAMS 0x%08x\n",
            cap >> 16, cap & 0xFFu, hcs, EhciMmioRead32(c, EHCI_CAP_HCCPARAMS));
    if ((cap >> 16) < 0x0095u || c->OpBase < 0x10u || c->NumPorts == 0u ||
        c->OpBase + EHCI_OP_PORTSC(c->NumPorts) > c->RegBytes) {
        MmUnmapIoSpace(c->Regs, c->RegBytes);
        c->Regs = NULL;
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    /* Packet profile: 32-bit addressing, so every common buffer is below 4 GiB. */
    WDF_DMA_ENABLER_CONFIG dmaCfg;
    WDF_DMA_ENABLER_CONFIG_INIT(&dmaCfg, WdfDmaProfilePacket, EHCI_BOUNCE_BULK);
    NTSTATUS status = WdfDmaEnablerCreate(Device, &dmaCfg, WDF_NO_OBJECT_ATTRIBUTES, &c->DmaEnabler);
    if (NT_SUCCESS(status)) status = WdfCommonBufferCreate(c->DmaEnabler, EHCI_POOL_BYTES, WDF_NO_OBJECT_ATTRIBUTES, &c->PoolBuf);
    if (NT_SUCCESS(status)) {
        PHYSICAL_ADDRESS pa = WdfCommonBufferGetAlignedLogicalAddress(c->PoolBuf);
        if ((pa.LowPart & 0xFFFu) || pa.HighPart) status = STATUS_DEVICE_CONFIGURATION_ERROR;
        c->PoolPa = pa.LowPart;
    }
    if (!NT_SUCCESS(status)) {
        if (c->PoolBuf) { WdfObjectDelete(c->PoolBuf); c->PoolBuf = NULL; }
        if (c->DmaEnabler) { WdfObjectDelete(c->DmaEnabler); c->DmaEnabler = NULL; }
        MmUnmapIoSpace(c->Regs, c->RegBytes);
        c->Regs = NULL;
        return status;
    }
    c->PoolVa = (PUCHAR)WdfCommonBufferGetAlignedVirtualAddress(c->PoolBuf);
    RtlZeroMemory(c->PoolVa, EHCI_POOL_BYTES);
    c->FrameList = (volatile ULONG *)c->PoolVa;
    c->AsyncHead = (EHCI_QH *)(c->PoolVa + 0x1000u);
    c->AsyncHeadPa = c->PoolPa + 0x1000u;
    return STATUS_SUCCESS;
}

static NTSTATUS EhciD0Entry(_In_ WDFDEVICE Device, _In_ WDF_POWER_DEVICE_STATE Previous)
{
    UNREFERENCED_PARAMETER(Previous);
    EHCI_CONTROLLER *c = EhciCtrl(Device);
    if (!c->Regs || !c->PoolVa) return STATUS_INVALID_DEVICE_STATE;
    return EhciHwStart(c) ? STATUS_SUCCESS : STATUS_IO_DEVICE_ERROR;
}

static NTSTATUS EhciD0Exit(_In_ WDFDEVICE Device, _In_ WDF_POWER_DEVICE_STATE Target)
{
    UNREFERENCED_PARAMETER(Target);
    EHCI_CONTROLLER *c = EhciCtrl(Device);
    for (ULONG p = 0; p < EHCI_MAX_PORTS; ++p) {
        if (c->PortTimer[p]) WdfTimerStop(c->PortTimer[p], TRUE);
        c->PortOp[p] = PortOpNone;
    }
    EhciHwStop(c);
    WDFREQUEST rh = EhciTakeRhIrp(c);
    if (rh) WdfRequestComplete(rh, STATUS_CANCELLED);
    return STATUS_SUCCESS;
}

static NTSTATUS EhciRelease(_In_ WDFDEVICE Device, _In_ WDFCMRESLIST Translated)
{
    UNREFERENCED_PARAMETER(Translated);
    EHCI_CONTROLLER *c = EhciCtrl(Device);
    EhciHwStop(c);
    while (!IsListEmpty(&c->FreeBufs)) {
        EHCI_EPBUF *b = CONTAINING_RECORD(RemoveHeadList(&c->FreeBufs), EHCI_EPBUF, Link);
        WdfObjectDelete(b->Buf);
        ExFreePoolWithTag(b, EHCI_POOL_TAG);
    }
    if (c->Regs) {
        MmUnmapIoSpace(c->Regs, c->RegBytes);
        c->Regs = NULL;
    }
    if (c->PoolBuf) { WdfObjectDelete(c->PoolBuf); c->PoolBuf = NULL; }
    if (c->DmaEnabler) { WdfObjectDelete(c->DmaEnabler); c->DmaEnabler = NULL; }
    c->PoolVa = NULL;
    c->FrameList = NULL;
    c->AsyncHead = NULL;
    return STATUS_SUCCESS;
}

static EVT_WDF_DRIVER_DEVICE_ADD EhciDeviceAdd;
static EVT_WDF_DRIVER_UNLOAD EhciUnload;

static NTSTATUS EhciDeviceAdd(_In_ WDFDRIVER Driver, _Inout_ PWDFDEVICE_INIT DeviceInit)
{
    UNREFERENCED_PARAMETER(Driver);
    NTSTATUS status = UcxInitializeDeviceInit(DeviceInit);
    if (!NT_SUCCESS(status)) return status;

    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = EhciPrepare;
    pnp.EvtDeviceReleaseHardware = EhciRelease;
    pnp.EvtDeviceD0Entry = EhciD0Entry;
    pnp.EvtDeviceD0Exit = EhciD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnp);

    WDF_OBJECT_ATTRIBUTES attr;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, EHCI_CONTROLLER);
    WDFDEVICE device = NULL;
    status = WdfDeviceCreate(&DeviceInit, &attr, &device);
    if (!NT_SUCCESS(status)) return status;

    EHCI_CONTROLLER *c = EhciCtrl(device);
    RtlZeroMemory(c, sizeof(*c));
    c->Device = device;
    KeInitializeSpinLock(&c->Lock);
    InitializeListHead(&c->Endpoints);
    InitializeListHead(&c->AsyncList);
    InitializeListHead(&c->PeriodicList);
    InitializeListHead(&c->FreeBufs);

    WDF_INTERRUPT_CONFIG icfg;
    WDF_INTERRUPT_CONFIG_INIT(&icfg, EhciIsr, EhciDpc);
    status = WdfInterruptCreate(device, &icfg, WDF_NO_OBJECT_ATTRIBUTES, &c->Interrupt);
    if (!NT_SUCCESS(status)) return status;

    for (ULONG p = 0; p < EHCI_MAX_PORTS; ++p) {
        WDF_TIMER_CONFIG tcfg;
        WDF_TIMER_CONFIG_INIT(&tcfg, EhciPortTimer);
        WDF_OBJECT_ATTRIBUTES tattr;
        WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&tattr, EHCI_TIMER_CTX);
        tattr.ParentObject = device;
        status = WdfTimerCreate(&tcfg, &tattr, &c->PortTimer[p]);
        if (!NT_SUCCESS(status)) return status;
        EhciTimerCtx(c->PortTimer[p])->Ctrl = c;
        EhciTimerCtx(c->PortTimer[p])->Port = p;
    }

    UCX_CONTROLLER_CONFIG ucfg;
    UCX_CONTROLLER_CONFIG_INIT(&ucfg, "sunxi_ehci");
    UCX_CONTROLLER_CONFIG_SET_ACPI_INFO(&ucfg, "RADX", "A321", "0001");
    ucfg.EvtControllerUsbDeviceAdd = EhciUsbDeviceAdd;
    ucfg.EvtControllerQueryUsbCapability = EhciQueryCapability;
    ucfg.EvtControllerReset = EhciControllerReset;
    ucfg.EvtControllerGetCurrentFrameNumber = EhciGetFrameNumber;

    WDF_OBJECT_ATTRIBUTES uattr;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&uattr, EHCI_CTRL_REF);
    status = UcxControllerCreate(device, &ucfg, &uattr, &c->UcxController);
    if (!NT_SUCCESS(status)) return status;
    EhciCtrlRef(c->UcxController)->Ctrl = c;

    UCX_ROOTHUB_CONFIG rhCfg;
    UCX_ROOTHUB_CONFIG_INIT(&rhCfg, EhciRhClearHubFeature, EhciRhClearPortFeature, EhciRhGetHubStatus,
                            EhciRhGetPortStatus, EhciRhSetHubFeature, EhciRhSetPortFeature,
                            EhciRhGetPortErrorCount, EhciRhInterruptTx, EhciRhGetInfo,
                            EhciRhGet20PortInfo, EhciRhGet30PortInfo);
    WDF_OBJECT_ATTRIBUTES rattr;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&rattr, EHCI_CTRL_REF);
    status = UcxRootHubCreate(c->UcxController, &rhCfg, &rattr, &c->RootHub);
    if (!NT_SUCCESS(status)) return status;
    EhciCtrlRef(c->RootHub)->Ctrl = c;
    return STATUS_SUCCESS;
}

static VOID EhciUnload(_In_ WDFDRIVER Driver)
{
    UNREFERENCED_PARAMETER(Driver);
    SunxiLogUnregister();
}

DRIVER_INITIALIZE DriverEntry;
NTSTATUS DriverEntry(_In_ PDRIVER_OBJECT DriverObject, _In_ PUNICODE_STRING RegistryPath)
{
    NTSTATUS status = SunxiLogRegister();
    if (!NT_SUCCESS(status)) return status;
    WDF_DRIVER_CONFIG cfg;
    WDF_DRIVER_CONFIG_INIT(&cfg, EhciDeviceAdd);
    cfg.EvtDriverUnload = EhciUnload;
    status = WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &cfg, WDF_NO_HANDLE);
    if (!NT_SUCCESS(status)) SunxiLogUnregister();
    return status;
}

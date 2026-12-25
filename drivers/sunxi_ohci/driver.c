/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "ohci_internal.h"

/* Bring-up trace: ETW provider WindowsSunxi.Driver, event "OhciLog", field "Message". IRQL <= DISPATCH. */
void OhciLog(_Printf_format_string_ const char *format, ...)
{
    if (!TraceLoggingProviderEnabled(SunxiTrace, 0, 0)) return;
    char buffer[200];
    va_list args;
    va_start(args, format);
    (void)RtlStringCbVPrintfA(buffer, sizeof(buffer), format, args);
    va_end(args);
    TraceLoggingWrite(SunxiTrace, "OhciLog", TraceLoggingString(buffer, "Message"));
}

uint32_t OhciMmioRead32(void *ctx, uint32_t off)
{
    OHCI_CONTROLLER *c = (OHCI_CONTROLLER *)ctx;
    if (!c || !c->Regs || off + 4u > c->RegBytes) return 0u;
    return READ_REGISTER_ULONG((volatile ULONG *)(c->Regs + off));
}

void OhciMmioWrite32(void *ctx, uint32_t off, uint32_t val)
{
    OHCI_CONTROLLER *c = (OHCI_CONTROLLER *)ctx;
    if (!c || !c->Regs || off + 4u > c->RegBytes) return;
    WRITE_REGISTER_ULONG((volatile ULONG *)(c->Regs + off), val);
}

static void OhciDelayUs(void *ctx, uint32_t us)
{
    UNREFERENCED_PARAMETER(ctx);
    KeStallExecutionProcessor(us);
}

void OhciDmaBarrier(void)
{
#if defined(_M_ARM64)
    __dsb(_ARM64_BARRIER_SY);
#else
    KeMemoryBarrier();
#endif
}

static OHCI_HW_IO MakeOhciIo(OHCI_CONTROLLER *c)
{
    OHCI_HW_IO io = { c, OhciMmioRead32, OhciMmioWrite32, OhciDelayUs };
    return io;
}

PVOID OhciResolveTransferVa(PVOID buf, PMDL mdl)
{
    if (buf) return buf;
    if (mdl) return MmGetSystemAddressForMdlSafe(mdl, NormalPagePriority | MdlMappingNoExecute);
    return NULL;
}

/* --- UCX Root Hub Callbacks --- */
static EVT_UCX_ROOTHUB_GET_INFO OhciRhGetInfo;
static EVT_UCX_ROOTHUB_GET_20PORT_INFO OhciRhGet20PortInfo;
static EVT_UCX_ROOTHUB_GET_30PORT_INFO OhciRhGet30PortInfo;
static EVT_UCX_ROOTHUB_CONTROL_URB OhciRhClearHubFeature;
static EVT_UCX_ROOTHUB_CONTROL_URB OhciRhClearPortFeature;
static EVT_UCX_ROOTHUB_CONTROL_URB OhciRhGetHubStatus;
static EVT_UCX_ROOTHUB_CONTROL_URB OhciRhGetPortStatus;
static EVT_UCX_ROOTHUB_CONTROL_URB OhciRhSetHubFeature;
static EVT_UCX_ROOTHUB_CONTROL_URB OhciRhSetPortFeature;
static EVT_UCX_ROOTHUB_CONTROL_URB OhciRhGetPortErrorCount;
static EVT_UCX_ROOTHUB_INTERRUPT_TX OhciRhInterruptTx;
static EVT_WDF_REQUEST_CANCEL OhciRhCancel;

static VOID OhciRhGetInfo(_In_ UCXROOTHUB Rh, _In_ WDFREQUEST Request)
{
    OHCI_CONTROLLER *c = OhciCtrlRef(Rh)->Ctrl;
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

static VOID OhciRhGet20PortInfo(_In_ UCXROOTHUB Rh, _In_ WDFREQUEST Request)
{
    OHCI_CONTROLLER *c = OhciCtrlRef(Rh)->Ctrl;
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

static VOID OhciRhGet30PortInfo(_In_ UCXROOTHUB Rh, _In_ WDFREQUEST Request)
{
    UNREFERENCED_PARAMETER(Rh);
    WdfRequestComplete(Request, STATUS_SUCCESS);
}

static VOID OhciRhGetHubStatus(_In_ UCXROOTHUB Rh, _In_ WDFREQUEST Request)
{
    UNREFERENCED_PARAMETER(Rh);
    WDF_REQUEST_PARAMETERS p;
    WDF_REQUEST_PARAMETERS_INIT(&p);
    WdfRequestGetParameters(Request, &p);
    PURB urb = (PURB)p.Parameters.Others.Arg1;
    if (urb) {
        PVOID va = OhciResolveTransferVa(
            urb->UrbControlTransferEx.TransferBuffer,
            urb->UrbControlTransferEx.TransferBufferMDL);
        if (va && urb->UrbControlTransferEx.TransferBufferLength >= 4) {
            RtlZeroMemory(va, 4);
            urb->UrbHeader.Status = USBD_STATUS_SUCCESS;
        }
    }
    WdfRequestComplete(Request, STATUS_SUCCESS);
}

static VOID OhciRhGetPortStatus(_In_ UCXROOTHUB Rh, _In_ WDFREQUEST Request)
{
    OHCI_CONTROLLER *c = OhciCtrlRef(Rh)->Ctrl;
    WDF_REQUEST_PARAMETERS p;
    WDF_REQUEST_PARAMETERS_INIT(&p);
    WdfRequestGetParameters(Request, &p);
    PURB urb = (PURB)p.Parameters.Others.Arg1;
    PVOID va = urb ? OhciResolveTransferVa(
        urb->UrbControlTransferEx.TransferBuffer,
        urb->UrbControlTransferEx.TransferBufferMDL) : NULL;
    if (!urb || !va || urb->UrbControlTransferEx.TransferBufferLength < 4) {
        WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return;
    }

    USHORT portIdx = *(PUSHORT)&urb->UrbControlTransferEx.SetupPacket[4];
    if (portIdx == 0 || portIdx > c->NumPorts) {
        WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return;
    }
    uint32_t ps = OhciMmioRead32(c, OHCI_REG_RHPORTSTATUS(portIdx - 1u));
    *(PULONG)va = ps;
    urb->UrbHeader.Status = USBD_STATUS_SUCCESS;
    WdfRequestComplete(Request, STATUS_SUCCESS);
}

static VOID OhciRhSetPortFeature(_In_ UCXROOTHUB Rh, _In_ WDFREQUEST Request)
{
    OHCI_CONTROLLER *c = OhciCtrlRef(Rh)->Ctrl;
    WDF_REQUEST_PARAMETERS p;
    WDF_REQUEST_PARAMETERS_INIT(&p);
    WdfRequestGetParameters(Request, &p);
    PURB urb = (PURB)p.Parameters.Others.Arg1;
    USHORT feature = *(PUSHORT)&urb->UrbControlTransferEx.SetupPacket[2];
    USHORT portIdx = *(PUSHORT)&urb->UrbControlTransferEx.SetupPacket[4];
    if (portIdx >= 1u && portIdx <= c->NumPorts) {
        uint32_t reg = OHCI_REG_RHPORTSTATUS(portIdx - 1u);
        switch (feature) {
        case 2: OhciMmioWrite32(c, reg, OHCI_RH_PS_PSS); break;  /* PORT_SUSPEND */
        case 4: OhciMmioWrite32(c, reg, OHCI_RH_PS_PRS); break;  /* PORT_RESET */
        case 8: OhciMmioWrite32(c, reg, OHCI_RH_PS_PPS); break;  /* PORT_POWER */
        default: break;
        }
    }
    urb->UrbHeader.Status = USBD_STATUS_SUCCESS;
    WdfRequestComplete(Request, STATUS_SUCCESS);
}

static VOID OhciRhClearPortFeature(_In_ UCXROOTHUB Rh, _In_ WDFREQUEST Request)
{
    OHCI_CONTROLLER *c = OhciCtrlRef(Rh)->Ctrl;
    WDF_REQUEST_PARAMETERS p;
    WDF_REQUEST_PARAMETERS_INIT(&p);
    WdfRequestGetParameters(Request, &p);
    PURB urb = (PURB)p.Parameters.Others.Arg1;
    USHORT feature = *(PUSHORT)&urb->UrbControlTransferEx.SetupPacket[2];
    USHORT portIdx = *(PUSHORT)&urb->UrbControlTransferEx.SetupPacket[4];
    if (portIdx >= 1u && portIdx <= c->NumPorts) {
        uint32_t reg = OHCI_REG_RHPORTSTATUS(portIdx - 1u);
        switch (feature) {
        case 1:  OhciMmioWrite32(c, reg, OHCI_RH_PS_CCS);  break; /* CLEAR PORT_ENABLE */
        case 2:  OhciMmioWrite32(c, reg, OHCI_RH_PS_POCI); break; /* CLEAR PORT_SUSPEND */
        case 8:  OhciMmioWrite32(c, reg, OHCI_RH_PS_LSDA); break; /* CLEAR PORT_POWER */
        case 16: OhciMmioWrite32(c, reg, OHCI_RH_PS_CSC);  break;
        case 17: OhciMmioWrite32(c, reg, OHCI_RH_PS_PESC); break;
        case 18: OhciMmioWrite32(c, reg, OHCI_RH_PS_PSSC); break;
        case 19: OhciMmioWrite32(c, reg, OHCI_RH_PS_OCIC); break;
        case 20: OhciMmioWrite32(c, reg, OHCI_RH_PS_PRSC); break;
        default: break;
        }
    }
    urb->UrbHeader.Status = USBD_STATUS_SUCCESS;
    WdfRequestComplete(Request, STATUS_SUCCESS);
}

static VOID OhciRhClearHubFeature(_In_ UCXROOTHUB Rh, _In_ WDFREQUEST Request)
{
    UNREFERENCED_PARAMETER(Rh);
    WdfRequestComplete(Request, STATUS_SUCCESS);
}

static VOID OhciRhSetHubFeature(_In_ UCXROOTHUB Rh, _In_ WDFREQUEST Request)
{
    UNREFERENCED_PARAMETER(Rh);
    WdfRequestComplete(Request, STATUS_SUCCESS);
}

static VOID OhciRhGetPortErrorCount(_In_ UCXROOTHUB Rh, _In_ WDFREQUEST Request)
{
    UNREFERENCED_PARAMETER(Rh);
    WdfRequestComplete(Request, STATUS_NOT_SUPPORTED);
}

static VOID OhciRhInterruptTx(_In_ UCXROOTHUB Rh, _In_ WDFREQUEST Request)
{
    OHCI_CONTROLLER *c = OhciCtrlRef(Rh)->Ctrl;
    ULONG changedMask = 0u;
    for (ULONG p = 0; p < c->NumPorts && p < OHCI_MAX_PORTS; ++p) {
        uint32_t ps = OhciMmioRead32(c, OHCI_REG_RHPORTSTATUS(p));
        if (ps & (OHCI_RH_PS_CSC | OHCI_RH_PS_PESC | OHCI_RH_PS_PSSC | OHCI_RH_PS_OCIC | OHCI_RH_PS_PRSC)) {
            changedMask |= (1u << (p + 1u));
        }
    }
    if (changedMask != 0u) {
        WDF_REQUEST_PARAMETERS p;
        WDF_REQUEST_PARAMETERS_INIT(&p);
        WdfRequestGetParameters(Request, &p);
        PURB urb = (PURB)p.Parameters.Others.Arg1;
        if (urb) {
            PVOID va = OhciResolveTransferVa(
                urb->UrbBulkOrInterruptTransfer.TransferBuffer,
                urb->UrbBulkOrInterruptTransfer.TransferBufferMDL);
            if (va && urb->UrbBulkOrInterruptTransfer.TransferBufferLength >= 1) {
                *(PUCHAR)va = (UCHAR)(changedMask & 0xFFu);
                urb->UrbBulkOrInterruptTransfer.TransferBufferLength = 1;
                urb->UrbHeader.Status = USBD_STATUS_SUCCESS;
            }
        }
        WdfRequestComplete(Request, STATUS_SUCCESS);
        return;
    }

    WDF_OBJECT_ATTRIBUTES attr;
    OHCI_CTRL_REF *ref = NULL;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, OHCI_CTRL_REF);
    NTSTATUS st = WdfObjectAllocateContext(Request, &attr, (PVOID *)&ref);
    if ((!NT_SUCCESS(st) && st != STATUS_OBJECT_NAME_EXISTS) || !ref) {
        WdfRequestComplete(Request, STATUS_INSUFFICIENT_RESOURCES);
        return;
    }
    ref->Ctrl = c;
    KIRQL oldIrql;
    KeAcquireSpinLock(&c->Lock, &oldIrql);
    if (c->PendingRhIrp) {
        KeReleaseSpinLock(&c->Lock, oldIrql);
        WdfRequestComplete(Request, STATUS_DEVICE_BUSY);
        return;
    }
    /* Cancelable: UsbHub3 cancels it and waits before the controller leaves D0. */
    st = WdfRequestMarkCancelableEx(Request, OhciRhCancel);
    if (!NT_SUCCESS(st)) {
        KeReleaseSpinLock(&c->Lock, oldIrql);
        WdfRequestComplete(Request, st);
        return;
    }
    c->PendingRhIrp = Request;
    KeReleaseSpinLock(&c->Lock, oldIrql);
    OhciMmioWrite32(c, OHCI_REG_INTRENABLE, OHCI_INTR_RHSC);
}

static VOID OhciRhCancel(_In_ WDFREQUEST Request)
{
    OHCI_CONTROLLER *c = OhciCtrlRef(Request)->Ctrl;
    KIRQL oldIrql;
    KeAcquireSpinLock(&c->Lock, &oldIrql);
    if (c->PendingRhIrp == Request) c->PendingRhIrp = NULL;
    KeReleaseSpinLock(&c->Lock, oldIrql);
    WdfRequestComplete(Request, STATUS_CANCELLED);
}

/* --- UCX Controller Callbacks --- */
static EVT_UCX_CONTROLLER_QUERY_USB_CAPABILITY OhciQueryCapability;
static EVT_UCX_CONTROLLER_RESET OhciControllerReset;
static EVT_UCX_CONTROLLER_GET_CURRENT_FRAMENUMBER OhciGetFrameNumber;

static NTSTATUS OhciQueryCapability(
    _In_ UCXCONTROLLER UcxController,
    _In_ PGUID CapabilityType,
    _In_ ULONG OutputBufferLength,
    _Out_writes_bytes_opt_(OutputBufferLength) PVOID OutputBuffer,
    _Out_ PULONG ResultLength)
{
    UNREFERENCED_PARAMETER(UcxController);
    UNREFERENCED_PARAMETER(CapabilityType);
    UNREFERENCED_PARAMETER(OutputBufferLength);
    UNREFERENCED_PARAMETER(OutputBuffer);
    if (ResultLength) *ResultLength = 0;
    return STATUS_NOT_SUPPORTED;
}

static VOID OhciControllerReset(_In_ UCXCONTROLLER UcxController)
{
    OHCI_CONTROLLER *c = OhciCtrlRef(UcxController)->Ctrl;
    OHCI_HW_IO io = MakeOhciIo(c);
    OhciHwStop(&io);
    if (c->DmaVa) {
        RtlZeroMemory(&c->DmaVa->Hcca, sizeof(c->DmaVa->Hcca));
        OhciInitPeriodicTree(&c->DmaVa->Hcca, c->DmaVa->IntTree, DmaPhysOf(c, c->DmaVa->IntTree));
        (void)OhciHwStart(&io, c->DmaPa.LowPart, &c->NumPorts);
    }
    UCX_CONTROLLER_RESET_COMPLETE_INFO info;
    UCX_CONTROLLER_RESET_COMPLETE_INFO_INIT(&info, UcxControllerStateLost, TRUE);
    UcxControllerResetComplete(UcxController, &info);
}

static NTSTATUS OhciGetFrameNumber(_In_ UCXCONTROLLER UcxController, _Out_ PULONG FrameNumber)
{
    OHCI_CONTROLLER *c = OhciCtrlRef(UcxController)->Ctrl;
    if (!FrameNumber) return STATUS_INVALID_PARAMETER;
    /* Drivers compute the StartFrame of an isochronous transfer from it. */
    KIRQL irql;
    KeAcquireSpinLock(&c->Lock, &irql);
    *FrameNumber = OhciFrameLocked(c);
    KeReleaseSpinLock(&c->Lock, irql);
    return STATUS_SUCCESS;
}

/* --- PnP / Power Callbacks --- */
static EVT_WDF_DEVICE_PREPARE_HARDWARE OhciPrepare;
static EVT_WDF_DEVICE_RELEASE_HARDWARE OhciRelease;
static EVT_WDF_DEVICE_D0_ENTRY OhciD0Entry;
static EVT_WDF_DEVICE_D0_EXIT OhciD0Exit;

static NTSTATUS OhciPrepare(_In_ WDFDEVICE Device, _In_ WDFCMRESLIST Raw, _In_ WDFCMRESLIST Translated)
{
    UNREFERENCED_PARAMETER(Raw);
    OHCI_CONTROLLER *c = OhciCtrl(Device);
    PCM_PARTIAL_RESOURCE_DESCRIPTOR mem = SunxiResource(Translated, CmResourceTypeMemory, 0, 0);
    if (!mem || mem->u.Memory.Length < OHCI_MIN_MMIO_BYTES) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    c->Regs = (PUCHAR)MmMapIoSpaceEx(mem->u.Memory.Start, mem->u.Memory.Length, PAGE_READWRITE | PAGE_NOCACHE);
    if (!c->Regs) return STATUS_INSUFFICIENT_RESOURCES;
    c->RegBytes = mem->u.Memory.Length;

    OHCI_HW_IO io = MakeOhciIo(c);
    uint32_t rev = 0u;
    if (!OhciHwCheckRevision(&io, &rev)) {
        MmUnmapIoSpace(c->Regs, c->RegBytes);
        c->Regs = NULL;
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    WDF_DMA_ENABLER_CONFIG dmaCfg;
    WDF_DMA_ENABLER_CONFIG_INIT(&dmaCfg, WdfDmaProfilePacket, sizeof(OHCI_DMA_POOL));
    NTSTATUS status = WdfDmaEnablerCreate(Device, &dmaCfg, WDF_NO_OBJECT_ATTRIBUTES, &c->DmaEnabler);
    if (NT_SUCCESS(status)) {
        status = WdfCommonBufferCreate(c->DmaEnabler, sizeof(OHCI_DMA_POOL), WDF_NO_OBJECT_ATTRIBUTES, &c->DmaCommonBuf);
    }
    if (!NT_SUCCESS(status)) {
        MmUnmapIoSpace(c->Regs, c->RegBytes);
        c->Regs = NULL;
        return status;
    }

    c->DmaVa = (OHCI_DMA_POOL *)WdfCommonBufferGetAlignedVirtualAddress(c->DmaCommonBuf);
    c->DmaPa = WdfCommonBufferGetAlignedLogicalAddress(c->DmaCommonBuf);
    RtlZeroMemory(c->DmaVa, sizeof(OHCI_DMA_POOL));
    OhciInitPeriodicTree(&c->DmaVa->Hcca, c->DmaVa->IntTree, DmaPhysOf(c, c->DmaVa->IntTree));
    return STATUS_SUCCESS;
}

static NTSTATUS OhciD0Entry(_In_ WDFDEVICE Device, _In_ WDF_POWER_DEVICE_STATE Previous)
{
    UNREFERENCED_PARAMETER(Previous);
    OHCI_CONTROLLER *c = OhciCtrl(Device);
    if (!c->Regs || !c->DmaVa) return STATUS_INVALID_DEVICE_STATE;
    OHCI_HW_IO io = MakeOhciIo(c);
    if (!OhciHwStart(&io, c->DmaPa.LowPart, &c->NumPorts)) {
        return STATUS_IO_DEVICE_ERROR;
    }
    c->Running = TRUE;
    return STATUS_SUCCESS;
}

static NTSTATUS OhciD0Exit(_In_ WDFDEVICE Device, _In_ WDF_POWER_DEVICE_STATE Target)
{
    UNREFERENCED_PARAMETER(Target);
    OHCI_CONTROLLER *c = OhciCtrl(Device);
    c->Running = FALSE;
    if (c->Regs) {
        OHCI_HW_IO io = MakeOhciIo(c);
        OhciHwStop(&io);
    }
    /* Complete any pending Root Hub interrupt IRP so power transition never hangs */
    WDFREQUEST rhReq = NULL;
    KIRQL oldIrql;
    KeAcquireSpinLock(&c->Lock, &oldIrql);
    rhReq = c->PendingRhIrp;
    c->PendingRhIrp = NULL;
    /* STATUS_CANCELLED: OhciRhCancel owns it. Under the lock, see OhciDpc. */
    if (rhReq && WdfRequestUnmarkCancelable(rhReq) == STATUS_CANCELLED) rhReq = NULL;
    KeReleaseSpinLock(&c->Lock, oldIrql);
    if (rhReq) {
        WdfRequestComplete(rhReq, STATUS_CANCELLED);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS OhciRelease(_In_ WDFDEVICE Device, _In_ WDFCMRESLIST Translated)
{
    UNREFERENCED_PARAMETER(Translated);
    OHCI_CONTROLLER *c = OhciCtrl(Device);
    c->Running = FALSE;
    if (c->Regs) {
        OHCI_HW_IO io = MakeOhciIo(c);
        OhciHwStop(&io);
        MmUnmapIoSpace(c->Regs, c->RegBytes);
        c->Regs = NULL;
    }
    OhciFreeIsoBufs(c);
    if (c->DmaCommonBuf) { WdfObjectDelete(c->DmaCommonBuf); c->DmaCommonBuf = NULL; }
    if (c->DmaEnabler)   { WdfObjectDelete(c->DmaEnabler);   c->DmaEnabler = NULL; }
    c->DmaVa = NULL;
    return STATUS_SUCCESS;
}

static EVT_WDF_DRIVER_DEVICE_ADD OhciDeviceAdd;
static EVT_WDF_DRIVER_UNLOAD OhciUnload;

static NTSTATUS OhciDeviceAdd(_In_ WDFDRIVER Driver, _Inout_ PWDFDEVICE_INIT DeviceInit)
{
    UNREFERENCED_PARAMETER(Driver);
    NTSTATUS status = UcxInitializeDeviceInit(DeviceInit);
    if (!NT_SUCCESS(status)) return status;

    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = OhciPrepare;
    pnp.EvtDeviceReleaseHardware = OhciRelease;
    pnp.EvtDeviceD0Entry = OhciD0Entry;
    pnp.EvtDeviceD0Exit = OhciD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnp);

    WDF_OBJECT_ATTRIBUTES attr;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, OHCI_CONTROLLER);
    WDFDEVICE device = NULL;
    status = WdfDeviceCreate(&DeviceInit, &attr, &device);
    if (!NT_SUCCESS(status)) return status;

    OHCI_CONTROLLER *c = OhciCtrl(device);
    RtlZeroMemory(c, sizeof(*c));
    c->Device = device;
    KeInitializeSpinLock(&c->Lock);
    InitializeListHead(&c->IsoList);
    InitializeListHead(&c->FreeIsoBufs);

    WDF_INTERRUPT_CONFIG icfg;
    WDF_INTERRUPT_CONFIG_INIT(&icfg, OhciIsr, OhciDpc);
    status = WdfInterruptCreate(device, &icfg, WDF_NO_OBJECT_ATTRIBUTES, &c->Interrupt);
    if (!NT_SUCCESS(status)) return status;

    UCX_CONTROLLER_CONFIG ucfg;
    UCX_CONTROLLER_CONFIG_INIT(&ucfg, "sunxi_ohci");
    UCX_CONTROLLER_CONFIG_SET_ACPI_INFO(&ucfg, "RADX", "A320", "0001");
    ucfg.EvtControllerUsbDeviceAdd = OhciUsbDeviceAdd;
    ucfg.EvtControllerQueryUsbCapability = OhciQueryCapability;
    ucfg.EvtControllerReset = OhciControllerReset;
    ucfg.EvtControllerGetCurrentFrameNumber = OhciGetFrameNumber;

    WDF_OBJECT_ATTRIBUTES uattr;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&uattr, OHCI_CTRL_REF);
    status = UcxControllerCreate(device, &ucfg, &uattr, &c->UcxController);
    if (!NT_SUCCESS(status)) return status;
    OhciCtrlRef(c->UcxController)->Ctrl = c;

    UCX_ROOTHUB_CONFIG rhCfg;
    UCX_ROOTHUB_CONFIG_INIT(&rhCfg,
        OhciRhClearHubFeature, OhciRhClearPortFeature, OhciRhGetHubStatus,
        OhciRhGetPortStatus, OhciRhSetHubFeature, OhciRhSetPortFeature,
        OhciRhGetPortErrorCount, OhciRhInterruptTx, OhciRhGetInfo,
        OhciRhGet20PortInfo, OhciRhGet30PortInfo);

    WDF_OBJECT_ATTRIBUTES rattr;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&rattr, OHCI_CTRL_REF);
    status = UcxRootHubCreate(c->UcxController, &rhCfg, &rattr, &c->RootHub);
    if (!NT_SUCCESS(status)) return status;
    OhciCtrlRef(c->RootHub)->Ctrl = c;
    return STATUS_SUCCESS;
}

static VOID OhciUnload(_In_ WDFDRIVER Driver)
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
    WDF_DRIVER_CONFIG_INIT(&cfg, OhciDeviceAdd);
    cfg.EvtDriverUnload = OhciUnload;
    status = WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &cfg, WDF_NO_HANDLE);
    if (!NT_SUCCESS(status)) SunxiLogUnregister();
    return status;
}

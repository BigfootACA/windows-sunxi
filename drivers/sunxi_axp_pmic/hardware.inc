// Word offsets for the firmware-described sun8i NMI resource.
#define NMI_ENABLE 1
#define NMI_PENDING 2
// AXP8191 register definitions from radxa/allwinner-bsp at 65cfe558,
// drivers/include/axp2101.h and drivers/mfd/axp2101.c.
static NTSTATUS ReadReg(PMIC *p, UCHAR address, UCHAR *value)
{
    SPB_TRANSFER_LIST_AND_ENTRIES(2) list;
    WDF_MEMORY_DESCRIPTOR buffer;
    ULONG_PTR transferred = 0;
    NTSTATUS status;
    SPB_TRANSFER_LIST_INIT(&list.List, 2);
    list.List.Transfers[0] = SPB_TRANSFER_LIST_ENTRY_INIT_SIMPLE(SpbTransferDirectionToDevice, 0, &address, 1);
    list.ExtraTransfers[0] = SPB_TRANSFER_LIST_ENTRY_INIT_SIMPLE(SpbTransferDirectionFromDevice, 0, value, 1);
    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&buffer, &list, sizeof(list));
    status = WdfIoTargetSendIoctlSynchronously(p->Bus, NULL, IOCTL_SPB_EXECUTE_SEQUENCE, &buffer, NULL, NULL, &transferred);
    return NT_SUCCESS(status) && transferred != 2 ? STATUS_DEVICE_DATA_ERROR : status;
}

static NTSTATUS WriteReg(PMIC *p, UCHAR address, UCHAR value)
{
    UCHAR bytes[] = { address, value };
    WDF_MEMORY_DESCRIPTOR buffer;
    ULONG_PTR transferred = 0;
    NTSTATUS status;
    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&buffer, bytes, sizeof(bytes));
    status = WdfIoTargetSendWriteSynchronously(p->Bus, NULL, &buffer, NULL, NULL, &transferred);
    return NT_SUCCESS(status) && transferred != 2 ? STATUS_DEVICE_DATA_ERROR : status;
}

#include "regulator.inc"
EVT_WDF_INTERRUPT_ISR PmicIsr;
EVT_WDF_INTERRUPT_ENABLE PmicIrqEnable;
EVT_WDF_INTERRUPT_DISABLE PmicIrqDisable;

BOOLEAN PmicIsr(WDFINTERRUPT interrupt, ULONG message)
{
    WDFDEVICE device = WdfInterruptGetDevice(interrupt);
    PMIC *p = PmicContext(device);
    UCHAR edges = 0, bank;
    BOOLEAN handled = FALSE;
    UNREFERENCED_PARAMETER(message);
    if (p->Nmi && !(READ_REGISTER_ULONG(p->Nmi + NMI_PENDING) & 1)) return FALSE;
    for (bank = 0; bank < p->Chip->Banks; bank++) {
        UCHAR statusReg = (UCHAR)((p->Chip->Banks == 1 ? 0x21 : 0x48) + bank);
        UCHAR enableReg = (UCHAR)((p->Chip->Banks == 1 ? 0x20 : 0x40) + bank);
        UCHAR pending = 0, enabled = 0;
        if (!NT_SUCCESS(ReadReg(p, statusReg, &pending))) goto fault;
        if (!pending) continue;
        if (!NT_SUCCESS(ReadReg(p, enableReg, &enabled))) goto fault;
        pending &= enabled;
        if (!pending) continue;
        if (!NT_SUCCESS(WriteReg(p, statusReg, pending))) goto fault;
        if (statusReg == p->Chip->Status) edges = pending;
        handled = TRUE;
    }
    if (p->Nmi) WRITE_REGISTER_ULONG(p->Nmi + NMI_PENDING, 1);
    if (edges & p->Chip->Press) PmicNotify(device, TRUE);
    if (edges & p->Chip->Release) PmicNotify(device, FALSE);
    return handled || p->Nmi != NULL;
fault:
    if (p->Nmi) WRITE_REGISTER_ULONG(p->Nmi + NMI_ENABLE, 0);
    WdfDeviceSetFailed(device, WdfDeviceFailedAttemptRestart);
    return TRUE;
}

/* Test override (GPU timing experiment): Parameters\Dcdc4Microvolts
   (REG_DWORD, 800000..1000000) sets the AXP8191 dcdc4 (vdd-gpu) rail each
   time the PMIC comes online; the DSD min/max of the rail still apply. No
   value leaves the rail as firmware left it. Caller holds p->Lock, Online. */
static VOID ApplyRailOverride(WDFDEVICE device, PMIC *p)
{
    DECLARE_CONST_UNICODE_STRING(valueName, L"Dcdc4Microvolts");
    WDFKEY key;
    ULONG uv = 0, readback = 0, k;
    NTSTATUS s = WdfDriverOpenParametersRegistryKey(WdfGetDriver(), KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, &key);
    if (!NT_SUCCESS(s)) return;
    s = WdfRegistryQueryULong(key, &valueName, &uv);
    WdfRegistryClose(key);
    if (!NT_SUCCESS(s)) return;
    for (k = 0; k < p->Chip->Count; k++)
        if (!strcmp(p->Chip->Table[k].Node, "dcdc4") && p->Rails[k].Name) break;
    if (k == p->Chip->Count || uv < 800000 || uv > 1000000) {
        KdPrintEx((DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL, "sunxi_axp_pmic: Dcdc4Microvolts %lu ignored\n", uv));
        return;
    }
    s = RailLocked(device, k, SetUv, &uv);
    (void)RailLocked(device, k, GetUv, &readback);
    KdPrintEx((DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL, "sunxi_axp_pmic: dcdc4 -> %lu uV: 0x%08lx, readback %lu uV\n", uv, s, readback));
}

NTSTATUS PmicIrqEnable(WDFINTERRUPT interrupt, WDFDEVICE device)
{
    PMIC *p = PmicContext(device);
    NTSTATUS status;
    UNREFERENCED_PARAMETER(interrupt);
    status = ReadReg(p, p->Chip->Enable, &p->SavedEnable);
    if (NT_SUCCESS(status)) status = WriteReg(p, p->Chip->Enable, p->SavedEnable | p->Chip->Press | p->Chip->Release);
    if (!NT_SUCCESS(status)) return status;
    WdfWaitLockAcquire(p->Lock, NULL);
    p->Online = TRUE;
    ApplyRailOverride(device, p);
    WdfWaitLockRelease(p->Lock);
    if (p->Nmi) WRITE_REGISTER_ULONG(p->Nmi + NMI_ENABLE, 1);
    return STATUS_SUCCESS;
}

NTSTATUS PmicIrqDisable(WDFINTERRUPT interrupt, WDFDEVICE device)
{
    PMIC *p = PmicContext(device);
    UNREFERENCED_PARAMETER(interrupt);
    if (p->Nmi) WRITE_REGISTER_ULONG(p->Nmi + NMI_ENABLE, 0);
    WdfWaitLockAcquire(p->Lock, NULL);
    p->Online = FALSE;
    EndClaims(p);
    WdfWaitLockRelease(p->Lock);
    return WriteReg(p, p->Chip->Enable, p->SavedEnable);
}

EVT_WDF_DEVICE_PREPARE_HARDWARE PmicPrepare;
EVT_WDF_DEVICE_RELEASE_HARDWARE PmicRelease;
NTSTATUS PmicPrepare(WDFDEVICE device, WDFCMRESLIST raw, WDFCMRESLIST translated)
{
    PMIC *p = PmicContext(device);
    const SUNXI_VARIANT *variant = NULL;
    PCM_PARTIAL_RESOURCE_DESCRIPTOR irq = NULL, irqRaw = NULL, bus = NULL, memory = NULL;
    DECLARE_UNICODE_STRING_SIZE(path, RESOURCE_HUB_PATH_SIZE);
    WDF_IO_TARGET_OPEN_PARAMS open;
    WDF_INTERRUPT_CONFIG config;
    NTSTATUS status;
    UCHAR id = 0;
    ULONG i;
    status = SunxiEvaluateDsd(WdfDeviceWdmGetPhysicalDevice(device), &p->Dsd);
    if (NT_SUCCESS(status)) status = SunxiCheckInterface(p->Dsd);
    if (NT_SUCCESS(status)) status = SunxiMatchCompatible(p->Dsd, Variants, RTL_NUMBER_OF(Variants), &variant);
    if (!NT_SUCCESS(status)) return status;
    if (!variant || !variant->Data) return STATUS_NOT_SUPPORTED;
    p->Chip = (const CHIP *)variant->Data;
    for (i = 0; i < WdfCmResourceListGetCount(translated); i++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR r = WdfCmResourceListGetDescriptor(translated, i);
        if (r->Type == CmResourceTypeInterrupt) {
            irq = r;
            irqRaw = WdfCmResourceListGetDescriptor(raw, i);
        } else if (r->Type == CmResourceTypeMemory) memory = r;
        else if (r->Type == CmResourceTypeConnection &&
                 r->u.Connection.Class == CM_RESOURCE_CONNECTION_CLASS_SERIAL &&
                 r->u.Connection.Type == CM_RESOURCE_CONNECTION_TYPE_SERIAL_I2C) bus = r;
    }
    if (!bus || !irq || !irqRaw) return STATUS_DEVICE_CONFIGURATION_ERROR;
    if (memory) {
        SUNXI_ARG arg;
        ULONGLONG input;
        PCSTR trigger;
        if (memory->u.Memory.Length < 12 ||
            !NT_SUCCESS(SunxiProperty(p->Dsd, "sunxi,nmi-input", &arg)) ||
            !NT_SUCCESS(SunxiInteger(arg, &input)) || input != 0 ||
            !NT_SUCCESS(SunxiProperty(p->Dsd, "sunxi,nmi-trigger", &arg)) ||
            !NT_SUCCESS(SunxiString(arg, &trigger)) || strcmp(trigger, "level-low"))
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        p->Nmi = MmMapIoSpaceEx(memory->u.Memory.Start, 12, PAGE_READWRITE | PAGE_NOCACHE);
        if (!p->Nmi) return STATUS_INSUFFICIENT_RESOURCES;
    }
    status = RESOURCE_HUB_CREATE_PATH_FROM_ID(&path, bus->u.Connection.IdLowPart, bus->u.Connection.IdHighPart);
    if (NT_SUCCESS(status)) status = WdfIoTargetCreate(device, WDF_NO_OBJECT_ATTRIBUTES, &p->Bus);
    if (!NT_SUCCESS(status)) return status;
    WDF_IO_TARGET_OPEN_PARAMS_INIT_OPEN_BY_NAME(&open, &path, GENERIC_READ | GENERIC_WRITE);
    status = WdfIoTargetOpen(p->Bus, &open);
    if (NT_SUCCESS(status)) status = ParseRails(p);
    if (NT_SUCCESS(status) && p->Chip->Id != 0xff) status = ReadReg(p, p->Chip->Id, &id);
    if (!NT_SUCCESS(status)) return status;
    if (p->Chip->Id != 0xff) KdPrintEx((DPFLTR_IHVDRIVER_ID, DPFLTR_INFO_LEVEL, "sunxi_axp_pmic: %s chip ID %02x\n", variant->Compatible, id));
    PmicSetModel(device, variant->Compatible, p->Chip->Id != 0xff, id);
    p->SlaveDcdc2 = FALSE;
    if (p->Chip->DualPhase) {
        status = ReadReg(p, 0x22, &id);
        if (!NT_SUCCESS(status)) return status;
        p->SlaveDcdc2 = !!(id & 2);
    }
    for (i = 0; i < p->Chip->Count; i++) {
        const RAIL *r = &p->Chip->Table[i];
        UCHAR selector = 0;
        if (!p->Rails[i].Name) continue;
        if (r->Mask) {
            status = ReadReg(p, r->VoltageReg, &selector);
            if (!NT_SUCCESS(status)) return status;
            selector = r->Curve == 16 ? selector >> 4 : selector & r->Mask;
        }
        KdPrintEx((DPFLTR_IHVDRIVER_ID, DPFLTR_INFO_LEVEL, "sunxi_axp_pmic: rail %s (%s), %lu uV (0=unknown)\n", p->Rails[i].Name,r->Node,Decode(r,selector)));
    }
    WDF_INTERRUPT_CONFIG_INIT(&config, PmicIsr, NULL);
    config.PassiveHandling = TRUE;
    config.InterruptRaw = irqRaw;
    config.InterruptTranslated = irq;
    config.EvtInterruptEnable = PmicIrqEnable;
    config.EvtInterruptDisable = PmicIrqDisable;
    return WdfInterruptCreate(device, &config, WDF_NO_OBJECT_ATTRIBUTES, &p->Irq);
}

NTSTATUS PmicRelease(WDFDEVICE device, WDFCMRESLIST translated)
{
    PMIC *p = PmicContext(device);
    UNREFERENCED_PARAMETER(translated);
    WdfWaitLockAcquire(p->Lock, NULL);
    p->Online = FALSE;
    EndClaims(p);
    ClearSubscription(p);
    WdfWaitLockRelease(p->Lock);
    if (p->Irq) { WdfObjectDelete(p->Irq); p->Irq = NULL; }
    if (p->Bus) { WdfObjectDelete(p->Bus); p->Bus = NULL; }
    if (p->Nmi) { MmUnmapIoSpace(p->Nmi, 12); p->Nmi = NULL; }
    if (p->Dsd) { ExFreePool(p->Dsd); p->Dsd = NULL; }
    return STATUS_SUCCESS;
}

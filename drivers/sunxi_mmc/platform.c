/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <ntifs.h>
#include <initguid.h>
#include "smhc.h"
#include <ntstrsafe.h>
#include "../sunxi_gpio/voltage.h"
#include "../sunxi_axp_pmic/sunxi_axp_pek_interface.h"
#include "../sunxi_axp_pmic/sunxi_regulator_interface.h"

static const GUID GpioVoltageQuery = SUNXI_GPIO_VOLTAGE_INTERFACE_GUID;

static const MMC_VARIANT Vendor46 = {0x200,4096,0x300f00f0,0,TRUE,TRUE,TRUE,TRUE};
static const MMC_VARIANT Vendor53 = {0x200,4096,0x200700f8,0,TRUE,TRUE,TRUE,TRUE};
static const MMC_VARIANT Vendor56 = {0x200,2048,0x300f00f0,0,TRUE,TRUE,TRUE,TRUE};
static const MMC_VARIANT D1Class = {0x200,8192,0x300f00f0,2,FALSE,TRUE,TRUE,TRUE};
static const MMC_VARIANT H616Class = {0x200,32768,0x300f00f0,2,FALSE,TRUE,TRUE,TRUE};
static const MMC_VARIANT A100Emmc = {0x200,4096,0x300f00f0,2,FALSE,TRUE,FALSE,TRUE};
static const SUNXI_VARIANT MmcVariants[] = {
    {"allwinner,sunxi-mmc-v4p6x", &Vendor46},
    {"allwinner,sunxi-mmc-v5p3x", &Vendor53},
    {"allwinner,sunxi-mmc-v5p6x", &Vendor56},
    {"allwinner,sun55i-a523-mmc", &D1Class},
    {"allwinner,sun20i-d1-mmc", &D1Class},
    {"allwinner,sun50i-a100-mmc", &D1Class},
    {"allwinner,sun50i-a100-emmc", &A100Emmc},
    {"allwinner,sun50i-h616-mmc", &H616Class}
};

static NTSTATUS ReadInteger(SUNXI_DSD dsd, PCSTR name, PULONG value, BOOLEAN required)
{
    SUNXI_ARG arg;
    ULONGLONG raw = 0;
    NTSTATUS status = SunxiProperty(dsd, name, &arg);
    if (!required && status == STATUS_NOT_FOUND) return STATUS_SUCCESS;
    if (NT_SUCCESS(status)) status = SunxiInteger(arg, &raw);
    if (!NT_SUCCESS(status)) return status;
    if (raw > MAXULONG) return STATUS_ACPI_INVALID_DATA;
    *value = (ULONG)raw;
    return STATUS_SUCCESS;
}

static BOOLEAN ReadFlag(SUNXI_DSD dsd, PCSTR name)
{
    ULONG value = 0;
    return NT_SUCCESS(ReadInteger(dsd,name,&value,FALSE)) && value == 1;
}

static NTSTATUS OptionalText(SUNXI_DSD dsd, PCSTR name, PCHAR text, SIZE_T capacity, BOOLEAN path)
{
    SUNXI_ARG arg;
    PCSTR value = NULL;
    NTSTATUS status = SunxiProperty(dsd, name, &arg);
    if (status == STATUS_NOT_FOUND) return STATUS_SUCCESS;
    if (NT_SUCCESS(status)) status = path ? SunxiReference(arg, &value) : SunxiString(arg, &value);
    if (!NT_SUCCESS(status)) return status;
    if ((path && value[0] != '\\') || !value[0]) return STATUS_ACPI_INVALID_DATA;
    return RtlStringCbCopyA(text,capacity,value);
}

NTSTATUS MmcReadFirmware(MMC_SLOT *Slot)
{
    SUNXI_DSD dsd = NULL;
    const SUNXI_VARIANT *variant = NULL;
    ULONG fixedMillivolts = 0;
    NTSTATUS status = SunxiEvaluateDsd(Slot->Pdo, &dsd);
    if (!NT_SUCCESS(status)) return status;
    status = SunxiCheckInterface(dsd);
    if (NT_SUCCESS(status)) status = SunxiMatchCompatible(dsd,MmcVariants,RTL_NUMBER_OF(MmcVariants),&variant);
    if (NT_SUCCESS(status)) status = ReadInteger(dsd,"sunxi,input-clock-hz",&Slot->InputHz,TRUE);
    if (NT_SUCCESS(status)) status = ReadInteger(dsd,"max-frequency",&Slot->MaxHz,TRUE);
    if (NT_SUCCESS(status)) status = ReadInteger(dsd,"bus-width",&Slot->BusWidth,TRUE);
    if (NT_SUCCESS(status)) status = ReadInteger(dsd,"sunxi,fixed-io-millivolts",&fixedMillivolts,FALSE);
    if (NT_SUCCESS(status)) status = ReadInteger(dsd,"sunxi,io-voltage-bank",&Slot->VoltageBank,FALSE);
    if (NT_SUCCESS(status)) status = OptionalText(dsd,"sunxi,vqmmc-controller",Slot->PmicPath,sizeof(Slot->PmicPath),TRUE);
    if (NT_SUCCESS(status)) status = OptionalText(dsd,"sunxi,io-voltage-controller",Slot->GpioPath,sizeof(Slot->GpioPath),TRUE);
    if (NT_SUCCESS(status)) status = OptionalText(dsd,"vqmmc",Slot->RailName,sizeof(Slot->RailName),FALSE);
    if (NT_SUCCESS(status)) status = OptionalText(dsd,"sunxi,vqmmc-1v8",Slot->Rail18,sizeof(Slot->Rail18),FALSE);
    if (NT_SUCCESS(status)) status = OptionalText(dsd,"sunxi,vqmmc-3v3",Slot->Rail33,sizeof(Slot->Rail33),FALSE);
    if (NT_SUCCESS(status)) status = OptionalText(dsd,"sunxi,cd-controller",Slot->CdPath,sizeof(Slot->CdPath),TRUE);
    if (NT_SUCCESS(status) && Slot->CdPath[0]) status = ReadInteger(dsd,"sunxi,cd-bank",&Slot->CdBank,TRUE);
    if (NT_SUCCESS(status) && Slot->CdPath[0]) status = ReadInteger(dsd,"sunxi,cd-pin",&Slot->CdPin,TRUE);
    if (!NT_SUCCESS(status)) goto exit;

    if (!variant || Slot->InputHz < 400000 || Slot->MaxHz < 400000 ||
        (Slot->BusWidth != 1 && Slot->BusWidth != 4 && Slot->BusWidth != 8) ||
        (fixedMillivolts != 0 && fixedMillivolts != 1800 && fixedMillivolts != 3300) ||
        (Slot->Rail18[0] != 0) != (Slot->Rail33[0] != 0) ||
        (Slot->RailName[0] && Slot->Rail18[0]) ||
        (Slot->GpioPath[0] && Slot->VoltageBank != 5)) {
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto exit;
    }
    Slot->Variant = variant->Data;
    Slot->AddressShift = Slot->Variant->FixedAddressShift;
    if (Slot->Variant->ReadVersion) {
        ULONG version = MmcRead(Slot, SmVersion) & 0xffffff;
        if (version == 0x40502 || version >= 0x50300) Slot->AddressShift = 2;
    }
    Slot->NonRemovable = ReadFlag(dsd,"non-removable");
    Slot->Sdio = ReadFlag(dsd,"cap-sdio-irq");
    Slot->NativeCardDetect = ReadFlag(dsd,"sunxi,native-card-detect");
    Slot->CdActiveHigh = ReadFlag(dsd,"sunxi,cd-active-high");
    Slot->CdPresent = TRUE;
    if (Slot->CdPath[0] && (Slot->NonRemovable || Slot->NativeCardDetect || Slot->CdPin >= 32)) {
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto exit;
    }
    Slot->HighSpeed = ReadFlag(dsd,"cap-sd-highspeed") || ReadFlag(dsd,"cap-mmc-highspeed");
    Slot->FixedIo18 = fixedMillivolts == 1800;
    {
        // Removable SD UHS-I (v5p3x) and non-removable 8-bit eMMC DDR52/HS200 (v5p3x).
        const BOOLEAN io18 = Slot->Variant == &Vendor53 && !Slot->NonRemovable &&
            !Slot->Sdio && Slot->BusWidth == 4 && !fixedMillivolts &&
            !ReadFlag(dsd,"no-1-8-v") && Slot->PmicPath[0] && Slot->GpioPath[0] &&
            (Slot->RailName[0] || Slot->Rail18[0]);
        const BOOLEAN emmc8 = Slot->NonRemovable && !Slot->Sdio && Slot->BusWidth == 8 &&
            fixedMillivolts != 3300 && !ReadFlag(dsd,"no-1-8-v");
        ULONG limit = min(Slot->MaxHz, Slot->InputHz / 2);
        Slot->UhsSdr50 = io18 && limit >= 100000000 && ReadFlag(dsd,"sd-uhs-sdr50");
        Slot->UhsDdr50 = io18 && Slot->InputHz >= 200000000 &&
            limit >= 50000000 && ReadFlag(dsd,"sd-uhs-ddr50");
        Slot->UhsSdr104 = io18 && limit > 100000000 && ReadFlag(dsd,"sd-uhs-sdr104");
        const BOOLEAN hs200 = emmc8 && limit >= 200000000 && ReadFlag(dsd,"mmc-hs200-1_8v");
        // Parse TM4 SM3 tuning seeds for telemetry, but keep v4p6x HS200
        // disabled: CMD21 tuning leaves CmdStart wedged on Radxa CM-A7 eMMC
        // (0x7B during boot) and requires hardware-qualified delay-line
        // calibration and per-tap host reset before enabling.
        (void)ReadInteger(dsd,"sdc_tm4_sm3_freq0",&Slot->Tm4Sm3[0],FALSE);
        (void)ReadInteger(dsd,"sdc_tm4_sm3_freq1",&Slot->Tm4Sm3[1],FALSE);
        Slot->Tm4 = FALSE;
        Slot->EmmcHs200 = hs200 && Slot->Variant == &Vendor53;
        // Avoid DDR52 on a fixed 400 MHz HS200 module clock (sample phases differ
        // from 200 MHz); fall back cleanly to 52 MHz SDR if HS200 is not chosen.
        Slot->EmmcDdr52 = emmc8 && Slot->Variant == &Vendor53 && !Slot->EmmcHs200 && Slot->InputHz >= 200000000 &&
            limit >= 50000000 && (ReadFlag(dsd,"mmc-ddr-1_8v") || Slot->HighSpeed);
        Slot->MaxHz = min(Slot->MaxHz, (Slot->UhsSdr104 || Slot->EmmcHs200) ? 208000000UL :
            Slot->UhsSdr50 ? 100000000UL : (Slot->HighSpeed || Slot->UhsDdr50 || Slot->EmmcDdr52) ?
            52000000UL : 25000000UL);
    }
    Slot->AtIo18 = Slot->FixedIo18 || Slot->EmmcDdr52 || Slot->EmmcHs200;
    SunxiLogBinding(variant->Compatible,1);
    TraceLoggingWrite(SunxiTrace,"MmcCapabilities",
        TraceLoggingUInt32(Slot->InputHz,"InputClockHz"),
        TraceLoggingUInt32(Slot->MaxHz,"MaximumBusHz"),
        TraceLoggingBoolean(Slot->Tm4,"Tm4"),
        TraceLoggingHexUInt32(Slot->Tm4Sm3[0],"Sm3Freq0"),
        TraceLoggingHexUInt32(Slot->Tm4Sm3[1],"Sm3Freq1"),
        TraceLoggingBoolean(Slot->Variant->HasCalibration,"CalibrationRegisters"));
exit:
    ExFreePool(dsd);
    return status;
}

static NTSTATUS EnumObjects(PDEVICE_OBJECT pdo, PVOID output, ULONG size, PULONG_PTR returned)
{
    ACPI_ENUM_CHILDREN_INPUT_BUFFER input = {0};
    KEVENT event;
    IO_STATUS_BLOCK ios = {0};
    input.Signature = ACPI_ENUM_CHILDREN_INPUT_BUFFER_SIGNATURE;
    input.Flags = ENUM_CHILDREN_IMMEDIATE_ONLY;
    KeInitializeEvent(&event, NotificationEvent, FALSE);
    PIRP irp = IoBuildDeviceIoControlRequest(IOCTL_ACPI_ENUM_CHILDREN,pdo,
        &input,sizeof(input),output,size,FALSE,&event,&ios);
    if (!irp) return STATUS_INSUFFICIENT_RESOURCES;
    NTSTATUS status = IoCallDriver(pdo,irp);
    if (status == STATUS_PENDING) {
        KeWaitForSingleObject(&event,Executive,KernelMode,FALSE,NULL);
        status = ios.Status;
    }
    *returned = ios.Information;
    return status;
}

// Firmware writes NameSeg-padded paths ("\_SB_.GPI0"); ACPI reports the
// expanded name without the trailing underscores ("\_SB.GPI0").
static BOOLEAN SamePath(PCSTR a, PCSTR b)
{
    if (*a++ != '\\' || *b++ != '\\') return FALSE;
    for (;;) {
        for (ULONG i = 0; i < 4; ++i) {
            CHAR x = !*a || *a == '.' ? '_' : *a++;
            CHAR y = !*b || *b == '.' ? '_' : *b++;
            if (x >= 'a' && x <= 'z') x -= 'a' - 'A';
            if (y >= 'a' && y <= 'z') y -= 'a' - 'A';
            if (x != y) return FALSE;
        }
        if (!*a || !*b) return *a == *b;
        if (*a++ != '.' || *b++ != '.') return FALSE;
    }
}

static BOOLEAN ProviderPath(PDEVICE_OBJECT pdo, PCSTR match)
{
    ULONG size = 1024;
    PACPI_ENUM_CHILDREN_OUTPUT_BUFFER output = ExAllocatePool2(POOL_FLAG_PAGED,size,'poMS');
    BOOLEAN result = FALSE;
    ULONG_PTR returned = 0;
    if (!output) return FALSE;
    NTSTATUS status = EnumObjects(pdo,output,size,&returned);
    if (status == STATUS_BUFFER_OVERFLOW && output->NumberOfChildren > size &&
        output->NumberOfChildren <= 64*1024) {
        size = output->NumberOfChildren;
        ExFreePool(output);
        output = ExAllocatePool2(POOL_FLAG_PAGED,size,'poMS');
        if (!output) return FALSE;
        status = EnumObjects(pdo,output,size,&returned);
    }
    if (NT_SUCCESS(status) && returned >= FIELD_OFFSET(ACPI_ENUM_CHILDREN_OUTPUT_BUFFER,Children) &&
        returned <= size && output->Signature == ACPI_ENUM_CHILDREN_OUTPUT_BUFFER_SIGNATURE) {
        PUCHAR end = (PUCHAR)output + returned;
        PACPI_ENUM_CHILD child = output->Children;
        PCSTR ownPath = NULL;
        ULONG shortest = MAXULONG;
        for (ULONG i = 0; i < output->NumberOfChildren; ++i) {
            if ((PUCHAR)child > end ||
                (SIZE_T)(end - (PUCHAR)child) < FIELD_OFFSET(ACPI_ENUM_CHILD,Name) ||
                !child->NameLength || child->NameLength > (ULONG_PTR)(end - (PUCHAR)child->Name) ||
                child->Name[child->NameLength-1] != '\0') {
                ownPath = NULL;
                break;
            }
            if (child->Name[0] == '\\' && child->NameLength < shortest) {
                shortest = child->NameLength;
                ownPath = child->Name;
            }
            child = ACPI_ENUM_CHILD_NEXT(child);
        }
        if (ownPath) result = SamePath(ownPath,match);
    }
    ExFreePool(output);
    return result;
}

static NTSTATUS CompleteQuery(PDEVICE_OBJECT Device, PIRP Irp, PVOID Context)
{
    UNREFERENCED_PARAMETER(Device);
    UNREFERENCED_PARAMETER(Irp);
    KeSetEvent(Context,IO_NO_INCREMENT,FALSE);
    return STATUS_MORE_PROCESSING_REQUIRED;
}

static NTSTATUS QueryInterface(PDEVICE_OBJECT target, const GUID *id, PINTERFACE iface, USHORT size)
{
    KEVENT event;
    PIRP irp = IoAllocateIrp(target->StackSize,FALSE);
    if (!irp) return STATUS_INSUFFICIENT_RESOURCES;
    KeInitializeEvent(&event,NotificationEvent,FALSE);
    PIO_STACK_LOCATION stack = IoGetNextIrpStackLocation(irp);
    stack->MajorFunction = IRP_MJ_PNP;
    stack->MinorFunction = IRP_MN_QUERY_INTERFACE;
    stack->Parameters.QueryInterface.InterfaceType = id;
    stack->Parameters.QueryInterface.Size = size;
    stack->Parameters.QueryInterface.Version = 1;
    stack->Parameters.QueryInterface.Interface = iface;
    irp->IoStatus.Status = STATUS_NOT_SUPPORTED;
    IoSetCompletionRoutine(irp,CompleteQuery,&event,TRUE,TRUE,TRUE);
    NTSTATUS status = IoCallDriver(target,irp);
    if (status == STATUS_PENDING) KeWaitForSingleObject(&event,Executive,KernelMode,FALSE,NULL);
    status = irp->IoStatus.Status;
    IoFreeIrp(irp);
    return status;
}

static NTSTATUS FindProvider(const GUID *discovery, PCSTR path, const GUID *query,
    PINTERFACE iface, USHORT size)
{
    PWSTR links = NULL;
    NTSTATUS status = IoGetDeviceInterfaces(discovery,NULL,0,&links);
    if (!NT_SUCCESS(status)) return status;
    status = STATUS_NOT_FOUND;
    for (PWSTR link = links; link && *link;) {
        UNICODE_STRING name;
        PFILE_OBJECT file;
        PDEVICE_OBJECT target;
        RtlInitUnicodeString(&name,link);
        link += name.Length / sizeof(WCHAR) + 1;
        if (!NT_SUCCESS(IoGetDeviceObjectPointer(&name,FILE_READ_DATA,&file,&target))) continue;
        PDEVICE_OBJECT pdo = IoGetDeviceAttachmentBaseRef(target);
        BOOLEAN matched = ProviderPath(pdo,path);
        ObDereferenceObject(pdo);
        if (matched) status = QueryInterface(target,query,iface,size);
        ObDereferenceObject(file);
        if (matched) break;
    }
    if (links) ExFreePool(links);
    return status;
}

static const GUID GpioPinQuery = SUNXI_GPIO_PIN_INTERFACE_GUID;

// PASSIVE_LEVEL, at IRP_MN_START_DEVICE before sdport sees the resources.
BOOLEAN MmcHasExternalCardDetect(PDEVICE_OBJECT Pdo)
{
    SUNXI_DSD dsd = NULL;
    SUNXI_ARG arg;
    BOOLEAN found = NT_SUCCESS(SunxiEvaluateDsd(Pdo,&dsd)) &&
        NT_SUCCESS(SunxiProperty(dsd,"sunxi,cd-controller",&arg));
    if (dsd) ExFreePool(dsd);
    return found;
}

// PASSIVE_LEVEL (sdport's card-detect worker). The provider reference is kept
// until MmcReleaseCardDetect.
NTSTATUS MmcReadCardDetect(MMC_SLOT *Slot, PBOOLEAN Present)
{
    BOOLEAN high = FALSE;
    NTSTATUS status = STATUS_SUCCESS;
    if (!Slot->CdGpio.ReadPin) {
        SUNXI_GPIO_PIN_INTERFACE pins = {0};
        status = FindProvider(&GUID_DEVINTERFACE_SUNXI_GPIO_VOLTAGE_PROVIDER,Slot->CdPath,
            &GpioPinQuery,&pins.Header,sizeof(pins));
        if (NT_SUCCESS(status) && (pins.Header.Version != 1 ||
            pins.Header.Size < sizeof(pins) || !pins.ReadPin)) {
            if (pins.Header.InterfaceDereference)
                pins.Header.InterfaceDereference(pins.Header.Context);
            status = STATUS_NOT_SUPPORTED;
        }
        if (!NT_SUCCESS(status)) return status;
        Slot->CdGpio = pins;
    }
    status = Slot->CdGpio.ReadPin(Slot->CdGpio.Header.Context,Slot->CdBank,Slot->CdPin,&high);
    if (NT_SUCCESS(status)) *Present = high == Slot->CdActiveHigh;
    return status;
}

VOID MmcReleaseCardDetect(MMC_SLOT *Slot)
{
    if (Slot->CdGpio.ReadPin && Slot->CdGpio.Header.InterfaceDereference)
        Slot->CdGpio.Header.InterfaceDereference(Slot->CdGpio.Header.Context);
    RtlZeroMemory(&Slot->CdGpio,sizeof(Slot->CdGpio));
}

static NTSTATUS SwitchVoltage(MMC_SLOT *slot, BOOLEAN io18)
{
    SUNXI_REGULATOR_INTERFACE regulator = {0};
    SUNXI_GPIO_VOLTAGE_INTERFACE gpio = {0};
    ULONG voltage = io18 ? 1800000 : 3300000;
    ULONG rail = MAXULONG;
    BOOLEAN dualRail = slot->Rail18[0] != 0;
    PCSTR name = dualRail ? (io18 ? slot->Rail18 : slot->Rail33) : slot->RailName;
    ULONG clock = MmcRead(slot, SmClock) & ~ClockMaskData0;
    BOOLEAN command11 = slot->VoltageArmed;
    NTSTATUS status;
    slot->VoltageArmed = FALSE;
    if (slot->EmmcDdr52 || slot->EmmcHs200) {
        slot->AtIo18 = TRUE;
        slot->VoltageUnknown = FALSE;
        return STATUS_SUCCESS;
    }
    if (slot->FixedIo18) return io18 ? STATUS_SUCCESS : STATUS_NOT_SUPPORTED;
    if (!slot->VoltageUnknown && slot->AtIo18 == io18) return STATUS_SUCCESS;
    if (!*name || !slot->PmicPath[0] || !slot->GpioPath[0]) return STATUS_NOT_SUPPORTED;

    status = FindProvider(&GUID_DEVINTERFACE_SUNXI_AXP_PEK_PROVIDER,slot->PmicPath,
        &GUID_SUNXI_REGULATOR_INTERFACE,&regulator.Header,sizeof(regulator));
    if (!NT_SUCCESS(status)) return status;
    status = FindProvider(&GUID_DEVINTERFACE_SUNXI_GPIO_VOLTAGE_PROVIDER,slot->GpioPath,
        &GpioVoltageQuery,&gpio.Header,sizeof(gpio));
    if (NT_SUCCESS(status)) {
        if (regulator.Header.Version != 1 || regulator.Header.Size < sizeof(regulator) ||
            gpio.Header.Version != 1 || gpio.Header.Size < sizeof(gpio) ||
            !regulator.Get || !regulator.Enable || !regulator.GetVoltage ||
            !regulator.SetVoltage || !gpio.SetVoltage) {
            status = STATUS_NOT_SUPPORTED;
        } else {
            status = regulator.Get(regulator.Header.Context,name,&rail);
            if (NT_SUCCESS(status) && rail == MAXULONG) status = STATUS_DEVICE_CONFIGURATION_ERROR;
        }
    }
    if (!NT_SUCCESS(status)) goto release;

    MmcWrite(slot, SmClock, clock & ~ClockEnable);
    status = MmcUpdateClock(slot,command11);
    if (!NT_SUCCESS(status)) goto release;
    if (dualRail) {
        ULONG measured = 0;
        status = regulator.GetVoltage(regulator.Header.Context,rail,&measured);
        if (NT_SUCCESS(status) && measured != voltage) status = STATUS_DEVICE_CONFIGURATION_ERROR;
        if (status == STATUS_NOT_SUPPORTED) status = STATUS_SUCCESS; // fixed switch, checked by GPIO
        if (!NT_SUCCESS(status)) {
            MmcWrite(slot, SmClock, clock);
            (void)MmcUpdateClock(slot,command11);
            goto release;
        }
    }
    slot->VoltageUnknown = TRUE;
    slot->Tuned = FALSE;
    slot->TuningFallback = FALSE;
    slot->HsFallback = FALSE;
    if (!dualRail) status = regulator.SetVoltage(regulator.Header.Context,rail,voltage);
    if (NT_SUCCESS(status)) status = regulator.Enable(regulator.Header.Context,rail);
    if (NT_SUCCESS(status)) status = gpio.SetVoltage(gpio.Header.Context,slot->VoltageBank,voltage/1000);
    if (!NT_SUCCESS(status)) goto release;

    LARGE_INTEGER delay;
    delay.QuadPart = -100000; // >=5 ms for SD CMD11 while clock is gated.
    KeDelayExecutionThread(KernelMode,FALSE,&delay);
    if (command11) MmcWrite(slot, SmRint,IntCommandDone);
    MmcWrite(slot, SmClock,clock);
    status = MmcUpdateClock(slot,command11);
    if (NT_SUCCESS(status) && command11 && (clock & ClockEnable)) {
        status = SunxiPoll32(&slot->Mmio,SmRint,IntCommandDone,IntCommandDone,10000);
        if (NT_SUCCESS(status) && (MmcRead(slot,SmStatus) & StatusCardBusy)) status = STATUS_IO_DEVICE_ERROR;
        MmcWrite(slot, SmRint,IntCommandDone | IntVoltageDone);
    }
    if (NT_SUCCESS(status)) {
        slot->VoltageUnknown = FALSE;
        slot->AtIo18 = io18;
        if (io18 && command11) slot->CardAt18 = TRUE;
    } else {
        MmcWrite(slot, SmClock, clock & ~ClockEnable);
        (void)MmcUpdateClock(slot,command11);
    }
release:
    slot->VoltageArmed = FALSE;
    if (gpio.Header.InterfaceDereference) gpio.Header.InterfaceDereference(gpio.Header.Context);
    if (regulator.Header.InterfaceDereference) regulator.Header.InterfaceDereference(regulator.Header.Context);
    return status;
}

typedef struct {
    MMC_SLOT *Slot;
    KEVENT Event;
    PIO_WORKITEM Item;
    BOOLEAN Io18;
    NTSTATUS Status;
} VOLTAGE_TASK;

static IO_WORKITEM_ROUTINE VoltageWorker;

static VOID VoltageWorker(_In_ PDEVICE_OBJECT Device, _In_opt_ PVOID Context)
{
    VOLTAGE_TASK *task = Context;
    UNREFERENCED_PARAMETER(Device);
    if (!task) return;
    task->Status = SwitchVoltage(task->Slot,task->Io18);
    TraceLoggingWrite(SunxiTrace,"SdVoltageWorker", TraceLoggingHexInt32(task->Status,"Status"));
    IoFreeWorkItem(task->Item);
    KeSetEvent(&task->Event,IO_NO_INCREMENT,FALSE);
}

NTSTATUS MmcPowerVoltage(MMC_SLOT *Slot, BOOLEAN Io18)
{
    // sdport can call bus operations under an APC-level fast mutex. The
    // providers' public calls require PASSIVE_LEVEL and run on a work item.
    if (KeGetCurrentIrql() == PASSIVE_LEVEL) return SwitchVoltage(Slot,Io18);
    if (KeGetCurrentIrql() > APC_LEVEL || !Slot->Pdo) return STATUS_INVALID_DEVICE_STATE;
    VOLTAGE_TASK task = {0};
    task.Slot = Slot;
    task.Io18 = Io18;
    task.Item = IoAllocateWorkItem(Slot->Pdo);
    if (!task.Item) return STATUS_INSUFFICIENT_RESOURCES;
    KeInitializeEvent(&task.Event,NotificationEvent,FALSE);
    IoQueueWorkItem(task.Item,VoltageWorker,DelayedWorkQueue,&task);
    KeWaitForSingleObject(&task.Event,Executive,KernelMode,FALSE,NULL);
    return task.Status;
}

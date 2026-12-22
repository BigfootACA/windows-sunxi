/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <ntddk.h>
#include <wdf.h>
#include <gpioclx.h>
#include "../../lib/sunxi_common/sunxi_common.h"

#include <initguid.h>
#include "voltage.h"
#define BANKS 11
typedef enum {
    NoPfVoltageSwitch,
    A733PfVoltageSwitch,
    A523PfVoltageSwitch
} GPIO_PF_VOLTAGE_SWITCH;

typedef struct {
    ULONG Banks, Base, Stride, Drive, Pull, LastPortOffset;
    ULONG Irq, IrqStride, IrqBanks;
    ULONG DriveStepMicroamps;
    GPIO_PF_VOLTAGE_SWITCH PfVoltageSwitch;
    ULONG Pins[BANKS];
} GPIO_LAYOUT;
static const GPIO_LAYOUT Main = {
    11,0x80,0x80,0x20,0x30,0,0xc0,0x80,0x7fe,1000,A733PfVoltageSwitch,
    {0,0xffe80fff,0x7ffff,0xfffffff,0xffff,0xffff0aff,0x54007fff,0xc00fffff,0x1ffff,0xfffffff,0x3ffffff}};
static const GPIO_LAYOUT AlwaysOn = {
    2,0,0x30,0x14,0x24,0,0x200,0x20,0x003,1000,NoPfVoltageSwitch,{0x3fff,0x3f}};
// NCAT2 layout, with PK outside the linear port window. Keep the PA
// numbering hole so PB's pin numbers and physical interrupt slot remain 1.
static const GPIO_LAYOUT A523Main = {
    11,0,0x30,0x14,0x24,0x500,0x200,0x20,0x7fe,10000,A523PfVoltageSwitch,
    {0,0x7fff,0x1ffff,0xffffff,0xffff,0x7f,0x7fff,0xfffff,0x1ffff,0xfffffff,0xffffff}};
static const GPIO_LAYOUT A523AlwaysOn = {
    2,0,0x30,0x14,0x24,0,0x200,0x20,0x003,10000,NoPfVoltageSwitch,{0x3fff,0x3f}};
static const SUNXI_VARIANT Variants[] = {
    {"allwinner,sun60iw2-pinctrl", &Main},
    {"allwinner,sun60iw2-r-pinctrl", &AlwaysOn},
    {"allwinner,sun55i-a523-pinctrl", &A523Main},
    {"allwinner,sun55i-a523-r-pinctrl", &A523AlwaysOn}
};
typedef enum {
    Pf6OwnerNone,
    Pf6OwnerInput,
    Pf6OwnerOutput,
    Pf6OwnerFunction
} PF6_PIN_OWNER;

typedef struct {
    const GPIO_LAYOUT *Layout;
    SUNXI_MMIO Mmio;
    ULONG Resource[BANKS];
    ULONG State[BANKS][16];
    BOOLEAN Saved;
    BOOLEAN VoltagePending;
    ULONG VoltageExpected;
    ULONG Pf6Connections, Pf6OwnerMux, Pf6ExpectedPull;
    PF6_PIN_OWNER Pf6Owner;
    BOOLEAN Pf6Interrupt, Pf6RearmPending;
    KINTERRUPT_MODE Pf6InterruptMode;
    KINTERRUPT_POLARITY Pf6InterruptPolarity;
    ULONG Invert[BANKS];
} GPIO_CONTEXT;
typedef struct { WDFWAITLOCK Gate; GPIO_CONTEXT *Running; } GPIO_POWER_CONTEXT;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(GPIO_POWER_CONTEXT,PowerContext)
static const GUID VoltageGuid = SUNXI_GPIO_VOLTAGE_INTERFACE_GUID;
static const GUID PinGuid = SUNXI_GPIO_PIN_INTERFACE_GUID;

enum {
    A523VoltageSelect = 0x380,
    A523VoltageOverride = 0x384,
    A523VoltageDetect = 0x388,
    A523PfSupplySwitch = 0x390,
    PfBank = 5,
    A523PfVoltageBit = 1u << PfBank
};

static NTSTATUS A523SetBias(GPIO_CONTEXT *c, BOOLEAN high)
{
    NTSTATUS s = SunxiModify32(&c->Mmio,A523VoltageSelect,A523PfVoltageBit,
        high ? A523PfVoltageBit : 0);
    if (NT_SUCCESS(s)) s = SunxiModify32(&c->Mmio,A523VoltageOverride,
        A523PfVoltageBit,A523PfVoltageBit);
    return s;
}

static NTSTATUS A523SetVoltage(GPIO_CONTEXT *c, BOOLEAN high)
{
    ULONG supply;
    NTSTATUS s = SunxiRead32(&c->Mmio,A523PfSupplySwitch,&supply);
    if (!NT_SUCCESS(s)) return s;

    // Raise pad tolerance before raising the rail. Keep the higher
    // tolerance on a failed downward transition until the detector agrees.
    if (high) {
        s = A523SetBias(c,TRUE);
        if (!NT_SUCCESS(s)) return s;
    }
    if (supply != (ULONG)high) s = SunxiWrite32(&c->Mmio,A523PfSupplySwitch,high);
    if (!NT_SUCCESS(s)) return s;

    // GPIO_POW_VAL bit 5: one is 1.8 V, zero is 3.3 V.
    s = SunxiPoll32(&c->Mmio,A523VoltageDetect,A523PfVoltageBit,
        high ? 0 : A523PfVoltageBit,10000);
    if (!NT_SUCCESS(s)) return s;
    KeStallExecutionProcessor(10);
    if (!high) s = A523SetBias(c,FALSE);
    return s;
}

static NTSTATUS SetVoltage(PVOID context, ULONG bank, ULONG millivolts)
{
    WDFDEVICE dev = context;
    GPIO_POWER_CONTEXT *power = PowerContext(dev);
    GPIO_CONTEXT *c;
    ULONG old, want, before, mask;
    NTSTATUS s;
    if (millivolts != 1800 && millivolts != 3300) return STATUS_INVALID_PARAMETER;
    s = WdfDeviceStopIdle(dev,TRUE);
    if (!NT_SUCCESS(s)) return s;
    WdfWaitLockAcquire(power->Gate,NULL);
    c = power->Running;
    if (!c) { s = STATUS_DEVICE_NOT_READY; goto Exit; }
    if (bank != PfBank || c->Layout->PfVoltageSwitch == NoPfVoltageSwitch) {
        s = STATUS_NOT_SUPPORTED;
        goto Exit;
    }
    want = millivolts == 3300;
    if (c->Layout->PfVoltageSwitch == A523PfVoltageSwitch) {
        s = A523SetVoltage(c,(BOOLEAN)want);
        goto Exit;
    }
    mask = 1u << (bank*2);
    if (c->VoltagePending) {
        s = SunxiPoll32(&c->Mmio,0x48,mask,c->VoltageExpected,10000);
        if (!NT_SUCCESS(s)) goto Exit;
        KeStallExecutionProcessor(10);
        c->VoltagePending = FALSE;
    }
    s = SunxiRead32(&c->Mmio,0x70,&old);
    if (!NT_SUCCESS(s) || old == want) goto Exit;
    s = SunxiRead32(&c->Mmio,0x48,&before);
    if (NT_SUCCESS(s)) s = SunxiWrite32(&c->Mmio,0x70,want);
    if (NT_SUCCESS(s)) {
        c->VoltageExpected = (~before) & mask;
        s = SunxiPoll32(&c->Mmio,0x48,mask,c->VoltageExpected,10000);
        c->VoltagePending = !NT_SUCCESS(s);
    }
    if (NT_SUCCESS(s)) KeStallExecutionProcessor(10);
Exit:
    WdfWaitLockRelease(power->Gate);
    WdfDeviceResumeIdle(dev);
    return s;
}
static BOOLEAN Valid(GPIO_CONTEXT *c, ULONG b, ULONG p);
static ULONG Port(GPIO_CONTEXT *c, ULONG b);
static ULONG Read(GPIO_CONTEXT *c, ULONG offset);

static NTSTATUS ReadPin(PVOID context, ULONG bank, ULONG pin, PBOOLEAN high)
{
    WDFDEVICE dev = context;
    GPIO_POWER_CONTEXT *power = PowerContext(dev);
    GPIO_CONTEXT *c;
    NTSTATUS s;
    if (!high || KeGetCurrentIrql() != PASSIVE_LEVEL) return STATUS_INVALID_PARAMETER;
    s = WdfDeviceStopIdle(dev,TRUE);
    if (!NT_SUCCESS(s)) return s;
    WdfWaitLockAcquire(power->Gate,NULL);
    c = power->Running;
    if (!c) s = STATUS_DEVICE_NOT_READY;
    else if (!Valid(c,bank,pin)) s = STATUS_INVALID_PARAMETER;
    else *high = (Read(c,Port(c,bank)+0x10) & (1u << pin)) != 0;
    WdfWaitLockRelease(power->Gate);
    WdfDeviceResumeIdle(dev);
    return s;
}

static VOID Reference(PVOID dev) { WdfObjectReference(dev); }
static VOID Dereference(PVOID dev) { WdfObjectDereference(dev); }

static ULONG Port(GPIO_CONTEXT *c, ULONG b)
{
    if (c->Layout->LastPortOffset && b == c->Layout->Banks-1) return c->Layout->LastPortOffset;
    return c->Layout->Base + b*c->Layout->Stride;
}
static ULONG Irq(GPIO_CONTEXT *c, ULONG b) { return c->Layout->Irq + b*c->Layout->IrqStride; }
static BOOLEAN InterruptBank(GPIO_CONTEXT *c, ULONG b)
{
    return b < c->Layout->Banks && (c->Layout->IrqBanks & (1u << b)) != 0;
}
static BOOLEAN Valid(GPIO_CONTEXT *c, ULONG b, ULONG p)
{
    return b < c->Layout->Banks && p < 32 && (c->Layout->Pins[b] & (1u << p)) != 0;
}
static ULONG Read(GPIO_CONTEXT *c, ULONG offset) { return READ_REGISTER_ULONG((PULONG)(c->Mmio.Base + offset)); }
static VOID Write(GPIO_CONTEXT *c, ULONG offset, ULONG value) { WRITE_REGISTER_ULONG((PULONG)(c->Mmio.Base + offset), value); }
static VOID Change(GPIO_CONTEXT *c, ULONG offset, ULONG mask, ULONG bits)
{
    Write(c,offset,(Read(c,offset) & ~mask) | (bits & mask));
}
static VOID Field(GPIO_CONTEXT *c, ULONG offset, ULONG p, ULONG width, ULONG value)
{
    ULONG shift = p * width % 32;
    Change(c,offset + p * width / 32 * 4,((1u << width)-1) << shift,value << shift);
}
static NTSTATUS Bind(GPIO_CONTEXT *c,WDFDEVICE dev,WDFCMRESLIST resources)
{
    SUNXI_DSD dsd;
    SUNXI_ARG list = NULL, item;
    const SUNXI_VARIANT *v = NULL;
    ULONG i, n = 0, seen = 0;
    ULONGLONG bank;
    NTSTATUS s = SunxiEvaluateDsd(WdfDeviceWdmGetPhysicalDevice(dev),&dsd);
    if (!NT_SUCCESS(s)) return s;
    s = SunxiCheckInterface(dsd);
    if (NT_SUCCESS(s)) s = SunxiMatchCompatible(dsd,Variants,RTL_NUMBER_OF(Variants),&v);
    if (NT_SUCCESS(s)) s = SunxiProperty(dsd,"sunxi,irq-banks",&list);
    if (NT_SUCCESS(s)) {
        c->Layout = v->Data;
        for (i = 0; i < BANKS; ++i) c->Resource[i] = GPIO_BANK_INTERRUPT_BINDING_RESERVED_INDEX;
        for (i = 0; i < WdfCmResourceListGetCount(resources); ++i) {
            PCM_PARTIAL_RESOURCE_DESCRIPTOR d = WdfCmResourceListGetDescriptor(resources,i);
            if (d->Type != CmResourceTypeInterrupt) continue;
            if (!NT_SUCCESS(SunxiElement(list,n++,&item)) || !NT_SUCCESS(SunxiInteger(item,&bank)) ||
                bank >= c->Layout->Banks || !InterruptBank(c,(ULONG)bank) || (seen & (1u << bank))) {
                s = STATUS_DEVICE_CONFIGURATION_ERROR; break;
            }
            c->Resource[bank] = i;
            seen |= 1u << bank;
        }
        if (NT_SUCCESS(s) && (SunxiElement(list,n,&item) != STATUS_NO_MORE_ENTRIES ||
            seen != c->Layout->IrqBanks)) s = STATUS_DEVICE_CONFIGURATION_ERROR;
        if (NT_SUCCESS(s)) SunxiLogBinding(v->Compatible,1);
    }
    ExFreePool(dsd);
    return s;
}
static NTSTATUS Prepare(WDFDEVICE dev,PVOID ctx,WDFCMRESLIST raw,WDFCMRESLIST translated)
{
    GPIO_CONTEXT *c = ctx;
    PCM_PARTIAL_RESOURCE_DESCRIPTOR mem;
    NTSTATUS s;
    UNREFERENCED_PARAMETER(raw);
    s = Bind(c,dev,translated);
    if (!NT_SUCCESS(s)) return s;
    mem = SunxiResource(translated,CmResourceTypeMemory,0,0);
    if (!mem || mem->u.Memory.Length < Irq(c,c->Layout->Banks-1)+0x1c ||
        mem->u.Memory.Length < Port(c,c->Layout->Banks-1)+c->Layout->Pull+8)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    c->Mmio.Length = mem->u.Memory.Length;
    c->Mmio.Base = MmMapIoSpaceEx(mem->u.Memory.Start,c->Mmio.Length,PAGE_READWRITE | PAGE_NOCACHE);
    if (!c->Mmio.Base) return STATUS_INSUFFICIENT_RESOURCES;
    WdfWaitLockAcquire(PowerContext(dev)->Gate,NULL);
    PowerContext(dev)->Running = c;
    WdfWaitLockRelease(PowerContext(dev)->Gate);
    return STATUS_SUCCESS;
}
static NTSTATUS Release(WDFDEVICE dev,PVOID ctx)
{
    GPIO_CONTEXT *c = ctx;
    WdfWaitLockAcquire(PowerContext(dev)->Gate,NULL);
    PowerContext(dev)->Running = NULL;
    WdfWaitLockRelease(PowerContext(dev)->Gate);
    if (c->Mmio.Base) MmUnmapIoSpace(c->Mmio.Base,c->Mmio.Length);
    c->Mmio.Base = NULL;
    if (c->Layout == &Main) c->Saved = FALSE;
    c->Pf6Owner = Pf6OwnerNone;
    c->Pf6OwnerMux = c->Pf6ExpectedPull = c->Pf6Connections = 0;
    c->Pf6Interrupt = FALSE;
    c->Pf6RearmPending = FALSE;
    RtlZeroMemory(c->Invert,sizeof(c->Invert));
    return STATUS_SUCCESS;
}
static NTSTATUS Basic(PVOID ctx,PCLIENT_CONTROLLER_BASIC_INFORMATION info)
{
    GPIO_CONTEXT *c = ctx;
    RtlZeroMemory(info,sizeof(*info));
    info->Size = sizeof(*info);
    info->Version = GPIO_CONTROLLER_BASIC_INFORMATION_VERSION;
    info->TotalPins = (USHORT)(32*c->Layout->Banks);
    info->NumberOfPinsPerBank = 32;
    info->Flags.MemoryMappedController = TRUE;
    info->Flags.FormatIoRequestsAsMasks = TRUE;
    info->Flags.EmulateDebouncing = TRUE;
    return STATUS_SUCCESS;
}
static NTSTATUS Query(PVOID ctx,PCLIENT_CONTROLLER_QUERY_SET_INFORMATION_INPUT in,PCLIENT_CONTROLLER_QUERY_SET_INFORMATION_OUTPUT out)
{
    GPIO_CONTEXT *c = ctx;
    ULONG count = c->Layout->Banks;
    if (in->RequestType != QueryBankInterruptBindingInformation) return STATUS_NOT_SUPPORTED;
    if (!out || in->BankInterruptBinding.TotalBanks != count) return STATUS_INVALID_PARAMETER;
    out->Version = GPIO_BANK_INTERRUPT_BINDING_INFORMATION_OUTPUT_VERSION;
    out->Size = (USHORT)(FIELD_OFFSET(CLIENT_CONTROLLER_QUERY_SET_INFORMATION_OUTPUT,BankInterruptBinding.ResourceMapping)+count*sizeof(ULONG));
    RtlCopyMemory(out->BankInterruptBinding.ResourceMapping,c->Resource,count*sizeof(ULONG));
    return STATUS_SUCCESS;
}
static NTSTATUS DriveCode(const GPIO_LAYOUT *layout, ULONG driveRequest, ULONG *code)
{
    if (layout->DriveStepMicroamps == 10000) {
        // The A523 uses the four documented 10 mA steps in its 4-bit field.
        // GpioClx supplies DriveStrength in units of 10 microamperes.
        ULONG microamps = driveRequest * 10;
        if (microamps < 10000 || microamps > 40000) return STATUS_NOT_SUPPORTED;
        *code = microamps / layout->DriveStepMicroamps - 1;
    } else {
        // Preserve the established A733 drive-strength encoding.
        if (driveRequest > 16000) return STATUS_NOT_SUPPORTED;
        *code = (driveRequest - 1) / layout->DriveStepMicroamps;
    }
    return STATUS_SUCCESS;
}
enum { Pf6Pin = 6, Pf6InterruptMux = 14 };

static BOOLEAN IsDualInputPin(const GPIO_CONTEXT *c, BANK_ID bank, ULONG pin)
{
    // A733 Main PF6 DATA remains readable while muxed to PF-EINT6.
    return c->Layout == &Main && bank == PfBank && pin == Pf6Pin;
}

static ULONG PullBits(ULONG pull)
{
    return pull == GPIO_PIN_PULL_CONFIGURATION_NONE ? 0 : pull;
}

static ULONG ReadField(GPIO_CONTEXT *c, ULONG offset, ULONG p, ULONG width)
{
    ULONG shift = p * width % 32;
    return (Read(c,offset + p * width / 32 * 4) >> shift) & ((1u << width) - 1);
}

/* The following helpers use only the physical bank already locked by the caller. */
static ULONG Pf6Pull(GPIO_CONTEXT *c)
{
    return ReadField(c,Port(c,PfBank)+c->Layout->Pull,Pf6Pin,2);
}

static BOOLEAN Pf6PullMatches(GPIO_CONTEXT *c, ULONG pull)
{
    return !pull || Pf6Pull(c) == PullBits(pull);
}

static BOOLEAN Pf6PadMatches(GPIO_CONTEXT *c)
{
    return ReadField(c,Port(c,PfBank),Pf6Pin,4) ==
        (c->Pf6Interrupt ? Pf6InterruptMux : c->Pf6OwnerMux) &&
        Pf6Pull(c) == c->Pf6ExpectedPull;
}

/* Match the observed mux and bias without assuming a hardware reset value. */
static BOOLEAN Pf6ColdInput(GPIO_CONTEXT *c)
{
    if (!c->Pf6RearmPending || !c->Pf6Interrupt ||
        c->Pf6ExpectedPull > GPIO_PIN_PULL_CONFIGURATION_PULLDOWN ||
        ReadField(c,Port(c,PfBank),Pf6Pin,4) != 0 ||
        (Read(c,Irq(c,PfBank)+0x10) & (1u << Pf6Pin)) != 0)
        return FALSE;

    ULONG currentPull = Pf6Pull(c);
    return currentPull == 0 || currentPull == c->Pf6ExpectedPull;
}

static NTSTATUS ChangePf6Owner(GPIO_CONTEXT *c, PF6_PIN_OWNER owner, BOOLEAN connect,
                             ULONG mux, ULONG pull, BOOLEAN programDrive, ULONG driveCode,
                             BOOLEAN preserve, PBOOLEAN keepMux)
{
    *keepMux = c->Pf6Interrupt || c->Pf6Connections != 0;
    if (connect) {
        if ((c->Pf6Interrupt && owner != Pf6OwnerInput) ||
            (c->Pf6Connections && (owner != c->Pf6Owner || mux != c->Pf6OwnerMux)))
            return STATUS_GPIO_INCOMPATIBLE_CONNECT_MODE;
        BOOLEAN coldInput = owner == Pf6OwnerInput && Pf6ColdInput(c);
        if (*keepMux && ((!coldInput && !Pf6PadMatches(c)) ||
            (pull && PullBits(pull) != c->Pf6ExpectedPull) ||
            (programDrive && ReadField(c,Port(c,PfBank)+c->Layout->Drive,Pf6Pin,4) != driveCode)))
            return STATUS_GPIO_INCOMPATIBLE_CONNECT_MODE;
        if (c->Pf6Connections == MAXULONG) return STATUS_INTEGER_OVERFLOW;
        if (!*keepMux) c->Pf6ExpectedPull = pull ? PullBits(pull) : Pf6Pull(c);
        /* A separately granted GPIO input can set its own matching explicit
           bias. Leave the mux as GPIO input and the IRQ masked until Enable. */
        if (coldInput && pull && !Pf6PullMatches(c,pull))
            Field(c,Port(c,PfBank)+c->Layout->Pull,Pf6Pin,2,c->Pf6ExpectedPull);
        ++c->Pf6Connections;
        c->Pf6Owner = owner;
        c->Pf6OwnerMux = mux;
    } else if (c->Pf6Connections && c->Pf6Owner == owner) {
        if (--c->Pf6Connections == 0) {
            /* Do not replay an old pad configuration after a no-restore D0. */
            *keepMux = preserve || c->Pf6Interrupt || !Pf6PadMatches(c);
            c->Pf6Owner = Pf6OwnerNone;
            c->Pf6OwnerMux = 0;
        }
    } else if (*keepMux) {
        return STATUS_GPIO_INCOMPATIBLE_CONNECT_MODE;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS Pins(GPIO_CONTEXT *c, BANK_ID b, const PIN_NUMBER *pins, ULONG count, ULONG mux, ULONG pull,
                     ULONG drive, PF6_PIN_OWNER owner, BOOLEAN connect, BOOLEAN preserve)
{
    ULONG driveCode = 0;
    BOOLEAN hasPf6 = FALSE;
    if (preserve && (c->Layout != &Main || b != PfBank)) return STATUS_SUCCESS;

    if (mux > 15 || pull > GPIO_PIN_PULL_CONFIGURATION_NONE) return STATUS_NOT_SUPPORTED;
    if (drive && !NT_SUCCESS(DriveCode(c->Layout,drive,&driveCode))) return STATUS_NOT_SUPPORTED;
    for (ULONG i=0; i<count; ++i) {
        if (!preserve && !Valid(c,b,pins[i])) return STATUS_INVALID_PARAMETER;
        if (IsDualInputPin(c,b,pins[i])) {
            if (hasPf6 && connect) return STATUS_INVALID_PARAMETER;
            hasPf6 = TRUE;
        }
    }
    if (preserve && !hasPf6) return STATUS_SUCCESS;

    BOOLEAN keepMux = FALSE;
    NTSTATUS status = STATUS_SUCCESS;
    GPIO_CLX_AcquireInterruptLock(c,b);
    if (hasPf6)
        status = ChangePf6Owner(c,owner,connect,mux,pull,drive != 0,driveCode,preserve,&keepMux);
    if (NT_SUCCESS(status) && !preserve) {
        for (ULONG i=0; i<count; ++i) {
            ULONG p = pins[i], base = Port(c,b);
            if (keepMux && IsDualInputPin(c,b,p)) continue;
            if (pull) Field(c,base+c->Layout->Pull,p,2,PullBits(pull));
            if (drive) Field(c,base+c->Layout->Drive,p,4,driveCode);
            Field(c,base,p,4,mux);
        }
    }
    GPIO_CLX_ReleaseInterruptLock(c,b);
    return status;
}
/* GpioIo vendor data byte 0 bit 0: report this input inverted. sdport reads
   its card-detect GpioIo as active low; firmware sets the bit for an
   active-high detector. */
#define GPIO_VENDOR_INVERT 0x01

static ULONG PinMask(const PIN_NUMBER *pins, ULONG count)
{
    ULONG mask = 0;
    for (ULONG i=0; i<count; ++i) if (pins[i] < 32) mask |= 1u << pins[i];
    return mask;
}
static NTSTATUS Connect(PVOID ctx,PGPIO_CONNECT_IO_PINS_PARAMETERS p)
{
    GPIO_CONTEXT *c = ctx;
    BOOLEAN invert = p->VendorData && p->VendorDataLength >= 1 &&
        (((const UCHAR *)p->VendorData)[0] & GPIO_VENDOR_INVERT) != 0;
    if (p->ConnectMode != ConnectModeInput && p->ConnectMode != ConnectModeOutput) return STATUS_INVALID_PARAMETER;
    if (invert && p->ConnectMode != ConnectModeInput) return STATUS_NOT_SUPPORTED;
    NTSTATUS s = Pins(ctx,p->BankId,p->PinNumberTable,p->PinCount,p->ConnectMode == ConnectModeOutput,
        p->PullConfiguration,p->DriveStrength,p->ConnectMode == ConnectModeInput ? Pf6OwnerInput : Pf6OwnerOutput,TRUE,FALSE);
    if (NT_SUCCESS(s) && invert) {
        GPIO_CLX_AcquireInterruptLock(ctx,p->BankId);
        c->Invert[p->BankId] |= PinMask(p->PinNumberTable,p->PinCount);
        GPIO_CLX_ReleaseInterruptLock(ctx,p->BankId);
    }
    return s;
}
static NTSTATUS Disconnect(PVOID ctx,PGPIO_DISCONNECT_IO_PINS_PARAMETERS p)
{
    GPIO_CONTEXT *c = ctx;
    PF6_PIN_OWNER owner = Pf6OwnerNone;
    if (p->DisconnectMode == ConnectModeInput) owner = Pf6OwnerInput;
    else if (p->DisconnectMode == ConnectModeOutput) owner = Pf6OwnerOutput;
    NTSTATUS s = Pins(ctx,p->BankId,p->PinNumberTable,p->PinCount,0,GPIO_PIN_PULL_CONFIGURATION_NONE,0,
        owner,FALSE,(BOOLEAN)(p->DisconnectFlags.PreserveConfiguration != 0));
    if (NT_SUCCESS(s) && p->DisconnectMode == ConnectModeInput && p->BankId < BANKS) {
        GPIO_CLX_AcquireInterruptLock(ctx,p->BankId);
        c->Invert[p->BankId] &= ~PinMask(p->PinNumberTable,p->PinCount);
        GPIO_CLX_ReleaseInterruptLock(ctx,p->BankId);
    }
    return s;
}
static NTSTATUS Function(PVOID ctx,PGPIO_CONNECT_FUNCTION_CONFIG_PINS_PARAMETERS p)
{
    return Pins(ctx,p->BankId,p->PinNumberTable,p->PinCount,p->FunctionNumber,p->PullConfiguration,0,Pf6OwnerFunction,TRUE,FALSE);
}
static NTSTATUS Unfunction(PVOID ctx,PGPIO_DISCONNECT_FUNCTION_CONFIG_PINS_PARAMETERS p)
{
    return Pins(ctx,p->BankId,p->PinNumberTable,p->PinCount,0,GPIO_PIN_PULL_CONFIGURATION_NONE,0,Pf6OwnerFunction,FALSE,FALSE);
}


static NTSTATUS ReadPins(PVOID ctx,PGPIO_READ_PINS_MASK_PARAMETERS p)
{
    GPIO_CONTEXT *c = ctx;
    if (p->BankId >= c->Layout->Banks || !c->Layout->Pins[p->BankId]) return STATUS_INVALID_PARAMETER;
    *p->PinValues = (Read(c,Port(c,p->BankId)+0x10) ^ c->Invert[p->BankId]) & c->Layout->Pins[p->BankId];
    return STATUS_SUCCESS;
}
static NTSTATUS WritePins(PVOID ctx,PGPIO_WRITE_PINS_MASK_PARAMETERS p)
{
    GPIO_CONTEXT *c = ctx;
    ULONG64 mask = p->SetMask | p->ClearMask;
    if (p->BankId >= c->Layout->Banks || (mask & ~(ULONG64)c->Layout->Pins[p->BankId]) || (p->SetMask & p->ClearMask)) return STATUS_INVALID_PARAMETER;
    Change(c,Port(c,p->BankId)+0x10,(ULONG)mask,(ULONG)p->SetMask);
    return STATUS_SUCCESS;
}
static NTSTATUS Mode(GPIO_CONTEXT *c,ULONG b,ULONG p,KINTERRUPT_MODE mode,KINTERRUPT_POLARITY polarity)
{
    ULONG code;
    if (!Valid(c,b,p)) return STATUS_INVALID_PARAMETER;
    if (mode == Latched && polarity == InterruptActiveBoth) code = 4;
    else if (polarity == InterruptActiveHigh) code = mode == Latched ? 0 : 2;
    else if (polarity == InterruptActiveLow) code = mode == Latched ? 1 : 3;
    else return STATUS_NOT_SUPPORTED;
    Field(c,Irq(c,b),p,4,code);
    return STATUS_SUCCESS;
}
/* An explicit Enable can rebuild a recorded IRQ after a no-restore start.
   Require a neutral GPIO-input mux and an unchanged or reset-neutral bias. */
static BOOLEAN CanRearmPf6(GPIO_CONTEXT *c, const GPIO_ENABLE_INTERRUPT_PARAMETERS *p)
{
    return c->Pf6InterruptMode == p->InterruptMode &&
        c->Pf6InterruptPolarity == p->Polarity &&
        (!p->PullConfiguration || PullBits(p->PullConfiguration) == c->Pf6ExpectedPull) &&
        Pf6ColdInput(c);
}

static NTSTATUS Enable(PVOID ctx,PGPIO_ENABLE_INTERRUPT_PARAMETERS p)
{
    GPIO_CONTEXT *c = ctx;
    BANK_ID b=p->BankId; ULONG pin=p->PinNumber, bit;
    NTSTATUS s;
    if (!Valid(c,b,pin) || p->PullConfiguration > 3) return STATUS_INVALID_PARAMETER;
    bit = 1u << pin;
    GPIO_CLX_AcquireInterruptLock(ctx,b);
    BOOLEAN dual = IsDualInputPin(c,b,pin);
    ULONG pull = p->PullConfiguration;
    if (dual && (c->Pf6Connections || c->Pf6Interrupt)) {
        if (c->Pf6Connections && c->Pf6Owner != Pf6OwnerInput) {
            GPIO_CLX_ReleaseInterruptLock(ctx,b);
            return STATUS_GPIO_INCOMPATIBLE_CONNECT_MODE;
        }
        if (!Pf6PadMatches(c)) {
            if (!CanRearmPf6(c,p)) {
                GPIO_CLX_ReleaseInterruptLock(ctx,b);
                return STATUS_GPIO_INCOMPATIBLE_CONNECT_MODE;
            }
            /* Program the recorded bias even if the rearm requested PullDefault. */
            pull = c->Pf6ExpectedPull ? c->Pf6ExpectedPull : GPIO_PIN_PULL_CONFIGURATION_NONE;
        } else if (!Pf6PullMatches(c,pull)) {
            GPIO_CLX_ReleaseInterruptLock(ctx,b);
            return STATUS_GPIO_INCOMPATIBLE_CONNECT_MODE;
        }
    }
    s = Mode(c,b,pin,p->InterruptMode,p->Polarity);
    if (NT_SUCCESS(s)) {
        if (dual && !c->Pf6Connections && !c->Pf6Interrupt)
            c->Pf6ExpectedPull = pull ? PullBits(pull) : Pf6Pull(c);
        if (pull) Field(c,Port(c,b)+c->Layout->Pull,pin,2,PullBits(pull));
        Field(c,Port(c,b),pin,4,Pf6InterruptMux);
        Write(c,Irq(c,b)+0x14,bit);
        Change(c,Irq(c,b)+0x10,bit,bit);
        if (dual) {
            c->Pf6Interrupt = TRUE;
            c->Pf6InterruptMode = p->InterruptMode;
            c->Pf6InterruptPolarity = p->Polarity;
            c->Pf6RearmPending = FALSE;
        }
    }
    GPIO_CLX_ReleaseInterruptLock(ctx,b);
    return s;
}
static NTSTATUS Disable(PVOID ctx,PGPIO_DISABLE_INTERRUPT_PARAMETERS p)
{
    GPIO_CONTEXT *c=ctx;
    if (!Valid(c,p->BankId,p->PinNumber)) return STATUS_INVALID_PARAMETER;
    GPIO_CLX_AcquireInterruptLock(ctx,p->BankId);
    BOOLEAN dual = IsDualInputPin(c,p->BankId,p->PinNumber);
    if (dual && !c->Pf6Interrupt && c->Pf6Connections) {
        GPIO_CLX_ReleaseInterruptLock(ctx,p->BankId);
        return STATUS_SUCCESS;
    }
    Change(c,Irq(c,p->BankId)+0x10,1u << p->PinNumber,0);
    if (!dual || !c->Pf6Interrupt || Pf6PadMatches(c))
        Field(c,Port(c,p->BankId),p->PinNumber,4,0);
    if (dual) {
        c->Pf6Interrupt = FALSE;
        c->Pf6RearmPending = FALSE;
    }
    GPIO_CLX_ReleaseInterruptLock(ctx,p->BankId);
    return STATUS_SUCCESS;
}
static NTSTATUS Mask(PVOID ctx,PGPIO_MASK_INTERRUPT_PARAMETERS p)
{
    GPIO_CONTEXT *c=ctx;
    if (!InterruptBank(c,p->BankId)) return STATUS_INVALID_PARAMETER;
    Change(c,Irq(c,p->BankId)+0x10,(ULONG)p->PinMask & c->Layout->Pins[p->BankId],0);
    p->FailedMask = p->PinMask & ~(ULONG64)c->Layout->Pins[p->BankId];
    return STATUS_SUCCESS;
}
static NTSTATUS Unmask(PVOID ctx,PGPIO_ENABLE_INTERRUPT_PARAMETERS p)
{
    GPIO_CONTEXT *c=ctx;
    ULONG bit;
    if (!Valid(c,p->BankId,p->PinNumber)) return STATUS_INVALID_PARAMETER;
    /* GpioClx holds this bank lock at DIRQL. Unmask cannot repair a
       missing IRQ configuration or acknowledge a pending interrupt. */
    if (IsDualInputPin(c,p->BankId,p->PinNumber) && c->Pf6RearmPending)
        return STATUS_DEVICE_NOT_READY;
    bit = 1u << p->PinNumber;
    Change(c,Irq(c,p->BankId)+0x10,bit,bit);
    return STATUS_SUCCESS;
}
static NTSTATUS Active(PVOID ctx,PGPIO_QUERY_ACTIVE_INTERRUPTS_PARAMETERS p)
{
    GPIO_CONTEXT *c=ctx;
    if (!InterruptBank(c,p->BankId)) return STATUS_INVALID_PARAMETER;
    p->ActiveMask = Read(c,Irq(c,p->BankId)+0x14) & p->EnabledMask & c->Layout->Pins[p->BankId];
    return STATUS_SUCCESS;
}
static NTSTATUS Enabled(PVOID ctx,PGPIO_QUERY_ENABLED_INTERRUPTS_PARAMETERS p)
{
    GPIO_CONTEXT *c=ctx;
    if (!InterruptBank(c,p->BankId)) return STATUS_INVALID_PARAMETER;
    p->EnabledMask = Read(c,Irq(c,p->BankId)+0x10) & c->Layout->Pins[p->BankId];
    return STATUS_SUCCESS;
}
static NTSTATUS Clear(PVOID ctx,PGPIO_CLEAR_ACTIVE_INTERRUPTS_PARAMETERS p)
{
    GPIO_CONTEXT *c=ctx;
    if (!InterruptBank(c,p->BankId)) return STATUS_INVALID_PARAMETER;
    Write(c,Irq(c,p->BankId)+0x14,(ULONG)p->ClearActiveMask & c->Layout->Pins[p->BankId]);
    p->FailedClearMask = p->ClearActiveMask & ~(ULONG64)c->Layout->Pins[p->BankId];
    return STATUS_SUCCESS;
}
static NTSTATUS Start(PVOID ctx,BOOLEAN restore,WDF_POWER_DEVICE_STATE previous)
{
    GPIO_CONTEXT *c=ctx;
    ULONG b,i,base;
    UNREFERENCED_PARAMETER(previous);
    /* Save/RestoreContext governs registers, not logical GpioClx connections. */
    if (c->Layout == &Main) {
        /* A snapshot can capture PF6 while it is still awaiting Enable. */
        c->Pf6RearmPending = c->Pf6Interrupt &&
            (c->Pf6RearmPending || !(restore && c->Saved));
    }
    for (b=0;b<c->Layout->Banks;++b) {
        if (!c->Layout->Pins[b]) continue;
        base=Port(c,b);
        if (restore && c->Saved) {
            Write(c,base+0x10,c->State[b][0]);
            for (i=0;i<4;++i) {
                Write(c,base+c->Layout->Drive+4*i,c->State[b][1+i]);
                Write(c,base+4*i,c->State[b][5+i]);
                Write(c,Irq(c,b)+4*i,c->State[b][9+i]);
            }
            for (i=0;i<2;++i) Write(c,base+c->Layout->Pull+4*i,c->State[b][13+i]);
        }
        ULONG enabled = restore && c->Saved ? c->State[b][15] : 0;
        if (c->Layout == &Main && b == PfBank && c->Pf6RearmPending)
            enabled &= ~(1u << Pf6Pin);
        Write(c,Irq(c,b)+0x10,enabled);
    }
    if (c->Layout == &Main && c->Pf6RearmPending) {
        TraceLoggingWrite(SunxiTrace,"GpioPf6AwaitingEnable",
            TraceLoggingLevel(4),TraceLoggingKeyword(0x1),
            TraceLoggingBoolean(restore,"RestoreRequested"),TraceLoggingBoolean(c->Saved,"SavedContext"));
    }
    return STATUS_SUCCESS;
}
static NTSTATUS Stop(PVOID ctx,BOOLEAN save,WDF_POWER_DEVICE_STATE target)
{
    GPIO_CONTEXT *c=ctx;
    ULONG b,i,base;
    UNREFERENCED_PARAMETER(target);
    c->Saved=save;
    for (b=0;b<c->Layout->Banks;++b) {
        if (!c->Layout->Pins[b]) continue;
        base=Port(c,b);
        if (save) {
            c->State[b][0]=Read(c,base+0x10);
            for (i=0;i<4;++i) {
                c->State[b][1+i]=Read(c,base+c->Layout->Drive+4*i);
                c->State[b][5+i]=Read(c,base+4*i);
                c->State[b][9+i]=Read(c,Irq(c,b)+4*i);
            }
            for (i=0;i<2;++i) c->State[b][13+i]=Read(c,base+c->Layout->Pull+4*i);
            c->State[b][15]=Read(c,Irq(c,b)+0x10);
        }
        Write(c,Irq(c,b)+0x10,0);
    }
    return STATUS_SUCCESS;
}
EVT_WDF_DRIVER_DEVICE_ADD AddDevice;
NTSTATUS AddDevice(WDFDRIVER driver,PWDFDEVICE_INIT init)
{
    WDF_OBJECT_ATTRIBUTES attributes;
    WDFDEVICE device = NULL;
    NTSTATUS s;
    GPIO_POWER_CONTEXT *power;
    SUNXI_GPIO_VOLTAGE_INTERFACE voltage = {0};
    SUNXI_GPIO_PIN_INTERFACE pins = {0};
    WDF_QUERY_INTERFACE_CONFIG query;
    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    s=GPIO_CLX_ProcessAddDevicePreDeviceCreate(driver,init,&attributes);
    if (NT_SUCCESS(s)) s=WdfDeviceCreate(&init,&attributes,&device);
    if (!NT_SUCCESS(s)) return s;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes,GPIO_POWER_CONTEXT);
    s=WdfObjectAllocateContext(device,&attributes,(PVOID *)&power);
    if (!NT_SUCCESS(s)) return s;
    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject=device;
    s=WdfWaitLockCreate(&attributes,&power->Gate);
    if (!NT_SUCCESS(s)) return s;
    voltage.Header.Size=sizeof(voltage);
    voltage.Header.Version=1;
    voltage.Header.Context=device;
    voltage.Header.InterfaceReference=Reference;
    voltage.Header.InterfaceDereference=Dereference;
    voltage.SetVoltage=SetVoltage;
    WDF_QUERY_INTERFACE_CONFIG_INIT(&query,(PINTERFACE)&voltage,&VoltageGuid,NULL);
    s=WdfDeviceAddQueryInterface(device,&query);
    if (NT_SUCCESS(s)) {
        pins.Header.Size=sizeof(pins);
        pins.Header.Version=1;
        pins.Header.Context=device;
        pins.Header.InterfaceReference=Reference;
        pins.Header.InterfaceDereference=Dereference;
        pins.ReadPin=ReadPin;
        WDF_QUERY_INTERFACE_CONFIG_INIT(&query,(PINTERFACE)&pins,&PinGuid,NULL);
        s=WdfDeviceAddQueryInterface(device,&query);
    }
    if (NT_SUCCESS(s))
        s=WdfDeviceCreateDeviceInterface(device,&GUID_DEVINTERFACE_SUNXI_GPIO_VOLTAGE_PROVIDER,NULL);
    if (NT_SUCCESS(s)) s=GPIO_CLX_ProcessAddDevicePostDeviceCreate(driver,device);
    return s;
}
EVT_WDF_DRIVER_UNLOAD Unload;
VOID Unload(WDFDRIVER driver)
{
    (void)GPIO_CLX_UnregisterClient(driver);
    SunxiLogUnregister();
}
DRIVER_INITIALIZE DriverEntry;
NTSTATUS DriverEntry(PDRIVER_OBJECT object,PUNICODE_STRING path)
{
    GPIO_CLIENT_REGISTRATION_PACKET packet = {0};
    WDF_DRIVER_CONFIG config;
    WDFDRIVER driver;
    NTSTATUS s;
    WDF_DRIVER_CONFIG_INIT(&config,AddDevice);
    config.EvtDriverUnload=Unload;
    s=WdfDriverCreate(object,path,WDF_NO_OBJECT_ATTRIBUTES,&config,&driver);
    if (!NT_SUCCESS(s)) return s;
    s=SunxiLogRegister();
    if (!NT_SUCCESS(s)) return s;
    packet.Version=GPIO_CLIENT_VERSION;
    packet.Size=sizeof(packet);
    packet.ControllerContextSize=sizeof(GPIO_CONTEXT);
    packet.CLIENT_PrepareController=Prepare;
    packet.CLIENT_ReleaseController=Release;
    packet.CLIENT_QueryControllerBasicInformation=Basic;
    packet.CLIENT_QuerySetControllerInformation=Query;
    packet.CLIENT_StartController=Start;
    packet.CLIENT_StopController=Stop;
    packet.CLIENT_ConnectIoPins=Connect;
    packet.CLIENT_DisconnectIoPins=Disconnect;
    packet.CLIENT_ConnectFunctionConfigPins=Function;
    packet.CLIENT_DisconnectFunctionConfigPins=Unfunction;
    packet.CLIENT_ReadGpioPinsUsingMask=ReadPins;
    packet.CLIENT_WriteGpioPinsUsingMask=WritePins;
    packet.CLIENT_EnableInterrupt=Enable;
    packet.CLIENT_DisableInterrupt=Disable;
    packet.CLIENT_MaskInterrupts=Mask;
    packet.CLIENT_UnmaskInterrupt=Unmask;
    packet.CLIENT_QueryActiveInterrupts=Active;
    packet.CLIENT_ClearActiveInterrupts=Clear;
    packet.CLIENT_QueryEnabledInterrupts=Enabled;
    s=GPIO_CLX_RegisterClient(driver,&packet,path);
    if (!NT_SUCCESS(s)) SunxiLogUnregister();
    return s;
}

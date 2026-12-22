/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "pwm_hw.h"
#include <ntstrsafe.h>
#define RESHUB_USE_HELPER_ROUTINES
#include <reshub.h>
#include <gpio.h>

#define PWM_PAIR_DIVIDER_MASK 0x0fu
#define PWM_PAIR_SOURCE_SHIFT 7
#define PWM_PAIR_SOURCE_MASK 3u
#define PWM_PAIR_DEADZONE_BASE 0x60u
#define PWM_ACTIVE_HIGH_BIT (1u << 8)
#define PWM_CONTROL_MASK 0x3ffu
#define PWM_PERIOD_OFFSET 4u
#define PWM_BYPASS_SHIFT 16

static const PWM_LAYOUT PwmV203 = {0x20, 0x40, 0x80, 0x100, 0x40, 2};
static const PWM_LAYOUT PwmV204 = {0x20, 0x40, 0x80, 0x100, 0x40, 2};
static const SUNXI_VARIANT PwmVariants[] = {
    {"allwinner,sunxi-pwm-v203", &PwmV203},
    {"allwinner,sunxi-pwm-v204", &PwmV204},
};

static ULONG ReadReg(const PWM_DEVICE *device, ULONG offset)
{
    ULONG value = 0;
    SunxiRead32(&device->Mmio, offset, &value);
    return value;
}

static ULONG ChannelReg(const PWM_DEVICE *device, ULONG index)
{
    return device->Layout->ChannelBase + index * device->Layout->ChannelStride;
}

static BOOLEAN IsRetained(const PWM_DEVICE *device, ULONG index)
{
    return (device->RetainMask & (1u << index)) != 0;
}

static NTSTATUS ReadDsdUlong(SUNXI_DSD dsd, PCSTR key, PULONG value, BOOLEAN optional)
{
    ULONGLONG number = 0;
    SUNXI_ARG arg;
    NTSTATUS status = SunxiProperty(dsd, key, &arg);
    if (optional && status == STATUS_NOT_FOUND) return STATUS_SUCCESS;
    if (NT_SUCCESS(status)) status = SunxiInteger(arg, &number);
    if (!NT_SUCCESS(status)) return status;
    if (number > MAXULONG) return STATUS_DEVICE_CONFIGURATION_ERROR;
    *value = (ULONG)number;
    return STATUS_SUCCESS;
}

static NTSTATUS LoadDsd(WDFDEVICE wdfDevice, PWM_DEVICE *device)
{
    SUNXI_DSD dsd = NULL;
    const SUNXI_VARIANT *match = NULL;
    NTSTATUS status = SunxiEvaluateDsd(WdfDeviceWdmGetPhysicalDevice(wdfDevice), &dsd);
    if (!NT_SUCCESS(status)) return status;
    status = SunxiCheckInterface(dsd);
    if (NT_SUCCESS(status))
        status = SunxiMatchCompatible(dsd, PwmVariants, RTL_NUMBER_OF(PwmVariants), &match);
    if (NT_SUCCESS(status) && !match) status = STATUS_DEVICE_CONFIGURATION_ERROR;
    if (NT_SUCCESS(status)) {
        device->Layout = match->Data;
        SunxiLogBinding(match->Compatible, 1);
        status = ReadDsdUlong(dsd, "sunxi,pwm-channel-count", &device->ChannelCount, FALSE);
    }
    if (NT_SUCCESS(status))
        status = ReadDsdUlong(dsd, "sunxi,pwm-channel-mask", &device->ChannelMask, FALSE);
    if (NT_SUCCESS(status))
        status = ReadDsdUlong(dsd, "sunxi,pwm-retain-mask", &device->RetainMask, TRUE);
    if (NT_SUCCESS(status))
        status = ReadDsdUlong(dsd, "sunxi,pwm-pinmux-mask", &device->MuxMask, TRUE);
    if (NT_SUCCESS(status))
        status = ReadDsdUlong(dsd, "sunxi,pwm-clock0-hz", &device->ClockHz[0], FALSE);
    if (NT_SUCCESS(status))
        status = ReadDsdUlong(dsd, "sunxi,pwm-clock1-hz", &device->ClockHz[1], TRUE);
    ExFreePool(dsd);
    if (!NT_SUCCESS(status)) return status;

    if (!device->ChannelCount || device->ChannelCount > PWM_MAX_CHANNELS ||
        !device->ChannelMask || device->ChannelMask >= (1u << device->ChannelCount) ||
        (device->RetainMask & ~device->ChannelMask) ||
        (device->MuxMask & (~device->ChannelMask | device->RetainMask)) ||
        device->ClockHz[0] < 1000 || device->ClockHz[0] > 1000000000 ||
        (device->ClockHz[1] && (device->ClockHz[1] < 1000 || device->ClockHz[1] > 1000000000)))
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    return STATUS_SUCCESS;
}

static NTSTATUS OpenMux(WDFDEVICE device, const CM_PARTIAL_RESOURCE_DESCRIPTOR *resource,
    WDFIOTARGET *target)
{
    DECLARE_UNICODE_STRING_SIZE(path, RESOURCE_HUB_PATH_CHARS);
    NTSTATUS status = RESOURCE_HUB_CREATE_PATH_FROM_ID(&path,
        resource->u.Connection.IdLowPart, resource->u.Connection.IdHighPart);
    if (!NT_SUCCESS(status)) return status;

    WDFIOTARGET mux;
    status = WdfIoTargetCreate(device, WDF_NO_OBJECT_ATTRIBUTES, &mux);
    if (!NT_SUCCESS(status)) return status;
    WDF_IO_TARGET_OPEN_PARAMS open;
    WDF_IO_TARGET_OPEN_PARAMS_INIT_OPEN_BY_NAME(&open, &path, FILE_GENERIC_READ | FILE_GENERIC_WRITE);
    status = WdfIoTargetOpen(mux, &open);
    if (NT_SUCCESS(status)) {
        WDF_REQUEST_SEND_OPTIONS options;
        WDF_REQUEST_SEND_OPTIONS_INIT(&options, WDF_REQUEST_SEND_OPTION_TIMEOUT);
        WDF_REQUEST_SEND_OPTIONS_SET_TIMEOUT(&options, WDF_REL_TIMEOUT_IN_SEC(2));
        status = WdfIoTargetSendIoctlSynchronously(mux, NULL, IOCTL_GPIO_COMMIT_FUNCTION_CONFIG_PINS,
            NULL, NULL, &options, NULL);
    }
    if (NT_SUCCESS(status)) *target = mux;
    else WdfObjectDelete(mux);
    return status;
}

static NTSTATUS ReadClocks(PWM_DEVICE *device, ULONG index, PWM_CHANNEL *channel)
{
    ULONG pair = index / 2;
    ULONG config = ReadReg(device, device->Layout->PairBase + pair * sizeof(ULONG));
    ULONG source = (config >> PWM_PAIR_SOURCE_SHIFT) & PWM_PAIR_SOURCE_MASK;
    ULONG divider = config & PWM_PAIR_DIVIDER_MASK;
    if (source >= RTL_NUMBER_OF(device->ClockHz) || source >= device->Layout->ClockCount ||
        !device->ClockHz[source] || divider > 8 ||
        (ReadReg(device, PWM_PAIR_DEADZONE_BASE + pair * sizeof(ULONG)) & 1u))
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    channel->ClockHz = device->ClockHz[source];
    channel->Divider = 1u << divider;
    return STATUS_SUCCESS;
}

static NTSTATUS ReadLiveTiming(PWM_DEVICE *device, ULONG index, PWM_CHANNEL *channel, PULONG duty)
{
    ULONG bit = 1u << index;
    ULONG ctrl = ChannelReg(device, index);
    ULONG control = ReadReg(device, ctrl);
    ULONG period = ReadReg(device, ctrl + PWM_PERIOD_OFFSET);
    ULONG gates = ReadReg(device, device->Layout->ClockGate);
    if (!(ReadReg(device, device->Layout->Enable) & bit) || !(gates & bit) ||
        (gates & (bit << PWM_BYPASS_SHIFT)) || (control & (1u << 9)))
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    channel->Timing.Prescaler = (control & 0xffu) + 1;
    channel->Timing.Cycles = (period >> 16) + 1;
    *duty = period & 0xffffu;
    if (channel->Timing.Cycles > PWM_MAX_CYCLES || *duty > channel->Timing.Cycles)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    channel->Polarity = (control & PWM_ACTIVE_HIGH_BIT) ? PWM_ACTIVE_HIGH : PWM_ACTIVE_LOW;
    channel->RetainedControl = control & PWM_CONTROL_MASK;
    return STATUS_SUCCESS;
}

static NTSTATUS ReadHandoff(PWM_DEVICE *device)
{
    PWM_PERIOD retained = 0;

    if (ReadReg(device, device->Layout->Enable) & (device->ChannelMask & ~device->RetainMask))
        return STATUS_DEVICE_CONFIGURATION_ERROR;

    device->MinimumPeriod = 1;
    device->MaximumPeriod = MAXULONGLONG;
    for (ULONG index = 0; index < device->ChannelCount; ++index) {
        if (!(device->ChannelMask & (1u << index))) continue;
        PWM_CHANNEL *channel = &device->Channel[index];
        NTSTATUS status = ReadClocks(device, index, channel);
        if (!NT_SUCCESS(status)) return status;
        if (IsRetained(device, index)) {
            status = ReadLiveTiming(device, index, channel, &channel->FirmwareDuty);
            if (!NT_SUCCESS(status)) return status;
            PWM_PERIOD actual = PwmActual(channel);
            if (retained && retained != actual) return STATUS_DEVICE_CONFIGURATION_ERROR;
            retained = actual;
            channel->Started = TRUE;
            channel->Duty = PwmDutyFraction(channel->FirmwareDuty, channel->Timing.Cycles);
        } else {
            channel->Polarity = PWM_ACTIVE_HIGH;
            device->MinimumPeriod = max(device->MinimumPeriod, PwmMinimum(channel));
            device->MaximumPeriod = min(device->MaximumPeriod, PwmMaximum(channel));
        }
    }
    if (retained) {
        if (retained < device->MinimumPeriod || retained > device->MaximumPeriod)
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        device->MinimumPeriod = retained;
        device->MaximumPeriod = retained;
    }
    if (device->MinimumPeriod > device->MaximumPeriod) return STATUS_DEVICE_CONFIGURATION_ERROR;
    PWM_PERIOD period = retained ? retained : min(max(1000000000ULL, device->MinimumPeriod), device->MaximumPeriod);
    return PwmSetPeriod(device, period, &device->Period);
}

NTSTATUS PwmLoadHardware(WDFDEVICE wdfDevice, WDFCMRESLIST resources)
{
    PWM_DEVICE *device = PwmDevice(wdfDevice);
    NTSTATUS status = LoadDsd(wdfDevice, device);
    if (!NT_SUCCESS(status)) return status;

    PCM_PARTIAL_RESOURCE_DESCRIPTOR mem = SunxiResource(resources, CmResourceTypeMemory, 0, 0);
    ULONG last = ChannelReg(device, device->ChannelCount - 1) + PWM_PERIOD_OFFSET;
    if (!mem || mem->u.Memory.Length < last + sizeof(ULONG) ||
        SunxiResource(resources, CmResourceTypeMemory, 0, 1))
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    device->Mmio.Length = mem->u.Memory.Length;
    device->Mmio.Base = MmMapIoSpaceEx(mem->u.Memory.Start, device->Mmio.Length,
        PAGE_READWRITE | PAGE_NOCACHE);
    if (!device->Mmio.Base) return STATUS_INSUFFICIENT_RESOURCES;

    status = ReadHandoff(device);
    ULONG ordinal = 0;
    for (ULONG index = 0; NT_SUCCESS(status) && index < device->ChannelCount; ++index) {
        if (!(device->MuxMask & (1u << index))) continue;
        PCM_PARTIAL_RESOURCE_DESCRIPTOR pin = SunxiResource(resources, CmResourceTypeConnection,
            CM_RESOURCE_CONNECTION_CLASS_FUNCTION_CONFIG, ordinal++);
        if (!pin || pin->u.Connection.Type != CM_RESOURCE_CONNECTION_TYPE_FUNCTION_CONFIG)
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
        else
            status = OpenMux(wdfDevice, pin, &device->Channel[index].Mux);
    }
    if (NT_SUCCESS(status) &&
        SunxiResource(resources, CmResourceTypeConnection, CM_RESOURCE_CONNECTION_CLASS_FUNCTION_CONFIG, ordinal))
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
    return status;
}

static VOID ProgramDuty(PWM_DEVICE *device, ULONG index, ULONG count)
{
    SunxiModify32(&device->Mmio, ChannelReg(device, index) + PWM_PERIOD_OFFSET, 0xffffu, count);
}

static VOID ProgramOrdinary(PWM_DEVICE *device, ULONG index)
{
    const PWM_CHANNEL *channel = &device->Channel[index];
    ULONG reg = ChannelReg(device, index);
    ULONG control = channel->Timing.Prescaler - 1;
    if (channel->Polarity == PWM_ACTIVE_HIGH) control |= PWM_ACTIVE_HIGH_BIT;
    SunxiModify32(&device->Mmio, reg, PWM_CONTROL_MASK, control);
    SunxiWrite32(&device->Mmio, reg + PWM_PERIOD_OFFSET,
        ((channel->Timing.Cycles - 1) << 16) | PwmDutyCounts(channel->Duty, channel->Timing.Cycles));
}

static VOID SetEnableBits(PWM_DEVICE *device, ULONG index, BOOLEAN on)
{
    ULONG bit = 1u << index;
    if (on) {
        SunxiModify32(&device->Mmio, device->Layout->ClockGate, bit | (bit << PWM_BYPASS_SHIFT), bit);
        SunxiModify32(&device->Mmio, device->Layout->Enable, bit, bit);
    } else {
        SunxiModify32(&device->Mmio, device->Layout->Enable, bit, 0);
        SunxiModify32(&device->Mmio, device->Layout->ClockGate, bit, 0);
    }
}

static NTSTATUS ValidateRetained(PWM_DEVICE *device, ULONG index, PULONG duty)
{
    PWM_CHANNEL live = {0};
    const PWM_CHANNEL *channel = &device->Channel[index];
    NTSTATUS status = ReadClocks(device, index, &live);
    if (NT_SUCCESS(status)) status = ReadLiveTiming(device, index, &live, duty);
    if (!NT_SUCCESS(status)) return status;
    if (live.ClockHz != channel->ClockHz || live.Divider != channel->Divider ||
        live.Timing.Cycles != channel->Timing.Cycles || live.RetainedControl != channel->RetainedControl)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    return STATUS_SUCCESS;
}

NTSTATUS PwmEnterHardware(PWM_DEVICE *device)
{
    for (ULONG index = 0; index < device->ChannelCount; ++index) {
        if (!(device->ChannelMask & (1u << index))) continue;
        PWM_CHANNEL live = {0};
        PWM_CHANNEL *channel = &device->Channel[index];
        ULONG duty;
        NTSTATUS status = IsRetained(device, index) ? ValidateRetained(device, index, &duty) :
            ReadClocks(device, index, &live);
        if (!NT_SUCCESS(status)) return status;
        if (!IsRetained(device, index) &&
            (live.ClockHz != channel->ClockHz || live.Divider != channel->Divider ||
             (ReadReg(device, device->Layout->Enable) & (1u << index))))
            return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    for (ULONG index = 0; index < device->ChannelCount; ++index) {
        PWM_CHANNEL *channel = &device->Channel[index];
        if (IsRetained(device, index) && channel->RestoreDuty) {
            ProgramDuty(device, index, channel->FirmwareDuty);
            channel->RestoreDuty = FALSE;
        } else if (IsRetained(device, index) && channel->Writer) {
            ProgramDuty(device, index, PwmDutyCounts(channel->Duty, channel->Timing.Cycles));
        } else if (!IsRetained(device, index) && (device->ChannelMask & (1u << index)) &&
            channel->Started) {
            ProgramOrdinary(device, index);
            SetEnableBits(device, index, TRUE);
        }
    }
    device->InD0 = TRUE;
    return STATUS_SUCCESS;
}

VOID PwmLeaveHardware(PWM_DEVICE *device)
{
    if (!device->InD0) return;
    for (ULONG index = 0; index < device->ChannelCount; ++index) {
        if (!IsRetained(device, index) && device->Channel[index].Started)
            SetEnableBits(device, index, FALSE);
    }
    device->InD0 = FALSE;
}

VOID PwmReleaseHardware(PWM_DEVICE *device)
{
    PwmLeaveHardware(device);
    for (ULONG index = 0; index < RTL_NUMBER_OF(device->Channel); ++index) {
        PWM_CHANNEL *channel = &device->Channel[index];
        if (channel->Mux) WdfObjectDelete(channel->Mux);
    }
    if (device->Mmio.Base) MmUnmapIoSpace(device->Mmio.Base, device->Mmio.Length);
    ++device->Generation;
    RtlZeroMemory(&device->Mmio, sizeof(*device) - FIELD_OFFSET(PWM_DEVICE, Mmio));
}

NTSTATUS PwmSetPeriod(PWM_DEVICE *device, PWM_PERIOD desired, PWM_PERIOD *actual)
{
    PWM_TIMING timing[PWM_MAX_CHANNELS] = {0};
    PWM_PERIOD chosen = device->RetainMask ? device->MinimumPeriod : 0;
    if (desired < device->MinimumPeriod || desired > device->MaximumPeriod)
        return STATUS_INVALID_PARAMETER;

    for (ULONG index = 0; index < device->ChannelCount; ++index) {
        if (!(device->ChannelMask & (1u << index)) || IsRetained(device, index)) continue;
        PWM_PERIOD period = PwmChooseTiming(&device->Channel[index], chosen ? chosen : desired, &timing[index]);
        if (chosen && period != chosen) return STATUS_NOT_SUPPORTED;
        chosen = period;
    }

    if (device->Period != chosen) {
        for (ULONG index = 0; index < device->ChannelCount; ++index) {
            if (!(device->ChannelMask & (1u << index)) || IsRetained(device, index)) continue;
            PWM_CHANNEL *channel = &device->Channel[index];
            channel->Timing = timing[index];
            if (device->InD0 && channel->Started) {
                SetEnableBits(device, index, FALSE);
                ProgramOrdinary(device, index);
                SetEnableBits(device, index, TRUE);
            }
        }
        device->Period = chosen;
    }
    *actual = chosen;
    return STATUS_SUCCESS;
}

NTSTATUS PwmSetDuty(PWM_DEVICE *device, ULONG index, PWM_PERCENTAGE duty)
{
    PWM_CHANNEL *channel = &device->Channel[index];
    ULONG active = PwmDutyCounts(duty, channel->Timing.Cycles);
    if (IsRetained(device, index)) {
        ULONG old;
        NTSTATUS status = ValidateRetained(device, index, &old);
        if (!NT_SUCCESS(status)) return status;
        if (old != active) ProgramDuty(device, index, active);
    } else if (channel->Started) {
        ProgramDuty(device, index, active);
    }
    channel->Duty = duty;
    return STATUS_SUCCESS;
}

NTSTATUS PwmSetPolarity(PWM_DEVICE *device, ULONG index, PWM_POLARITY polarity)
{
    PWM_CHANNEL *channel = &device->Channel[index];
    if (polarity != PWM_ACTIVE_HIGH && polarity != PWM_ACTIVE_LOW) return STATUS_INVALID_PARAMETER;
    if (channel->Polarity == polarity) return STATUS_SUCCESS;
    if (channel->Started) return STATUS_INVALID_DEVICE_STATE;
    channel->Polarity = polarity;
    return STATUS_SUCCESS;
}

NTSTATUS PwmSetRunning(PWM_DEVICE *device, ULONG index, BOOLEAN started)
{
    PWM_CHANNEL *channel = &device->Channel[index];
    if (IsRetained(device, index)) {
        ULONG duty;
        return started ? ValidateRetained(device, index, &duty) : STATUS_ACCESS_DENIED;
    }
    if (channel->Started == started) return STATUS_SUCCESS;
    if (started) ProgramOrdinary(device, index);
    SetEnableBits(device, index, started);
    if (device->FxConfigured && !!(ReadReg(device, device->Layout->Enable) & (1u << index)) != !!started)
        return STATUS_DEVICE_HARDWARE_ERROR;
    channel->Started = started;
    return STATUS_SUCCESS;
}

VOID PwmReleaseChannel(PWM_DEVICE *device, ULONG index)
{
    PWM_CHANNEL *channel = &device->Channel[index];
    if (IsRetained(device, index)) {
        ULONG duty;
        channel->RestoreDuty = !device->InD0;
        if (device->InD0 && NT_SUCCESS(ValidateRetained(device, index, &duty)) &&
            duty != channel->FirmwareDuty)
            ProgramDuty(device, index, channel->FirmwareDuty);
        channel->Duty = PwmDutyFraction(channel->FirmwareDuty, channel->Timing.Cycles);
    } else {
        if (device->InD0 && channel->Started) SetEnableBits(device, index, FALSE);
        channel->Started = FALSE;
        channel->Duty = 0;
        channel->Polarity = PWM_ACTIVE_HIGH;
    }
}

BOOLEAN PwmAllOff(PWM_DEVICE *device)
{
    ULONG per;
    return NT_SUCCESS(SunxiRead32(&device->Mmio, device->Layout->Enable, &per)) && per == 0;
}

/* Controllers sunxi_pep may gate (its GateProfiles allowlist): MMIO window,
   layout and _UID must all match one row. PWM1 (0x02528000) drives the fan. */
static const struct { ULONGLONG Base; const PWM_LAYOUT *Layout; ULONGLONG Uid; } PepPwms[] = {
    {0x07023000, &PwmV204, 2},     /* R_PWM, _SB.PWM2 */
    {0x02527000, &PwmV203, 0},     /* PWM0, _SB.PWM0 */
};

BOOLEAN PwmCandidate(WDFDEVICE wdf, WDFCMRESLIST raw, WDFCMRESLIST translated)
{
    PWM_DEVICE *d = PwmDevice(wdf);
    PCM_PARTIAL_RESOURCE_DESCRIPTOR a = SunxiResource(raw, CmResourceTypeMemory, 0, 0);
    PCM_PARTIAL_RESOURCE_DESCRIPTOR b = SunxiResource(translated, CmResourceTypeMemory, 0, 0);
    ULONG row;
    if (!a || !b) return FALSE;
    for (row = 0; row < RTL_NUMBER_OF(PepPwms); ++row)
        if (a->u.Memory.Start.QuadPart == (LONGLONG)PepPwms[row].Base) break;
    if (row == RTL_NUMBER_OF(PepPwms) || b->u.Memory.Start.QuadPart != a->u.Memory.Start.QuadPart ||
        a->u.Memory.Length != 0x400 || b->u.Memory.Length != 0x400 || d->Layout != PepPwms[row].Layout ||
        d->RetainMask || !PwmAllOff(d)) return FALSE;
    SUNXI_DSD uid = NULL;
    if (!NT_SUCCESS(SunxiEvaluatePackage(WdfDeviceWdmGetPhysicalDevice(wdf), "_UID", &uid))) return FALSE;
    ULONGLONG value = 0;
    const ULONG offset = FIELD_OFFSET(ACPI_EVAL_OUTPUT_BUFFER, Argument[0].Data);
    BOOLEAN match = uid->Count == 1 && uid->Length >= offset &&
        uid->Argument[0].Type == ACPI_METHOD_ARGUMENT_INTEGER &&
        (uid->Argument[0].DataLength == sizeof(ULONG) || uid->Argument[0].DataLength == sizeof(value)) &&
        uid->Argument[0].DataLength <= uid->Length - offset;
    if (match) RtlCopyMemory(&value, uid->Argument[0].Data, uid->Argument[0].DataLength);
    ExFreePool(uid);
    return match && value == PepPwms[row].Uid;
}

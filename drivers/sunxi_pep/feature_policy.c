/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "feature_policy.h"
#include "dmc.h"

static ULONGLONG RegistryMask;
static NTSTATUS RegistryStatus;
static volatile LONG ReportedDisabled;

static BOOLEAN IsAbsent(NTSTATUS Status)
{
    return Status == STATUS_OBJECT_NAME_NOT_FOUND || Status == STATUS_OBJECT_PATH_NOT_FOUND ||
        Status == STATUS_NOT_FOUND;
}

static NTSTATUS ReadRegistryMask(PDRIVER_OBJECT Driver, ULONGLONG *Mask)
{
    UNICODE_STRING name = RTL_CONSTANT_STRING(L"DisableMask");
    enum { BufferSize = FIELD_OFFSET(KEY_VALUE_PARTIAL_INFORMATION, Data) + sizeof(ULONGLONG) };
    union {
        KEY_VALUE_PARTIAL_INFORMATION Value;
        UCHAR Buffer[BufferSize];
    } data;
    ULONG returned;
    HANDLE key;
    NTSTATUS status = IoOpenDriverRegistryKey(Driver, DriverRegKeyParameters, KEY_QUERY_VALUE, 0, &key);
    if (!NT_SUCCESS(status))
        return status;

    status = ZwQueryValueKey(key, &name, KeyValuePartialInformation, data.Buffer,
        sizeof(data.Buffer), &returned);
    ZwClose(key);
    if (!NT_SUCCESS(status))
        return status;

    const ULONG bytes = data.Value.DataLength;
    if (returned != FIELD_OFFSET(KEY_VALUE_PARTIAL_INFORMATION, Data) + bytes ||
        returned > sizeof(data.Buffer) ||
        !((data.Value.Type == REG_DWORD && bytes == sizeof(ULONG)) ||
          (data.Value.Type == REG_QWORD && bytes == sizeof(ULONGLONG)))) {
        return STATUS_OBJECT_TYPE_MISMATCH;
    }

    *Mask = 0;
    RtlCopyMemory(Mask, data.Value.Data, bytes);
    return STATUS_SUCCESS;
}

static ULONG GpuClockDivider = 2;
/* PLL_PERI0 600M by default: on the A7Z the pll-gpu clock as first set up
   (PLL_GPU0 840 MHz with GPU0_CLK cycle mask 8, i.e. 840 MHz edges, not a
   /2) corrupts FBC decodes and locks up the fragment pipe; PERI0 400M and
   600M (800 mV, DCDC4's boot value) run clean (2026-12-11, native Gallium
   stagingcopy with FBC on, 3 runs each, no resets). GpuClkParent = 0 with
   GpuPllMHz runs pll-gpu at a real clock instead (gpu.c). */
#define GPU_CLK_PARENT_DEFAULT 2u
static ULONG GpuClockParent = GPU_CLK_PARENT_DEFAULT;
/* Parameters\GpuPllMHz: PLL_GPU0 output to program (0 = keep firmware's).
   A test switch until the GPU OPPs come from firmware. Capped at 800 MHz:
   the A7Z's bin (vf0400) runs 300..800 MHz at 800 mV, the vdd-gpu it boots
   with; 1008 MHz needs 900 mV (vfdefault: 800 @ 840, 1008 @ 960 mV) and the
   PEP does not set vdd-gpu yet. Not for other bins above 600 MHz. */
#define GPU_PLL_MHZ_MAX 800u
static ULONG GpuPllMHz;
/* Parameters\GpuOppMHz: the fastest GPU OPP allowed (the fastest firmware
   OPP not above it); 0 or no value = no cap. Parameters\GpuDvfs = 0 turns
   GPU DVFS off (GpuClkParent / GpuPllMHz as before); default on whenever
   the firmware publishes a GPU OPP table (gpu.c / vreg.inc). */
static ULONG GpuOppMHz;
static ULONG GpuDvfs = 1;
/* Parameters\G2dDvfs = 0: the G2D keeps the firmware's clock (no
   GUID_SUNXI_G2D_CLOCK_INTERFACE); Parameters\G2dMaxMHz: the fastest G2D
   level allowed (150 / 300 / 400), default 400 (PERI0_400M). g2d_clock.c. */
static ULONG G2dDvfs = 1;
static ULONG G2dMaxMHz;

static NTSTATUS ReadRegistryDword(PDRIVER_OBJECT Driver, PCWSTR Name, ULONG *Value)
{
    UNICODE_STRING name;
    enum { BufferSize = FIELD_OFFSET(KEY_VALUE_PARTIAL_INFORMATION, Data) + sizeof(ULONG) };
    union {
        KEY_VALUE_PARTIAL_INFORMATION Value;
        UCHAR Buffer[BufferSize];
    } data;
    ULONG returned;
    HANDLE key;
    if (!Driver)
        return STATUS_INVALID_DEVICE_STATE;
    RtlInitUnicodeString(&name, Name);
    NTSTATUS status = IoOpenDriverRegistryKey(Driver, DriverRegKeyParameters, KEY_QUERY_VALUE, 0, &key);
    if (!NT_SUCCESS(status))
        return status;

    status = ZwQueryValueKey(key, &name, KeyValuePartialInformation, data.Buffer,
        sizeof(data.Buffer), &returned);
    ZwClose(key);
    if (!NT_SUCCESS(status))
        return status;
    if (returned != FIELD_OFFSET(KEY_VALUE_PARTIAL_INFORMATION, Data) + sizeof(ULONG) ||
        returned > sizeof(data.Buffer) ||
        data.Value.Type != REG_DWORD || data.Value.DataLength != sizeof(ULONG))
        return STATUS_OBJECT_TYPE_MISMATCH;

    RtlCopyMemory(Value, data.Value.Data, sizeof(ULONG));
    return STATUS_SUCCESS;
}

static PDRIVER_OBJECT PepDriver;

BOOLEAN DmcParameter(PCWSTR name,ULONG *value)
{
    return NT_SUCCESS(ReadRegistryDword(PepDriver,name,value));
}

_Use_decl_annotations_
VOID PepInitializeFeaturePolicy(PDRIVER_OBJECT Driver)
{
    PepDriver = Driver;
    ULONG divider = 0;
    RegistryMask = 0;
    RegistryStatus = ReadRegistryMask(Driver, &RegistryMask);
    GpuClockDivider = (NT_SUCCESS(ReadRegistryDword(Driver, L"GpuClkDivider", &divider)) && divider == 4) ? 4 : 2;
    ULONG parent = 0;
    GpuClockParent = (NT_SUCCESS(ReadRegistryDword(Driver, L"GpuClkParent", &parent)) && parent <= 5) ?
        parent : GPU_CLK_PARENT_DEFAULT;
    ULONG pllMHz = 0;
    GpuPllMHz = (NT_SUCCESS(ReadRegistryDword(Driver, L"GpuPllMHz", &pllMHz)) &&
        pllMHz >= 200u && pllMHz <= GPU_PLL_MHZ_MAX) ? pllMHz : 0;
    ULONG oppMHz = 0;
    GpuOppMHz = (NT_SUCCESS(ReadRegistryDword(Driver, L"GpuOppMHz", &oppMHz)) && oppMHz <= 4000u) ? oppMHz : 0;
    ULONG dvfs = 1;
    GpuDvfs = (NT_SUCCESS(ReadRegistryDword(Driver, L"GpuDvfs", &dvfs)) && dvfs == 0) ? 0 : 1;
    ULONG g2d = 1;
    G2dDvfs = (NT_SUCCESS(ReadRegistryDword(Driver, L"G2dDvfs", &g2d)) && g2d == 0) ? 0 : 1;
    ULONG g2dMHz = 0;
    G2dMaxMHz = NT_SUCCESS(ReadRegistryDword(Driver, L"G2dMaxMHz", &g2dMHz)) ? g2dMHz : 0;
    (void)SunxiLogRegister();
}

BOOLEAN PepG2dDvfsEnabled(VOID)
{
    return G2dDvfs != 0;
}

ULONG PepG2dMaxMHz(VOID)
{
    return G2dMaxMHz;
}

ULONG PepGpuOppMHz(VOID)
{
    return GpuOppMHz;
}

BOOLEAN PepGpuDvfsEnabled(VOID)
{
    return GpuDvfs != 0;
}

ULONG PepGpuClockDivider(VOID)
{
    return GpuClockDivider;
}

ULONG PepGpuPllMHz(VOID)
{
    return GpuPllMHz;
}

ULONG PepGpuClockParent(VOID)
{
    return GpuClockParent;
}

static NTSTATUS ReadAcpiMask(SUNXI_DSD dsd, ULONGLONG *mask, ULONG *bits, NTSTATUS *highStatus)
{
    SUNXI_ARG argument;
    ULONGLONG primary = 0, high = 0;
    USHORT primaryBytes = 0;
    *mask = 0;
    *bits = 0;

    NTSTATUS primaryStatus = SunxiProperty(dsd, "sunxi,pep-disable-mask", &argument);
    if (NT_SUCCESS(primaryStatus)) {
        primaryStatus = SunxiInteger(argument, &primary);
        if (NT_SUCCESS(primaryStatus))
            RtlCopyMemory(&primaryBytes, &argument->DataLength, sizeof(primaryBytes));
    }

    *highStatus = SunxiProperty(dsd, "sunxi,pep-disable-mask-high", &argument);
    if (NT_SUCCESS(*highStatus)) {
        *highStatus = SunxiInteger(argument, &high);
        if (NT_SUCCESS(*highStatus) && high > MAXULONG)
            *highStatus = STATUS_ACPI_INVALID_DATA;
    }

    if (!NT_SUCCESS(primaryStatus)) {
        if (IsAbsent(primaryStatus) && !IsAbsent(*highStatus))
            return STATUS_ACPI_INVALID_DATA;
        return primaryStatus;
    }
    if (!NT_SUCCESS(*highStatus) && !IsAbsent(*highStatus))
        return *highStatus;

    if (NT_SUCCESS(*highStatus)) {
        if (primaryBytes == sizeof(primary) && (primary >> 32) != high)
            return STATUS_ACPI_INVALID_DATA;
        *mask = (high << 32) | (primary & MAXULONG);
        *bits = 64;
    } else {
        *mask = primary;
        // The V1 transport can truncate an AML QWORD to these low 32 bits.
        *bits = primaryBytes == sizeof(primary) ? 64 : 32;
    }
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
ULONGLONG PepReadFeatureMask(SUNXI_DSD Dsd)
{
    static const struct {
        ULONG Flag;
        PCSTR Name;
        PCSTR UnavailableReason;
    } features[] = {
        { SUNXI_PEP_DISABLE_DPM, "Dpm", NULL },
        { SUNXI_PEP_DISABLE_PWM2_ENROLL, "Pwm2Enroll", NULL },
        { SUNXI_PEP_DISABLE_PWM2_F1, "Pwm2F1", NULL },
        { SUNXI_PEP_DISABLE_MULTI_DEVICE, "MultiDevice", "NoAdditionalDev2Profile" },
        { SUNXI_PEP_DISABLE_PROCESSOR_IDLE, "ProcessorIdle", "FirmwarePsciIdle" },
        // PPM reports the transport itself (PpmTransport ResourceFound/PllMapped).
        { SUNXI_PEP_DISABLE_PROCESSOR_PERF, "ProcessorPerformance", NULL },
        { SUNXI_PEP_DISABLE_PLATFORM_IDLE, "PlatformIdle", "NoValidatedPlatformIdle" },
        { SUNXI_PEP_DISABLE_ACPI, "Acpi", "FirmwareAmlOwnsMethods" }
    };

    ULONGLONG acpiMask;
    ULONG acpiMaskBits;
    NTSTATUS acpiHighStatus;
    NTSTATUS acpiStatus = ReadAcpiMask(Dsd, &acpiMask, &acpiMaskBits, &acpiHighStatus);

    const BOOLEAN invalid =
        (!NT_SUCCESS(RegistryStatus) && !IsAbsent(RegistryStatus)) ||
        (!NT_SUCCESS(acpiStatus) && !IsAbsent(acpiStatus));
    const ULONGLONG effective = RegistryMask | acpiMask | (invalid ? SUNXI_PEP_DISABLE_ALL : 0);
    TraceLoggingWrite(SunxiTrace, "PepFeatureMask",
        TraceLoggingUInt64(RegistryMask, "RegistryMask"),
        TraceLoggingUInt64(acpiMask, "AcpiMask"),
        TraceLoggingUInt32(acpiMaskBits, "AcpiMaskBits"),
        TraceLoggingUInt64(effective, "EffectiveMask"),
        TraceLoggingNTStatus(RegistryStatus, "RegistryStatus"),
        TraceLoggingNTStatus(acpiStatus, "AcpiStatus"),
        TraceLoggingNTStatus(acpiHighStatus, "AcpiHighStatus"),
        TraceLoggingBoolean(invalid, "InvalidPolicy"));

    const LONG disabled = (LONG)(effective & SUNXI_PEP_DISABLE_ALL);
    const ULONG newlyDisabled = (ULONG)(disabled & ~InterlockedOr(&ReportedDisabled, disabled));
    for (ULONG i = 0; i < RTL_NUMBER_OF(features); ++i) {
        if (newlyDisabled & features[i].Flag) {
            TraceLoggingWrite(SunxiTrace, "FeatureDisabled",
                TraceLoggingString(features[i].Name, "Feature"),
                TraceLoggingUInt32(features[i].Flag, "BitMask"));
        } else if (!(effective & features[i].Flag) && features[i].UnavailableReason) {
            TraceLoggingWrite(SunxiTrace, "PepFeatureUnavailable",
                TraceLoggingString(features[i].Name, "Feature"),
                TraceLoggingString(features[i].UnavailableReason, "Reason"),
                TraceLoggingUInt32(features[i].Flag, "BitMask"));
        }
    }
    return effective;
}

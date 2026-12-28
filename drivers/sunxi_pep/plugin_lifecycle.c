/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "pep_internal.h"
#include "dmc.h"
#include "feature_policy.h"
#include "ppm.h"
#include "gpu.h"
#include "g2d_clock.h"
#include "ve_clock.h"
#include "npu_clock.h"

static volatile LONG Registration;

/* Exactly one exclusive 4-byte memory descriptor at the profile address. PEP0 may
   also carry other apertures (the CPU PLL block); those are not the PWM gate. */
static BOOLEAN ExactResource(PCM_RESOURCE_LIST resources, const GATE_PROFILE *profile)
{
    ULONG matches = 0;
    if (!resources || resources->Count != 1)
        return FALSE;
    const CM_PARTIAL_RESOURCE_LIST *list = &resources->List[0].PartialResourceList;
    for (ULONG i = 0; i < list->Count; ++i) {
        const CM_PARTIAL_RESOURCE_DESCRIPTOR *descriptor = &list->PartialDescriptors[i];
        if (descriptor->Type == CmResourceTypeDeviceSpecific)
            return FALSE;       /* variable size: fixed-stride walk would misalign */
        if (descriptor->Type != CmResourceTypeMemory ||
            descriptor->u.Memory.Start.QuadPart != profile->Address)
            continue;
        if (descriptor->ShareDisposition != CmResourceShareDeviceExclusive ||
            descriptor->Flags != CM_RESOURCE_MEMORY_READ_WRITE ||
            descriptor->u.Memory.Length != SUNXI_GATE_WIDTH)
            return FALSE;
        matches++;
    }
    return matches == 1;
}

static PULONG MapClock(PCM_RESOURCE_LIST raw, PCM_RESOURCE_LIST translated,
    const GATE_PROFILE *profile)
{
    if (!ExactResource(raw, profile) || !ExactResource(translated, profile))
        return NULL;
    PHYSICAL_ADDRESS address;
    address.QuadPart = profile->Address;
    return MmMapIoSpaceEx(address, SUNXI_GATE_WIDTH, PAGE_READWRITE | PAGE_NOCACHE);
}

static BOOLEAN ClockIsOn(PULONG word, const GATE_PROFILE *profile)
{
    ULONG clock = PepReadClock(word);
    ULONG expected = profile->GateBit | profile->RequiredBits;
    return clock != MAXULONG && (clock & expected) == expected;
}

VOID PepInitialize(VOID)
{
    KeInitializeSpinLock(&PepStateLock);
}

_Use_decl_annotations_
NTSTATUS StartPep(PDEVICE_OBJECT fdo, PDEVICE_OBJECT pdo, PCM_RESOURCE_LIST raw,
    PCM_RESOURCE_LIST translated, PBOOLEAN registered)
{
    SUNXI_DSD output;
    DEVICE_TABLE *table = NULL;
    PEP_INFORMATION info = {0};
    NTSTATUS status;
    ULONG step = 2, shape[4] = {0};
    ULONGLONG mask = 0;
    *registered = FALSE;
    if (InterlockedCompareExchange(&Registration, 1, 0) != 0) {
        PepStartFailure(fdo, 7, STATUS_DEVICE_BUSY, shape);
        return STATUS_DEVICE_BUSY;
    }

    status = SunxiEvaluateDsd(pdo, &output);
    if (!NT_SUCCESS(status)) goto Fail;
    step = 3;
    shape[0] = output->Count; shape[1] = output->Length;
    status = SunxiCheckInterface(output);
    if (NT_SUCCESS(status))
        mask = PepReadFeatureMask(output);
    // Processor performance has its own bit (9). Device power management (bit 0)
    // only decides whether DEVS/DEV2 devices are managed; with it disabled the
    // plug-in still registers for the processors when PPM is ready (B2 mask
    // 0x0101010F), with an empty device table.
    /* GPU DVFS data first: the vreg worker PpmParse sets up adds its rail. */
    if (NT_SUCCESS(status))
        GpuParseDvfs(output);
    if (NT_SUCCESS(status) && !(mask & SUNXI_PEP_DISABLE_PROCESSOR_PERF)) {
        PpmSetConsumer(pdo);
        NTSTATUS ppm = PpmParse(output);
        TraceLoggingWrite(SunxiTrace, "PpmParsed", TraceLoggingNTStatus(ppm, "Status"));
        if (NT_SUCCESS(ppm))
            PpmAttachResources(raw, translated);
    }
    ExFreePool(output);
    if (!NT_SUCCESS(status)) goto Fail;
    /* GPU power lease provider: only when PEP0 _CRS carries the GPU apertures. */
    GpuAttachResources(fdo, pdo, raw, translated);
    /* G2D clock levels: only when PEP0 _CRS carries G2D_CLK. */
    G2dClockAttach(pdo, raw, translated);
    if (mask & SUNXI_PEP_DISABLE_DPM) {
        if (!PpmReady())
            goto Empty;
        table = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*table), 'tpxS');
        if (!table) { status = STATUS_INSUFFICIENT_RESOURCES; goto Fail; }
        goto Register;
    }

    step = 4; RtlZeroMemory(shape, sizeof(shape));
    status = SunxiEvaluatePackage(pdo, "DEVS", &output);
    if (!NT_SUCCESS(status)) goto Fail;
    step = 5; shape[0] = output->Count; shape[1] = output->Length;
    if (output->Count && output->Length >= (ULONG)FIELD_OFFSET(ACPI_EVAL_OUTPUT_BUFFER, Argument[0].Data)) {
        shape[2] = output->Argument[0].Type; shape[3] = output->Argument[0].DataLength;
    }
    table = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*table), 'tpxS');
    status = table ? ParseDevs(output, table) : STATUS_INSUFFICIENT_RESOURCES;
    ExFreePool(output);
    if (!NT_SUCCESS(status)) goto Fail;

    if ((mask & SUNXI_PEP_DISABLE_MULTI_DEVICE) && table->Count > 1) {
        if (!PpmReady())
            goto Empty;
        RtlZeroMemory(table, sizeof(*table));   // manage no device, keep PPM
        goto Register;
    }
    if (!table->Count && !(mask & SUNXI_PEP_DISABLE_PWM2_ENROLL) &&
        NT_SUCCESS(SunxiEvaluatePackage(pdo, "DEV2", &output))) {
        NTSTATUS dev2 = ParseDev2(output, table);
        ExFreePool(output);
        // Bit 3 keeps only the first DEV2 entry (static firmware order, not
        // whichever maps). Each entry needs its own exclusive _CRS word with
        // the gate on; an entry that fails is dropped alone.
        if (NT_SUCCESS(dev2) && (mask & SUNXI_PEP_DISABLE_MULTI_DEVICE) && table->Count > 1) {
            RtlZeroMemory(&table->Items[1], (table->Count - 1) * sizeof(table->Items[0]));
            table->Count = 1;
        }
        ULONG kept = 0;
        for (ULONG i = 0; NT_SUCCESS(dev2) && i < table->Count; ++i) {
            MANAGED_DEVICE *device = &table->Items[i];
            PULONG word = MapClock(raw, translated, device->Profile);
            BOOLEAN on = word && ClockIsOn(word, device->Profile);
            TraceLoggingWrite(SunxiTrace, "PepDev2Entry",
                TraceLoggingUInt32(device->Profile->Uid, "Uid"),
                TraceLoggingHexUInt32(device->Profile->Address, "Address"),
                TraceLoggingBoolean(word != NULL, "Mapped"),
                TraceLoggingBoolean(on, "ClockOn"));
            if (!on) {
                if (word)
                    MmUnmapIoSpace(word, SUNXI_GATE_WIDTH);
                continue;
            }
            device->Clock = word;
            if (kept != i)
                table->Items[kept] = *device;
            kept++;
        }
        RtlZeroMemory(&table->Items[kept], (MAX_DEVICES - kept) * sizeof(table->Items[0]));
        table->Count = kept;
    }
    if (!table->Count && !PpmReady())
        goto Empty;

Register:
    PepDisableMask = mask;
    PepClockRemoved = FALSE;
    info.Version = PEP_INFORMATION_VERSION;
    info.Size = sizeof(info);
    info.AcceptDeviceNotification = PepNotify;
    info.AcceptProcessorNotification = PpmReady() ? PpmNotify : NULL;
    PepKernel.Version = PEP_KERNEL_INFORMATION_VERSION;
    PepKernel.Size = sizeof(PepKernel);
    PepDevices = table;
    step = 6;
    status = PoFxRegisterPlugin(&info, &PepKernel);
    if (NT_SUCCESS(status)) {
        *registered = TRUE;
        PepVeClockAttach(pdo, raw, translated);
        PepNpuClockAttach(pdo, raw, translated);
        DmcAttach(pdo, raw, translated);
        TraceLoggingWrite(SunxiTrace, "PepRegistered",
            TraceLoggingUInt32(table->Count, "ManagedDevices"),
            TraceLoggingBoolean(table->Count && table->Items[0].Clock, "ClockBackend"),
            TraceLoggingUInt64(PepDisableMask, "DisableMask"));
        return status;
    }
    RtlZeroMemory(&PepKernel, sizeof(PepKernel));

Fail:
    PepStartFailure(fdo,step,status,shape);
    PepDevices = NULL;
    G2dClockDetach();
    GpuDetachResources(FALSE);
    PpmDetachResources();
    PpmReset();
    for (ULONG i = 0; table && i < table->Count; ++i)
        if (table->Items[i].Clock) {
            MmUnmapIoSpace(table->Items[i].Clock, SUNXI_GATE_WIDTH);
            table->Items[i].Clock = NULL;
        }
    if (table)
        ExFreePool(table);
    InterlockedExchange(&Registration, 0);
    return status;

Empty:
    TraceLoggingWrite(SunxiTrace, "PepDpmSkipped",
        TraceLoggingUInt64(mask, "DisableMask"),
        TraceLoggingUInt32(table ? table->Count : 0, "ManagedDevices"));
    if (table)
        ExFreePool(table);
    InterlockedExchange(&Registration, 0);
    return STATUS_SUCCESS;
}

/* Devices with a clock profile (DEV2 rows); PepDevices is immutable after registration. */
#define FOR_EACH_CLOCK_DEVICE(device) \
    for (ULONG _i = 0; PepDevices && _i < PepDevices->Count; ++_i) \
        if (((device) = &PepDevices->Items[_i])->Profile)

NTSTATUS CanQuiescePep(void)
{
    KIRQL irql;
    NTSTATUS status = STATUS_SUCCESS;
    MANAGED_DEVICE *device;
    KeAcquireSpinLock(&PepStateLock, &irql);
    /* A Dx row gated in D3 is ordinary and QuiescePep turns it back on. */
    FOR_EACH_CLOCK_DEVICE(device)
        if (PepIsFx(device) &&
            (device->Gate.Enrolled || device->Gate.OwnsOff || device->Gate.RestorePending))
            status = STATUS_DEVICE_BUSY;
    KeReleaseSpinLock(&PepStateLock, irql);
    /* A held GPU lease keeps PEP0 started. */
    if (NT_SUCCESS(status))
        status = GpuCanQuiesce();
    return status;
}

NTSTATUS QuiescePep(BOOLEAN surprise, BOOLEAN detach)
{
    if (!detach)
        return CanQuiescePep();

    NTSTATUS status = STATUS_SUCCESS;
    BOOLEAN request = FALSE;
    PULONG unmap[MAX_DEVICES];
    ULONG unmapCount = 0;
    MANAGED_DEVICE *device;
    KIRQL irql;
    /* PERF_SET keeps being accepted but stops touching the PLL until START returns it. */
    DmcDetach(surprise);
    PpmDetachResources();
    GpuDetachResources(surprise);
    G2dClockDetach();
    PepVeClockDetach();
    PepNpuClockDetach();
    KeAcquireSpinLock(&PepStateLock, &irql);
    if (surprise)
        PepClockRemoved = TRUE;
    FOR_EACH_CLOCK_DEVICE(device) {
        device->Gate.Enrolled = FALSE;
        if (device->Gate.OwnsOff) {
            SUNXI_GATE_IO io = PepClockIo(device);
            if (!PepCanAccessClock(device) || PepGateRestore(&device->Gate, &io) == SunxiGateRecover) {
                status = STATUS_DEVICE_HARDWARE_ERROR;
                if (PepIsDx(device))
                    device->Gate.Blocked = TRUE;    /* no fault contract to notify */
                else
                    PepEnterFault(device, &request);
            }
        }
        PepForgetInitialD0(device);
        device->D0ExitPending = FALSE;
        if (device->Clock)
            unmap[unmapCount++] = device->Clock;
        device->Clock = NULL;
    }
    KeReleaseSpinLock(&PepStateLock, irql);
    for (ULONG i = 0; i < unmapCount; ++i)
        MmUnmapIoSpace(unmap[i], SUNXI_GATE_WIDTH);
    if (request)
        PepKernel.RequestWorker(PepKernel.Plugin);
    TraceLoggingWrite(SunxiTrace, "PepClockDetach",
        TraceLoggingNTStatus(status, "Status"),
        TraceLoggingBoolean(surprise, "Surprise"),
        TraceLoggingBoolean(unmapCount != 0, "MappingReleased"),
        TraceLoggingUInt32(unmapCount, "MappingsReleased"));
    return status;
}

/* PnP START is serialized with STOP and surprise removal on this FDO. */
static NTSTATUS RestartClock(MANAGED_DEVICE *device, PCM_RESOURCE_LIST raw, PCM_RESOURCE_LIST translated)
{
    KIRQL irql;
    KeAcquireSpinLock(&PepStateLock, &irql);
    if (device->Clock) {
        KeReleaseSpinLock(&PepStateLock, irql);
        return STATUS_SUCCESS;
    }
    if (PepClockRemoved || device->Gate.Faulted || device->Gate.Blocked || device->Gate.OwnsOff ||
        device->Gate.RestorePending || (PepDisableMask & SUNXI_PEP_DISABLE_PWM2_ENROLL)) {
        KeReleaseSpinLock(&PepStateLock, irql);
        return STATUS_DEVICE_NOT_READY;
    }
    const GATE_PROFILE *profile = device->Profile;
    KeReleaseSpinLock(&PepStateLock, irql);

    PULONG mapping = MapClock(raw, translated, profile);
    NTSTATUS status = STATUS_DEVICE_CONFIGURATION_ERROR;
    if (mapping) {
        KeAcquireSpinLock(&PepStateLock, &irql);
        if (!PepClockRemoved && !device->Clock && !device->Gate.Faulted && !device->Gate.Blocked &&
            !device->Gate.OwnsOff && !device->Gate.RestorePending && ClockIsOn(mapping, profile)) {
            device->Clock = mapping;
            mapping = NULL;
            status = STATUS_SUCCESS;
        }
        KeReleaseSpinLock(&PepStateLock, irql);
        if (mapping)
            MmUnmapIoSpace(mapping, SUNXI_GATE_WIDTH);
    }
    return status;
}

/* A device whose word cannot be restored stays unmapped (Clock NULL: logical
   F1 only, never touched) instead of failing START for PPM and the others. */
NTSTATUS RestartPep(PCM_RESOURCE_LIST raw, PCM_RESOURCE_LIST translated)
{
    MANAGED_DEVICE *device;
    if (PpmReady())
        PpmAttachResources(raw, translated);
    GpuAttachResources(NULL, NULL, raw, translated);
    G2dClockAttach(NULL, raw, translated);
    PepVeClockAttach(NULL, raw, translated);
    PepNpuClockAttach(NULL, raw, translated);
    DmcAttach(NULL, raw, translated);
    FOR_EACH_CLOCK_DEVICE(device) {
        NTSTATUS status = RestartClock(device, raw, translated);
        TraceLoggingWrite(SunxiTrace, "PepClockRestart",
            TraceLoggingNTStatus(status, "Status"),
            TraceLoggingUInt32(device->Profile->Uid, "Uid"));
    }
    return STATUS_SUCCESS;
}

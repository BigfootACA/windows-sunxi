/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "ppm_internal.h"
#include "dmc.h"
#include <ntstrsafe.h>
#include <string.h>
#include "../../lib/sunxi_common/sunxi_log.h"

/* CPU PLL block (DT cpupll node): per-domain register window at base + (i + 1) * 0x1000. */
#define PLL_RAW_BASE        0x08870000ULL
#define PLL_RAW_LENGTH      0x3034UL
#define PLL_STRIDE          0x1000UL
#define PLL_CTRL            0x00UL
#define PLL_CLUSTER         0x1CUL
#define   PLL_EN            0x80000000UL
#define   PLL_LOCK          0x10000000UL
#define   PLL_UPDATE        0x04000000UL
#define   PLL_N_SHIFT       8
#define   PLL_N_MASK        0x0000FF00UL
#define   CLUSTER_MUX(r)    (((r) >> 24) & 7UL)
#define   CLUSTER_P(r)      (((r) >> 16) & 3UL)
/* DCXO rate verified by the firmware and published on PEP0. */
static ULONGLONG PpmReferenceHz;
#define VCO_MIN_HZ          672000000ULL
#define RETRY_MS            1
#define RETRY_LIMIT         20      /* worst measured ramp ~0.8 ms; 20 ms is far past it */

PPM_DOMAIN Domains[PPM_DOMAINS] = { { "cpu-l" }, { "cpu-b" } };
static BOOLEAN Parsed;
static PUCHAR PllBase;              /* NULL = probe mode */

static KDEFERRED_ROUTINE RetryDpc;

/* DSU clock (below) */
static VOID DsuParse(SUNXI_DSD Dsd, ULONG BootKhz);
static VOID DsuAttach(PUCHAR Base);
static BOOLEAN DsuFollow(ULONG Domain, ULONG Opp);
static ULONG DsuSharedBootUv(VOID);
static VOID DsuRestore(VOID);

/* vreg.inc */
static VOID VregParse(SUNXI_DSD Dsd, const ULONG Source[PPM_DOMAINS][PPM_MAX_OPPS]);
static VOID VregReset(VOID);
static ULONG VregClamp(const PPM_DOMAIN *Dom, ULONG Opp);
static VOID VregKick(VOID);
static VOID VregStart(VOID);
static VOID VregStop(VOID);

/* PllBase changes only with both domain locks held, so PERF_SET never sees a stale mapping. */
static VOID SetBase(PUCHAR Base)
{
    KIRQL irql;
    KeAcquireSpinLock(&Domains[0].Lock, &irql);
    KeAcquireSpinLockAtDpcLevel(&Domains[1].Lock);
    PllBase = Base;
    if (!Base) {
        for (ULONG d = 0; d < PPM_DOMAINS; ++d) {
            Domains[d].PendingOpp = -1;
            Domains[d].Retries = 0;
        }
    }
    KeReleaseSpinLockFromDpcLevel(&Domains[1].Lock);
    KeReleaseSpinLock(&Domains[0].Lock, irql);
}

static NTSTATUS ReadIntegers(SUNXI_DSD Dsd, PCSTR Name, ULONG *Out, ULONG Max, ULONG *Count)
{
    SUNXI_ARG package, element;
    ULONGLONG value;
    NTSTATUS status = SunxiProperty(Dsd, Name, &package);
    if (!NT_SUCCESS(status))
        return status;
    *Count = 0;
    for (ULONG i = 0;; ++i) {
        status = SunxiElement(package, i, &element);
        if (!NT_SUCCESS(status))
            break;
        status = SunxiInteger(element, &value);
        if (!NT_SUCCESS(status) || value > MAXULONG || i >= Max)
            return STATUS_ACPI_INVALID_DATA;
        Out[i] = (ULONG)value;
        *Count = i + 1;
    }
    return *Count ? STATUS_SUCCESS : STATUS_ACPI_INVALID_DATA;
}

NTSTATUS PpmParse(SUNXI_DSD Dsd)
{
    SUNXI_ARG arg;
    ULONGLONG ref = 0;
    ULONG boot[3] = {0}, bootCount = 0;
    ULONG source[PPM_DOMAINS][PPM_MAX_OPPS];    /* kept OPP -> index in the _DSD table */
    CHAR name[48];
    NTSTATUS status;

    Parsed = FALSE;
    PpmInitCpus();
    status = SunxiProperty(Dsd, "sunxi,dvfs-reference-hz", &arg);
    if (!NT_SUCCESS(status))
        return STATUS_NOT_FOUND;
    status = SunxiInteger(arg, &ref);
    if (!NT_SUCCESS(status) || !ref || ref > MAXULONG || ref % 1000000u)
        return STATUS_NOT_SUPPORTED;
    PpmReferenceHz = ref;
    (void)ReadIntegers(Dsd, "sunxi,dvfs-boot-khz", boot, RTL_NUMBER_OF(boot), &bootCount);

    for (ULONG d = 0; d < PPM_DOMAINS; ++d) {
        PPM_DOMAIN *dom = &Domains[d];
        ULONG khz[PPM_MAX_OPPS], count = 0;
        RtlStringCbPrintfA(name, sizeof(name), "sunxi,dvfs-%s-uids", dom->Name);
        status = ReadIntegers(Dsd, name, dom->Uids, PPM_MAX_CPUS, &dom->CpuCount);
        if (!NT_SUCCESS(status))
            return status;
        RtlStringCbPrintfA(name, sizeof(name), "sunxi,dvfs-opp-%s-khz", dom->Name);
        status = ReadIntegers(Dsd, name, khz, PPM_MAX_OPPS, &count);
        if (!NT_SUCCESS(status))
            return status;
        dom->OppCount = 0;
        for (ULONG i = 0; i < count; ++i) {
            ULONGLONG hz = (ULONGLONG)khz[i] * 1000;
            ULONGLONG n = hz / PpmReferenceHz;
            /* P = 0 only: one CTRL store per transition. Others need the cluster divider. */
            if (hz % PpmReferenceHz || hz < VCO_MIN_HZ || n > 0xFF || khz[i] % 1000)
                continue;
            if (dom->OppCount && khz[i] / 1000 <= dom->Mhz[dom->OppCount - 1])
                return STATUS_ACPI_INVALID_DATA;
            dom->Mhz[dom->OppCount] = khz[i] / 1000;
            dom->N[dom->OppCount] = (UCHAR)n;
            source[d][dom->OppCount] = i;
            dom->OppCount++;
        }
        if (dom->OppCount < 2)
            return STATUS_ACPI_INVALID_DATA;
        dom->BootMhz = d < bootCount ? boot[d] / 1000 : 0;
        dom->CurrentOpp = 0;
        for (ULONG i = 0; i < dom->OppCount; ++i)
            if (dom->Mhz[i] == dom->BootMhz)
                dom->CurrentOpp = i;
        dom->Desired = dom->CurrentOpp;
        dom->PendingOpp = -1;
        KeInitializeSpinLock(&dom->Lock);
        KeInitializeTimer(&dom->Timer);
        KeInitializeDpc(&dom->Dpc, RetryDpc, dom);
        TraceLoggingWrite(SunxiTrace, "PpmDomain",
            TraceLoggingString(dom->Name, "Domain"),
            TraceLoggingUInt32(dom->CpuCount, "Cpus"),
            TraceLoggingUInt32(dom->OppCount, "Opps"),
            TraceLoggingUInt32(dom->Mhz[0], "LowestMhz"),
            TraceLoggingUInt32(dom->Mhz[dom->OppCount - 1], "HighestMhz"),
            TraceLoggingUInt32(dom->BootMhz, "BootMhz"));
    }
    VregParse(Dsd, source);
    DsuParse(Dsd, bootCount > 2 ? boot[2] : 0);
    Parsed = TRUE;
    return STATUS_SUCCESS;
}

BOOLEAN PpmReady(VOID)
{
    return Parsed;
}

VOID PpmReset(VOID)
{
    Parsed = FALSE;
    VregReset();
}

static ULONG ReadReg(ULONG Domain, ULONG Offset)
{
    return READ_REGISTER_ULONG((PULONG)(PllBase + (Domain + 1) * PLL_STRIDE + Offset));
}

static VOID WriteReg(ULONG Domain, ULONG Offset, ULONG Value)
{
    WRITE_REGISTER_ULONG((PULONG)(PllBase + (Domain + 1) * PLL_STRIDE + Offset), Value);
}

VOID PpmAttachResources(PCM_RESOURCE_LIST Raw, PCM_RESOURCE_LIST Translated)
{
    PHYSICAL_ADDRESS physical = {0};
    BOOLEAN found = FALSE;
    if (!Parsed || PllBase || !Raw || !Translated || Raw->Count != 1 || Translated->Count != 1)
        goto Done;
    const CM_PARTIAL_RESOURCE_LIST *raw = &Raw->List[0].PartialResourceList;
    const CM_PARTIAL_RESOURCE_LIST *tr = &Translated->List[0].PartialResourceList;
    if (raw->Count != tr->Count)
        goto Done;
    for (ULONG i = 0; i < raw->Count; ++i) {
        const CM_PARTIAL_RESOURCE_DESCRIPTOR *r = &raw->PartialDescriptors[i];
        const CM_PARTIAL_RESOURCE_DESCRIPTOR *t = &tr->PartialDescriptors[i];
        /* Variable-size descriptors break fixed-stride indexing: stop. */
        if (r->Type == CmResourceTypeDeviceSpecific || t->Type == CmResourceTypeDeviceSpecific)
            break;
        if (r->Type == CmResourceTypeMemory && t->Type == CmResourceTypeMemory &&
            (ULONGLONG)r->u.Memory.Start.QuadPart == PLL_RAW_BASE &&
            r->u.Memory.Length == PLL_RAW_LENGTH && t->u.Memory.Length == PLL_RAW_LENGTH) {
            physical = t->u.Memory.Start;
            found = TRUE;
            break;
        }
    }
    if (found) {
        PUCHAR base = MmMapIoSpaceEx(physical, PLL_RAW_LENGTH, PAGE_READWRITE | PAGE_NOCACHE);
        BOOLEAN usable = base != NULL;
        ULONG current[PPM_DOMAINS] = {0};
        /* Refuse to drive a PLL that is not feeding its cluster at P = 0. */
        for (ULONG d = 0; usable && d < PPM_DOMAINS; ++d) {
            PUCHAR block = base + (d + 1) * PLL_STRIDE;
            ULONG cluster = READ_REGISTER_ULONG((PULONG)(block + PLL_CLUSTER));
            ULONG ctrl = READ_REGISTER_ULONG((PULONG)(block + PLL_CTRL));
            ULONG n = (ctrl & PLL_N_MASK) >> PLL_N_SHIFT;
            TraceLoggingWrite(SunxiTrace, "PpmPllState",
                TraceLoggingString(Domains[d].Name, "Domain"),
                TraceLoggingHexUInt32(ctrl, "Ctrl"),
                TraceLoggingHexUInt32(cluster, "Cluster"),
                TraceLoggingUInt32((ULONG)(PpmReferenceHz / 1000000 * n), "EffectiveMhz"));
            if (CLUSTER_MUX(cluster) != 3 || CLUSTER_P(cluster) != 0 || !(ctrl & PLL_EN) || !(ctrl & PLL_LOCK))
                usable = FALSE;
            current[d] = Domains[d].CurrentOpp;
            for (ULONG i = 0; i < Domains[d].OppCount; ++i)
                if (Domains[d].N[i] == n)
                    current[d] = i;
        }
        if (usable) {
            KIRQL irql;
            KeAcquireSpinLock(&Domains[0].Lock, &irql);
            KeAcquireSpinLockAtDpcLevel(&Domains[1].Lock);
            for (ULONG d = 0; d < PPM_DOMAINS; ++d) {
                Domains[d].CurrentOpp = Domains[d].Desired = current[d];
                Domains[d].PendingOpp = -1;
                Domains[d].Retries = 0;
            }
            DsuAttach(base);
            PllBase = base;
            KeReleaseSpinLockFromDpcLevel(&Domains[1].Lock);
            KeReleaseSpinLock(&Domains[0].Lock, irql);
            /* Rails start at the firmware voltage, which covers every OPP; scaling begins once the PMIC answers. */
            VregStart();
        } else if (base) {
            MmUnmapIoSpace(base, PLL_RAW_LENGTH);
        }
    }
Done:
    TraceLoggingWrite(SunxiTrace, "PpmTransport",
        TraceLoggingBoolean(found, "ResourceFound"),
        TraceLoggingBoolean(PllBase != NULL, "PllMapped"));
}

VOID PpmDetachResources(VOID)
{
    PUCHAR base = PllBase;
    if (!base)
        return;
    /* Rails back to the firmware voltage before the PLL stops being ours: any OPP may be left running. */
    VregStop();
    DsuRestore();
    SetBase(NULL);
    for (ULONG d = 0; d < PPM_DOMAINS; ++d)
        KeCancelTimer(&Domains[d].Timer);
    KeFlushQueuedDpcs();
    MmUnmapIoSpace(base, PLL_RAW_LENGTH);
}

/*
 * DSU (cluster L3 / interconnect) clock, task 27. The CPU PLL block's third
 * window (+0x3000, CPU_DSU_PLL_CTRL_REG; +0x301C CPU_DSU_PLL_CLK_REG, mux
 * 26:24 = 3 for DSU_PLL/P, P 17:16; A733 TRM 5.1.10.30/.37) has the cluster
 * windows' layout, inside the PLL resource PEP0 already owns.
 *
 * Policy from the vendor dsufreq driver (radxa/allwinner-bsp
 * drivers/dsufreq/sunxi-dsufreq.c, GPL): DSU = 3/4 of the faster cluster,
 * capped by the DSU OPP whose voltage the little cluster's OPP grants (the
 * DSU shares the little cluster's rail). Allow above-boot OPPs only on a
 * confirmed shared rail. The little PLL is already voltage-clamped, and
 * Settled checks both PLLs before lowering the rail. No extra voltage vote.
 */
#define DSU_WINDOW 2u                   /* (2 + 1) * PLL_STRIDE = +0x3000 */
#define DSU_TRACE_LEVEL 5u              /* ETW verbose */

static struct {
    BOOLEAN Usable;
    ULONG Count, Boot;                  /* ascending, P = 0 */
    ULONG Mhz[PPM_MAX_OPPS];
    UCHAR N[PPM_MAX_OPPS];
    ULONG Uv[PPM_MAX_OPPS];
    ULONG BootMhz, Current;
    ULONG CpuOpp[PPM_DOMAINS];           /* last applied indices, protected by Lock */
    ULONG Writes, Busy;
    KSPIN_LOCK Lock;
} Dsu;

static VOID DsuParse(SUNXI_DSD Dsd, ULONG BootKhz)
{
    ULONG khz[PPM_MAX_OPPS], uv[PPM_MAX_OPPS], count = 0, uvCount = 0;
    KeInitializeSpinLock(&Dsu.Lock);
    Dsu.Count = 0;
    Dsu.Boot = MAXULONG;
    ULONG sharedUv = DsuSharedBootUv();
    Dsu.BootMhz = BootKhz / 1000;
    if (!Dsu.BootMhz || !NT_SUCCESS(ReadIntegers(Dsd, "sunxi,dvfs-opp-dsu-khz", khz, PPM_MAX_OPPS, &count)))
        return;
    if (!NT_SUCCESS(ReadIntegers(Dsd, "sunxi,dvfs-opp-dsu-uv", uv, PPM_MAX_OPPS, &uvCount)) || uvCount != count)
        return;
    for (ULONG i = 0; i < count; ++i) {
        ULONGLONG hz = (ULONGLONG)khz[i] * 1000;
        ULONGLONG n = hz / PpmReferenceHz;
        if (hz % PpmReferenceHz || hz < VCO_MIN_HZ || n > 0xFF || khz[i] % 1000 || !uv[i])
            continue;
        if (khz[i] > BootKhz && (!sharedUv || uv[i] > sharedUv))
            continue;
        if (Dsu.Count && (khz[i] / 1000 <= Dsu.Mhz[Dsu.Count - 1] || uv[i] < Dsu.Uv[Dsu.Count - 1])) {
            Dsu.Count = 0;
            return;
        }
        Dsu.Mhz[Dsu.Count] = khz[i] / 1000;
        Dsu.N[Dsu.Count] = (UCHAR)n;
        Dsu.Uv[Dsu.Count] = uv[i];
        if (khz[i] == BootKhz)
            Dsu.Boot = Dsu.Count;
        Dsu.Count++;
    }
    /* The boot clock itself must be one of them, or there is no safe way back. */
    if (Dsu.Count < 2 || Dsu.Boot >= Dsu.Count ||
        (sharedUv && Dsu.Uv[Dsu.Boot] > sharedUv))
        Dsu.Count = 0;
}

/* Base mapped, before SetBase. Only a DSU running from its own PLL at P = 0, at a known OPP. */
static VOID DsuAttach(PUCHAR Base)
{
    PUCHAR block = Base + (DSU_WINDOW + 1) * PLL_STRIDE;
    ULONG clk = READ_REGISTER_ULONG((PULONG)(block + PLL_CLUSTER));
    ULONG ctrl = READ_REGISTER_ULONG((PULONG)(block + PLL_CTRL));
    ULONG n = (ctrl & PLL_N_MASK) >> PLL_N_SHIFT;
    KeAcquireSpinLockAtDpcLevel(&Dsu.Lock);
    Dsu.Usable = FALSE;
    for (ULONG d = 0; d < PPM_DOMAINS; ++d)
        Dsu.CpuOpp[d] = Domains[d].CurrentOpp;
    for (ULONG i = 0; Dsu.Count && i < Dsu.Count; ++i)
        if (Dsu.N[i] == n) {
            Dsu.Current = i;
            Dsu.Usable = CLUSTER_MUX(clk) == 3 && CLUSTER_P(clk) == 0 && (ctrl & PLL_EN) && (ctrl & PLL_LOCK) &&
                         Dsu.Mhz[i] == Dsu.BootMhz;
        }
    ULONG count = Dsu.Count;
    ULONG lowestMhz = count ? Dsu.Mhz[0] : 0;
    ULONG bootMhz = Dsu.BootMhz;
    BOOLEAN usable = Dsu.Usable;
    KeReleaseSpinLockFromDpcLevel(&Dsu.Lock);
    TraceLoggingWrite(SunxiTrace, "PpmDsu",
        TraceLoggingHexUInt32(ctrl, "Ctrl"),
        TraceLoggingHexUInt32(clk, "Clk"),
        TraceLoggingUInt32(count, "Opps"),
        TraceLoggingUInt32(lowestMhz, "LowestMhz"),
        TraceLoggingUInt32(bootMhz, "BootMhz"),
        TraceLoggingBoolean(usable, "Scaling"));
}

/* One store of DSU OPP i if the PLL is idle; FALSE when it is busy (the next CPU change retries). */
static BOOLEAN DsuStore(ULONG i)
{
    PUCHAR reg = PllBase + (DSU_WINDOW + 1) * PLL_STRIDE + PLL_CTRL;
    ULONG ctrl = READ_REGISTER_ULONG((PULONG)reg);
    if (!(ctrl & PLL_LOCK) || (ctrl & PLL_UPDATE)) {
        Dsu.Busy++;
        return FALSE;
    }
    if (((ctrl & PLL_N_MASK) >> PLL_N_SHIFT) != Dsu.N[i]) {
        WRITE_REGISTER_ULONG((PULONG)reg, (ctrl & ~(PLL_N_MASK | PLL_UPDATE)) | ((ULONG)Dsu.N[i] << PLL_N_SHIFT) | PLL_UPDATE);
        Dsu.Writes++;
    }
    Dsu.Current = i;
    return TRUE;
}

/* Both clusters can change in parallel. Publish the new index and select
 * the target under the same lock, without taking the other domain lock. */
static ULONG DsuTarget(VOID)
{
    const PPM_DOMAIN *l = &Domains[0], *b = &Domains[1];
    ULONG little = l->Mhz[Dsu.CpuOpp[0]], big = b->Mhz[Dsu.CpuOpp[1]];
    ULONG fast = little > big ? little : big;
    ULONG target = fast * 3 / 4;
    ULONG littleUv = l->Uv[Dsu.CpuOpp[0]];     /* 0 = no voltage data: no voltage cap */
    ULONG want = 0;
    for (ULONG i = 0; i < Dsu.Count; ++i)
        if (Dsu.Mhz[i] <= target && (!littleUv || Dsu.Uv[i] <= littleUv))
            want = i;
    return want;
}

static BOOLEAN DsuFollow(ULONG Domain, ULONG Opp)
{
    BOOLEAN done = TRUE;
    KeAcquireSpinLockAtDpcLevel(&Dsu.Lock);
    if (Dsu.Usable) {
        Dsu.CpuOpp[Domain] = Opp;
        ULONG want = DsuTarget();
        if (want != Dsu.Current)
            done = DsuStore(want);
    }
    KeReleaseSpinLockFromDpcLevel(&Dsu.Lock);
    return done;  /* busy: use the existing per-domain retry DPC */
}

/* Called with the little domain locked, after reducing its voltage grant.
 * Even a late big-cluster request can only use the clamped little OPP. */
static BOOLEAN DsuSettled(ULONG Uv)
{
    BOOLEAN ok = TRUE;
    KeAcquireSpinLockAtDpcLevel(&Dsu.Lock);
    if (Dsu.Usable) {
        ULONG ctrl = ReadReg(DSU_WINDOW, PLL_CTRL);
        ok = Dsu.Uv[Dsu.Current] <= Uv &&
             (ctrl & (PLL_EN | PLL_LOCK | PLL_UPDATE)) == (PLL_EN | PLL_LOCK) &&
             ((ctrl & PLL_N_MASK) >> PLL_N_SHIFT) == Dsu.N[Dsu.Current];
    }
    KeReleaseSpinLockFromDpcLevel(&Dsu.Lock);
    return ok;
}

/* Use existing memory worker wakeups. No tracing or polling in PERF_SET.
 * Take locks in SetBase order so the sample cannot straddle a CPU store. */
VOID PpmTraceDsu(VOID)
{
    KIRQL irql;
    if (!Parsed || !TraceLoggingProviderEnabled(SunxiTrace, DSU_TRACE_LEVEL, 0))
        return;
    KeAcquireSpinLock(&Domains[0].Lock, &irql);
    KeAcquireSpinLockAtDpcLevel(&Domains[1].Lock);
    if (!PllBase) {
        KeReleaseSpinLockFromDpcLevel(&Domains[1].Lock);
        KeReleaseSpinLock(&Domains[0].Lock, irql);
        return;
    }
    KeAcquireSpinLockAtDpcLevel(&Dsu.Lock);
    ULONG little = ReadReg(0, PLL_CTRL), big = ReadReg(1, PLL_CTRL);
    ULONG ctrl = ReadReg(DSU_WINDOW, PLL_CTRL);
    ULONG clk = ReadReg(DSU_WINDOW, PLL_CLUSTER);
    BOOLEAN scaling = Dsu.Usable;
    ULONG want = scaling ? Dsu.Mhz[DsuTarget()] : 0;
    ULONG writes = Dsu.Writes, busy = Dsu.Busy;
    KeReleaseSpinLockFromDpcLevel(&Dsu.Lock);
    KeReleaseSpinLockFromDpcLevel(&Domains[1].Lock);
    KeReleaseSpinLock(&Domains[0].Lock, irql);
    ULONG n = (ctrl & PLL_N_MASK) >> PLL_N_SHIFT;
    ULONG ref = (ULONG)(PpmReferenceHz / 1000000);
    BOOLEAN stable = (little & big & ctrl & (PLL_EN | PLL_LOCK)) == (PLL_EN | PLL_LOCK) &&
                     !((little | big | ctrl) & PLL_UPDATE) && CLUSTER_MUX(clk) == 3 && CLUSTER_P(clk) == 0;
    TraceLoggingWrite(SunxiTrace, "PpmDsuSample",
        TraceLoggingLevel(DSU_TRACE_LEVEL),
        TraceLoggingBoolean(scaling, "Scaling"), TraceLoggingBoolean(stable, "Stable"),
        TraceLoggingUInt32(ref * ((little & PLL_N_MASK) >> PLL_N_SHIFT), "LittleMhz"),
        TraceLoggingUInt32(ref * ((big & PLL_N_MASK) >> PLL_N_SHIFT), "BigMhz"),
        TraceLoggingUInt32(want, "TargetMhz"), TraceLoggingUInt32(ref * n, "ActualMhz"),
        TraceLoggingUInt32(n, "N"), TraceLoggingUInt32(Dsu.BootMhz, "BootMhz"),
        TraceLoggingUInt32(Dsu.Count, "Opps"), TraceLoggingUInt32(writes, "Writes"),
        TraceLoggingUInt32(busy, "Busy"), TraceLoggingHexUInt32(ctrl, "Ctrl"),
        TraceLoggingHexUInt32(clk, "Clk"));
}

/* The boot clock may be an interior OPP. */
static VOID DsuRestore(VOID)
{
    KIRQL irql;
    if (!Parsed)
        return;
    KeAcquireSpinLock(&Domains[0].Lock, &irql);
    KeAcquireSpinLockAtDpcLevel(&Dsu.Lock);
    if (!PllBase || !Dsu.Usable) {
        KeReleaseSpinLockFromDpcLevel(&Dsu.Lock);
        KeReleaseSpinLock(&Domains[0].Lock, irql);
        return;
    }
    Dsu.Usable = FALSE;
    KeReleaseSpinLockFromDpcLevel(&Dsu.Lock);
    KeReleaseSpinLock(&Domains[0].Lock, irql);
    /* No new DSU writes from PERF_SET. Wait outside the spin lock and
     * verify the effective N after the final asynchronous PLL ramp. */
    ULONG ctrl = 0;
    BOOLEAN verified = FALSE;
    for (ULONG tries = 0; tries < 1000; ++tries) {
        KeAcquireSpinLock(&Domains[0].Lock, &irql);
        if (!PllBase || Dsu.Usable) {
            KeReleaseSpinLock(&Domains[0].Lock, irql);
            break;
        }
        KeAcquireSpinLockAtDpcLevel(&Dsu.Lock);
        ctrl = ReadReg(DSU_WINDOW, PLL_CTRL);
        verified = (ctrl & (PLL_EN | PLL_LOCK | PLL_UPDATE)) == (PLL_EN | PLL_LOCK) &&
                   ((ctrl & PLL_N_MASK) >> PLL_N_SHIFT) == Dsu.N[Dsu.Boot];
        if (!verified && (ctrl & (PLL_LOCK | PLL_UPDATE)) == PLL_LOCK)
            (void)DsuStore(Dsu.Boot);
        KeReleaseSpinLockFromDpcLevel(&Dsu.Lock);
        KeReleaseSpinLock(&Domains[0].Lock, irql);
        if (verified)
            break;
        KeStallExecutionProcessor(20);
    }
    TraceLoggingWrite(SunxiTrace, "PpmDsuRestore",
        TraceLoggingBoolean(verified, "Verified"), TraceLoggingHexUInt32(ctrl, "Ctrl"),
        TraceLoggingUInt32((ULONG)(PpmReferenceHz / 1000000) * ((ctrl & PLL_N_MASK) >> PLL_N_SHIFT), "Mhz"),
        TraceLoggingUInt32(Dsu.Writes, "Writes"),
        TraceLoggingUInt32(Dsu.Busy, "Busy"));
}

/* Domain lock held. Returns TRUE when the store was issued. */
static BOOLEAN TryApply(PPM_DOMAIN *dom, ULONG d, ULONG opp)
{
    if (!PllBase) {
        dom->CurrentOpp = opp;      /* probe: record only */
        return TRUE;
    }
    ULONG ctrl = ReadReg(d, PLL_CTRL);
    if (!(ctrl & PLL_LOCK) || (ctrl & PLL_UPDATE))
        return FALSE;
    if (((ctrl & PLL_N_MASK) >> PLL_N_SHIFT) != dom->N[opp]) {
        /* N and UPDATE in one store: the N field reads back the effective value. */
        WriteReg(d, PLL_CTRL, (ctrl & ~(PLL_N_MASK | PLL_UPDATE)) |
            ((ULONG)dom->N[opp] << PLL_N_SHIFT) | PLL_UPDATE);
        dom->Writes++;
    }
    dom->CurrentOpp = opp;
    return DsuFollow(d, opp);
}

static VOID RetryDpc(PKDPC Dpc, PVOID Context, PVOID A1, PVOID A2)
{
    PPM_DOMAIN *dom = Context;
    ULONG d = (ULONG)(dom - Domains);
    UNREFERENCED_PARAMETER(Dpc); UNREFERENCED_PARAMETER(A1); UNREFERENCED_PARAMETER(A2);
    KeAcquireSpinLockAtDpcLevel(&dom->Lock);
    if (dom->PendingOpp >= 0 && PllBase) {
        if (TryApply(dom, d, (ULONG)dom->PendingOpp)) {
            dom->PendingOpp = -1;
        } else if (++dom->Retries < RETRY_LIMIT) {
            LARGE_INTEGER due = { .QuadPart = -10000LL * RETRY_MS };
            KeSetTimer(&dom->Timer, due, &dom->Dpc);
        } else {
            dom->Faults++;
            dom->PendingOpp = -1;
        }
    }
    KeReleaseSpinLockFromDpcLevel(&dom->Lock);
}

/* Domain lock held. Opp is already within the rail clamp. */
static VOID ApplyLocked(PPM_DOMAIN *dom, ULONG d, ULONG opp)
{
    if (dom->PendingOpp >= 0) {
        dom->PendingOpp = (LONG)opp;        /* newest request wins; the timer applies it */
    } else if (!TryApply(dom, d, opp)) {
        LARGE_INTEGER due = { .QuadPart = -10000LL * RETRY_MS };
        dom->PendingOpp = (LONG)opp;
        dom->Retries = 0;
        dom->Deferred++;
        KeSetTimer(&dom->Timer, due, &dom->Dpc);
    }
}

/*
 * PERF_SET path (up to DISPATCH_LEVEL). The OPP is capped to what the rail
 * voltage already granted; a faster or slower wish wakes the vreg worker,
 * which raises the rail first and then re-applies (Reapply), or lowers the
 * clock first and the rail afterwards.
 */
VOID PpmRequest(ULONG d, ULONG opp)
{
    PPM_DOMAIN *dom = &Domains[d];
    KIRQL irql;
    BOOLEAN changed;
    KeAcquireSpinLock(&dom->Lock, &irql);
    dom->Requests++;
    changed = dom->Desired != opp;
    dom->Desired = opp;
    DmcVote(d,opp,dom->OppCount-1);
    ApplyLocked(dom, d, VregClamp(dom, opp));
    KeReleaseSpinLock(&dom->Lock, irql);
    if (changed)
        VregKick();
}

/* Re-apply the last wish under the current rail clamp (vreg worker, PASSIVE_LEVEL). */
static VOID Reapply(ULONG d)
{
    PPM_DOMAIN *dom = &Domains[d];
    KIRQL irql;
    KeAcquireSpinLock(&dom->Lock, &irql);
    ULONG opp = VregClamp(dom, dom->Desired);
    if (dom->PendingOpp >= 0 || opp != dom->CurrentOpp)
        ApplyLocked(dom, d, opp);
    KeReleaseSpinLock(&dom->Lock, irql);
}

/* Lowest OPP that satisfies Desired, kept within [Minimum, Maximum]. */
ULONG PpmSelectOpp(const PPM_DOMAIN *dom, ULONG minimum, ULONG maximum, ULONG desired)
{
    ULONG pick = dom->OppCount - 1;
    for (ULONG i = 0; i < dom->OppCount; ++i)
        if (dom->Mhz[i] >= desired) { pick = i; break; }
    while (pick > 0 && dom->Mhz[pick] > maximum)
        pick--;
    while (pick + 1 < dom->OppCount && dom->Mhz[pick] < minimum)
        pick++;
    return pick;
}

#include "vreg.inc"

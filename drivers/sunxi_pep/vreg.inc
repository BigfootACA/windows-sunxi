/*
 * CPU rail voltage scaling for PPM (included by ppm.c).
 *
 * Data: PEP0 _DSD sunxi,dvfs-rails / -opp-<domain>-uv / -boot-khz / -boot-uv
 * (docs/acpi-interface.md 4.1). Transport: the AXP PMIC regulator interface
 * V2, claimed for this PDO (\_SB.PEP0) on each rail the firmware authorized
 * (PMIC _DSD consumer rows, permission 0xB).
 *
 * Invariant: GrantUv <= the voltage actually on the rail, and no domain runs
 * an OPP whose voltage exceeds its rail's GrantUv. PERF_SET (DISPATCH_LEVEL)
 * only reads GrantUv and clamps; one PASSIVE worker thread owns the PMIC:
 *   faster: vote up, wait for the ramp, read back, then raise GrantUv and
 *           re-apply the clock;
 *   slower: after VREG_LOWER_MS of a lower wish, drop GrantUv, re-apply the
 *           clock, confirm the PLL reads back the slower N, then vote down.
 * The rail shared with the DSU never goes below the DSU OPP voltage at the
 * DSU boot clock. Higher DSU OPPs track the applied little CPU OPP.
 * Every failure leaves
 * GrantUv at or below the real voltage; stopping (STOP / surprise removal /
 * shutdown) returns the rails to the firmware boot voltage, which covers
 * every OPP. Without complete data, a PLL mapping, or the PMIC
 * authorization, the rails keep the firmware voltage and nothing is clamped.
 */
#include <initguid.h>
#include <wdmguid.h>          /* GUID_TARGET_DEVICE_* */
#include "../sunxi_axp_pmic/sunxi_regulator_interface.h"
#include "../sunxi_axp_pmic/sunxi_axp_pek_interface.h"
#include "gpu.h"

/*
 * GPU rail (GPU DVFS, gpu.c): when gpu.c has an active GPU OPP table its
 * supply is one more rail here, after the CPU rails, voted for the GPU's
 * wanted OPP. It never shares a rail with a CPU domain. Its grant goes to
 * gpu.c (GpuDvfsSetGrant); Lower waits for GpuDvfsSettled like for a PLL.
 * If the PMIC refuses its claim (no consumer row) it is dropped and the CPU
 * rails carry on.
 */
#define VREG_RAILS          4
#define VREG_NAME           32
#define VREG_RAMP_UV_US     250     /* DT regulator-ramp-delay of dcdc3 / dcdc5 */
#define VREG_SETTLE_US      100
#define VREG_LOWER_MS       50      /* a slower wish must hold this long before the rail drops */
#define VREG_RECHECK_MS     10
#define VREG_PROBE_MS       500
#define VREG_PROBE_LIMIT    240     /* two minutes for the PMIC to start */
#define VREG_CONFIRM_LIMIT  20      /* 1 ms polls for the PLL to read back the slower N */
#define VREG_FAULT_LIMIT    8

typedef struct {
    CHAR Name[VREG_NAME];
    ULONG BootUv;
    ULONG FloorUv;              /* DSU need, when the DSU shares this rail */
    ULONG MinUv, MaxUv;
    ULONG VotedUv;              /* last setpoint known to be on the PMIC; worker only */
    ULONG GrantUv;              /* PERF_SET clamp; written with every domain lock held */
    ULONGLONG Token;
    ULONGLONG LowerSince;
    ULONG Votes, Faults;
} VREG_RAIL;

static VREG_RAIL Rails[VREG_RAILS];
static ULONG RailCount;
static ULONG GpuRail = MAXULONG;    /* index of the GPU rail, MAXULONG = none */
static BOOLEAN VregParsed;
static PDEVICE_OBJECT VregPdo;
static KEVENT VregGate;         /* serializes VregStart / VregStop; an event keeps PASSIVE_LEVEL for PsCreateSystemThread */
static HANDLE Worker;           /* kernel handle of the worker thread */
NTSYSAPI NTSTATUS NTAPI ZwWaitForSingleObject(HANDLE Handle, BOOLEAN Alertable, PLARGE_INTEGER Timeout); /* ntifs.h */
static KEVENT Wake;
static volatile LONG Active;
static volatile LONG Stopping;
static SUNXI_REGULATOR_INTERFACE_V2 Pmic;
static BOOLEAN Connected, GaveUp, Halted;
static ULONG Probes, FaultRun;
/*
 * PMIC removal (driver update, disable, surprise removal). The interface is
 * function pointers into the PMIC image, so the PMIC file object stays
 * referenced while connected (the image cannot unload under us) and a target
 * device-change notification makes the worker hand everything back first:
 * QUERY_REMOVE / REMOVE_COMPLETE detach (rails to boot voltage, claims,
 * interface and file released) and pause probing; REMOVE_COMPLETE /
 * REMOVE_CANCELLED drop the registration and probe again.
 */
static PDRIVER_OBJECT VregDriver;
static PFILE_OBJECT PmicFile;
static PVOID volatile Notify;   /* registration entry; whoever exchanges it out unregisters it */
static KEVENT Detached;         /* notification event: worker -> removal callback */
static volatile LONG DetachRequest;
static volatile LONG Paused;    /* query-removed: no probing until the removal settles */
static volatile LONG Exited;    /* worker gone: nobody left to wait for */
static volatile LONG Draining;  /* worker detached and unregistering its PnP notification */
static volatile LONG UnregisterNotify; /* removal fired before Notify published */

VOID PpmSetConsumer(PDEVICE_OBJECT Pdo)
{
    VregPdo = Pdo;
}

VOID PpmSetDriver(PDRIVER_OBJECT Driver)
{
    VregDriver = Driver;
}

static BOOLEAN DsuSharesLittle;

static ULONG DsuSharedBootUv(VOID)
{
    return VregParsed && DsuSharesLittle ? Rails[Domains[0].Rail].BootUv : 0;
}

static VOID VregReset(VOID)
{
    VregParsed = FALSE;
    DsuSharesLittle = FALSE;
    RtlZeroMemory(Rails, sizeof(Rails));
    RailCount = 0;
    GpuRail = MAXULONG;
}

static VOID VregParse(SUNXI_DSD Dsd, const ULONG Source[PPM_DOMAINS][PPM_MAX_OPPS])
{
    static const PCSTR names[3] = { "cpu-l", "cpu-b", "dsu" };
    ULONG bootKhz[3], bootUv[3], railOf[3], count = 0, khzCount = 0;
    ULONG uv[PPM_MAX_OPPS], khz[PPM_MAX_OPPS], domUv[PPM_DOMAINS][PPM_MAX_OPPS] = { { 0 } };
    ULONG floor = 0;
    CHAR name[48];
    SUNXI_ARG package, element;
    PCSTR rail;
    NTSTATUS status = STATUS_ACPI_INVALID_DATA;

    KeInitializeEvent(&VregGate, SynchronizationEvent, TRUE);
    KeInitializeEvent(&Wake, SynchronizationEvent, FALSE);
    KeInitializeEvent(&Detached, NotificationEvent, TRUE);
    VregReset();

    if (!NT_SUCCESS(ReadIntegers(Dsd, "sunxi,dvfs-boot-khz", bootKhz, 3, &count)) || count != 3 ||
        !NT_SUCCESS(ReadIntegers(Dsd, "sunxi,dvfs-boot-uv", bootUv, 3, &count)) || count != 3) {
        status = STATUS_NOT_FOUND;
        goto Done;
    }
    if (!NT_SUCCESS(SunxiProperty(Dsd, "sunxi,dvfs-rails", &package)) ||
        NT_SUCCESS(SunxiElement(package, 3, &element)))
        goto Done;
    for (ULONG i = 0; i < 3; ++i) {
        ULONG r;
        if (!NT_SUCCESS(SunxiElement(package, i, &element)) || !NT_SUCCESS(SunxiString(element, &rail)) ||
            !rail[0] || strlen(rail) >= VREG_NAME || !bootUv[i])
            goto Done;
        for (r = 0; r < RailCount && strcmp(Rails[r].Name, rail); ++r)
            ;
        if (r == RailCount) {
            RtlStringCbCopyA(Rails[r].Name, sizeof(Rails[r].Name), rail);
            Rails[r].BootUv = bootUv[i];
            RailCount++;
        } else if (Rails[r].BootUv != bootUv[i]) {
            goto Done;              /* one rail, two boot readings */
        }
        railOf[i] = r;
    }
    for (ULONG d = 0; d < PPM_DOMAINS; ++d) {
        RtlStringCbPrintfA(name, sizeof(name), "sunxi,dvfs-opp-%s-uv", names[d]);
        if (!NT_SUCCESS(ReadIntegers(Dsd, name, uv, PPM_MAX_OPPS, &count)))
            goto Done;
        RtlStringCbPrintfA(name, sizeof(name), "sunxi,dvfs-opp-%s-khz", names[d]);
        if (!NT_SUCCESS(ReadIntegers(Dsd, name, khz, PPM_MAX_OPPS, &khzCount)) || khzCount != count)
            goto Done;
        for (ULONG k = 0; k < Domains[d].OppCount; ++k) {
            ULONG v = uv[Source[d][k]];
            if (!v || v % 10000 || (k && v < domUv[d][k - 1]))
                goto Done;          /* zero, off the 10 mV PMIC grid, or not monotonic */
            domUv[d][k] = v;
        }
    }
    if (!NT_SUCCESS(ReadIntegers(Dsd, "sunxi,dvfs-opp-dsu-uv", uv, PPM_MAX_OPPS, &count)) ||
        !NT_SUCCESS(ReadIntegers(Dsd, "sunxi,dvfs-opp-dsu-khz", khz, PPM_MAX_OPPS, &khzCount)) || khzCount != count)
        goto Done;
    for (ULONG k = 0; k < count; ++k)       /* slowest DSU OPP at or above the DSU boot clock */
        if (khz[k] >= bootKhz[2] && (!floor || uv[k] < floor))
            floor = uv[k];
    Rails[railOf[2]].FloorUv = floor ? floor : bootUv[2];
    DsuSharesLittle = railOf[2] == railOf[0];
    if (Rails[railOf[2]].FloorUv % 10000)
        goto Done;

    for (ULONG d = 0; d < PPM_DOMAINS; ++d) {
        RtlCopyMemory(Domains[d].Uv, domUv[d], sizeof(Domains[d].Uv));
        Domains[d].Rail = railOf[d];
    }
    for (ULONG r = 0; r < RailCount; ++r)
        Rails[r].GrantUv = Rails[r].VotedUv = Rails[r].BootUv;
    VregParsed = TRUE;
    status = STATUS_SUCCESS;
    {
        PCSTR gpuName;
        ULONG gpuBoot, r;
        if (GpuDvfsRail(&gpuName, &gpuBoot) && gpuBoot && !(gpuBoot % 10000) &&
            strlen(gpuName) < VREG_NAME && RailCount < VREG_RAILS) {
            for (r = 0; r < RailCount && strcmp(Rails[r].Name, gpuName); ++r)
                ;
            if (r == RailCount) {
                RtlStringCbCopyA(Rails[r].Name, sizeof(Rails[r].Name), gpuName);
                Rails[r].BootUv = Rails[r].GrantUv = Rails[r].VotedUv = gpuBoot;
                GpuRail = r;
                RailCount++;
            }
        }
    }
Done:
    if (!VregParsed) {
        for (ULONG d = 0; d < PPM_DOMAINS; ++d) {
            RtlZeroMemory(Domains[d].Uv, sizeof(Domains[d].Uv));
            Domains[d].Rail = 0;
        }
        RtlZeroMemory(Rails, sizeof(Rails));
        RailCount = 0;
    }
    TraceLoggingWrite(SunxiTrace, "VregParsed",
        TraceLoggingNTStatus(status, "Status"),
        TraceLoggingUInt32(RailCount, "Rails"),
        TraceLoggingString(RailCount > 0 ? Rails[0].Name : "", "Rail0"),
        TraceLoggingUInt32(RailCount > 0 ? Rails[0].BootUv : 0, "Rail0BootUv"),
        TraceLoggingUInt32(RailCount > 0 ? Rails[0].FloorUv : 0, "Rail0FloorUv"),
        TraceLoggingString(RailCount > 1 ? Rails[1].Name : "", "Rail1"),
        TraceLoggingUInt32(RailCount > 1 ? Rails[1].BootUv : 0, "Rail1BootUv"),
        TraceLoggingUInt32(RailCount > 1 ? Rails[1].FloorUv : 0, "Rail1FloorUv"),
        TraceLoggingString(GpuRail < RailCount ? Rails[GpuRail].Name : "", "GpuRail"),
        TraceLoggingUInt32(GpuRail < RailCount ? Rails[GpuRail].BootUv : 0, "GpuRailBootUv"));
}

/* Domain lock held (or the domain not yet live). */
static ULONG VregClamp(const PPM_DOMAIN *Dom, ULONG Opp)
{
    ULONG grant = Rails[Dom->Rail].GrantUv;
    while (Opp > 0 && Dom->Uv[Opp] > grant)
        Opp--;
    return Opp;
}

static VOID VregKick(VOID)
{
    if (ReadNoFence(&Active))
        KeSetEvent(&Wake, IO_NO_INCREMENT, FALSE);
}

/* Both domain locks, as SetBase: PERF_SET never sees a half-updated clamp. */
static VOID SetGrant(ULONG Rail, ULONG Uv)
{
    KIRQL irql;
    KeAcquireSpinLock(&Domains[0].Lock, &irql);
    KeAcquireSpinLockAtDpcLevel(&Domains[1].Lock);
    Rails[Rail].GrantUv = Uv;
    KeReleaseSpinLockFromDpcLevel(&Domains[1].Lock);
    KeReleaseSpinLock(&Domains[0].Lock, irql);
    if (Rail == GpuRail)
        GpuDvfsSetGrant(Uv);
}

static VOID ReapplyRail(ULONG Rail)
{
    if (Rail == GpuRail) {
        GpuDvfsReapply();
        return;                     /* no CPU domain is on the GPU rail */
    }
    for (ULONG d = 0; d < PPM_DOMAINS; ++d)
        if (Domains[d].Rail == Rail)
            Reapply(d);
}

static VOID DelayUs(ULONG Us)
{
    LARGE_INTEGER due = { .QuadPart = -10LL * (LONGLONG)Us };
    KeDelayExecutionThread(KernelMode, FALSE, &due);
}

/* Every domain on the rail runs an OPP within Uv and its PLL reads that N back, settled. */
static BOOLEAN Settled(ULONG Rail, ULONG Uv)
{
    BOOLEAN ok = TRUE;
    if (Rail == GpuRail)
        return GpuDvfsSettled(Uv);
    for (ULONG d = 0; ok && d < PPM_DOMAINS; ++d) {
        PPM_DOMAIN *dom = &Domains[d];
        KIRQL irql;
        if (dom->Rail != Rail)
            continue;
        KeAcquireSpinLock(&dom->Lock, &irql);
        if (!PllBase || dom->PendingOpp >= 0 || dom->Uv[dom->CurrentOpp] > Uv) {
            ok = FALSE;
        } else {
            ULONG ctrl = ReadReg(d, PLL_CTRL);
            ok = (ctrl & PLL_LOCK) && !(ctrl & PLL_UPDATE) &&
                ((ctrl & PLL_N_MASK) >> PLL_N_SHIFT) == dom->N[dom->CurrentOpp];
            if (ok && d == 0 && DsuSharesLittle)
                ok = DsuSettled(Uv);
        }
        KeReleaseSpinLock(&dom->Lock, irql);
    }
    return ok;
}

static VOID Fault(ULONG Rail, ULONG Stage, NTSTATUS Status, ULONG Uv)
{
    Rails[Rail].Faults++;
    TraceLoggingWrite(SunxiTrace, "VregFault",
        TraceLoggingString(Rails[Rail].Name, "Rail"),
        TraceLoggingUInt32(Stage, "Stage"),
        TraceLoggingNTStatus(Status, "Status"),
        TraceLoggingUInt32(Uv, "TargetUv"),
        TraceLoggingUInt32(Rails[Rail].VotedUv, "VotedUv"),
        TraceLoggingUInt32(Rails[Rail].GrantUv, "GrantUv"));
    if (++FaultRun >= VREG_FAULT_LIMIT)
        Halted = TRUE;              /* stop scaling; the rails keep what is known safe */
}

static VOID Traced(ULONG Rail, ULONG From, ULONG To)
{
    Rails[Rail].Votes++;
    FaultRun = 0;
    TraceLoggingWrite(SunxiTrace, "VregVote",
        TraceLoggingString(Rails[Rail].Name, "Rail"),
        TraceLoggingUInt32(From, "FromUv"),
        TraceLoggingUInt32(To, "ToUv"),
        TraceLoggingUInt32(Domains[0].Mhz[Domains[0].CurrentOpp], "CpuLMhz"),
        TraceLoggingUInt32(Domains[1].Mhz[Domains[1].CurrentOpp], "CpuBMhz"));
}

/* Vote up, wait for the ramp, read back; only then widen the clamp. */
static BOOLEAN Raise(ULONG Rail, ULONG Uv)
{
    VREG_RAIL *r = &Rails[Rail];
    SUNXI_RAIL_INFO info;
    ULONG from = r->VotedUv;
    NTSTATUS status = Pmic.Vote(Pmic.Header.Context, r->Token, TRUE, Uv);
    if (!NT_SUCCESS(status)) {
        Fault(Rail, 1, status, Uv);
        return FALSE;
    }
    DelayUs((Uv > from ? Uv - from : 0) / VREG_RAMP_UV_US + VREG_SETTLE_US);
    status = Pmic.Info(Pmic.Header.Context, r->Token, &info);
    if (!NT_SUCCESS(status) || info.CurrentUv < Uv) {
        Fault(Rail, 2, NT_SUCCESS(status) ? STATUS_DEVICE_DATA_ERROR : status, Uv);
        return FALSE;               /* VotedUv stays below Uv: the next pass votes again */
    }
    r->VotedUv = Uv;
    if (r->GrantUv < Uv)
        SetGrant(Rail, Uv);
    Traced(Rail, from, Uv);
    ReapplyRail(Rail);
    return TRUE;
}

/* Narrow the clamp, see the slower clock take effect, then vote down. */
static VOID Lower(ULONG Rail, ULONG Uv)
{
    VREG_RAIL *r = &Rails[Rail];
    ULONG from = r->VotedUv, i;
    if (r->GrantUv > Uv)
        SetGrant(Rail, Uv);
    ReapplyRail(Rail);
    for (i = 0; i < VREG_CONFIRM_LIMIT && !Settled(Rail, Uv); ++i)
        DelayUs(1000);
    if (i == VREG_CONFIRM_LIMIT) {
        Fault(Rail, 3, STATUS_TIMEOUT, Uv);
        return;                     /* voltage untouched; the clamp is merely conservative */
    }
    NTSTATUS status = Pmic.Vote(Pmic.Header.Context, r->Token, TRUE, Uv);
    /* A failed write may or may not have landed: assume the lower value, so any raise votes again. */
    r->VotedUv = Uv;
    if (!NT_SUCCESS(status)) {
        Fault(Rail, 4, status, Uv);
        return;
    }
    Traced(Rail, from, Uv);
}

static ULONG Target(ULONG Rail)
{
    ULONG uv = Rails[Rail].FloorUv;
    if (Rail == GpuRail) {
        ULONG want = GpuDvfsWantUv();
        if (want > uv)
            uv = want;
    }
    for (ULONG d = 0; d < PPM_DOMAINS; ++d)
        if (Domains[d].Rail == Rail) {
            ULONG want = Domains[d].Uv[ReadNoFence((volatile LONG *)&Domains[d].Desired)];
            if (want > uv)
                uv = want;
        }
    if (uv < Rails[Rail].MinUv)
        uv = Rails[Rail].MinUv;
    if (uv > Rails[Rail].MaxUv)
        uv = Rails[Rail].MaxUv;
    return uv;
}

/* One pass for one rail. TRUE when it must run again soon: a lower step debouncing or a failed raise. */
static BOOLEAN Step(ULONG Rail)
{
    VREG_RAIL *r = &Rails[Rail];
    ULONG uv = Target(Rail);
    if (uv > r->VotedUv) {
        r->LowerSince = 0;
        return !Raise(Rail, uv);    /* a failed raise is retried after VREG_RECHECK_MS (review #2) */
    }
    if (uv > r->GrantUv) {          /* already powered for it */
        SetGrant(Rail, uv);
        ReapplyRail(Rail);
    }
    if (uv == r->VotedUv) {
        r->LowerSince = 0;
        return FALSE;
    }
    ULONGLONG now = KeQueryInterruptTime();
    if (!r->LowerSince)
        r->LowerSince = now;
    if (now - r->LowerSince < 10000ULL * VREG_LOWER_MS)
        return TRUE;
    r->LowerSince = 0;
    Lower(Rail, uv);
    return FALSE;
}

static VOID Disconnect(VOID)
{
    for (ULONG r = 0; r < RailCount; ++r)
        if (Rails[r].Token) {
            (void)Pmic.Release(Pmic.Header.Context, Rails[r].Token);
            Rails[r].Token = 0;
        }
    if (Pmic.Header.InterfaceDereference)
        Pmic.Header.InterfaceDereference(Pmic.Header.Context);
    RtlZeroMemory(&Pmic, sizeof(Pmic));
    if (PmicFile) {
        ObDereferenceObject(PmicFile);
        PmicFile = NULL;
    }
    Connected = FALSE;
}

/* Worker: rails back to the boot voltage (it covers every OPP), then hand the PMIC back. */
static VOID Detach(VOID)
{
    if (!Connected)
        return;
    for (ULONG r = 0; r < RailCount; ++r)
        if (Rails[r].VotedUv < Rails[r].BootUv || Rails[r].GrantUv < Rails[r].BootUv)
            (void)Raise(r, Rails[r].BootUv);
    Disconnect();
}

static VOID DropNotify(VOID)
{
    PVOID entry = InterlockedExchangePointer((PVOID volatile *)&Notify, NULL);
    if (entry)
        (void)IoUnregisterPlugPlayNotificationEx(entry);
}

/* Worker thread only, after Disconnect(): signal Detached and set Draining so
   IoUnregisterPlugPlayNotificationEx cannot deadlock with VregTargetChange
   waiting on Detached. */
static VOID DrainDropNotify(VOID)
{
    InterlockedExchange(&Draining, 1);
    KeSetEvent(&Detached, IO_NO_INCREMENT, FALSE);
    DropNotify();
    InterlockedExchange(&Draining, 0);
}

/* PnP thread, PASSIVE_LEVEL. Never vetoes; returns once the worker has let go of the PMIC. */
static DRIVER_NOTIFICATION_CALLBACK_ROUTINE VregTargetChange;
static NTSTATUS VregTargetChange(PVOID Structure, PVOID Context)
{
    const TARGET_DEVICE_REMOVAL_NOTIFICATION *n = Structure;
    BOOLEAN query = IsEqualGUID(&n->Event, &GUID_TARGET_DEVICE_QUERY_REMOVE);
    BOOLEAN complete = IsEqualGUID(&n->Event, &GUID_TARGET_DEVICE_REMOVE_COMPLETE);
    BOOLEAN cancelled = IsEqualGUID(&n->Event, &GUID_TARGET_DEVICE_REMOVE_CANCELLED);
    UNREFERENCED_PARAMETER(Context);
    if (!query && !complete && !cancelled)
        return STATUS_SUCCESS;
    TraceLoggingWrite(SunxiTrace, "VregPmicRemoval",
        TraceLoggingBoolean(query, "Query"),
        TraceLoggingBoolean(complete, "Complete"),
        TraceLoggingBoolean(Connected, "Connected"));
    if (query || complete) {
        InterlockedExchange(&Paused, 1);
        KeClearEvent(&Detached);
        InterlockedExchange(&DetachRequest, 1);
        KeSetEvent(&Wake, IO_NO_INCREMENT, FALSE);
        if (!ReadAcquire(&Exited) && !ReadAcquire(&Draining))
            KeWaitForSingleObject(&Detached, Executive, KernelMode, FALSE, NULL);
    }
    if (complete || cancelled) {
        InterlockedExchange(&UnregisterNotify, 1);
        DropNotify();               /* the Ex form may be called from its own callback */
        InterlockedExchange(&Paused, 0);
        KeSetEvent(&Wake, IO_NO_INCREMENT, FALSE);
    }
    return STATUS_SUCCESS;
}

static IO_COMPLETION_ROUTINE QueryDone;
static NTSTATUS QueryDone(PDEVICE_OBJECT Device, PIRP Irp, PVOID Context)
{
    UNREFERENCED_PARAMETER(Device);
    UNREFERENCED_PARAMETER(Irp);
    KeSetEvent(Context, IO_NO_INCREMENT, FALSE);
    return STATUS_MORE_PROCESSING_REQUIRED;
}

static NTSTATUS QueryV2(PDEVICE_OBJECT Target_)
{
    KEVENT event;
    PIRP irp = IoAllocateIrp(Target_->StackSize, FALSE);
    if (!irp)
        return STATUS_INSUFFICIENT_RESOURCES;
    KeInitializeEvent(&event, NotificationEvent, FALSE);
    PIO_STACK_LOCATION stack = IoGetNextIrpStackLocation(irp);
    stack->MajorFunction = IRP_MJ_PNP;
    stack->MinorFunction = IRP_MN_QUERY_INTERFACE;
    stack->Parameters.QueryInterface.InterfaceType = &GUID_SUNXI_REGULATOR_INTERFACE_V2;
    stack->Parameters.QueryInterface.Size = sizeof(Pmic);
    stack->Parameters.QueryInterface.Version = 2;
    stack->Parameters.QueryInterface.Interface = (PINTERFACE)&Pmic;
    irp->IoStatus.Status = STATUS_NOT_SUPPORTED;
    IoSetCompletionRoutine(irp, QueryDone, &event, TRUE, TRUE, TRUE);
    NTSTATUS status = IoCallDriver(Target_, irp);
    if (status == STATUS_PENDING)
        KeWaitForSingleObject(&event, Executive, KernelMode, FALSE, NULL);
    status = irp->IoStatus.Status;
    IoFreeIrp(irp);
    return status;
}

/* Claim every rail; on success the clamp starts from what the rails really carry. */
/* The GPU rail (always the last one) could not be claimed: drop it, keep the CPU rails. */
static VOID DropGpuRail(NTSTATUS Status)
{
    ULONG r = GpuRail;
    if (Rails[r].Token) {
        (void)Pmic.Release(Pmic.Header.Context, Rails[r].Token);
        Rails[r].Token = 0;
    }
    TraceLoggingWrite(SunxiTrace, "VregGpuRailDropped",
        TraceLoggingString(Rails[r].Name, "Rail"),
        TraceLoggingNTStatus(Status, "Status"));
    GpuDvfsSetGrant(Rails[r].BootUv);
    RtlZeroMemory(&Rails[r], sizeof(Rails[r]));
    RailCount = r;
    GpuRail = MAXULONG;
}

static NTSTATUS ClaimAll(VOID)
{
    for (ULONG r = 0; r < RailCount; ++r) {
        SUNXI_RAIL_INFO info = { 0 };
        NTSTATUS status = Pmic.Claim(Pmic.Header.Context, VregPdo, Rails[r].Name, &Rails[r].Token);
        if (NT_SUCCESS(status))
            status = Pmic.Info(Pmic.Header.Context, Rails[r].Token, &info);
        if (NT_SUCCESS(status) && (!(info.Flags & 1) || !info.CurrentUv ||
            info.MinimumUv > info.MaximumUv || info.MinimumUv > MAXULONG - 9999))
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
        ULONG minUv = 0, maxUv = 0;
        if (NT_SUCCESS(status)) {
            minUv = (info.MinimumUv + 9999) / 10000 * 10000;   /* on the PMIC grid (review #6) */
            maxUv = info.MaximumUv / 10000 * 10000;
            if (minUv > maxUv)
                status = STATUS_DEVICE_CONFIGURATION_ERROR;
        }
        if (NT_SUCCESS(status))
            status = Pmic.Vote(Pmic.Header.Context, Rails[r].Token, TRUE, info.CurrentUv);
        if (!NT_SUCCESS(status) && r == GpuRail) {
            DropGpuRail(status);
            break;
        }
        if (!NT_SUCCESS(status))
            return status;
        Rails[r].MinUv = minUv;
        Rails[r].MaxUv = maxUv;
        Rails[r].VotedUv = info.CurrentUv;
        SetGrant(r, info.CurrentUv);
        TraceLoggingWrite(SunxiTrace, "VregRail",
            TraceLoggingString(Rails[r].Name, "Rail"),
            TraceLoggingUInt32(info.CurrentUv, "CurrentUv"),
            TraceLoggingUInt32(info.MinimumUv, "MinimumUv"),
            TraceLoggingUInt32(info.MaximumUv, "MaximumUv"),
            TraceLoggingHexUInt32(info.Flags, "Flags"),
            TraceLoggingUInt32(Rails[r].FloorUv, "FloorUv"));
    }
    for (ULONG r = 0; r < RailCount; ++r)
        ReapplyRail(r);
    return STATUS_SUCCESS;
}

static VOID Connect(VOID)
{
    PWSTR links = NULL;
    NTSTATUS status = IoGetDeviceInterfaces(&GUID_DEVINTERFACE_SUNXI_AXP_PEK_PROVIDER, NULL, 0, &links);
    NTSTATUS claim = STATUS_NOT_FOUND;
    if (!NT_SUCCESS(status))
        links = NULL;
    for (PWSTR link = links; link && *link && !Connected && !GaveUp;) {
        UNICODE_STRING name;
        PFILE_OBJECT file;
        PDEVICE_OBJECT target;
        RtlInitUnicodeString(&name, link);
        link += name.Length / sizeof(WCHAR) + 1;
        if (!NT_SUCCESS(IoGetDeviceObjectPointer(&name, FILE_READ_DATA, &file, &target)))
            continue;
        RtlZeroMemory(&Pmic, sizeof(Pmic));
        status = QueryV2(target);
        if (!NT_SUCCESS(status)) {
            ObDereferenceObject(file);
            continue;
        }
        PmicFile = file;            /* held while connected: the PMIC image stays loaded */
        if (Pmic.Header.Size < sizeof(Pmic) || Pmic.Header.Version < 2 ||
            !Pmic.Claim || !Pmic.Info || !Pmic.Vote || !Pmic.Release) {
            Disconnect();
            continue;
        }
        /* Without a removal notification a PMIC driver update would unload code we call into. */
        PVOID entry = NULL;
        InterlockedExchange(&UnregisterNotify, 0);
        status = VregDriver ? IoRegisterPlugPlayNotification(EventCategoryTargetDeviceChange, 0, file,
            VregDriver, VregTargetChange, NULL, &entry) : STATUS_INVALID_DEVICE_STATE;
        if (!NT_SUCCESS(status)) {
            Disconnect();
            claim = status;
            GaveUp = TRUE;
            break;
        }
        PVOID prev = InterlockedExchangePointer((PVOID volatile *)&Notify, entry);
        if (prev) {
            InterlockedExchange(&Draining, 1);
            KeSetEvent(&Detached, IO_NO_INCREMENT, FALSE);
            (void)IoUnregisterPlugPlayNotificationEx(prev);
            InterlockedExchange(&Draining, 0);
        }
        if (InterlockedExchange(&UnregisterNotify, 0)) {
            Disconnect();
            DrainDropNotify();
            break;
        }
        Connected = TRUE;
        claim = ClaimAll();
        if (!NT_SUCCESS(claim)) {
            Disconnect();
            DrainDropNotify();
            GaveUp = TRUE;          /* no authorization (old firmware) or an unusable rail */
            /* Grants stay at min(boot, read-back): safe; re-apply so no clock waits on them. */
            for (ULONG r = 0; r < RailCount; ++r)
                ReapplyRail(r);
        }
    }
    if (links)
        ExFreePool(links);
    if (Connected || GaveUp || ++Probes >= VREG_PROBE_LIMIT) {
        GaveUp = GaveUp || !Connected;
        TraceLoggingWrite(SunxiTrace, "VregConnect",
            TraceLoggingBoolean(Connected, "Connected"),
            TraceLoggingNTStatus(claim, "ClaimStatus"),
            TraceLoggingUInt32(Probes, "Probes"));
    }
}

static KSTART_ROUTINE VregThread;
static VOID VregThread(PVOID Context)
{
    BOOLEAN recheck = FALSE;
    UNREFERENCED_PARAMETER(Context);
    for (;;) {
        LARGE_INTEGER due;
        PLARGE_INTEGER timeout = NULL;
        if (ReadNoFence(&Paused)) {
            timeout = NULL;         /* the removal callback wakes us */
        } else if (!Connected && !GaveUp) {
            due.QuadPart = Probes ? -10000LL * VREG_PROBE_MS : 0;
            timeout = &due;
        } else if (recheck) {
            due.QuadPart = -10000LL * VREG_RECHECK_MS;
            timeout = &due;
        }
        KeWaitForSingleObject(&Wake, Executive, KernelMode, FALSE, timeout);
        if (ReadNoFence(&Stopping))
            break;
        if (InterlockedExchange(&DetachRequest, 0)) {
            BOOLEAN was = Connected;
            Detach();
            if (was) {              /* a new PMIC instance gets the full probe window */
                GaveUp = FALSE;
                Probes = 0;
            }
            recheck = FALSE;
            KeSetEvent(&Detached, IO_NO_INCREMENT, FALSE);
        }
        if (ReadNoFence(&Paused))
            continue;
        if (!Connected) {
            if (!GaveUp)
                Connect();
            if (!Connected)
                continue;           /* connected: fall through and step at once (review #1) */
        }
        if (Halted)
            continue;
        recheck = FALSE;
        for (ULONG r = 0; r < RailCount; ++r)
            recheck |= Step(r);
        PpmTraceDsu();
    }
    /* Back to the boot voltage (it covers every OPP), then hand the rails back. */
    Detach();
    InterlockedExchange(&Exited, 1);
    KeSetEvent(&Detached, IO_NO_INCREMENT, FALSE);  /* a removal callback may be waiting */
    TraceLoggingWrite(SunxiTrace, "VregStopped",
        TraceLoggingUInt32(RailCount > 0 ? Rails[0].Votes : 0, "Rail0Votes"),
        TraceLoggingUInt32(RailCount > 1 ? Rails[1].Votes : 0, "Rail1Votes"),
        TraceLoggingUInt32(RailCount > 0 ? Rails[0].GrantUv : 0, "Rail0GrantUv"),
        TraceLoggingUInt32(RailCount > 1 ? Rails[1].GrantUv : 0, "Rail1GrantUv"),
        TraceLoggingBoolean(Halted, "Halted"));
    PsTerminateSystemThread(STATUS_SUCCESS);
}

/* PASSIVE_LEVEL, PLL mapped. */
static VOID VregStart(VOID)
{
    OBJECT_ATTRIBUTES attributes;
    if (!VregParsed || !VregPdo)
        return;
    KeWaitForSingleObject(&VregGate, Executive, KernelMode, FALSE, NULL);
    if (!Worker) {
        Stopping = 0;
        Exited = 0;
        Draining = 0;
        UnregisterNotify = 0;
        DetachRequest = 0;
        Paused = 0;
        Connected = GaveUp = Halted = FALSE;
        Probes = FaultRun = 0;
        KeClearEvent(&Wake);
        /* A kernel handle is kept and waited on at stop: no separate object reference to fail (review #4). */
        InitializeObjectAttributes(&attributes, NULL, OBJ_KERNEL_HANDLE, NULL, NULL);
        if (!NT_SUCCESS(PsCreateSystemThread(&Worker, SYNCHRONIZE, &attributes, NULL, NULL, VregThread, NULL)))
            Worker = NULL;
        else
            InterlockedExchange(&Active, 1);
    }
    KeSetEvent(&VregGate, IO_NO_INCREMENT, FALSE);
}

/* PASSIVE_LEVEL. Returns with the rails at the boot voltage (or as safe as the PMIC allowed). */
static VOID VregStop(VOID)
{
    if (!VregParsed)
        return;
    KeWaitForSingleObject(&VregGate, Executive, KernelMode, FALSE, NULL);
    if (Worker) {
        InterlockedExchange(&Active, 0);
        InterlockedExchange(&Stopping, 1);
        KeSetEvent(&Wake, IO_NO_INCREMENT, FALSE);
        (void)ZwWaitForSingleObject(Worker, FALSE, NULL);
        ZwClose(Worker);
        Worker = NULL;
        DropNotify();               /* the worker has exited: no callback can still wait on it */
    }
    KeSetEvent(&VregGate, IO_NO_INCREMENT, FALSE);
}

VOID PpmShutdown(VOID)
{
    VregStop();
    DsuRestore();
}

/* gpu.c: the GPU's wanted level changed; let the worker retarget the GPU rail. */
VOID GpuDvfsKickVreg(VOID)
{
    VregKick();
}

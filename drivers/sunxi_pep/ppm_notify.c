/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "ppm_internal.h"
#include <string.h>

typedef struct {
    BOOLEAN Used;
    BOOLEAN Registered;
    ULONG Domain;
    ULONG Uid;
    POHANDLE Kernel;
} PPM_CPU;

static PPM_CPU Cpus[PPM_MAX_CPUS];
static KSPIN_LOCK CpuLock;
static volatile LONG SeenIds;

VOID PpmInitCpus(VOID)
{
    KeInitializeSpinLock(&CpuLock);
}

/* ---- processor identity ---- */

static BOOLEAN Classify(PCUNICODE_STRING Id, ULONG *Domain, ULONG *Uid)
{
    CHAR s[160];
    ULONG len = Id->Length / sizeof(WCHAR);
    if (len >= sizeof(s))
        return FALSE;
    for (ULONG i = 0; i < len; ++i) {
        WCHAR c = Id->Buffer[i];
        if (c >= 'a' && c <= 'z') c = (WCHAR)(c - 'a' + 'A');
        s[i] = c < 0x80 ? (CHAR)c : '?';
    }
    s[len] = 0;
    /* Instance form: ...ACPI0007\<uid> */
    PCSTR p = strstr(s, "ACPI0007\\");
    if (p) {
        ULONG uid = 0, digits = 0;
        for (p += 9; *p >= '0' && *p <= '9' && digits < 6; ++p, ++digits)
            uid = uid * 10 + (ULONG)(*p - '0');
        if (!digits || (*p >= '0' && *p <= '9'))
            return FALSE;
        for (ULONG d = 0; d < PPM_DOMAINS; ++d)
            for (ULONG i = 0; i < Domains[d].CpuCount; ++i)
                if (Domains[d].Uids[i] == uid) { *Domain = d; *Uid = uid; return TRUE; }
        return FALSE;
    }
    /* Namespace form: \_SB.SYSM.CLSn.CPUm */
    p = strstr(s, ".CLS");
    if (p && (p[4] == '0' || p[4] == '1') && !strncmp(p + 5, ".CPU", 4)) {
        ULONG d = (ULONG)(p[4] - '0');
        ULONG index = (ULONG)(p[9] >= '0' && p[9] <= '9' ? p[9] - '0' : 99);
        if (index >= Domains[d].CpuCount)
            return FALSE;
        *Domain = d;
        *Uid = Domains[d].Uids[index];
        return TRUE;
    }
    return FALSE;
}

static PPM_CPU *FindCpu(ULONG Uid)
{
    for (ULONG i = 0; i < PPM_MAX_CPUS; ++i)
        if (Cpus[i].Used && Cpus[i].Uid == Uid)
            return &Cpus[i];
    return NULL;
}

static PPM_CPU *CpuSlot(PEPHANDLE h)
{
    ULONG_PTR addr = (ULONG_PTR)h;
    ULONG_PTR base = (ULONG_PTR)Cpus;
    if (addr < base || addr >= base + sizeof(Cpus) || (addr - base) % sizeof(PPM_CPU))
        return NULL;
    return (PPM_CPU *)addr;
}

static PPM_CPU *Handle(PEPHANDLE h)
{
    PPM_CPU *cpu = CpuSlot(h);
    if (!cpu || !cpu->Registered)
        return NULL;
    return cpu;
}

BOOLEAN PpmPrepareDevice(PEP_PREPARE_DEVICE *Prepare)
{
    ULONG d, uid;
    KIRQL irql;
    if (ReadNoFence(&SeenIds) < 48 && InterlockedIncrement(&SeenIds) <= 48) {
        TraceLoggingWrite(SunxiTrace, "PpmDeviceSeen",
            TraceLoggingUnicodeString(Prepare->DeviceId, "DeviceId"));
    }
    if (!PpmReady() || !Classify(Prepare->DeviceId, &d, &uid))
        return FALSE;
    KeAcquireSpinLock(&CpuLock, &irql);
    PPM_CPU *cpu = FindCpu(uid);
    for (ULONG i = 0; !cpu && i < PPM_MAX_CPUS; ++i)
        if (!Cpus[i].Used) {
            cpu = &Cpus[i];
            cpu->Used = TRUE;
            cpu->Uid = uid;
            cpu->Domain = d;
        }
    Prepare->DeviceAccepted = cpu != NULL;
    KeReleaseSpinLock(&CpuLock, irql);
    TraceLoggingWrite(SunxiTrace, "PpmProcessorPrepared",
        TraceLoggingUnicodeString(Prepare->DeviceId, "DeviceId"),
        TraceLoggingUInt32(uid, "Uid"),
        TraceLoggingString(Domains[d].Name, "Domain"),
        TraceLoggingBoolean(Prepare->DeviceAccepted, "Accepted"));
    return TRUE;
}

BOOLEAN PpmAbandonDevice(PEP_ABANDON_DEVICE *Abandon)
{
    ULONG d, uid;
    KIRQL irql;
    if (!PpmReady() || !Classify(Abandon->DeviceId, &d, &uid))
        return FALSE;
    KeAcquireSpinLock(&CpuLock, &irql);
    PPM_CPU *cpu = FindCpu(uid);
    Abandon->DeviceAccepted = cpu && !cpu->Registered;
    if (Abandon->DeviceAccepted)
        cpu->Used = FALSE;
    KeReleaseSpinLock(&CpuLock, irql);
    return TRUE;
}

BOOLEAN PpmRegisterDevice(PEP_REGISTER_DEVICE_V2 *Register)
{
    ULONG d, uid;
    KIRQL irql;
    if (!PpmReady() || !Register->DeviceId || !Classify(Register->DeviceId, &d, &uid))
        return FALSE;
    KeAcquireSpinLock(&CpuLock, &irql);
    PPM_CPU *cpu = FindCpu(uid);
    Register->DeviceHandle = NULL;
    Register->DeviceAccepted = PepDeviceNotAccepted;
    if (cpu && !cpu->Registered) {
        cpu->Registered = TRUE;
        cpu->Kernel = Register->KernelHandle;
        Register->DeviceHandle = (PEPHANDLE)cpu;
        Register->DeviceAccepted = PepDeviceAccepted;
    }
    KeReleaseSpinLock(&CpuLock, irql);
    TraceLoggingWrite(SunxiTrace, "PpmProcessorRegistered",
        TraceLoggingUInt32(uid, "Uid"),
        TraceLoggingString(Domains[d].Name, "Domain"),
        TraceLoggingUInt32(Register->Register ? Register->Register->ComponentCount : 0, "Components"),
        TraceLoggingBoolean(Register->DeviceAccepted == PepDeviceAccepted, "Accepted"));
    return TRUE;
}

BOOLEAN PpmUnregisterDevice(PEP_UNREGISTER_DEVICE *Unregister)
{
    KIRQL irql;
    PPM_CPU *cpu = CpuSlot(Unregister->DeviceHandle);
    BOOLEAN was;
    if (!cpu)
        return FALSE;
    KeAcquireSpinLock(&CpuLock, &irql);
    was = cpu->Registered;
    if (was) {
        cpu->Registered = FALSE;
        cpu->Kernel = NULL;
    }
    KeReleaseSpinLock(&CpuLock, irql);
    return was;
}

/* ---- PPM notifications ---- */

static volatile LONG Seen[0x40];

/*
 * LPI telemetry (no behaviour change: idle stays with firmware _LPI).
 * The state lists Windows parsed from _LPI are logged when they arrive;
 * PRE_EXECUTE runs on the idle path, so it only bumps interlocked counters,
 * and a periodic DPC reports them (PpmLpiStats) every LPI_STATS_SECONDS.
 */
#define LPI_STATS_SLOTS   8
#define LPI_STATS_SECONDS 30
static volatile LONG LpiPre, LpiPreEmpty, LpiComplete, LpiEnter[LPI_STATS_SLOTS], LpiEnterOther;
static KTIMER LpiTimer;
static KDPC LpiDpc;
static volatile LONG LpiTimerStarted;

static VOID LpiStatsDpc(PKDPC Dpc, PVOID Context, PVOID A1, PVOID A2)
{
    UNREFERENCED_PARAMETER(Dpc);
    UNREFERENCED_PARAMETER(Context);
    UNREFERENCED_PARAMETER(A1);
    UNREFERENCED_PARAMETER(A2);
    TraceLoggingWrite(SunxiTrace, "PpmLpiStats",
        TraceLoggingUInt32((ULONG)ReadNoFence(&LpiPre), "PreExecute"),
        TraceLoggingUInt32((ULONG)ReadNoFence(&LpiPreEmpty), "PreExecuteEmpty"),
        TraceLoggingUInt32((ULONG)ReadNoFence(&LpiComplete), "Complete"),
        TraceLoggingUInt32((ULONG)ReadNoFence(&LpiEnter[0]), "State0"),
        TraceLoggingUInt32((ULONG)ReadNoFence(&LpiEnter[1]), "State1"),
        TraceLoggingUInt32((ULONG)ReadNoFence(&LpiEnter[2]), "State2"),
        TraceLoggingUInt32((ULONG)ReadNoFence(&LpiEnter[3]), "State3"),
        TraceLoggingUInt32((ULONG)ReadNoFence(&LpiEnterOther), "StateOther"));
}

static VOID LpiStatsStart(VOID)
{
    LARGE_INTEGER due;
    if (InterlockedCompareExchange(&LpiTimerStarted, 1, 0) != 0)
        return;
    KeInitializeTimer(&LpiTimer);
    KeInitializeDpc(&LpiDpc, LpiStatsDpc, NULL);
    due.QuadPart = -10000LL * 1000 * LPI_STATS_SECONDS;
    KeSetTimerEx(&LpiTimer, due, LPI_STATS_SECONDS * 1000, &LpiDpc);
}

static ULONG64 LpiRegisterAddress(const PEP_PPM_LPI_REGISTER *Reg)
{
    return (ULONG64)Reg->Address.QuadPart;
}

static VOID LpiTraceProcessorStates(const PPM_CPU *Cpu, const PEP_PPM_LPI_PROCESSOR_STATES *List)
{
    ULONG uid = Cpu ? Cpu->Uid : MAXULONG;
    TraceLoggingWrite(SunxiTrace, "PpmLpiProcessorStates",
        TraceLoggingUInt32(uid, "Uid"),
        TraceLoggingUInt32(List->Count, "Count"));
    for (ULONG i = 0; i < List->Count && i < LPI_STATS_SLOTS; ++i) {
        const PEP_PPM_PROCESSOR_LPI_STATE *s = &List->LpiStates[i];
        TraceLoggingWrite(SunxiTrace, "PpmLpiProcessorState",
            TraceLoggingUInt32(uid, "Uid"),
            TraceLoggingUInt32(i, "Index"),
            TraceLoggingUInt32(s->MinResidency, "MinResidencyUs"),
            TraceLoggingUInt32(s->WakeupLatency, "WakeupLatencyUs"),
            TraceLoggingHexUInt32(s->Flags.AsUlong, "Flags"),
            TraceLoggingHexUInt32(s->ArchContextFlags.AsUlong, "ArchFlags"),
            TraceLoggingUInt8(s->EntryMethod.AddressSpaceID, "EntrySpace"),
            TraceLoggingHexUInt64(LpiRegisterAddress(&s->EntryMethod), "Entry"),
            TraceLoggingWideString(s->StateName ? s->StateName : L"", "Name"));
    }
}

static VOID LpiTraceCoordinatedStates(const PPM_CPU *Cpu, const PEP_PPM_LPI_COORDINATED_STATES *List)
{
    ULONG uid = Cpu ? Cpu->Uid : MAXULONG;
    TraceLoggingWrite(SunxiTrace, "PpmLpiCoordinatedStates",
        TraceLoggingUInt32(uid, "Uid"),
        TraceLoggingUInt32(List->Count, "Count"));
    for (ULONG i = 0; i < List->Count && i < 32; ++i) {
        const PEP_PPM_COORDINATED_LPI_STATE *s = &List->LpiStates[i];
        ULONG64 entry = s->IntegerEntryMethod ? s->EntryMethod.AsInteger :
            LpiRegisterAddress(&s->EntryMethod.AsRegister);
        ULONG dep0 = MAXULONG, dep0Options = 0, dep0Option0 = MAXULONG;
        if (s->DependencyCount && s->Dependencies) {
            const PPM_CPU *t = Handle(s->Dependencies[0].TargetProcessor);
            dep0 = t ? t->Uid : MAXULONG;
            dep0Options = s->Dependencies[0].OptionCount;
            if (dep0Options && s->Dependencies[0].Options)
                dep0Option0 = s->Dependencies[0].Options[0];
        }
        TraceLoggingWrite(SunxiTrace, "PpmLpiCoordinatedState",
            TraceLoggingUInt32(uid, "Uid"),
            TraceLoggingUInt32(i, "Index"),
            TraceLoggingUInt32(s->MinResidency, "MinResidencyUs"),
            TraceLoggingUInt32(s->WakeupLatency, "WakeupLatencyUs"),
            TraceLoggingHexUInt32(s->Flags.AsUlong, "Flags"),
            TraceLoggingHexUInt32(s->ArchContextFlags.AsUlong, "ArchFlags"),
            TraceLoggingBoolean(s->IntegerEntryMethod, "IntegerEntry"),
            TraceLoggingHexUInt64(entry, "Entry"),
            TraceLoggingUInt32(s->DependencyCount, "Dependencies"),
            TraceLoggingUInt32(dep0, "Dep0Uid"),
            TraceLoggingUInt32(dep0Options, "Dep0Options"),
            TraceLoggingUInt32(dep0Option0, "Dep0Option0"),
            TraceLoggingWideString(s->StateName ? s->StateName : L"", "Name"));
    }
}

BOOLEAN PpmNotify(PEPHANDLE Handle_, ULONG Notification, PVOID Data)
{
    PPM_CPU *cpu = Handle(Handle_);
    BOOLEAN first = Notification < RTL_NUMBER_OF(Seen) &&
        InterlockedIncrement(&Seen[Notification]) == 1;
    BOOLEAN handled = FALSE;
    PPM_DOMAIN *dom = cpu ? &Domains[cpu->Domain] : NULL;

    switch (Notification) {
    case PEP_NOTIFY_PPM_QUERY_CAPABILITIES: {
        PEP_PPM_QUERY_CAPABILITIES *caps = Data;
        if (!dom || !caps) break;
        /*
         * fxppm drops PEP performance control when FeedbackCounterCount is
         * 0 (its perf init fails and clears the processor's PEP-perf flag
         * before QUERY_PERF_CAPABILITIES). One instantaneous frequency
         * counter per processor: the domain's current OPP in MHz.
         */
        caps->FeedbackCounterCount = 1;
        caps->IdleStateCount = 0;           /* idle stays with ACPI _LPI */
        caps->PerformanceStatesSupported = TRUE;
        caps->ParkingSupported = FALSE;
        caps->DiscretePerformanceStateCount = (UCHAR)dom->OppCount;
        caps->Reserved = 0;
        handled = TRUE;
        break;
    }
    case PEP_NOTIFY_PPM_QUERY_FEEDBACK_COUNTERS: {
        PEP_PPM_QUERY_FEEDBACK_COUNTERS *fb = Data;
        if (!dom || !fb || fb->Count < 1) break;
        RtlZeroMemory(&fb->Counters[0], sizeof(fb->Counters[0]));
        fb->Counters[0].Affinitized = 0;    /* domain state, readable from any CPU */
        fb->Counters[0].Type = PROCESSOR_FEEDBACK_TYPE_INSTANTANEOUS;
        fb->Counters[0].Counter = PROCESSOR_FEEDBACK_COUNTER_FREQUENCY;
        fb->Counters[0].NominalRate = dom->Mhz[dom->OppCount - 1];     /* MHz */
        fb->Count = 1;
        handled = TRUE;
        break;
    }
    case PEP_NOTIFY_PPM_FEEDBACK_READ: {
        PEP_PPM_FEEDBACK_READ *rd = Data;
        if (!dom || !rd || rd->CounterIndex != 0) break;
        rd->InstantaneousValue = dom->Mhz[(ULONG)ReadNoFence((volatile LONG *)&dom->CurrentOpp)];
        handled = TRUE;
        break;
    }
    case PEP_NOTIFY_PPM_LPI_SUPPORTED: {
        PEP_PPM_LPI_SUPPORTED *lpi = Data;
        if (!lpi) break;
        lpi->OverrideLpiStates = FALSE;     /* keep firmware _LPI unchanged */
        handled = TRUE;
        break;
    }
    case PEP_NOTIFY_PPM_LPI_PROCESSOR_STATES:
        if (Data && KeGetCurrentIrql() <= DISPATCH_LEVEL) {
            LpiTraceProcessorStates(cpu, Data);
            LpiStatsStart();
        }
        handled = Data != NULL;
        break;
    case PEP_NOTIFY_PPM_LPI_COORDINATED_STATES:
        if (Data && KeGetCurrentIrql() <= DISPATCH_LEVEL) {
            LpiTraceCoordinatedStates(cpu, Data);
            LpiStatsStart();
        }
        handled = Data != NULL;
        break;
    case PEP_NOTIFY_PPM_LPI_COMPLETE:
        if (Data)
            InterlockedIncrement(&LpiComplete);
        handled = Data != NULL;
        break;
    case PEP_NOTIFY_PPM_LPI_PRE_EXECUTE: {
        PEP_PPM_LPI_PRE_EXECUTE *pre = Data;
        if (!pre) break;
        /* Idle path: counters only, no tracing. */
        InterlockedIncrement(&LpiPre);
        if (!pre->CoordinatedStateCount || !pre->CoordinatedStates)
            InterlockedIncrement(&LpiPreEmpty);
        else
            for (ULONG i = 0; i < pre->CoordinatedStateCount; ++i) {
                ULONG idx = pre->CoordinatedStates[i];
                InterlockedIncrement(idx < LPI_STATS_SLOTS ? &LpiEnter[idx] : &LpiEnterOther);
            }
        pre->Status = STATUS_SUCCESS;
        handled = TRUE;
        break;
    }
    case PEP_NOTIFY_PPM_QUERY_DOMAIN_INFO: {
        PEP_PPM_QUERY_DOMAIN_INFO *info = Data;
        if (!dom || !info) break;
        info->DomainId = cpu->Domain;
        info->CoordinationType = PROCESSOR_DOMAIN_COORDINATION_SW_ANY;
        info->IdleProcessorsDiscounted = FALSE;
        info->SchedulerDirectedTransitionsSupported = FALSE;
        info->AffinitizePerfSet = FALSE;
        info->WorstCaseTransitionLatency = 1000;    /* us: measured full-range ramp ~0.8 ms */
        info->WorstCaseTransitionOverhead = 1;
        handled = TRUE;
        break;
    }
    case PEP_NOTIFY_PPM_QUERY_PERF_CAPABILITIES: {
        PEP_PPM_QUERY_PERF_CAPABILITIES *perf = Data;
        if (!dom || !perf) break;
        perf->HighestPerformance = dom->Mhz[dom->OppCount - 1];
        perf->NominalPerformance = dom->Mhz[dom->OppCount - 1];
        perf->LowestNonlinearPerformance = dom->Mhz[0];
        perf->LowestPerformance = dom->Mhz[0];
        perf->DomainId = cpu->Domain;
        perf->DomainMembers = dom->CpuCount;
        handled = TRUE;
        break;
    }
    case PEP_NOTIFY_PPM_QUERY_DISCRETE_PERF_STATES: {
        PEP_PPM_QUERY_DISCRETE_PERF_STATES *list = Data;
        if (!dom || !list || !list->States || list->Count < dom->OppCount) break;
        for (ULONG i = 0; i < dom->OppCount; ++i) {    /* fastest first */
            PEP_PROCESSOR_PERF_STATE *s = &list->States[i];
            RtlZeroMemory(s, sizeof(*s));
            s->Performance = dom->Mhz[dom->OppCount - 1 - i];
            s->Frequency = s->Performance;
        }
        list->Count = dom->OppCount;
        handled = TRUE;
        break;
    }
    case PEP_NOTIFY_PPM_PERF_CONSTRAINTS: {
        PEP_PPM_PERF_CONSTRAINTS *c = Data;
        if (!dom || !c) break;
        c->GuaranteedPerformanceLimit = dom->Mhz[dom->OppCount - 1];
        c->LimitReasons = 0;
        handled = TRUE;
        break;
    }
    case PEP_NOTIFY_PPM_PERF_SET: {
        const PEP_PPM_PERF_SET *set = Data;
        if (!dom || !set) break;
        PpmRequest(cpu->Domain, PpmSelectOpp(dom, set->MinimumPerformance, set->MaximumPerformance,
            set->DesiredPerformance));
        handled = TRUE;
        break;
    }
    case PEP_NOTIFY_PPM_PERF_SET_STATE: {
        const PEP_PPM_PERF_SET_STATE *set = Data;
        if (!dom || !set || set->DesiredPerformanceState == PEP_SET_STATE_AUTONOMOUS_MODE ||
            set->DesiredPerformanceState >= dom->OppCount) break;
        PpmRequest(cpu->Domain, dom->OppCount - 1 - set->DesiredPerformanceState);
        handled = TRUE;
        break;
    }
    default:
        break;
    }

    if (first && KeGetCurrentIrql() <= DISPATCH_LEVEL)
        TraceLoggingWrite(SunxiTrace, "PpmNotification",
            TraceLoggingHexUInt32(Notification, "Notification"),
            TraceLoggingUInt32(cpu ? cpu->Uid : MAXULONG, "Uid"),
            TraceLoggingBoolean(handled, "Handled"));
    return handled;
}

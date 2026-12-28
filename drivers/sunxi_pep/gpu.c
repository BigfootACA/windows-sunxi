/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * gpu.c: exclusive, fail-closed GPU power lease for sunxi_gpu on the A733
 * (GUID_SUNXI_GPU_POWER_INTERFACE v1).
 *
 * Power-up order verified on the Radxa Cubie A7Z (2026-12-10, BVNC
 * 36.56.104.183 read afterwards):
 *   1. GPU0_BGR: bus gate (bit 0) on, RST_BUS_GPU0 (bit 16) deasserted;
 *   2. PLL_GPU0: EN | LOCK_EN, wait for LOCK, then OUTPUT;
 *   3. GPU0_CLK: gate on, mux 0 (pll-gpu), cycle mask 8, update key (bit 27);
 *   4. PCK-600 domain 5 and domain 6 policy ON, wait for PWSR ON.
 * GPU_CORE (domain 6) completes its device handshake only with the GPU clock
 * coming from pll-gpu; with a PERI0 parent it never leaves OFF.
 *
 * GPU0_CLK[3:0] is NOT a divider (A733 UM V0.91 p.148): it masks N of every
 * 16 cycles. Mask 8 on the firmware's PLL (N 70, P0 2: 840 MHz, the PLL input
 * is 24 MHz also with a 26 MHz DCXO) gives half that on average but full-rate
 * edges, beyond the 800 MHz @ 800 mV OPP of the A7Z's bin (vf0400) - the FBC
 * bit errors and fragment lockups of 2026-12-11. Parameters\GpuPllMHz
 * programs the PLL itself to a real clock instead (24 MHz * N / M1 / P0, VCO
 * 1.26-2.52 GHz) with mask 0.
 *
 * Every wait is bounded and fails closed. GPU MMIO is never read here.
 */
#include <initguid.h>
#include "dmc.h"
#include "pep.h"
#include "gpu.h"
#include "feature_policy.h"
#include "../sunxi_gpu/gpu/sunxi_gpu_power_interface.h"
#include <ntstrsafe.h>
#include <string.h>

#define GPU_PLL_RAW 0x020020E0ULL      /* PLL_GPU0_CTRL_REG */
#define GPU_PLL_LEN 4u
#define GPU_CLK_RAW 0x02002B20ULL      /* GPU0_CLK_REG, GPU0_BGR_REG */
#define GPU_CLK_LEN 8u
#define GPU_PCK_RAW 0x07065000ULL      /* PCK-600 PPU of domains 5 and 6 */
#define GPU_PCK_LEN 0x2000u

#define PLL_EN      (1u << 31)
#define PLL_LOCK_EN (1u << 29)
#define PLL_LOCK    (1u << 28)
#define PLL_OUTPUT  (1u << 27)
#define PLL_N(v)    ((((v) >> 8) & 0xFFu) + 1u)
#define PLL_P0(v)   ((((v) >> 20) & 0x7u) + 1u)   /* output divider P0 */
#define PLL_M1(v)   ((((v) >> 1) & 0x1u) + 1u)    /* input divider M1 */
#define PLL_FACTORS ((0xFFu << 8) | (0x7u << 20) | (0x1u << 1))
#define PLL_VCO_MIN_MHZ 1260u
#define PLL_VCO_MAX_MHZ 2520u

#define CLK_GATE    (1u << 31)
#define CLK_UPDATE  (1u << 27)
#define CLK_MUX_PLL (0u << 24)
#define CLK_MASK(v) ((v) & 0xFu)        /* cycles masked out of every 16 */
#define CLK_DIV2    8u                  /* mask 8/16: "half" (840 MHz edges) */
#define CLK_DIV4    12u                 /* mask 12/16 */
#define BGR_GATE    (1u << 0)
#define BGR_RESET   (1u << 16)

#define PPU_PWPR    0x000u
#define PPU_PWSR    0x008u
#define PPU_POLICY  0x10Fu              /* DYN_EN (bit 8) + policy [3:0] */
#define PPU_ON      0x8u
#define PPU_OFF     0x0u
#define PPU_DOMAIN5 0x0000u
#define PPU_DOMAIN6 0x1000u

#define PLL_LOCK_US   2000u
#define DOMAIN_US     10000u

static struct {
    PULONG Pll;
    PULONG Clk;                         /* [0] GPU0_CLK, [1] GPU0_BGR */
    PUCHAR Pck;
    PDEVICE_OBJECT Fdo;
    PDEVICE_OBJECT Pdo;
    UNICODE_STRING Link;
    BOOLEAN LinkValid;
    BOOLEAN Detaching;
    FAST_MUTEX Sequence;                /* hardware sequences, PASSIVE_LEVEL */
    KSPIN_LOCK Lock;                    /* fields below */
    BOOLEAN Leased;
    ULONG State;
    ULONG CoreClockHz;
    ULONGLONG Token;
    ULONGLONG NextToken;
    PFN_SUNXI_GPU_POWER_NOTIFY Callback;
    PVOID CallbackContext;
} Gpu;

/* PEP0 provides the verified reference, live PERI rates and a transition
 * parent covered by the lowest GPU OPP's voltage. Mux zero is PLL_GPU. */
static ULONG RefMHz;
static ULONG PeriParentHz[6];
static ULONG TransitionMux;

static BOOLEAN Mapped(VOID)
{
    return Gpu.Pll && Gpu.Clk && Gpu.Pck;
}

static BOOLEAN WaitBits(PULONG reg, ULONG mask, ULONG value, ULONG us)
{
    for (ULONG waited = 0;; waited += 10) {
        if ((READ_REGISTER_ULONG(reg) & mask) == value)
            return TRUE;
        if (waited >= us)
            return FALSE;
        KeStallExecutionProcessor(10);
    }
}

static PULONG Ppu(ULONG domain, ULONG reg)
{
    return (PULONG)(Gpu.Pck + domain + reg);
}

static BOOLEAN DomainSet(ULONG domain, ULONG policy)
{
    PULONG pwsr = Ppu(domain, PPU_PWSR);
    if ((READ_REGISTER_ULONG(pwsr) & 0xFu) == policy)
        return TRUE;
    PULONG pwpr = Ppu(domain, PPU_PWPR);
    WRITE_REGISTER_ULONG(pwpr, (READ_REGISTER_ULONG(pwpr) & ~PPU_POLICY) | policy);
    return WaitBits(pwsr, 0xFu, policy, DOMAIN_US);
}


/* Average core clock: the parent rate with the 16-cycle mask applied. */
static ULONG CoreClockHz(VOID)
{
    ULONG pll = READ_REGISTER_ULONG(Gpu.Pll);
    ULONG clk = READ_REGISTER_ULONG(&Gpu.Clk[0]);
    ULONG pass = 16u - CLK_MASK(clk);
    ULONG mux = (clk >> 24) & 7u;
    ULONGLONG hz;
    if (!(clk & CLK_GATE) || mux > 5u)
        return 0;
    if (mux != 0) {
        hz = PeriParentHz[mux];
    } else {
        if (!(pll & PLL_EN) || !(pll & PLL_OUTPUT))
            return 0;
        if (!RefMHz)
            return 0;
        hz = (ULONGLONG)RefMHz * 1000000u * PLL_N(pll) / PLL_M1(pll) / PLL_P0(pll);
    }
    return (ULONG)(hz * pass / 16u);
}

/* PLL_GPU0 factors (M1 = 1) for the fastest output not above mhz whose VCO
   RefMHz * N is in range. FALSE without a known reference or a fit. */
static BOOLEAN PllFactors(ULONG mhz, PULONG n, PULONG p0)
{
    ULONG bestKhz = 0;
    if (!RefMHz)
        return FALSE;
    for (ULONG p = 1; p <= 8u; ++p) {
        ULONGLONG nn = (ULONGLONG)mhz * p / RefMHz;
        ULONGLONG vco = nn * RefMHz;
        if (nn < 12u || nn > 255u || vco < PLL_VCO_MIN_MHZ || vco > PLL_VCO_MAX_MHZ)
            continue;
        ULONG khz = (ULONG)(vco * 1000ULL / p);
        if (khz > bestKhz) {
            bestKhz = khz;
            *n = (ULONG)nn;
            *p0 = p;
        }
    }
    return bestKhz != 0;
}

/* Reprogram PLL_GPU0 to mhz while the GPU clock is not taken from it
   (GPU0_CLK is moved to PERI0 600M first; the mux switches glitch-free).
   Returns FALSE if mhz has no factors or the PLL does not lock. */
static BOOLEAN PllProgram(ULONG mhz)
{
    ULONG n, p0;
    if (!PllFactors(mhz, &n, &p0))
        return FALSE;
    ULONG pll = READ_REGISTER_ULONG(Gpu.Pll);
    ULONG want = ((n - 1u) << 8) | ((p0 - 1u) << 20);
    if ((pll & (PLL_EN | PLL_LOCK | PLL_OUTPUT)) == (PLL_EN | PLL_LOCK | PLL_OUTPUT) &&
        (pll & PLL_FACTORS) == want)
        return TRUE;
    ULONG clk = READ_REGISTER_ULONG(&Gpu.Clk[0]);
    if ((clk & CLK_GATE) && !((clk >> 24) & 7u)) {
        if (!TransitionMux) return FALSE;
        WRITE_REGISTER_ULONG(&Gpu.Clk[0], CLK_GATE | (TransitionMux << 24) | CLK_UPDATE);
        if (!WaitBits(&Gpu.Clk[0], CLK_UPDATE, 0, 1000u)) return FALSE;
    }
    pll &= ~(PLL_FACTORS | PLL_OUTPUT);
    WRITE_REGISTER_ULONG(Gpu.Pll, pll | want | PLL_EN | PLL_LOCK_EN);
    KeStallExecutionProcessor(20);
    if (!WaitBits(Gpu.Pll, PLL_LOCK, PLL_LOCK, PLL_LOCK_US))
        return FALSE;
    WRITE_REGISTER_ULONG(Gpu.Pll, READ_REGISTER_ULONG(Gpu.Pll) | PLL_OUTPUT);
    return TRUE;
}

/* TRUE while PLL_GPU0 runs at the GpuPllMHz clock PowerUp programmed. */
static BOOLEAN PllReal;

/* The cycle mask to use on mux 0: none when the PLL was set to a real
   clock (GpuPllMHz), else the old mask 8 / 12 on the firmware's 840 MHz. */
static ULONG PllMask(VOID)
{
    if (PllReal)
        return 0;
    return PepGpuClockDivider() == 4 ? CLK_DIV4 : CLK_DIV2;
}

/*
 * GPU DVFS state. Table and Desired are written once in GpuParseDvfs
 * (START, before the vreg worker exists) and read-only afterwards. GrantUv
 * is written by the vreg worker; Current / Applied under Gpu.Lock.
 */
#define GPU_DVFS_MAX_OPPS 16
#define GPU_DVFS_RAIL_NAME 32
static struct {
    BOOLEAN Active;
    ULONG Count;
    ULONG Khz[GPU_DVFS_MAX_OPPS];
    ULONG Uv[GPU_DVFS_MAX_OPPS];
    CHAR Rail[GPU_DVFS_RAIL_NAME];
    ULONG BootUv;
    volatile LONG Desired;              /* OPP index wanted (sunxi_gpu, SetPerformance) */
    ULONG MaxLevel;                     /* GpuOppMHz cap */
    ULONG TransitionOpp;                /* OPP matching TransitionMux */
    volatile LONG GrantUv;              /* the rail covers this much */
    ULONG Current;                      /* OPP index of the powered GPU */
    BOOLEAN Applied;                    /* Current is running */
} Dvfs;

/* GPU0_CLK mux of a fixed PLL_PERI0 output with that rate, else 0 (pll-gpu). */
static ULONG PeriMux(ULONG khz)
{
    for (ULONG m = 1; m < RTL_NUMBER_OF(PeriParentHz); ++m)
        if ((ULONGLONG)PeriParentHz[m] == (ULONGLONG)khz * 1000ULL)
            return m;
    return 0;
}

/* The wanted OPP, capped to what the rail grants. */
static ULONG DvfsClamp(VOID)
{
    ULONG grant = (ULONG)ReadNoFence(&Dvfs.GrantUv);
    ULONG opp = (ULONG)ReadNoFence(&Dvfs.Desired);
    while (opp > 0 && Dvfs.Uv[opp] > grant)
        opp--;
    return opp;
}

static NTSTATUS DsdIntegers(SUNXI_DSD Dsd, PCSTR Name, ULONG *Out, ULONG Max, ULONG *Count)
{
    SUNXI_ARG package, element;
    ULONGLONG value;
    NTSTATUS status = SunxiProperty(Dsd, Name, &package);
    if (!NT_SUCCESS(status))
        return status;
    *Count = 0;
    for (ULONG i = 0;; ++i) {
        if (!NT_SUCCESS(SunxiElement(package, i, &element)))
            break;
        if (i >= Max || !NT_SUCCESS(SunxiInteger(element, &value)) || value > MAXULONG)
            return STATUS_ACPI_INVALID_DATA;
        Out[i] = (ULONG)value;
        *Count = i + 1;
    }
    return *Count ? STATUS_SUCCESS : STATUS_ACPI_INVALID_DATA;
}

static NTSTATUS DsdInteger(SUNXI_DSD Dsd, PCSTR Name, ULONGLONG *Value)
{
    SUNXI_ARG arg;
    NTSTATUS status = SunxiProperty(Dsd, Name, &arg);
    return NT_SUCCESS(status) ? SunxiInteger(arg, Value) : status;
}

VOID GpuParseDvfs(SUNXI_DSD Dsd)
{
    ULONGLONG version = 0, reference = 0, boot = 0;
    ULONG khzCount = 0, uvCount = 0, wantMHz = PepGpuOppMHz();
    ULONG parents[RTL_NUMBER_OF(PeriParentHz)-1], parentCount = 0;
    ULONGLONG transition = 0;
    SUNXI_ARG arg;
    PCSTR rail = NULL;
    NTSTATUS status;

    RtlZeroMemory(&Dvfs, sizeof(Dvfs));
    RefMHz = TransitionMux = 0;
    RtlZeroMemory(PeriParentHz, sizeof(PeriParentHz));
    status = DsdInteger(Dsd, "sunxi,gpu-dvfs-data-version", &version);
    if (!NT_SUCCESS(status) || version != 1)
        goto Done;
    status = STATUS_ACPI_INVALID_DATA;
    if (!NT_SUCCESS(DsdInteger(Dsd, "sunxi,gpu-dvfs-reference-hz", &reference)) ||
        !reference || reference > MAXULONG || reference % 1000000u)
        goto Done;
    RefMHz = (ULONG)(reference / 1000000u);
    if (!NT_SUCCESS(DsdIntegers(Dsd, "sunxi,gpu-dvfs-peri-hz", parents, RTL_NUMBER_OF(parents), &parentCount)) ||
        parentCount != RTL_NUMBER_OF(parents) ||
        !NT_SUCCESS(DsdInteger(Dsd, "sunxi,gpu-dvfs-transition-parent", &transition)) ||
        !transition || transition > parentCount)
        goto Done;
    for (ULONG i = 0; i < parentCount; ++i)
        if (!parents[i] || parents[i] % 1000u || (i && parents[i] >= parents[i-1])) goto Done;
    if (!NT_SUCCESS(SunxiProperty(Dsd, "sunxi,gpu-dvfs-rail", &arg)) || !NT_SUCCESS(SunxiString(arg, &rail)) ||
        !rail[0] || strlen(rail) >= sizeof(Dvfs.Rail))
        goto Done;
    if (!NT_SUCCESS(DsdIntegers(Dsd, "sunxi,gpu-dvfs-opp-khz", Dvfs.Khz, GPU_DVFS_MAX_OPPS, &khzCount)) ||
        !NT_SUCCESS(DsdIntegers(Dsd, "sunxi,gpu-dvfs-opp-uv", Dvfs.Uv, GPU_DVFS_MAX_OPPS, &uvCount)) ||
        khzCount != uvCount)
        goto Done;
    for (ULONG i = 0; i < khzCount; ++i)
        if (!Dvfs.Khz[i] || !Dvfs.Uv[i] || Dvfs.Uv[i] % 10000u ||
            (i && (Dvfs.Khz[i] <= Dvfs.Khz[i - 1] || Dvfs.Uv[i] < Dvfs.Uv[i - 1])))
            goto Done;
    ULONG safe = 0;
    while (safe < khzCount && (ULONGLONG)Dvfs.Khz[safe] * 1000u != parents[transition - 1]) ++safe;
    if (safe == khzCount || Dvfs.Uv[safe] > Dvfs.Uv[0] || Dvfs.Khz[safe] % 1000u) goto Done;
    RtlCopyMemory(&PeriParentHz[1], parents, sizeof(parents));
    TransitionMux = (ULONG)transition;
    Dvfs.TransitionOpp = safe;
    /* Without a boot reading only the lowest OPP is known to be covered. */
    if (!NT_SUCCESS(DsdInteger(Dsd, "sunxi,gpu-dvfs-boot-uv", &boot)) || !boot || boot > MAXULONG)
        boot = Dvfs.Uv[0];
    RtlStringCbCopyA(Dvfs.Rail, sizeof(Dvfs.Rail), rail);
    Dvfs.Count = khzCount;
    Dvfs.BootUv = (ULONG)boot;
    InterlockedExchange(&Dvfs.GrantUv, (LONG)Dvfs.BootUv);
    status = STATUS_SUCCESS;
    /* Top level: the fastest OPP, or the fastest not above GpuOppMHz. A
       lease powers up there (as far as the rail grants) until sunxi_gpu
       asks for another level. */
    Dvfs.MaxLevel = Dvfs.Count - 1;
    if (wantMHz) {
        Dvfs.MaxLevel = 0;
        while (Dvfs.MaxLevel + 1 < Dvfs.Count && Dvfs.Khz[Dvfs.MaxLevel + 1] <= wantMHz * 1000u)
            Dvfs.MaxLevel++;
    }
    InterlockedExchange(&Dvfs.Desired, (LONG)Dvfs.MaxLevel);
    Dvfs.Active = PepGpuDvfsEnabled();
Done:
    if (!NT_SUCCESS(status)) {
        RtlZeroMemory(&Dvfs, sizeof(Dvfs));
        RefMHz = 0;
    }
    TraceLoggingWrite(SunxiTrace, "GpuDvfsParsed",
        TraceLoggingNTStatus(status, "Status"),
        TraceLoggingBoolean(Dvfs.Active, "Active"),
        TraceLoggingString(Dvfs.Rail, "Rail"),
        TraceLoggingUInt32(Dvfs.Count, "Opps"),
        TraceLoggingUInt32(Dvfs.BootUv, "BootUv"),
        TraceLoggingUInt32(Dvfs.Count ? Dvfs.Khz[Dvfs.MaxLevel] : 0, "MaxKhz"),
        TraceLoggingUInt32(Dvfs.Count ? Dvfs.Uv[Dvfs.MaxLevel] : 0, "MaxUv"));
}

BOOLEAN GpuDvfsRail(PCSTR *Name, ULONG *BootUv)
{
    if (!Dvfs.Active)
        return FALSE;
    *Name = Dvfs.Rail;
    *BootUv = Dvfs.BootUv;
    return TRUE;
}

ULONG GpuDvfsWantUv(VOID)
{
    return Dvfs.Active ? Dvfs.Uv[(ULONG)ReadNoFence(&Dvfs.Desired)] : 0;
}

VOID GpuDvfsSetGrant(ULONG Uv)
{
    InterlockedExchange(&Dvfs.GrantUv, (LONG)Uv);
}

BOOLEAN GpuDvfsSettled(ULONG Uv)
{
    KIRQL irql;
    BOOLEAN ok;
    KeAcquireSpinLock(&Gpu.Lock, &irql);
    ok = !Dvfs.Applied || Dvfs.Uv[Dvfs.Current] <= Uv;
    KeReleaseSpinLock(&Gpu.Lock, irql);
    return ok;
}

/*
 * Gpu.Sequence held, lease powered. Move the running core to opp. A PLL OPP
 * gets its PLL locked first (the core is then on a PERI0 output, the PLL
 * is free). The grant check, the mux write and Current are one step under
 * Gpu.Lock: vreg lowers the grant before it checks GpuDvfsSettled (same
 * lock), so either it sees this OPP running or this sees the lower grant.
 * FALSE when nothing changed.
 */
/* If PllProgram switched GPU0_CLK to TransitionMux and we did not finish
   moving to the target OPP, keep Dvfs.Current and CoreClockHz in sync with
   hardware so GpuDvfsSettled never sees a stale higher OPP. */
static VOID SyncTransitionState(VOID)
{
    ULONG clk = READ_REGISTER_ULONG(&Gpu.Clk[0]);
    if (TransitionMux && ((clk >> 24) & 7u) == TransitionMux) {
        ULONG hz = CoreClockHz();
        KIRQL irql;
        KeAcquireSpinLock(&Gpu.Lock, &irql);
        Dvfs.Current = Dvfs.TransitionOpp;
        Gpu.CoreClockHz = hz;
        KeReleaseSpinLock(&Gpu.Lock, irql);
    }
}

static BOOLEAN ApplyOppLocked(ULONG opp)
{
    KIRQL irql;
    BOOLEAN done = FALSE;
    ULONG mux = PeriMux(Dvfs.Khz[opp]);
    if (!mux) {
        if (!RefMHz || !PllProgram(Dvfs.Khz[opp] / 1000u)) {
            SyncTransitionState();
            return FALSE;
        }
        PllReal = TRUE;
    }
    KeAcquireSpinLock(&Gpu.Lock, &irql);
    if (Dvfs.Uv[opp] <= (ULONG)ReadNoFence(&Dvfs.GrantUv)) {
        WRITE_REGISTER_ULONG(&Gpu.Clk[0], CLK_GATE | (mux << 24) | CLK_UPDATE);
        Dvfs.Current = opp;
        done = TRUE;
    }
    KeReleaseSpinLock(&Gpu.Lock, irql);
    if (!done) {
        if (!mux)
            SyncTransitionState();
        return FALSE;
    }
    /* GPU0_UPD clears once the GPU acknowledged the new configuration. */
    BOOLEAN acked = WaitBits(&Gpu.Clk[0], CLK_UPDATE, 0, 1000u);
    ULONG hz = CoreClockHz();
    KeAcquireSpinLock(&Gpu.Lock, &irql);
    Gpu.CoreClockHz = hz;
    KeReleaseSpinLock(&Gpu.Lock, irql);
    if (!acked)
        TraceLoggingWrite(SunxiTrace, "GpuDvfsUpdateNotAcked",
            TraceLoggingHexUInt32(READ_REGISTER_ULONG(&Gpu.Clk[0]), "Clk"));
    return TRUE;
}

static NTSTATUS QueryPerformance(PVOID context, SUNXI_GPU_PERF_INFO *info)
{
    UNREFERENCED_PARAMETER(context);
    KIRQL irql;
    if (!info)
        return STATUS_INVALID_PARAMETER;
    RtlZeroMemory(info, sizeof(*info));
    info->Size = sizeof(*info);
    if (!Dvfs.Active)
        return STATUS_SUCCESS;
    info->LevelCount = min(Dvfs.MaxLevel + 1, SUNXI_GPU_PERF_MAX_LEVELS);
    for (ULONG i = 0; i < info->LevelCount; ++i)
        info->LevelKhz[i] = Dvfs.Khz[i];
    ULONG grant = (ULONG)ReadNoFence(&Dvfs.GrantUv);
    while (info->GrantedLevel + 1 < info->LevelCount && Dvfs.Uv[info->GrantedLevel + 1] <= grant)
        info->GrantedLevel++;
    KeAcquireSpinLock(&Gpu.Lock, &irql);
    info->CurrentLevel = Dvfs.Applied ? Dvfs.Current : 0;
    info->CoreClockHz = Gpu.Leased ? Gpu.CoreClockHz : 0;
    KeReleaseSpinLock(&Gpu.Lock, irql);
    return STATUS_SUCCESS;
}

static NTSTATUS SetPerformance(PVOID context, ULONGLONG token, ULONG level, ULONG *coreClockHz)
{
    UNREFERENCED_PARAMETER(context);
    KIRQL irql;
    NTSTATUS status;
    ULONG from = 0, to = 0;
    if (!coreClockHz || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    *coreClockHz = 0;
    if (!Dvfs.Active)
        return STATUS_NOT_SUPPORTED;
    if (level > Dvfs.MaxLevel)
        level = Dvfs.MaxLevel;
    BOOLEAN kick = FALSE;
    ExAcquireFastMutex(&Gpu.Sequence);
    KeAcquireSpinLock(&Gpu.Lock, &irql);
    BOOLEAN ours = Gpu.Leased && Gpu.Token == token && Dvfs.Applied;
    from = Dvfs.Current;
    KeReleaseSpinLock(&Gpu.Lock, irql);
    if (!ours || !Mapped()) {
        status = STATUS_INVALID_DEVICE_STATE;
    } else {
        /* The rail follows the wish in the background (vreg worker). */
        InterlockedExchange(&Dvfs.Desired, (LONG)level);
        kick = TRUE;
        to = DvfsClamp();
        if (to != from)
            (void)ApplyOppLocked(to);
        KeAcquireSpinLock(&Gpu.Lock, &irql);
        to = Dvfs.Current;
        *coreClockHz = Gpu.CoreClockHz;
        DmcVote(DmcGpu,level,Dvfs.MaxLevel);
        KeReleaseSpinLock(&Gpu.Lock, irql);
        status = STATUS_SUCCESS;
    }
    if (to != from || !NT_SUCCESS(status))
        TraceLoggingWrite(SunxiTrace, "GpuDvfsSet",
            TraceLoggingNTStatus(status, "Status"),
            TraceLoggingUInt32(level, "Level"),
            TraceLoggingUInt32(Dvfs.Khz[from], "FromKhz"),
            TraceLoggingUInt32(Dvfs.Khz[to], "ToKhz"),
            TraceLoggingUInt32((ULONG)ReadNoFence(&Dvfs.GrantUv), "GrantUv"),
            TraceLoggingUInt32(*coreClockHz, "CoreClockHz"),
            TraceLoggingHexUInt32(Mapped() ? READ_REGISTER_ULONG(Gpu.Pll) : 0, "Pll"),
            TraceLoggingHexUInt32(Mapped() ? READ_REGISTER_ULONG(&Gpu.Clk[0]) : 0, "Clk"));
    ExReleaseFastMutex(&Gpu.Sequence);
    if (kick)
        GpuDvfsKickVreg();
    return status;
}

/* The grant changed. sunxi_gpu asks again on its next governor tick (a
   faster level needs the GPU firmware told about the new clock, which only
   sunxi_gpu can do), so nothing moves here. */
VOID GpuDvfsReapply(VOID)
{
    TraceLoggingWrite(SunxiTrace, "GpuDvfsGrant",
        TraceLoggingUInt32((ULONG)ReadNoFence(&Dvfs.GrantUv), "GrantUv"),
        TraceLoggingUInt32(Dvfs.Active ? Dvfs.Khz[DvfsClamp()] : 0, "NextKhz"),
        TraceLoggingBoolean(Dvfs.Applied, "Leased"));
}

/* Order: GPU_CORE off while the GPU still has its clock, then the clock, the
   reset and the bus gate, then the PLL. Domain 5 (GPU_TOP) is left as firmware
   left it (ON at boot). A PERI0 parent (GpuClkParent) is switched back to
   pll-gpu first: the GPU_CORE handshake is only known to work on mux 0. */
static VOID PowerDown(VOID)
{
    if ((READ_REGISTER_ULONG(&Gpu.Clk[0]) >> 24) & 7u)
        WRITE_REGISTER_ULONG(&Gpu.Clk[0], CLK_GATE | CLK_MUX_PLL | PllMask() | CLK_UPDATE);
    BOOLEAN off = DomainSet(PPU_DOMAIN6, PPU_OFF);
    WRITE_REGISTER_ULONG(&Gpu.Clk[0], (READ_REGISTER_ULONG(&Gpu.Clk[0]) & ~CLK_GATE) | CLK_UPDATE);
    WRITE_REGISTER_ULONG(&Gpu.Clk[1], READ_REGISTER_ULONG(&Gpu.Clk[1]) & ~(BGR_RESET | BGR_GATE));
    WRITE_REGISTER_ULONG(Gpu.Pll, READ_REGISTER_ULONG(Gpu.Pll) & ~(PLL_OUTPUT | PLL_EN | PLL_LOCK_EN));
    KIRQL irql;
    KeAcquireSpinLock(&Gpu.Lock, &irql);
    Dvfs.Applied = FALSE;               /* clock gated: the rail may drop */
    DmcVote(DmcGpu, 0, 1);
    KeReleaseSpinLock(&Gpu.Lock, irql);
    TraceLoggingWrite(SunxiTrace, "GpuPowerDown",
        TraceLoggingBoolean(off, "CoreOff"),
        TraceLoggingHexUInt32(READ_REGISTER_ULONG(Ppu(PPU_DOMAIN6, PPU_PWSR)), "CorePwsr"));
}

/* Returns 0 on success, else the failed step (1 PLL lock, 2 GPU_TOP, 3 GPU_CORE, 4 clock). */
static ULONG PowerUp(VOID)
{
    KIRQL irql;
    BOOLEAN dvfs = Dvfs.Active;
    ULONG opp = 0;
    if (dvfs) {
        /* Clamp and publish Applied atomically under Gpu.Lock so vreg's
           GpuDvfsSettled cannot lower the rail between clamp and power-up. */
        KeAcquireSpinLock(&Gpu.Lock, &irql);
        opp = DvfsClamp();
        Dvfs.Current = opp;
        Dvfs.Applied = TRUE;
        KeReleaseSpinLock(&Gpu.Lock, irql);
    }
    /* PLL-backed OPPs start at their target. For PERI-backed OPPs use
       the validated transition source's rate for the domain handshake. */
    ULONG mhz = !dvfs ? PepGpuPllMHz() : PeriMux(Dvfs.Khz[opp]) ?
        PeriParentHz[TransitionMux] / 1000000u : Dvfs.Khz[opp] / 1000u;
    if (!TransitionMux) mhz = 0;
    WRITE_REGISTER_ULONG(&Gpu.Clk[1], READ_REGISTER_ULONG(&Gpu.Clk[1]) | BGR_GATE | BGR_RESET);
    PllReal = mhz && PllProgram(mhz);
    if (mhz && !PllReal)
        TraceLoggingWrite(SunxiTrace, "GpuPllProgramFailed",
            TraceLoggingUInt32(mhz, "MHz"),
            TraceLoggingHexUInt32(READ_REGISTER_ULONG(Gpu.Pll), "Pll"));
    if (!PllReal) {
        /* Firmware's PLL (840 MHz) with the cycle mask, as before. */
        ULONG pll = READ_REGISTER_ULONG(Gpu.Pll);
        if (!(pll & PLL_EN))
            WRITE_REGISTER_ULONG(Gpu.Pll, pll | PLL_EN | PLL_LOCK_EN);
        if (!WaitBits(Gpu.Pll, PLL_LOCK, PLL_LOCK, PLL_LOCK_US))
            return 1;
        WRITE_REGISTER_ULONG(Gpu.Pll, READ_REGISTER_ULONG(Gpu.Pll) | PLL_OUTPUT);
    }
    /* Mask 8/12 on the firmware's 840 MHz PLL (GpuClkDivider 4 = mask 12),
       or no mask on a PLL set to a real clock (GpuPllMHz). */
    WRITE_REGISTER_ULONG(&Gpu.Clk[0], CLK_GATE | CLK_MUX_PLL | PllMask() | CLK_UPDATE);
    if (!DomainSet(PPU_DOMAIN5, PPU_ON))
        return 2;
    if (!DomainSet(PPU_DOMAIN6, PPU_ON))
        return 3;
    if (dvfs) {
        /* Enter the OPP: a PERI0 output by mux (glitch-free), or stay on the
           pll-gpu it was programmed to. If that PLL did not lock, fall back to
           the fastest OPP on a PERI0 output (the core is on the masked
           firmware PLL until then, as before GPU DVFS). */
        ULONG mux = PeriMux(Dvfs.Khz[opp]);
        if (!mux && !PllReal) {
            while (opp > 0 && !PeriMux(Dvfs.Khz[opp]))
                opp--;
            mux = PeriMux(Dvfs.Khz[opp]);
            if (!mux)
                return 4;
        }
        if (mux)
            WRITE_REGISTER_ULONG(&Gpu.Clk[0], CLK_GATE | (mux << 24) | CLK_UPDATE);
        KeAcquireSpinLock(&Gpu.Lock, &irql);
        Dvfs.Current = opp;
        KeReleaseSpinLock(&Gpu.Lock, irql);
        TraceLoggingWrite(SunxiTrace, "GpuDvfsOpp",
            TraceLoggingUInt32(Dvfs.Khz[opp], "OppKhz"),
            TraceLoggingUInt32(Dvfs.Uv[opp], "OppUv"),
            TraceLoggingUInt32(Dvfs.Khz[(ULONG)ReadNoFence(&Dvfs.Desired)], "WantKhz"),
            TraceLoggingUInt32((ULONG)ReadNoFence(&Dvfs.GrantUv), "GrantUv"),
            TraceLoggingUInt32(CoreClockHz(), "CoreClockHz"),
            TraceLoggingHexUInt32(READ_REGISTER_ULONG(Gpu.Pll), "Pll"),
            TraceLoggingHexUInt32(READ_REGISTER_ULONG(&Gpu.Clk[0]), "Clk"));
        return CoreClockHz() ? 0 : 4;
    }
    /* Parameters\GpuClkParent = 1..5 moves the running core to a PLL_PERI0
       output (divider /1) once both domains are ON, as the vendor kernel
       clocks its 400/600/800 MHz OPPs (timing tests). */
    ULONG parent = PepGpuClockParent();
    if (parent && parent < RTL_NUMBER_OF(PeriParentHz) && PeriParentHz[parent])
        WRITE_REGISTER_ULONG(&Gpu.Clk[0], CLK_GATE | (parent << 24) | CLK_UPDATE);
    return CoreClockHz() ? 0 : 4;
}

static VOID Fill(SUNXI_GPU_POWER_LEASE *lease, ULONG state, ULONG hz, ULONGLONG token)
{
    RtlZeroMemory(lease, sizeof(*lease));
    lease->Size = sizeof(*lease);
    lease->Version = SUNXI_GPU_POWER_INTERFACE_VERSION;
    lease->State = state;
    lease->CoreClockHz = hz;
    lease->PhysAddrBits = 40;
    lease->CacheCoherent = FALSE;
    lease->IommuEnabled = FALSE;
    lease->LeaseToken = token;
}

static NTSTATUS Acquire(PVOID context, SUNXI_GPU_POWER_LEASE *lease)
{
    UNREFERENCED_PARAMETER(context);
    KIRQL irql;
    NTSTATUS status;
    ULONG step = 0, hz = 0;
    ULONGLONG token = 0;
    if (!lease || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    Fill(lease, SunxiGpuPowerFaulted, 0, 0);
    ExAcquireFastMutex(&Gpu.Sequence);
    if (!Mapped() || Gpu.Detaching) {
        status = STATUS_DEVICE_NOT_READY;
    } else if (Gpu.Leased) {
        status = STATUS_DEVICE_BUSY;
    } else {
        step = PowerUp();
        if (step) {
            PowerDown();
            status = step == 1 ? STATUS_IO_TIMEOUT : STATUS_DEVICE_POWER_FAILURE;
        } else {
            hz = CoreClockHz();
            KeAcquireSpinLock(&Gpu.Lock, &irql);
            token = ++Gpu.NextToken;
            if (!token)
                token = ++Gpu.NextToken;
            Gpu.Token = token;
            Gpu.Leased = TRUE;
            Gpu.State = SunxiGpuPowerReady;
            Gpu.CoreClockHz = hz;
            KeReleaseSpinLock(&Gpu.Lock, irql);
            Fill(lease, SunxiGpuPowerReady, hz, token);
            status = STATUS_SUCCESS;
        }
        if (step) {
            KeAcquireSpinLock(&Gpu.Lock, &irql);
            Gpu.State = SunxiGpuPowerFaulted;
            KeReleaseSpinLock(&Gpu.Lock, irql);
        }
    }
    TraceLoggingWrite(SunxiTrace, "GpuLeaseAcquire",
        TraceLoggingNTStatus(status, "Status"),
        TraceLoggingUInt32(step, "FailedStep"),
        TraceLoggingUInt32(hz, "CoreClockHz"),
        TraceLoggingUInt64(token, "Token"),
        TraceLoggingHexUInt32(Mapped() ? READ_REGISTER_ULONG(Gpu.Pll) : 0, "Pll"),
        TraceLoggingHexUInt32(Mapped() ? READ_REGISTER_ULONG(&Gpu.Clk[0]) : 0, "Clk"),
        TraceLoggingHexUInt32(Mapped() ? READ_REGISTER_ULONG(Ppu(PPU_DOMAIN5, PPU_PWSR)) : 0, "TopPwsr"),
        TraceLoggingHexUInt32(Mapped() ? READ_REGISTER_ULONG(Ppu(PPU_DOMAIN6, PPU_PWSR)) : 0, "CorePwsr"));
    ExReleaseFastMutex(&Gpu.Sequence);
    return status;
}

static VOID Release(PVOID context, ULONGLONG token)
{
    UNREFERENCED_PARAMETER(context);
    KIRQL irql;
    BOOLEAN match;
    if (!token || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;
    ExAcquireFastMutex(&Gpu.Sequence);
    KeAcquireSpinLock(&Gpu.Lock, &irql);
    match = Gpu.Leased && Gpu.Token == token;
    if (match) {
        Gpu.Leased = FALSE;
        Gpu.Token = 0;
        Gpu.State = SunxiGpuPowerOff;
        Gpu.CoreClockHz = 0;
    }
    KeReleaseSpinLock(&Gpu.Lock, irql);
    if (match && Mapped())
        PowerDown();
    TraceLoggingWrite(SunxiTrace, "GpuLeaseRelease",
        TraceLoggingUInt64(token, "Token"),
        TraceLoggingBoolean(match, "Matched"));
    ExReleaseFastMutex(&Gpu.Sequence);
}

static NTSTATUS QueryStatus(PVOID context, SUNXI_GPU_POWER_LEASE *status)
{
    UNREFERENCED_PARAMETER(context);
    KIRQL irql;
    if (!status)
        return STATUS_INVALID_PARAMETER;
    KeAcquireSpinLock(&Gpu.Lock, &irql);
    Fill(status, Gpu.State, Gpu.CoreClockHz, Gpu.Leased ? Gpu.Token : 0);
    KeReleaseSpinLock(&Gpu.Lock, irql);
    return STATUS_SUCCESS;
}

static NTSTATUS RegisterNotify(PVOID context, PFN_SUNXI_GPU_POWER_NOTIFY callback, PVOID callbackContext)
{
    UNREFERENCED_PARAMETER(context);
    KIRQL irql;
    NTSTATUS status = STATUS_SUCCESS;
    if (!callback)
        return STATUS_INVALID_PARAMETER;
    KeAcquireSpinLock(&Gpu.Lock, &irql);
    if (Gpu.Callback)
        status = STATUS_DEVICE_BUSY;
    else {
        Gpu.Callback = callback;
        Gpu.CallbackContext = callbackContext;
    }
    KeReleaseSpinLock(&Gpu.Lock, irql);
    return status;
}

static VOID UnregisterNotify(PVOID context, PFN_SUNXI_GPU_POWER_NOTIFY callback, PVOID callbackContext)
{
    UNREFERENCED_PARAMETER(context);
    KIRQL irql;
    KeAcquireSpinLock(&Gpu.Lock, &irql);
    if (Gpu.Callback == callback && Gpu.CallbackContext == callbackContext) {
        Gpu.Callback = NULL;
        Gpu.CallbackContext = NULL;
    }
    KeReleaseSpinLock(&Gpu.Lock, irql);
}

static VOID InterfaceReference(PVOID context)
{
    UNREFERENCED_PARAMETER(context);
    if (Gpu.Fdo)
        ObReferenceObject(Gpu.Fdo);
}

static VOID InterfaceDereference(PVOID context)
{
    UNREFERENCED_PARAMETER(context);
    if (Gpu.Fdo)
        ObDereferenceObject(Gpu.Fdo);
}

VOID GpuInitialize(VOID)
{
    RtlZeroMemory(&Gpu, sizeof(Gpu));
    ExInitializeFastMutex(&Gpu.Sequence);
    KeInitializeSpinLock(&Gpu.Lock);
}

static PVOID MapExact(PCM_RESOURCE_LIST raw, PCM_RESOURCE_LIST translated, ULONGLONG base, ULONG length)
{
    if (!raw || !translated || raw->Count != 1 || translated->Count != 1)
        return NULL;
    const CM_PARTIAL_RESOURCE_LIST *r = &raw->List[0].PartialResourceList;
    const CM_PARTIAL_RESOURCE_LIST *t = &translated->List[0].PartialResourceList;
    if (r->Count != t->Count)
        return NULL;
    for (ULONG i = 0; i < r->Count; ++i) {
        const CM_PARTIAL_RESOURCE_DESCRIPTOR *rd = &r->PartialDescriptors[i];
        const CM_PARTIAL_RESOURCE_DESCRIPTOR *td = &t->PartialDescriptors[i];
        /* Variable-size descriptors break fixed-stride indexing: stop. */
        if (rd->Type == CmResourceTypeDeviceSpecific || td->Type == CmResourceTypeDeviceSpecific)
            break;
        if (rd->Type == CmResourceTypeMemory && td->Type == CmResourceTypeMemory &&
            (ULONGLONG)rd->u.Memory.Start.QuadPart == base &&
            rd->u.Memory.Length == length && td->u.Memory.Length == length)
            return MmMapIoSpaceEx(td->u.Memory.Start, length, PAGE_READWRITE | PAGE_NOCACHE);
    }
    return NULL;
}

VOID GpuAttachResources(PDEVICE_OBJECT fdo, PDEVICE_OBJECT pdo, PCM_RESOURCE_LIST raw, PCM_RESOURCE_LIST translated)
{
    NTSTATUS status = STATUS_NOT_FOUND;
    /* RestartPep passes NULL: keep the objects of the first START. */
    if (fdo)
        Gpu.Fdo = fdo;
    if (pdo)
        Gpu.Pdo = pdo;
    if (!Mapped() && Gpu.Fdo && Gpu.Pdo) {
        PULONG pll = MapExact(raw, translated, GPU_PLL_RAW, GPU_PLL_LEN);
        PULONG clk = MapExact(raw, translated, GPU_CLK_RAW, GPU_CLK_LEN);
        PUCHAR pck = MapExact(raw, translated, GPU_PCK_RAW, GPU_PCK_LEN);
        if (pll && clk && pck) {
            ExAcquireFastMutex(&Gpu.Sequence);
            Gpu.Pll = pll;
            Gpu.Clk = clk;
            Gpu.Pck = pck;
            Gpu.Detaching = FALSE;
            ExReleaseFastMutex(&Gpu.Sequence);
        } else {
            if (pll) MmUnmapIoSpace(pll, GPU_PLL_LEN);
            if (clk) MmUnmapIoSpace(clk, GPU_CLK_LEN);
            if (pck) MmUnmapIoSpace(pck, GPU_PCK_LEN);
        }
    }
    if (Mapped()) {
        status = STATUS_SUCCESS;
        if (!Gpu.LinkValid) {
            status = IoRegisterDeviceInterface(Gpu.Pdo, &GUID_SUNXI_GPU_POWER_INTERFACE, NULL, &Gpu.Link);
            Gpu.LinkValid = NT_SUCCESS(status);
        }
        if (Gpu.LinkValid)
            status = IoSetDeviceInterfaceState(&Gpu.Link, TRUE);
    }
    TraceLoggingWrite(SunxiTrace, "GpuLeaseProvider",
        TraceLoggingBoolean(Mapped(), "Mapped"),
        TraceLoggingUInt32(RefMHz, "RefMHz"),
        TraceLoggingNTStatus(status, "InterfaceStatus"),
        TraceLoggingHexUInt32(Mapped() ? READ_REGISTER_ULONG(Gpu.Pll) : 0, "Pll"),
        TraceLoggingHexUInt32(Mapped() ? READ_REGISTER_ULONG(Ppu(PPU_DOMAIN5, PPU_PWSR)) : 0, "TopPwsr"),
        TraceLoggingHexUInt32(Mapped() ? READ_REGISTER_ULONG(Ppu(PPU_DOMAIN6, PPU_PWSR)) : 0, "CorePwsr"));
}

VOID GpuDetachResources(BOOLEAN surprise)
{
    KIRQL irql;
    PFN_SUNXI_GPU_POWER_NOTIFY callback;
    PVOID callbackContext;
    BOOLEAN leased, stillLeased;
    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;
    if (Gpu.LinkValid)
        (void)IoSetDeviceInterfaceState(&Gpu.Link, FALSE);
    ExAcquireFastMutex(&Gpu.Sequence);
    Gpu.Detaching = TRUE;
    KeAcquireSpinLock(&Gpu.Lock, &irql);
    leased = Gpu.Leased;
    callback = Gpu.Callback;
    callbackContext = Gpu.CallbackContext;
    KeReleaseSpinLock(&Gpu.Lock, irql);
    ExReleaseFastMutex(&Gpu.Sequence);
    /* The consumer stops touching the GPU before its clocks go away. */
    if (leased && callback)
        callback(callbackContext, SunxiGpuPowerRevoked);
    ExAcquireFastMutex(&Gpu.Sequence);
    KeAcquireSpinLock(&Gpu.Lock, &irql);
    stillLeased = Gpu.Leased;
    Gpu.Leased = FALSE;
    Gpu.Token = 0;
    Gpu.State = (leased || stillLeased) ? SunxiGpuPowerRevoked : SunxiGpuPowerOff;
    Gpu.CoreClockHz = 0;
    KeReleaseSpinLock(&Gpu.Lock, irql);
    if (Mapped()) {
        if (stillLeased && !surprise)
            PowerDown();
        else {
            KeAcquireSpinLock(&Gpu.Lock, &irql);
            Dvfs.Applied = FALSE;
            DmcVote(DmcGpu, 0, 1);
            KeReleaseSpinLock(&Gpu.Lock, irql);
        }
        MmUnmapIoSpace(Gpu.Pll, GPU_PLL_LEN);
        MmUnmapIoSpace(Gpu.Clk, GPU_CLK_LEN);
        MmUnmapIoSpace(Gpu.Pck, GPU_PCK_LEN);
        Gpu.Pll = NULL;
        Gpu.Clk = NULL;
        Gpu.Pck = NULL;
    } else {
        KeAcquireSpinLock(&Gpu.Lock, &irql);
        Dvfs.Applied = FALSE;
        DmcVote(DmcGpu, 0, 1);
        KeReleaseSpinLock(&Gpu.Lock, irql);
    }
    ExReleaseFastMutex(&Gpu.Sequence);
    TraceLoggingWrite(SunxiTrace, "GpuLeaseRevoke",
        TraceLoggingBoolean(leased || stillLeased, "WasLeased"),
        TraceLoggingBoolean(surprise, "Surprise"));
}

NTSTATUS GpuCanQuiesce(VOID)
{
    KIRQL irql;
    BOOLEAN leased;
    KeAcquireSpinLock(&Gpu.Lock, &irql);
    leased = Gpu.Leased;
    KeReleaseSpinLock(&Gpu.Lock, irql);
    return leased ? STATUS_DEVICE_BUSY : STATUS_SUCCESS;
}

NTSTATUS GpuQueryInterface(PIO_STACK_LOCATION stack)
{
    const GUID *type = stack->Parameters.QueryInterface.InterfaceType;
    SUNXI_GPU_POWER_INTERFACE *out = (SUNXI_GPU_POWER_INTERFACE *)stack->Parameters.QueryInterface.Interface;
    if (!type || !IsEqualGUID(type, &GUID_SUNXI_GPU_POWER_INTERFACE))
        return STATUS_NOT_SUPPORTED;
    USHORT version = stack->Parameters.QueryInterface.Version;
    USHORT size = stack->Parameters.QueryInterface.Size;
    BOOLEAN v2 = version == SUNXI_GPU_POWER_INTERFACE_VERSION_2 && size >= sizeof(SUNXI_GPU_POWER_INTERFACE_V2);
    if (!out || (!v2 && (version != SUNXI_GPU_POWER_INTERFACE_VERSION || size < sizeof(*out))))
        return STATUS_INVALID_PARAMETER;
    ExAcquireFastMutex(&Gpu.Sequence);
    BOOLEAN ready = Mapped() && !Gpu.Detaching;
    ExReleaseFastMutex(&Gpu.Sequence);
    if (!ready)
        return STATUS_DEVICE_NOT_READY;
    RtlZeroMemory(out, v2 ? sizeof(SUNXI_GPU_POWER_INTERFACE_V2) : sizeof(*out));
    if (v2) {
        SUNXI_GPU_POWER_INTERFACE_V2 *out2 = (SUNXI_GPU_POWER_INTERFACE_V2 *)out;
        out2->QueryPerformance = QueryPerformance;
        out2->SetPerformance = SetPerformance;
    }
    out->Header.Size = v2 ? sizeof(SUNXI_GPU_POWER_INTERFACE_V2) : sizeof(*out);
    out->Header.Version = version;
    out->Header.Context = &Gpu;
    out->Header.InterfaceReference = InterfaceReference;
    out->Header.InterfaceDereference = InterfaceDereference;
    out->Acquire = Acquire;
    out->Release = Release;
    out->QueryStatus = QueryStatus;
    out->RegisterNotify = RegisterNotify;
    out->UnregisterNotify = UnregisterNotify;
    InterfaceReference(&Gpu);
    return STATUS_SUCCESS;
}

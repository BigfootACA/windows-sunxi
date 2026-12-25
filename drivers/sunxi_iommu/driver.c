/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <ntddk.h>
#include <initguid.h>
#include <wdf.h>
#include "../../lib/sunxi_common/sunxi_common.h"
#include "sunxi_iommu_interface.h"

/*
 * sunxi_iommu (ACPI\RADXA030): the A733 IOMMU, "allwinner,iommu-v20"
 * version 0x16 (BSP drivers/iommu/sunxi-iommu-v2.c).
 *
 * Two instances (registers at +0 and +0x10000), six masters each, one page
 * table for all: 34-bit IOVA, L1 = 4096 entries of 4 MiB (16 KiB, 16 KiB
 * aligned: TTB holds address >> 14), L2 = 1024 entries of 4 KiB pages.
 *   L1 entry: L2 address [31:10] | address [33:32] << 8 | valid (bit 0)
 *   L2 entry: page [31:12] | address [33:32] << 8 | W (bit 3) | R (bit 2) |
 *             valid (bit 1)
 * The walker is not cache coherent: the tables live in uncached memory, so a
 * store is visible to it once it has left the CPU (a DSB).
 *
 * At start every master is bypassed and the IOMMU enabled; a master is
 * switched to translation only when its driver asks (SetTranslation). The
 * display engine (DE0) is switched by sunxi_gpu only when a primary sits in
 * scattered pages, after mapping at itself everything it reads by address.
 */

#define IOMMU_INSTANCES             2u
/*
 * Only instance 1 is ever touched: VE_DEC0/1 and G2D are there, and every
 * master of it (VE_DEC0/1, DE0, DI, G2D, EINK) sits in a power domain that
 * is on (VE_DEC, DE_SYS). Instance 0 holds CSI / ISP (PCK_VI) and VE_ENC,
 * whose domains are off on Windows: a register access to a powered-off
 * micro TLB never completes and hangs the machine (seen 2026-12-12 10:20,
 * when 1.0.0.1 wrote every master of both instances). Instance 0 stays as
 * firmware left it: off, every master bypassed, unless the opt-in below is
 * set and one of its masters' drivers asks.
 */
#define IOMMU_USED_INSTANCE         1u
#define IOMMU_FIRST_USED_MASTER     (IOMMU_USED_INSTANCE * 6u)
/*
 * Instance 0. SetTranslation may switch VE_ENC (3), the encoder asks when it
 * finds no contiguous memory, and CSI (1) / ISP (2), the camera: all three
 * verified on boards and enabled by default. Parameters\Instance0 = 1 or
 * Parameters\Instance0Once = 1 (cleared and flushed before the first
 * instance-0 register is written, as EnableOnce) also permits them explicitly;
 * Parameters\Instance0 = 0 refuses all three. A refused master gets
 * STATUS_NOT_SUPPORTED, and instance 0 is not touched at all.
 *
 * Preconditions, all the caller's (sunxi_vin_camera for CSI/ISP):
 *  - the master's power domain (PCK_VI for CSI/ISP, PCK_VE_ENC) is on and its
 *    clocks run for the whole time it is switched, and the master is idle at
 *    each SetTranslation; it is switched back before the domain goes off;
 *  - IOMMU0's bus clock and reset are released (CCU IOMMU0_BGR 0x0200258C,
 *    0x00010007 at hand-off) and the USB controllers are clocked: bringing
 *    instance 0 up writes USB's micro TLB (master 0, no power domain in the
 *    DT) to bypass, so USB keeps physical addresses.
 * Instance 0 is enabled at the first Translate = TRUE of one of its masters
 * and disabled again when the last of them is switched back (each time
 * under that master's power), so it is never on while PCK_VI may be off.
 * Its global registers (enable, TTB, invalidation, interrupts) are written
 * then too; the BSP writes those of both instances without powering any
 * master (sunxi_tlb_invalid_locked, WRITE_EQUAL_REG). Another master's
 * micro TLB is never written unless its own driver asks: if its reset
 * bypass bit were 0 it would translate while instance 0 is on. The trace
 * SunxiIommuTranslation shows the bit found at each switch-on (BypassFound).
 */
#define IOMMU_INSTANCE0_MASTERS     ((1u << SUNXI_IOMMU_MASTER_CSI) | (1u << SUNXI_IOMMU_MASTER_ISP) | \
                                     (1u << SUNXI_IOMMU_MASTER_VE_ENC))
#define IOMMU_INST0_UNDECIDED       0u
#define IOMMU_INST0_ALLOWED         1u
#define IOMMU_INST0_REFUSED         2u
#define IOMMU_INST0_DEFAULT         3u      /* IOMMU_INST0_DEFAULT_MASTERS only */
#define IOMMU_INST0_DEFAULT_MASTERS ((1u << SUNXI_IOMMU_MASTER_CSI) | (1u << SUNXI_IOMMU_MASTER_ISP) | \
                                     (1u << SUNXI_IOMMU_MASTER_VE_ENC))
#define IOMMU_INSTANCE_BYTES        0x10000u
#define IOMMU_MASTERS_PER_INSTANCE  6u

#define R_VERSION                   0x0000u
#define R_RESET                     0x0010u
#define R_ENABLE                    0x0014u
#define R_AUTO_GATING               0x001cu
#define R_TTB                       0x0020u
#define R_TLB_PREFETCH              0x002cu
#define R_TLB_FLUSH_ENABLE          0x0030u
#define R_TLB_IVLD_MODE_SEL         0x0040u
#define R_TLB_IVLD_START            0x0044u
#define R_TLB_IVLD_END              0x0048u
#define R_TLB_IVLD_ENABLE           0x0054u
#define R_PC_IVLD_MODE_SEL          0x0060u
#define R_PC_IVLD_START             0x0068u
#define R_PC_IVLD_ENABLE            0x006cu
#define R_PC_IVLD_END               0x0070u
#define R_INT_ENABLE                0x0080u
#define R_INT_CLR                   0x0084u
#define R_INT_STA                   0x0088u
/* Page-table fault addresses (BSP sunxi-iommu-v2.c: L1 = "7", L2 = "8"). */
#define R_INT_ERR_LOW_ADDR7         0x008cu
#define R_INT_ERR_HIGH_ADDR7        0x0090u
#define R_INT_ERR_LOW_ADDR8         0x0094u
#define R_INT_ERR_HIGH_ADDR8        0x0098u
#define R_INT_ERR_DATA7             0x009cu
#define R_INT_ERR_DATA8             0x00a0u
#define INT_STA_L1PG                (1u << 16)
#define INT_STA_L2PG                (1u << 17)
#define R_L1PG_INT                  0x00b0u
#define R_L2PG_INT                  0x00b4u
#define MIC(m, off)                 (0x400u + 0x200u * (m) + (off))
#define MIC_BYP                     0x04u
#define MIC_TLB_FLUSH_ENABLE        0x18u
#define MIC_INT_ENABLE              0x30u
#define MIC_INT_CLR                 0x34u
#define MIC_INT_STA                 0x38u
#define MIC_INT_ERR_LOW             0x3cu
#define MIC_INT_ERR_HIGH            0x40u
#define MIC_INT_ERR_DATA            0x44u

#define AUTO_GATING_DEFAULT         0x7fff0003u
#define TLB_PREFETCH_DEFAULT        0x0003007fu     /* device tree tlb_prefetch */
#define INT_L1PG                    0x1u
#define INT_L2PG                    0x2u
#define MIN_VERSION                 0x14u

#define PD_SHIFT                    22u
#define PT_SHIFT                    12u
#define L1_ENTRIES                  4096u
#define L2_ENTRIES                  1024u
#define L1_BYTES                    (L1_ENTRIES * 4u)
#define L2_BYTES                    (L2_ENTRIES * 4u)
#define PDE_VALID                   0x1u
#define PTE_VALID                   0x2u
#define PTE_READ                    0x4u
#define PTE_WRITE                   0x8u
#define ADDR_HIGH_SHIFT             8u

#define IOVA_PAGES ((SUNXI_IOMMU_IOVA_LIMIT - SUNXI_IOMMU_IOVA_BASE) >> PT_SHIFT)

typedef struct _IOMMU_FAULT {
    ULONG Instance;
    ULONG Status;
    ULONG L1Pg;
    ULONG L2Pg;
    ULONG Master;
    ULONGLONG Address;
    ULONG Data;
    ULONG PortStatus;
    ULONGLONG PortAddress;
    ULONG PortData;
    BOOLEAN PortSampled;
} IOMMU_FAULT;

typedef struct _IOMMU_DEVICE {
    WDFDEVICE Device;
    WDFINTERRUPT Interrupt[IOMMU_INSTANCES];
    PUCHAR Regs;
    SIZE_T RegBytes;
    ULONG Version;
    BOOLEAN Active;
    BOOLEAN Enabled;                /* instance 1 enabled by this driver */
    BOOLEAN Enabled0;               /* instance 0 enabled (opt-in, while one of its masters translates) */
    ULONG Inst0State;               /* IOMMU_INST0_*, decided once under Inst0Lock */
    ULONG Inst0BypassFound;         /* micro TLB bypass bit an instance-0 master had before its last switch-on */
    KMUTEX Inst0Lock;               /* passive: the opt-in decision and instance 0 up / down */

    WDFSPINLOCK IntLock;            /* both interrupts' lock: register sequences (invalidation, bypass) */
    FAST_MUTEX MapLock;             /* page tables and the IOVA bitmap */

    volatile ULONG *L1;             /* uncached */
    ULONGLONG L1Pa;
    volatile ULONG *L2[L1_ENTRIES]; /* uncached, made on demand */
    ULONG L2Tables;

    RTL_BITMAP IovaMap;             /* pages of [IOVA_BASE, IOVA_LIMIT) in use */
    PULONG IovaBits;
    ULONG TranslatedMasters;        /* bit per master */

    volatile LONG Faults;
    IOMMU_FAULT LastFault;
} IOMMU_DEVICE;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(IOMMU_DEVICE, IommuDev)

static ULONG Rd(IOMMU_DEVICE *d, ULONG inst, ULONG off)
{
    return READ_REGISTER_ULONG((volatile ULONG *)(d->Regs + inst * IOMMU_INSTANCE_BYTES + off));
}

static VOID Wr(IOMMU_DEVICE *d, ULONG inst, ULONG off, ULONG v)
{
    WRITE_REGISTER_ULONG((volatile ULONG *)(d->Regs + inst * IOMMU_INSTANCE_BYTES + off), v);
}

/* A global register of the instance in use. */
static VOID WrUsed(IOMMU_DEVICE *d, ULONG off, ULONG v)
{
    Wr(d, IOMMU_USED_INSTANCE, off, v);
}

/* Register lock held. Drops one instance's cached translations and table entries of [start, end). */
static VOID InvalidateInstanceLocked(IOMMU_DEVICE *d, ULONG inst, ULONGLONG start, ULONGLONG end)
{
    Wr(d, inst, R_TLB_IVLD_START, (ULONG)(start >> PT_SHIFT));
    Wr(d, inst, R_TLB_IVLD_END, (ULONG)((end + (1ull << PT_SHIFT) - 1u) >> PT_SHIFT));
    Wr(d, inst, R_TLB_IVLD_ENABLE, 1u);
    KeStallExecutionProcessor(10);
    Wr(d, inst, R_TLB_IVLD_ENABLE, 0u);

    Wr(d, inst, R_PC_IVLD_START, (ULONG)(start >> PD_SHIFT));
    Wr(d, inst, R_PC_IVLD_END, (ULONG)((end + (1ull << PD_SHIFT) - 1u) >> PD_SHIFT));
    Wr(d, inst, R_PC_IVLD_ENABLE, 1u);
    KeStallExecutionProcessor(10);
    Wr(d, inst, R_PC_IVLD_ENABLE, 0u);
}

/*
 * Register lock held. Every enabled instance: each has its own L2 TLB and
 * page-table cache over the one shared table (TRM V0.91 p.407).
 */
static VOID InvalidateLocked(IOMMU_DEVICE *d, ULONGLONG start, ULONGLONG end)
{
    InvalidateInstanceLocked(d, IOMMU_USED_INSTANCE, start, end);
    if (d->Enabled0) InvalidateInstanceLocked(d, 0u, start, end);
}

/*
 * The register lock is the interrupts' own (one WDFSPINLOCK for both): the
 * ISR runs under it, and nothing it interleaves with can.
 */
static VOID LockRegs(IOMMU_DEVICE *d) { WdfInterruptAcquireLock(d->Interrupt[0]); }
static VOID UnlockRegs(IOMMU_DEVICE *d) { WdfInterruptReleaseLock(d->Interrupt[0]); }

static VOID Invalidate(IOMMU_DEVICE *d, ULONGLONG start, ULONGLONG end)
{
    LockRegs(d);
    InvalidateLocked(d, start, end);
    UnlockRegs(d);
}

/* Register lock held. An instance's TLB and page-table cache (micro TLBs: per master, when switched). */
static VOID FlushInstanceLocked(IOMMU_DEVICE *d, ULONG inst)
{
    Wr(d, inst, R_TLB_FLUSH_ENABLE, 3u);
    KeStallExecutionProcessor(10);
    Wr(d, inst, R_TLB_FLUSH_ENABLE, 0u);
}

static VOID FlushAllLocked(IOMMU_DEVICE *d)
{
    FlushInstanceLocked(d, IOMMU_USED_INSTANCE);
}

static PVOID AllocUncached(SIZE_T bytes, ULONGLONG boundary, ULONGLONG *pa)
{
    PHYSICAL_ADDRESS low, high, skip;
    low.QuadPart = 0;
    high.QuadPart = (LONGLONG)((1ull << 34) - 1u);  /* the walker reads 34-bit addresses */
    skip.QuadPart = (LONGLONG)boundary;
    PVOID va = MmAllocateContiguousNodeMemory(bytes, low, high, skip, PAGE_READWRITE | PAGE_NOCACHE, MM_ANY_NODE_OK);
    if (!va) return NULL;
    RtlZeroMemory(va, bytes);
    *pa = (ULONGLONG)MmGetPhysicalAddress(va).QuadPart;
    return va;
}

/* Map lock held. The L2 table for iova, made if needed. */
static volatile ULONG *L2For(IOMMU_DEVICE *d, ULONGLONG iova)
{
    const ULONG pd = (ULONG)(iova >> PD_SHIFT) & (L1_ENTRIES - 1u);
    if (d->L2[pd]) return d->L2[pd];
    ULONGLONG pa = 0;
    volatile ULONG *t = (volatile ULONG *)AllocUncached(L2_BYTES, 0, &pa);
    if (!t) return NULL;
    d->L2[pd] = t;
    d->L2Tables++;
    KeMemoryBarrier();
    d->L1[pd] = (ULONG)(pa & 0xFFFFFC00u) | ((ULONG)(pa >> 32) & 3u) << ADDR_HIGH_SHIFT | PDE_VALID;
    KeMemoryBarrier();
    return t;
}

static ULONG MakePte(ULONGLONG pa, ULONG access)
{
    ULONG e = (ULONG)(pa & 0xFFFFF000u) | ((ULONG)(pa >> 32) & 3u) << ADDR_HIGH_SHIFT | PTE_VALID;
    if (access & SUNXI_IOMMU_READ) e |= PTE_READ;
    if (access & SUNXI_IOMMU_WRITE) e |= PTE_WRITE;
    return e;
}

/* ---- the interface --------------------------------------------------------------- */

static NTSTATUS IfMapPages(_In_ PVOID Context, _In_reads_(PageCount) const PFN_NUMBER *Pages, _In_ ULONG PageCount,
                           _In_ ULONG Access, _Out_ ULONG *Iova)
{
    IOMMU_DEVICE *d = (IOMMU_DEVICE *)Context;
    if (Iova) *Iova = 0u;
    if (!d || !Pages || !Iova || PageCount == 0u || PageCount > IOVA_PAGES) return STATUS_INVALID_PARAMETER;
    if (!d->Active) return STATUS_DEVICE_NOT_READY;
    /*
     * A PTE holds a 34-bit physical address (MakePte: bits 31:12 plus two
     * high bits). A page above that would be stored truncated and the master
     * would read and write the wrong memory, so refuse the whole request;
     * callers allocate below 2^34 (the walker's own tables are, see L2For).
     */
    for (ULONG i = 0u; i < PageCount; ++i) {
        if ((ULONGLONG)Pages[i] >= (1ull << (34 - PAGE_SHIFT))) return STATUS_INVALID_ADDRESS;
    }

    ExAcquireFastMutex(&d->MapLock);
    /* One guard page behind each range: a master that reads ahead faults instead of reading a neighbour. */
    const ULONG first = RtlFindClearBitsAndSet(&d->IovaMap, PageCount + 1u, 0u);
    if (first == 0xFFFFFFFFu) {
        ExReleaseFastMutex(&d->MapLock);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    const ULONGLONG base = SUNXI_IOMMU_IOVA_BASE + ((ULONGLONG)first << PT_SHIFT);
    NTSTATUS status = STATUS_SUCCESS;
    for (ULONG i = 0u; i < PageCount; ++i) {
        const ULONGLONG iova = base + ((ULONGLONG)i << PT_SHIFT);
        volatile ULONG *t = L2For(d, iova);
        if (!t) {
            status = STATUS_INSUFFICIENT_RESOURCES;
            break;
        }
        t[(iova >> PT_SHIFT) & (L2_ENTRIES - 1u)] = MakePte((ULONGLONG)Pages[i] << PAGE_SHIFT, Access);
    }
    if (!NT_SUCCESS(status)) {
        for (ULONG i = 0u; i < PageCount; ++i) {
            const ULONGLONG iova = base + ((ULONGLONG)i << PT_SHIFT);
            volatile ULONG *t = d->L2[(iova >> PD_SHIFT) & (L1_ENTRIES - 1u)];
            if (t) t[(iova >> PT_SHIFT) & (L2_ENTRIES - 1u)] = 0u;
        }
        RtlClearBits(&d->IovaMap, first, PageCount + 1u);
    }
    KeMemoryBarrier();
    ExReleaseFastMutex(&d->MapLock);
    if (!NT_SUCCESS(status)) return status;

    /* Entries that were invalid may sit in the walker's cache as such. */
    Invalidate(d, base, base + ((ULONGLONG)PageCount << PT_SHIFT));
    *Iova = (ULONG)base;
    return STATUS_SUCCESS;
}

static VOID IfUnmap(_In_ PVOID Context, _In_ ULONG Iova, _In_ ULONG PageCount)
{
    IOMMU_DEVICE *d = (IOMMU_DEVICE *)Context;
    if (!d || PageCount == 0u || Iova < SUNXI_IOMMU_IOVA_BASE ||
        (ULONGLONG)Iova + ((ULONGLONG)PageCount << PT_SHIFT) > SUNXI_IOMMU_IOVA_LIMIT || (Iova & 0xFFFu)) {
        return;
    }
    ExAcquireFastMutex(&d->MapLock);
    for (ULONG i = 0u; i < PageCount; ++i) {
        const ULONGLONG iova = (ULONGLONG)Iova + ((ULONGLONG)i << PT_SHIFT);
        volatile ULONG *t = d->L2[(iova >> PD_SHIFT) & (L1_ENTRIES - 1u)];
        if (t) t[(iova >> PT_SHIFT) & (L2_ENTRIES - 1u)] = 0u;
    }
    KeMemoryBarrier();
    Invalidate(d, Iova, (ULONGLONG)Iova + ((ULONGLONG)PageCount << PT_SHIFT));
    RtlClearBits(&d->IovaMap, (Iova - SUNXI_IOMMU_IOVA_BASE) >> PT_SHIFT, PageCount + 1u);
    ExReleaseFastMutex(&d->MapLock);
}

static NTSTATUS IfMapIdentity(_In_ PVOID Context, _In_ ULONGLONG Phys, _In_ ULONGLONG Bytes)
{
    IOMMU_DEVICE *d = (IOMMU_DEVICE *)Context;
    if (!d || Bytes == 0u) return STATUS_INVALID_PARAMETER;
    if (!d->Active) return STATUS_DEVICE_NOT_READY;
    const ULONGLONG start = Phys & ~0xFFFull;
    const ULONGLONG end = (Phys + Bytes + 0xFFFull) & ~0xFFFull;
    if (start < SUNXI_IOMMU_IDENTITY_BASE || end > SUNXI_IOMMU_IDENTITY_LIMIT || end <= start) {
        return STATUS_INVALID_PARAMETER;
    }

    BOOLEAN added = FALSE;
    NTSTATUS status = STATUS_SUCCESS;
    ExAcquireFastMutex(&d->MapLock);
    for (ULONGLONG a = start; a < end; a += 1ull << PT_SHIFT) {
        volatile ULONG *t = L2For(d, a);
        if (!t) {
            status = STATUS_INSUFFICIENT_RESOURCES;
            break;
        }
        volatile ULONG *e = &t[(a >> PT_SHIFT) & (L2_ENTRIES - 1u)];
        const ULONG want = MakePte(a, SUNXI_IOMMU_READ | SUNXI_IOMMU_WRITE);
        if (*e != want) {
            *e = want;
            added = TRUE;
        }
    }
    KeMemoryBarrier();
    ExReleaseFastMutex(&d->MapLock);
    if (added) Invalidate(d, start, end);
    return status;
}

/* ---- instance 0 (opt-in, see IOMMU_INSTANCE0_MASTERS) ------------------------------------ */

/*
 * Passive. Parameters\Instance0, or Parameters\Instance0Once (cleared and the
 * key flushed first, so a bring-up that hangs the machine is not repeated at
 * the next boot). Asked once per driver load, at the first Translate = TRUE.
 */
static ULONG Instance0OptIn(VOID)
{
    WDFKEY key = NULL;
    ULONG allow = IOMMU_INST0_DEFAULT;
    if (!NT_SUCCESS(WdfDriverOpenParametersRegistryKey(WdfGetDriver(), KEY_READ | KEY_WRITE, WDF_NO_OBJECT_ATTRIBUTES,
                                                       &key))) {
        return allow;
    }
    DECLARE_CONST_UNICODE_STRING(allowName, L"Instance0");
    DECLARE_CONST_UNICODE_STRING(onceName, L"Instance0Once");
    ULONG value = 0u;
    if (NT_SUCCESS(WdfRegistryQueryULong(key, &allowName, &value))) {
        allow = value != 0u ? IOMMU_INST0_ALLOWED : IOMMU_INST0_REFUSED;
    } else if (NT_SUCCESS(WdfRegistryQueryULong(key, &onceName, &value)) && value != 0u) {
        if (NT_SUCCESS(WdfRegistryAssignULong(key, &onceName, 0u)) &&
            NT_SUCCESS(ZwFlushKey(WdfRegistryWdmGetHandle(key)))) {
            allow = IOMMU_INST0_ALLOWED;
        }
    }
    WdfRegistryClose(key);
    return allow;
}

/*
 * Register lock held; the requesting master's domain is on (caller). USB's
 * micro TLB to bypass, then the global setup instance 1 got at start, over
 * the same L1 table.
 */
static BOOLEAN Instance0UpLocked(IOMMU_DEVICE *d)
{
    /* Do not replace a live page table left by another owner. */
    if (Rd(d, 0u, R_ENABLE) != 0u) return FALSE;
    Wr(d, 0u, MIC(SUNXI_IOMMU_MASTER_USB, MIC_INT_ENABLE), 0u);
    Wr(d, 0u, MIC(SUNXI_IOMMU_MASTER_USB, MIC_BYP), 1u);
    if (Rd(d, 0u, MIC(SUNXI_IOMMU_MASTER_USB, MIC_BYP)) != 1u) return FALSE;
    const ULONG ttb = (ULONG)(d->L1Pa >> 14);
    Wr(d, 0u, R_TTB, ttb);
    if (Rd(d, 0u, R_TTB) != ttb) return FALSE;
    Wr(d, 0u, R_TLB_PREFETCH, TLB_PREFETCH_DEFAULT);
    Wr(d, 0u, R_TLB_IVLD_MODE_SEL, 1u);
    Wr(d, 0u, R_PC_IVLD_MODE_SEL, 1u);
    Wr(d, 0u, R_INT_ENABLE, INT_L1PG | INT_L2PG);
    FlushInstanceLocked(d, 0u);     /* nothing it cached while off survives */
    Wr(d, 0u, R_AUTO_GATING, AUTO_GATING_DEFAULT);
    Wr(d, 0u, R_ENABLE, 1u);
    if (Rd(d, 0u, R_ENABLE) != 1u) {
        Wr(d, 0u, R_INT_ENABLE, 0u);
        Wr(d, 0u, R_ENABLE, 0u);
        return FALSE;
    }
    d->Enabled0 = TRUE;
    return TRUE;
}

/* Register lock held. Global registers only: no micro TLB is written. */
static BOOLEAN Instance0DownLocked(IOMMU_DEVICE *d)
{
    Wr(d, 0u, R_INT_ENABLE, 0u);
    Wr(d, 0u, R_ENABLE, 0u);
    d->Enabled0 = Rd(d, 0u, R_ENABLE) != 0u;
    return !d->Enabled0;
}

/* Caller owns this master's power and has stopped DMA. Never probe
 * another master's micro TLB to infer the state of the requested one. */
static BOOLEAN Instance0BypassLocked(IOMMU_DEVICE *d, ULONG m)
{
    Wr(d, 0u, MIC(m, MIC_BYP), 1u);
    if (Rd(d, 0u, MIC(m, MIC_BYP)) != 1u) return FALSE;
    Wr(d, 0u, MIC(m, MIC_INT_ENABLE), 0u);
    Wr(d, 0u, MIC(m, MIC_TLB_FLUSH_ENABLE), 1u);
    return TRUE;
}

static NTSTATUS Instance0SwitchLocked(IOMMU_DEVICE *d, ULONG m, BOOLEAN translate)
{
    const ULONG bit = 1u << m;
    const ULONG others = d->TranslatedMasters & IOMMU_INSTANCE0_MASTERS & ~bit;
    if (!translate) {
        if (!(d->TranslatedMasters & bit)) return STATUS_SUCCESS;
        if (!Instance0BypassLocked(d, m)) {
            /* The last user can fall back to global bypass. If that
             * fails too, keep the owner recorded so it can retry. */
            if (others || !Instance0DownLocked(d)) return STATUS_DEVICE_HARDWARE_ERROR;
        } else if (!others && !Instance0DownLocked(d)) {
            return STATUS_DEVICE_HARDWARE_ERROR;
        }
        d->TranslatedMasters &= ~bit;
        return STATUS_SUCCESS;
    }
    if (d->TranslatedMasters & bit) {
        return d->Enabled0 && Rd(d, 0u, R_ENABLE) == 1u &&
               Rd(d, 0u, MIC(m, MIC_BYP)) == 0u ? STATUS_SUCCESS : STATUS_DEVICE_HARDWARE_ERROR;
    }
    if (!d->Enabled0) {
        if (others || !Instance0UpLocked(d)) return STATUS_DEVICE_CONFIGURATION_ERROR;
    } else if (Rd(d, 0u, R_ENABLE) != 1u ||
               Rd(d, 0u, R_TTB) != (ULONG)(d->L1Pa >> 14) ||
               Rd(d, 0u, MIC(SUNXI_IOMMU_MASTER_USB, MIC_BYP)) != 1u) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    d->Inst0BypassFound = Rd(d, 0u, MIC(m, MIC_BYP)) & 1u;
    Wr(d, 0u, MIC(m, MIC_INT_ENABLE), 1u);
    Wr(d, 0u, MIC(m, MIC_BYP), 0u);
    if (Rd(d, 0u, MIC(m, MIC_BYP)) != 0u) {
        const BOOLEAN bypass = Instance0BypassLocked(d, m);
        const BOOLEAN stopped = !others && Instance0DownLocked(d);
        if (!bypass && !stopped) d->TranslatedMasters |= bit;
        return STATUS_DEVICE_HARDWARE_ERROR;
    }
    Wr(d, 0u, MIC(m, MIC_TLB_FLUSH_ENABLE), 1u);
    d->TranslatedMasters |= bit;
    return STATUS_SUCCESS;
}

/* Passive. CSI / ISP / VE_ENC, under the preconditions above IOMMU_INSTANCE0_MASTERS. */
static NTSTATUS SetTranslationInstance0(IOMMU_DEVICE *d, ULONG Master, BOOLEAN Translate)
{
    if (KeGetCurrentIrql() != PASSIVE_LEVEL) return STATUS_INVALID_DEVICE_STATE;
    NTSTATUS status = STATUS_SUCCESS;
    KeWaitForSingleObject(&d->Inst0Lock, Executive, KernelMode, FALSE, NULL);
    if (Translate) {
        if (d->Inst0State == IOMMU_INST0_UNDECIDED) {
            d->Inst0State = Instance0OptIn();
            TraceLoggingWrite(SunxiTrace, "SunxiIommuInstance0",
                TraceLoggingBoolean(d->Inst0State == IOMMU_INST0_ALLOWED, "Allowed"),
                TraceLoggingUInt32(d->Inst0State, "State"));
        }
        if (d->Inst0State != IOMMU_INST0_ALLOWED &&
            !(d->Inst0State == IOMMU_INST0_DEFAULT && (IOMMU_INST0_DEFAULT_MASTERS & (1u << Master)))) {
            status = STATUS_NOT_SUPPORTED;
        }
    }
    LockRegs(d);
    if (NT_SUCCESS(status)) status = Instance0SwitchLocked(d, Master, Translate);
    const ULONG mask = d->TranslatedMasters;
    const BOOLEAN on = d->Enabled0;
    const ULONG found = d->Inst0BypassFound;
    UnlockRegs(d);
    KeReleaseMutex(&d->Inst0Lock, FALSE);
    TraceLoggingWrite(SunxiTrace, "SunxiIommuTranslation",
        TraceLoggingUInt32(Master, "Master"),
        TraceLoggingBoolean(Translate, "Translate"),
        TraceLoggingNTStatus(status, "Status"),
        TraceLoggingBoolean(on, "Instance0Enabled"),
        TraceLoggingUInt32(found, "BypassFound"),
        TraceLoggingHexUInt32(mask, "TranslatedMasters"));
    return status;
}

static NTSTATUS IfSetTranslation(_In_ PVOID Context, _In_ ULONG Master, _In_ BOOLEAN Translate)
{
    IOMMU_DEVICE *d = (IOMMU_DEVICE *)Context;
    /* Masters of the instance in use, and the opt-in instance-0 ones. The
     * display engine (DE0) is switched by sunxi_gpu (1.0.0.216) once
     * everything it reads by physical address is mapped at itself
     * (MapIdentity): primaries in scattered pages are then scanned out at
     * their IOVA instead of copied at every flip. */
    if (!d || Master >= IOMMU_FIRST_USED_MASTER + IOMMU_MASTERS_PER_INSTANCE) return STATUS_INVALID_PARAMETER;
    if (Master < IOMMU_FIRST_USED_MASTER && !(IOMMU_INSTANCE0_MASTERS & (1u << Master))) {
        return STATUS_INVALID_PARAMETER;    /* USB and the dummies: never */
    }
    if (!d->Active) return STATUS_DEVICE_NOT_READY;
    if (Master < IOMMU_FIRST_USED_MASTER) return SetTranslationInstance0(d, Master, Translate);
    const ULONG inst = IOMMU_USED_INSTANCE, m = Master - IOMMU_FIRST_USED_MASTER;
    LockRegs(d);
    Wr(d, inst, MIC(m, MIC_INT_ENABLE), Translate ? 1u : 0u);
    Wr(d, inst, MIC(m, MIC_BYP), Translate ? 0u : 1u);
    Wr(d, inst, MIC(m, MIC_TLB_FLUSH_ENABLE), 1u);
    if (Translate) d->TranslatedMasters |= 1u << Master; else d->TranslatedMasters &= ~(1u << Master);
    const ULONG mask = d->TranslatedMasters;
    UnlockRegs(d);
    TraceLoggingWrite(SunxiTrace, "SunxiIommuTranslation",
        TraceLoggingUInt32(Master, "Master"),
        TraceLoggingBoolean(Translate, "Translate"),
        TraceLoggingHexUInt32(mask, "TranslatedMasters"));
    return STATUS_SUCCESS;
}

/* ---- faults ------------------------------------------------------------------------ */

static EVT_WDF_INTERRUPT_ISR IommuIsr;
static EVT_WDF_INTERRUPT_DPC IommuDpc;

static BOOLEAN IommuIsr(_In_ WDFINTERRUPT Interrupt, _In_ ULONG MessageID)
{
    UNREFERENCED_PARAMETER(MessageID);
    IOMMU_DEVICE *d = IommuDev(WdfInterruptGetDevice(Interrupt));
    if (!d || !d->Regs) return FALSE;
    const ULONG inst = (Interrupt == d->Interrupt[1]) ? 1u : 0u;
    /* Instance 0 only while enabled (opt-in): one of its masters translates, so its domain is on. */
    if (!d->Enabled || (inst != IOMMU_USED_INSTANCE && !d->Enabled0)) return FALSE;

    /* Called with the interrupt lock held. */
    const ULONG sta = Rd(d, inst, R_INT_STA) & 0x3FFFFu;
    const ULONG l1 = Rd(d, inst, R_L1PG_INT);
    const ULONG l2 = Rd(d, inst, R_L2PG_INT);
    if ((sta | l1 | l2) == 0u) return FALSE;
    const ULONG bits = (sta | l1 | l2) & 0x3Fu;
    ULONG m = 0u;
    while (m < IOMMU_MASTERS_PER_INSTANCE && !(bits & (1u << m))) ++m;
    IOMMU_FAULT f;
    RtlZeroMemory(&f, sizeof(f));
    f.Instance = inst;
    f.Status = sta;
    f.L1Pg = l1;
    f.L2Pg = l2;
    f.Master = inst * IOMMU_MASTERS_PER_INSTANCE + m;
    /* A stale or shared page fault can name an unpowered camera port.
     * Instance 0 MIC access is only valid under an active translation
     * lease. The USB bypass port is never such a lease. */
    const BOOLEAN accessible = m < IOMMU_MASTERS_PER_INSTANCE &&
        (inst == IOMMU_USED_INSTANCE || (d->TranslatedMasters & (1u << m)) != 0u);
    if (sta & INT_STA_L1PG) {
        /* Page-table faults keep their address in the instance's own registers, not the master's (BSP v2). */
        f.Address = Rd(d, inst, R_INT_ERR_LOW_ADDR7) | ((ULONGLONG)Rd(d, inst, R_INT_ERR_HIGH_ADDR7) << 32);
        f.Data = Rd(d, inst, R_INT_ERR_DATA7);
    } else if (sta & INT_STA_L2PG) {
        f.Address = Rd(d, inst, R_INT_ERR_LOW_ADDR8) | ((ULONGLONG)Rd(d, inst, R_INT_ERR_HIGH_ADDR8) << 32);
        f.Data = Rd(d, inst, R_INT_ERR_DATA8);
    } else if (accessible) {
        f.Address = Rd(d, inst, MIC(m, MIC_INT_ERR_LOW)) | ((ULONGLONG)Rd(d, inst, MIC(m, MIC_INT_ERR_HIGH)) << 32);
        f.Data = Rd(d, inst, MIC(m, MIC_INT_ERR_DATA));
    }
    if (accessible && inst == 0u && m == SUNXI_IOMMU_MASTER_VE_ENC) {
        /* Capture before interrupt clear/reset. The MIC address can be
         * stale on a page-table-only fault, so log it separately. */
        f.PortSampled = TRUE;
        f.PortStatus = Rd(d,inst,MIC(m,MIC_INT_STA));
        f.PortAddress = Rd(d,inst,MIC(m,MIC_INT_ERR_LOW)) |
                        ((ULONGLONG)Rd(d,inst,MIC(m,MIC_INT_ERR_HIGH)) << 32);
        f.PortData = Rd(d,inst,MIC(m,MIC_INT_ERR_DATA));
    }
    InvalidateLocked(d, f.Address, f.Address + 4u * (1ull << PT_SHIFT));
    Wr(d, inst, R_INT_CLR, (l1 ? INT_L1PG : 0u) | (l2 ? INT_L2PG : 0u));
    if (accessible) Wr(d, inst, MIC(m, MIC_INT_CLR), 1u);
    /* Reset the faulting master's micro TLB, as the BSP does. */
    Wr(d, inst, R_RESET, ~((sta | l1 | l2) & 0xFFFFu));
    Wr(d, inst, R_RESET, 0xFFFFFFFFu);
    d->LastFault = f;

    InterlockedIncrement(&d->Faults);
    WdfInterruptQueueDpcForIsr(Interrupt);
    return TRUE;
}

static VOID IommuDpc(_In_ WDFINTERRUPT Interrupt, _In_ WDFOBJECT AssociatedObject)
{
    UNREFERENCED_PARAMETER(Interrupt);
    IOMMU_DEVICE *d = IommuDev(AssociatedObject);
    if (!d) return;
    LockRegs(d);
    const IOMMU_FAULT f = d->LastFault;
    UnlockRegs(d);
    TraceLoggingWrite(SunxiTrace, "SunxiIommuFault",
        TraceLoggingUInt32(f.Master, "Master"),
        TraceLoggingHexUInt32(f.Status, "Status"),
        TraceLoggingHexUInt32(f.L1Pg, "L1PageFault"),
        TraceLoggingHexUInt32(f.L2Pg, "L2PageFault"),
        TraceLoggingHexUInt64(f.Address, "Address"),
        TraceLoggingHexUInt32(f.Data, "Data"),
        TraceLoggingBoolean(f.PortSampled, "PortSampled"),
        TraceLoggingHexUInt32(f.PortStatus, "PortStatus"),
        TraceLoggingHexUInt64(f.PortAddress, "PortAddress"),
        TraceLoggingHexUInt32(f.PortData, "PortData"),
        TraceLoggingInt32(d->Faults, "Faults"));
}

/* ---- device ------------------------------------------------------------------------- */

/* Interrupts disconnected (release) or never connected (a failed prepare): no lock. */
static VOID IommuStop(IOMMU_DEVICE *d)
{
    d->Active = FALSE;
    if (d->Regs && d->Enabled) {
        /* Switched masters back to physical addresses first; the others were never touched. */
        for (ULONG master = IOMMU_FIRST_USED_MASTER; master < SUNXI_IOMMU_MASTERS; ++master) {
            if (!(d->TranslatedMasters & (1u << master))) continue;
            const ULONG m = master % IOMMU_MASTERS_PER_INSTANCE;
            Wr(d, IOMMU_USED_INSTANCE, MIC(m, MIC_BYP), 1u);
            Wr(d, IOMMU_USED_INSTANCE, MIC(m, MIC_INT_ENABLE), 0u);
        }
        /*
         * Instance 0: its micro TLBs sit in domains this driver cannot see
         * (PCK_VI, PCK_VE_ENC), so they are not written here; turning the
         * instance off (global registers) returns its masters to physical
         * addresses. Their drivers switch them back before this anyway.
         */
        if (d->Enabled0) {
            TraceLoggingWrite(SunxiTrace, "SunxiIommuInstance0StoppedTranslating",
                TraceLoggingHexUInt32(d->TranslatedMasters & IOMMU_INSTANCE0_MASTERS, "Masters"));
            Instance0DownLocked(d);
        }
        WrUsed(d, R_INT_ENABLE, 0u);
        WrUsed(d, R_ENABLE, 0u);
        d->TranslatedMasters = 0u;
        d->Enabled = FALSE;
    }
}

static VOID IommuFreeTables(IOMMU_DEVICE *d)
{
    for (ULONG i = 0u; i < L1_ENTRIES; ++i) {
        if (d->L2[i]) {
            MmFreeContiguousMemory((PVOID)d->L2[i]);
            d->L2[i] = NULL;
        }
    }
    d->L2Tables = 0u;
    if (d->L1) {
        MmFreeContiguousMemory((PVOID)d->L1);
        d->L1 = NULL;
    }
    if (d->IovaBits) {
        ExFreePoolWithTag(d->IovaBits, 'mmoI');
        d->IovaBits = NULL;
    }
}

/*
 * Whether to take the hardware over: yes, unless Parameters\Enable is a DWORD
 * 0 (the INF sets 1 and keeps an existing value; an offline installer was
 * seen to write an empty string there, which must not turn the IOMMU off).
 * With Enable 0, Parameters\EnableOnce turns it on for one boot. EnableOnce is cleared (and the key
 * flushed) before the hardware is touched, so that a start that hangs the
 * machine is not repeated at the next boot; it holds for every later start
 * while the driver stays loaded, as PnP may stop and start the device
 * again in the same boot.
 */
static BOOLEAN IommuMayEnable(VOID)
{
    static BOOLEAN onceThisBoot = FALSE;
    if (onceThisBoot) return TRUE;

    WDFKEY key = NULL;
    BOOLEAN enable = TRUE;
    if (!NT_SUCCESS(WdfDriverOpenParametersRegistryKey(WdfGetDriver(), KEY_READ | KEY_WRITE, WDF_NO_OBJECT_ATTRIBUTES,
                                                       &key))) {
        return FALSE;
    }
    DECLARE_CONST_UNICODE_STRING(enableName, L"Enable");
    DECLARE_CONST_UNICODE_STRING(onceName, L"EnableOnce");
    ULONG value = 0u;
    if (NT_SUCCESS(WdfRegistryQueryULong(key, &enableName, &value))) enable = value != 0u;
    if (!enable && NT_SUCCESS(WdfRegistryQueryULong(key, &onceName, &value)) && value != 0u) {
        if (NT_SUCCESS(WdfRegistryAssignULong(key, &onceName, 0u)) &&
            NT_SUCCESS(ZwFlushKey(WdfRegistryWdmGetHandle(key)))) {
            enable = TRUE;
            onceThisBoot = TRUE;
        }
    }
    WdfRegistryClose(key);
    return enable;
}

static EVT_WDF_DEVICE_PREPARE_HARDWARE IommuPrepare;
static EVT_WDF_DEVICE_RELEASE_HARDWARE IommuRelease;

static NTSTATUS IommuPrepare(_In_ WDFDEVICE Device, _In_ WDFCMRESLIST Raw, _In_ WDFCMRESLIST Translated)
{
    UNREFERENCED_PARAMETER(Raw);
    IOMMU_DEVICE *d = IommuDev(Device);
    PCM_PARTIAL_RESOURCE_DESCRIPTOR mem = SunxiResource(Translated, CmResourceTypeMemory, 0, 0);
    if (!mem || mem->u.Memory.Length < IOMMU_INSTANCES * IOMMU_INSTANCE_BYTES) return STATUS_DEVICE_CONFIGURATION_ERROR;
    d->Regs = (PUCHAR)MmMapIoSpaceEx(mem->u.Memory.Start, mem->u.Memory.Length, PAGE_READWRITE | PAGE_NOCACHE);
    if (!d->Regs) return STATUS_INSUFFICIENT_RESOURCES;
    d->RegBytes = mem->u.Memory.Length;

    d->Version = Rd(d, 0u, R_VERSION) & 0xFFu;
    if (d->Version < MIN_VERSION || (Rd(d, 1u, R_VERSION) & 0xFFu) != d->Version) {
        TraceLoggingWrite(SunxiTrace, "SunxiIommuUnsupported", TraceLoggingHexUInt32(d->Version, "Version"));
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    if (!IommuMayEnable()) {
        /* Started, hardware untouched: the interface answers STATUS_DEVICE_NOT_READY. */
        TraceLoggingWrite(SunxiTrace, "SunxiIommuLeftOff", TraceLoggingHexUInt32(d->Version, "Version"));
        return STATUS_SUCCESS;
    }

    /* The L1 table must be 16 KiB aligned: 16 KiB that do not cross a 16 KiB boundary are. */
    d->L1 = (volatile ULONG *)AllocUncached(L1_BYTES, L1_BYTES, &d->L1Pa);
    const ULONG bitmapBytes = ((IOVA_PAGES + 31u) / 32u) * 4u;
    d->IovaBits = (PULONG)ExAllocatePool2(POOL_FLAG_NON_PAGED, bitmapBytes, 'mmoI');
    if (!d->L1 || !d->IovaBits || (d->L1Pa & (L1_BYTES - 1u))) {
        IommuFreeTables(d);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    RtlInitializeBitMap(&d->IovaMap, d->IovaBits, IOVA_PAGES);
    RtlClearAllBits(&d->IovaMap);

    /*
     * The interrupts are connected only after this: no lock. Every master
     * of the instance is explicitly bypassed before it is enabled. The reset
     * value found so far is bypass for all six (BypassBits 0x3F), but one
     * that is not would go through the empty page table. All of them sit in
     * powered domains (VE_DEC, DE_SYS); the BSP writes them too.
     */
    ULONG byp = 0u;
    for (ULONG m = 0u; m < IOMMU_MASTERS_PER_INSTANCE; ++m) {
        byp |= (Rd(d, IOMMU_USED_INSTANCE, MIC(m, MIC_BYP)) & 1u) << m;
        Wr(d, IOMMU_USED_INSTANCE, MIC(m, MIC_INT_ENABLE), 0u);
        Wr(d, IOMMU_USED_INSTANCE, MIC(m, MIC_BYP), 1u);
    }
    TraceLoggingWrite(SunxiTrace, "SunxiIommuBypassAtStart", TraceLoggingHexUInt32(byp, "BypassBits"));
    WrUsed(d, R_TTB, (ULONG)(d->L1Pa >> 14));
    WrUsed(d, R_TLB_PREFETCH, TLB_PREFETCH_DEFAULT);
    WrUsed(d, R_TLB_IVLD_MODE_SEL, 1u);         /* range invalidation */
    WrUsed(d, R_PC_IVLD_MODE_SEL, 1u);
    WrUsed(d, R_INT_ENABLE, INT_L1PG | INT_L2PG);
    FlushAllLocked(d);
    WrUsed(d, R_AUTO_GATING, AUTO_GATING_DEFAULT);
    WrUsed(d, R_ENABLE, 1u);
    d->Enabled = TRUE;
    const ULONG en0 = Rd(d, 0u, R_ENABLE), en1 = Rd(d, 1u, R_ENABLE);

    TraceLoggingWrite(SunxiTrace, "SunxiIommuStart",
        TraceLoggingHexUInt32(d->Version, "Version"),
        TraceLoggingHexUInt64(d->L1Pa, "L1"),
        TraceLoggingUInt32(en0, "Enable0"),
        TraceLoggingUInt32(en1, "Enable1"));
    if (en1 != 1u) {
        IommuStop(d);
        IommuFreeTables(d);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    d->Active = TRUE;
    return STATUS_SUCCESS;
}

static NTSTATUS IommuRelease(_In_ WDFDEVICE Device, _In_ WDFCMRESLIST Translated)
{
    UNREFERENCED_PARAMETER(Translated);
    IOMMU_DEVICE *d = IommuDev(Device);
    IommuStop(d);
    IommuFreeTables(d);
    if (d->Regs) {
        MmUnmapIoSpace(d->Regs, d->RegBytes);
        d->Regs = NULL;
    }
    return STATUS_SUCCESS;
}

static EVT_WDF_DRIVER_DEVICE_ADD IommuAdd;
static EVT_WDF_DRIVER_UNLOAD IommuUnload;

static NTSTATUS IommuAdd(_In_ WDFDRIVER Driver, _Inout_ PWDFDEVICE_INIT Init)
{
    UNREFERENCED_PARAMETER(Driver);
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = IommuPrepare;
    pnp.EvtDeviceReleaseHardware = IommuRelease;
    WdfDeviceInitSetPnpPowerEventCallbacks(Init, &pnp);

    WDF_OBJECT_ATTRIBUTES attr;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, IOMMU_DEVICE);
    WDFDEVICE device = NULL;
    NTSTATUS status = WdfDeviceCreate(&Init, &attr, &device);
    if (!NT_SUCCESS(status)) return status;

    IOMMU_DEVICE *d = IommuDev(device);
    RtlZeroMemory(d, sizeof(*d));
    d->Device = device;
    ExInitializeFastMutex(&d->MapLock);
    KeInitializeMutex(&d->Inst0Lock, 0);
    WDF_OBJECT_ATTRIBUTES lockAttr;
    WDF_OBJECT_ATTRIBUTES_INIT(&lockAttr);
    lockAttr.ParentObject = device;
    status = WdfSpinLockCreate(&lockAttr, &d->IntLock);
    if (!NT_SUCCESS(status)) return status;

    for (ULONG i = 0u; i < IOMMU_INSTANCES; ++i) {
        WDF_INTERRUPT_CONFIG icfg;
        WDF_INTERRUPT_CONFIG_INIT(&icfg, IommuIsr, IommuDpc);
        icfg.SpinLock = d->IntLock;
        status = WdfInterruptCreate(device, &icfg, WDF_NO_OBJECT_ATTRIBUTES, &d->Interrupt[i]);
        if (!NT_SUCCESS(status)) return status;
    }

    SUNXI_IOMMU_INTERFACE iface;
    RtlZeroMemory(&iface, sizeof(iface));
    iface.Header.Size = sizeof(iface);
    iface.Header.Version = SUNXI_IOMMU_INTERFACE_VERSION;
    iface.Header.Context = d;
    iface.Header.InterfaceReference = WdfDeviceInterfaceReferenceNoOp;
    iface.Header.InterfaceDereference = WdfDeviceInterfaceDereferenceNoOp;
    iface.MapPages = IfMapPages;
    iface.Unmap = IfUnmap;
    iface.MapIdentity = IfMapIdentity;
    iface.SetTranslation = IfSetTranslation;
    WDF_QUERY_INTERFACE_CONFIG qiCfg;
    WDF_QUERY_INTERFACE_CONFIG_INIT(&qiCfg, (PINTERFACE)&iface, &GUID_SUNXI_IOMMU_INTERFACE, NULL);
    status = WdfDeviceAddQueryInterface(device, &qiCfg);
    if (!NT_SUCCESS(status)) return status;

    return WdfDeviceCreateDeviceInterface(device, &GUID_SUNXI_IOMMU_INTERFACE, NULL);
}

static VOID IommuUnload(_In_ WDFDRIVER Driver)
{
    UNREFERENCED_PARAMETER(Driver);
    SunxiLogUnregister();
}

DRIVER_INITIALIZE DriverEntry;
NTSTATUS DriverEntry(_In_ PDRIVER_OBJECT DriverObject, _In_ PUNICODE_STRING RegistryPath)
{
    NTSTATUS status = SunxiLogRegister();
    if (!NT_SUCCESS(status)) return status;

    WDF_DRIVER_CONFIG cfg;
    WDF_DRIVER_CONFIG_INIT(&cfg, IommuAdd);
    cfg.EvtDriverUnload = IommuUnload;
    status = WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &cfg, WDF_NO_HANDLE);
    if (!NT_SUCCESS(status)) SunxiLogUnregister();
    return status;
}

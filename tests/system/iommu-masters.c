/* SPDX-License-Identifier: GPL-2.0-or-later */
/* The Python launcher supplies the public constants and production C routines. */
#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "iommu-defs.inc"

typedef uint32_t ULONG;
typedef uint64_t ULONGLONG, PFN_NUMBER;
typedef int BOOLEAN, NTSTATUS;
typedef void VOID, *PVOID;
#define TRUE 1
#define FALSE 0
#define PASSIVE_LEVEL 0
#define PAGE_SHIFT 12
#define STATUS_SUCCESS 0
#define STATUS_DEVICE_CONFIGURATION_ERROR (-1)
#define STATUS_DEVICE_HARDWARE_ERROR (-2)
#define STATUS_DEVICE_NOT_READY (-3)
#define STATUS_INVALID_PARAMETER (-4)
#define STATUS_INVALID_ADDRESS (-5)
#define STATUS_INSUFFICIENT_RESOURCES (-6)
#define STATUS_NOT_SUPPORTED (-7)
#define STATUS_INVALID_DEVICE_STATE (-8)
#define NT_SUCCESS(s) ((s) >= 0)
#define _In_
#define _Out_
#define _In_reads_(n)
#define TraceLoggingWrite(provider, name, ...) ((void)(__VA_ARGS__))
#define TraceLoggingBoolean(value, name) ((void)(value))
#define TraceLoggingUInt32(value, name) ((void)(value))
#define TraceLoggingHexUInt32(value, name) ((void)(value))
#define TraceLoggingNTStatus(value, name) ((void)(value))
#define KeMemoryBarrier() ((void)0)
#define KeGetCurrentIrql() irql

typedef struct {
    BOOLEAN Active, Enabled, Enabled0;
    ULONG Inst0State, Inst0BypassFound, TranslatedMasters;
    ULONGLONG L1Pa;
    volatile ULONG *L1, *L2[L1_ENTRIES];
    ULONG L2Tables;
    unsigned char *Regs;
    int Inst0Lock, Interrupt[2], MapLock, IovaMap;
} IOMMU_DEVICE;

static IOMMU_DEVICE dev;
static pthread_mutex_t gate = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t regsLock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t mapLock = PTHREAD_MUTEX_INITIALIZER;
static _Thread_local int regsHeld, gateHeld, irql;
static _Thread_local unsigned current = UINT32_MAX;
static unsigned policy, decisions, stopping;

static void acquire(pthread_mutex_t *lock, int *flag) {
    assert(!*flag && !pthread_mutex_lock(lock));
    *flag = 1;
}
static void release(pthread_mutex_t *lock, int *flag) {
    assert(*flag);
    *flag = 0;
    assert(!pthread_mutex_unlock(lock));
}
#define KeWaitForSingleObject(p, ...) acquire(&gate, &gateHeld)
#define KeReleaseMutex(p, ...) release(&gate, &gateHeld)
#define WdfInterruptAcquireLock(i) (assert(&(i) == &dev.Interrupt[0]), acquire(&regsLock, &regsHeld))
#define WdfInterruptReleaseLock(i) (assert(&(i) == &dev.Interrupt[0]), release(&regsLock, &regsHeld))
#define ExAcquireFastMutex(p) assert(!pthread_mutex_lock(&mapLock))
#define ExReleaseFastMutex(p) assert(!pthread_mutex_unlock(&mapLock))

static ULONG Instance0OptIn(void) {
    assert(gateHeld && !regsHeld);
    ++decisions;
    return policy;
}

/* Record the cache command stream, including delays, not just final zeros. */
typedef struct { ULONG inst, off, value; } Write;
static Write events[256];
static unsigned recording, count, writes, on, off, flush[2], micro[12];
static ULONG regs[2][0x1000 / 4];
static ULONG dropReg, dropValue;
static void record(ULONG inst, ULONG offset, ULONG value) {
    if (!recording) return;
    assert(count < sizeof(events) / sizeof(events[0]));
    events[count++] = (Write){inst, offset, value};
}
static void KeStallExecutionProcessor(ULONG us) {
    assert(regsHeld && us == 10);
    record(UINT32_MAX, UINT32_MAX, us);
}
static void check(ULONG inst, ULONG offset) {
    assert((regsHeld || stopping) && inst < 2 && !(offset % 4) && offset < sizeof(regs[0]));
    if (offset >= 0x400) {
        ULONG master = (offset - 0x400) / 0x200 + 6 * inst;
        assert(master < 12);
        /* Instance 0 touches only the caller's powered micro-TLB and USB.
         * Shutdown cannot assume any instance-0 master is still powered. */
        if (!inst) assert(!stopping && gateHeld && (master == current || master == 0));
        else if (!stopping) assert(master == current);
    }
}
static ULONG Rd(IOMMU_DEVICE *d, ULONG inst, ULONG offset) {
    assert(d == &dev);
    check(inst, offset);
    return regs[inst][offset / 4];
}
static void Wr(IOMMU_DEVICE *d, ULONG inst, ULONG offset, ULONG v) {
    assert(d == &dev);
    check(inst, offset);
    ++writes;
    record(inst, offset, v);
    if (!inst && dropReg == offset && dropValue == v) return;
    if (!inst && offset == R_ENABLE && v) {
        assert(!d->Enabled0 && !(d->TranslatedMasters & IOMMU_INSTANCE0_MASTERS));
        assert(regs[0][MIC(0, MIC_BYP) / 4] == 1);
        assert(regs[0][R_TTB / 4] == d->L1Pa >> 14);
        assert(regs[0][R_INT_ENABLE / 4] == (INT_L1PG | INT_L2PG));
        assert(flush[0] > on);
        ++on;
    }
    if (!inst && offset == R_ENABLE && !v && regs[0][R_ENABLE / 4]) {
        if (!stopping) assert(!(d->TranslatedMasters & IOMMU_INSTANCE0_MASTERS & ~(1u << current)));
        ++off;
    }
    if (offset == R_TLB_FLUSH_ENABLE && v == 3) ++flush[inst];
    if (offset >= 0x400 && (offset - 0x400) % 0x200 == MIC_TLB_FLUSH_ENABLE) {
        assert(v == 1);
        ++micro[(offset - 0x400) / 0x200 + 6 * inst];
    }
    regs[inst][offset / 4] = v;
}

/* Small deterministic backing for the real L2For / map / unmap helpers. */
static ULONG l1[L1_ENTRIES], tables[4][L2_ENTRIES];
static unsigned allocated, firstPage, reserved;
static PVOID AllocUncached(size_t bytes, ULONGLONG boundary, ULONGLONG *pa) {
    assert(bytes == L2_BYTES && !boundary && allocated < 4);
    *pa = 0x100100000ull + allocated * L2_BYTES;
    return tables[allocated++];
}
static ULONG RtlFindClearBitsAndSet(int *map, ULONG pages, ULONG hint) {
    assert(map == &dev.IovaMap && !hint && !reserved && firstPage + pages < IOVA_PAGES);
    reserved = pages;
    return firstPage;
}
static void RtlClearBits(int *map, ULONG start, ULONG pages) {
    assert(map == &dev.IovaMap && firstPage == start && pages == reserved);
    reserved = 0;
}

#include "iommu-driver.inc"

static void reset(unsigned selected) {
    memset(&dev, 0, sizeof(dev));
    memset(l1, 0, sizeof(l1));
    memset(tables, 0, sizeof(tables));
    memset(regs, 0, sizeof(regs));
    memset(flush, 0, sizeof(flush));
    memset(micro, 0, sizeof(micro));
    count = recording = writes = on = off = decisions = stopping = 0;
    allocated = reserved = firstPage = 0;
    dropReg = UINT32_MAX;
    dev.Enabled = dev.Active = TRUE;
    dev.Regs = (unsigned char *)regs;
    dev.L1 = l1;
    dev.L1Pa = 0x100004000ull;
    policy = selected;
    regs[1][R_ENABLE / 4] = 1;
    for (int i = 0; i < 2; ++i)
        for (int m = 0; m < 6; ++m) regs[i][MIC(m, MIC_BYP) / 4] = 1;
}
static NTSTATUS set(ULONG master, BOOLEAN translate) {
    current = master;
    NTSTATUS status = IfSetTranslation(&dev, master, translate);
    current = UINT32_MAX;
    assert(!gateHeld && !regsHeld);
    return status;
}
static void expectMask(ULONG mask) {
    assert(dev.TranslatedMasters == mask);
    int active = !!(mask & IOMMU_INSTANCE0_MASTERS);
    assert(dev.Enabled0 == active && regs[0][R_ENABLE / 4] == (ULONG)active);
    assert(regs[0][MIC(0, MIC_BYP) / 4] == 1);
    assert(regs[1][R_ENABLE / 4] == 1);
    for (unsigned m = 1; m <= 3; ++m) {
        unsigned used = (mask >> m) & 1u;
        assert(regs[0][MIC(m, MIC_BYP) / 4] == !used);
        assert(regs[0][MIC(m, MIC_INT_ENABLE) / 4] == used);
    }
}
static void step(ULONG m, BOOLEAN enable, ULONG expected) {
    assert(set(m, enable) == STATUS_SUCCESS);
    expectMask(expected);
}
enum { CSI = SUNXI_IOMMU_MASTER_CSI, ENC = SUNXI_IOMMU_MASTER_VE_ENC,
       ISP = SUNXI_IOMMU_MASTER_ISP, DE = SUNXI_IOMMU_MASTER_DE0 };

static void checkOrders(void) {
    for (unsigned first = 0; first < 2; ++first) {
        for (unsigned last = 0; last < 2; ++last) {
            reset(IOMMU_INST0_DEFAULT);
            step(DE, TRUE, 0x100);
            step(first ? ENC : CSI, TRUE, first ? 0x108 : 0x102);
            step(first ? CSI : ENC, TRUE, 0x10a);
            assert(on == 1 && !off && decisions == 1 && flush[0] == 1);
            // SetTranslation is idempotent per master, not a nested acquire.
            unsigned before = writes;
            step(CSI, TRUE, 0x10a);
            step(ENC, TRUE, 0x10a);
            assert(writes == before);
            step(last ? CSI : ENC, FALSE, last ? 0x108 : 0x102);
            assert(!off);
            step(last ? ENC : CSI, FALSE, 0x100);
            assert(on == 1 && off == 1 && micro[CSI] == 2 && micro[ENC] == 2);
            before = writes;
            step(CSI, FALSE, 0x100);
            step(ENC, FALSE, 0x100);
            assert(before == writes && !micro[ISP] && !micro[0]);
            step(DE, FALSE, 0);
        }
    }
}

static void checkPolicyAndBypass(void) {
    reset(IOMMU_INST0_REFUSED);
    assert(set(CSI, TRUE) == STATUS_NOT_SUPPORTED && !writes);
    assert(set(ISP, TRUE) == STATUS_NOT_SUPPORTED && !writes);
    policy = IOMMU_INST0_ALLOWED; /* cached policy for this device */
    assert(set(ENC, TRUE) == STATUS_NOT_SUPPORTED && decisions == 1 && !writes);
    reset(IOMMU_INST0_DEFAULT);
    for (unsigned i = 0; i <= 12; ++i)
        if (i == 0 || i == 4 || i == 5 || i == 12)
            assert(set(i, TRUE) == STATUS_INVALID_PARAMETER);
    irql = 2;
    assert(set(CSI, TRUE) == STATUS_INVALID_DEVICE_STATE);
    irql = 0;
    step(ISP, TRUE, 4);
    step(ISP, FALSE, 0);
    step(CSI, TRUE, 2);
    dropReg = MIC(ENC, MIC_BYP);
    dropValue = 0;
    assert(set(ENC, TRUE) == STATUS_DEVICE_HARDWARE_ERROR);
    expectMask(2);
    dropReg = UINT32_MAX;
    step(ENC, TRUE, 10);

    dropReg = MIC(CSI, MIC_BYP);
    dropValue = 1;
    assert(set(CSI, FALSE) == STATUS_DEVICE_HARDWARE_ERROR);
    expectMask(10); /* peer active: cannot bypass the whole instance */
    dropReg = UINT32_MAX;
    step(ENC, FALSE, 2);
    dropReg = MIC(CSI, MIC_BYP);
    assert(set(CSI, FALSE) == STATUS_SUCCESS); /* last owner: global fallback */
    assert(!dev.Enabled0 && !dev.TranslatedMasters && !regs[0][R_ENABLE / 4]);

    reset(IOMMU_INST0_ALLOWED);
    step(ISP, TRUE, 4);
    step(ENC, TRUE, 12);
    step(CSI, TRUE, 14);
    step(ISP, FALSE, 10);
    step(CSI, FALSE, 8);
    dropReg = R_ENABLE;
    dropValue = 0;
    assert(set(ENC, FALSE) == STATUS_DEVICE_HARDWARE_ERROR);
    assert(dev.Enabled0 && dev.TranslatedMasters == 8);
    dropReg = UINT32_MAX;
    step(ENC, FALSE, 0);

    reset(IOMMU_INST0_DEFAULT);
    step(CSI, TRUE, 2);
    step(DE, TRUE, 0x102);
    stopping = TRUE;
    IommuStop(&dev);
    stopping = FALSE;
    assert(!dev.Active && !dev.Enabled && !dev.Enabled0 && !dev.TranslatedMasters);
    assert(regs[1][MIC(2, MIC_BYP) / 4] == 1);
    assert(set(CSI, TRUE) == STATUS_DEVICE_NOT_READY);
}

static void beginLog(void) {
    count = 0;
    recording = 1;
}
static void expectRange(unsigned inst, unsigned pos, ULONGLONG start, ULONGLONG end) {
    const Write expected[] = {
        {inst, R_TLB_IVLD_START, start / 4096},
        {inst, R_TLB_IVLD_END, (end + 4095) / 4096},
        {inst, R_TLB_IVLD_ENABLE, 1}, {UINT32_MAX, UINT32_MAX, 10},
        {inst, R_TLB_IVLD_ENABLE, 0},
        {inst, R_PC_IVLD_START, start / 4194304},
        {inst, R_PC_IVLD_END, (end + 4194303) / 4194304},
        {inst, R_PC_IVLD_ENABLE, 1}, {UINT32_MAX, UINT32_MAX, 10},
        {inst, R_PC_IVLD_ENABLE, 0}
    };
    for (unsigned i = 0; i < sizeof(expected) / sizeof(expected[0]); ++i) {
        assert(pos + i < count);
        Write w = events[pos + i];
        assert(w.inst == expected[i].inst && w.off == expected[i].off && w.value == expected[i].value);
    }
}
static void expectInvalidation(ULONGLONG start, ULONGLONG end, int both) {
    recording = 0;
    assert(count == (both ? 20u : 10u));
    expectRange(1, 0, start, end);
    if (both) expectRange(0, 10, start, end);
}
static void checkTranslationCaches(void) {
    reset(IOMMU_INST0_DEFAULT);
    LockRegs(&dev);
    FlushAllLocked(&dev);
    UnlockRegs(&dev);
    assert(flush[1] == 1 && !flush[0]);
    step(DE, TRUE, 0x100);
    beginLog();
    Invalidate(&dev, 0x3ff123, 0x400001);
    expectInvalidation(0x3ff123, 0x400001, 0);
    step(ENC, TRUE, 0x108);
    step(CSI, TRUE, 0x10a);
    PFN_NUMBER pages[] = { 0x140001, 0x320002 };
    firstPage = (0x3ff000u - SUNXI_IOMMU_IOVA_BASE) >> 12;
    ULONG iova = 0;
    beginLog();
    assert(IfMapPages(&dev, pages, 2, SUNXI_IOMMU_READ, &iova) == STATUS_SUCCESS);
    assert(iova == 0x3ff000u && reserved == 3 && dev.L2Tables == 2);
    assert(dev.L2[0][1023] == (0x40001100u | PTE_READ | PTE_VALID));
    assert(dev.L2[1][0] == (0x20002300u | PTE_READ | PTE_VALID));
    assert(!dev.L2[1][1]); /* guard page */
    expectInvalidation(iova, 0x401000, 1);
    step(ENC, FALSE, 0x102);
    beginLog();
    IfUnmap(&dev, iova, 2);
    assert(!dev.L2[0][1023] && !dev.L2[1][0] && !reserved);
    expectInvalidation(iova, 0x401000, 1);
    beginLog();
    assert(IfMapIdentity(&dev, 0xfffff001ull, 4095) == STATUS_SUCCESS);
    expectInvalidation(0xfffff000ull, 0x100000000ull, 1);
    beginLog();
    assert(IfMapIdentity(&dev, 0xfffff001ull, 4095) == STATUS_SUCCESS);
    assert(!count);
    recording = 0;
    step(CSI, FALSE, 0x100);
    beginLog();
    Invalidate(&dev, 0x200000, 0x400000);
    expectInvalidation(0x200000, 0x400000, 0);
    assert(flush[0] == 1 && flush[1] == 1);
}

static pthread_barrier_t barrier;
static void rendezvous(void) {
    const int rc = pthread_barrier_wait(&barrier);
    assert(rc == 0 || rc == PTHREAD_BARRIER_SERIAL_THREAD);
}
enum { ROUNDS = 256 };
static void *toggle(void *arg) {
    const unsigned m = *(const unsigned *)arg;
    for (int i = 0; i < ROUNDS; ++i) {
        rendezvous(); /* both start together */
        assert(!set(m, TRUE));
        rendezvous();
        if (m == CSI) {
            expectMask(0x10a);
            Invalidate(&dev, 0x2ff000, 0x300000);
        }
        rendezvous(); /* neither releases before both are on */
        assert(!set(m, FALSE));
        rendezvous();
        if (m == ENC) expectMask(0x100);
    }
    return NULL;
}
static void stress(void) {
    reset(IOMMU_INST0_DEFAULT);
    step(DE, TRUE, 0x100);
    pthread_t t[2];
    unsigned m[] = { CSI, ENC };
    assert(!pthread_barrier_init(&barrier, NULL, 2));
    for (unsigned i = 0; i < 2; ++i) assert(!pthread_create(&t[i], NULL, toggle, &m[i]));
    for (unsigned i = 0; i < 2; ++i) assert(!pthread_join(t[i], NULL));
    assert(!pthread_barrier_destroy(&barrier));
    assert(on == ROUNDS && off == ROUNDS && decisions == 1 && flush[0] == ROUNDS);
    assert(micro[CSI] == ROUNDS * 2 && micro[ENC] == ROUNDS * 2);
    expectMask(0x100);
}

int main(void) {
    checkOrders();
    checkPolicyAndBypass();
    checkTranslationCaches();
    stress();
    puts("PASS: CSI/VE2 ownership, bypass rollback, TLB/PTW ranges and 256 concurrent cycles");
    return 0;
}

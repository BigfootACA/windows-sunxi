/* SPDX-License-Identifier: GPL-2.0-or-later */
// Exercise the same D-state transitions, reset and table construction as
// the miniport. Only register side effects, ACPI and OS locking are mocked.
#include <assert.h>
#include <string.h>
#include <stdio.h>
#include "../vip_v83.h"
#include "../vip_nbg.h"

typedef uint32_t ULONG;
typedef int NTSTATUS;
typedef bool BOOLEAN;
#define TRUE true
#define FALSE false
#define STATUS_SUCCESS 0
#define STATUS_DEVICE_NOT_READY (-1)
#define STATUS_DEVICE_CONFIGURATION_ERROR (-2)
#define STATUS_IO_DEVICE_ERROR (-3)
#define STATUS_CONFLICTING_ADDRESSES (-4)
#define NT_SUCCESS(s) ((s) >= 0)
#define KeMemoryBarrier() ((void)0)
#define RtlZeroMemory(p,n) memset((p),0,(n))
#define InterlockedExchange(p,v) (*(p)=(v))

typedef struct Mock {
    uint32_t regs[1024];
    unsigned reads, writes, resets, checks;
    uint32_t cid, rate;
    bool stuck, badEnable, failSync, absent, removeOnHandoff, replaceOnReset;
} Mock;

typedef struct NPU_ADAPTER {
    Mock *Regs;
    void *Pdo;
    uint8_t *Buffer, *Graph;
    struct { uint64_t QuadPart; } BusAddress, GraphAddress;
    SUNXI_NPU_CHIP_INFO ChipInfo;
    VIP_NBG_INFO GraphInfo;
    bool GraphResume;
    VIP_NBG_IMAGE *GraphImage;
    VIP_COEFF_CACHE Coefficients;
    ULONG VerifiedDepths[5], HandoffHz;
    ULONG PendingMask, LastIrqStatus;
    BOOLEAN DmaOutstanding, NnInitialized, Removed, Started, Faulted, V83;
} NPU_ADAPTER;

static uint32_t Read(void *ctx, uint32_t off)
{
    Mock *m = ctx;
    assert(!(off & 3) && off < sizeof(m->regs));
    ++m->reads;
    return m->regs[off/4];
}
static void Write(void *ctx, uint32_t off, uint32_t value)
{
    Mock *m = ctx;
    assert(!(off & 3) && off < sizeof(m->regs));
    ++m->writes;
    if (off == VIP_REG_RESET_CONTROL && value == 1) {
        ++m->resets;
        if (m->replaceOnReset) m->regs[VIP_REG_CHIP_REV/4] = 0x9203;
        if (!m->stuck) {
            m->regs[VIP_REG_MMU_SEC_CTRL/4] = 0;
            m->regs[VIP_REG_HI_IDLE/4] = 0x7fffffffu;
        }
    }
    if (off == VIP_REG_MMU_SEC_CTRL && m->badEnable) return;
    m->regs[off/4] = value;
}
static void Delay(void *ctx, uint32_t us) { assert(ctx && us && us <= 50); }
static SUNXI_NPU_HW_IO MakeNpuIo(NPU_ADAPTER *a)
{
    SUNXI_NPU_HW_IO io = {a->Regs, Read, Write, Delay};
    return io;
}
static bool NpuAllIdle(NPU_ADAPTER *a, const SUNXI_NPU_HW_IO *io)
{
    assert(a->V83);
    return Vip83Idle(io);
}
static bool NpuDisarm(NPU_ADAPTER *a)
{
    a->PendingMask = 0;
    Write(a->Regs, VIP_REG_INTR_ENBL, 0);
    return true;
}
static NTSTATUS NpuSynchronize(NPU_ADAPTER *a, bool (*cb)(NPU_ADAPTER *), NPU_ADAPTER *ctx)
{
    return !a->Regs->failSync && cb(ctx) ? STATUS_SUCCESS : STATUS_DEVICE_NOT_READY;
}
static NTSTATUS NpuCheckHandoff(void *pdo, ULONG *cid, ULONG *hz)
{
    NPU_ADAPTER *a = pdo;
    Mock *m = a->Regs;
    ++m->checks;
    if (m->absent) return STATUS_DEVICE_NOT_READY;
    if (m->removeOnHandoff) a->Removed = true;
    *cid = m->cid;
    *hz = m->rate;
    return STATUS_SUCCESS;
}
#include "../npu_power.inl"

static uint32_t buffer[(VIP_ARENA_BYTES + 4096u)/4];
static uint8_t graph[VIP_NBG_GRAPH_BYTES];
static void ClearState(const NPU_ADAPTER *a)
{
    assert(!a->GraphInfo.CommandBytes && !a->Coefficients.Count && !a->NnInitialized);
    for (unsigned i = 0; i < 5; ++i) assert(!a->VerifiedDepths[i]);
    assert(!a->PendingMask && !a->LastIrqStatus);
}
static void VerifyMappings(const NPU_ADAPTER *a)
{
    assert(a->Started && !a->Faulted && !a->DmaOutstanding && a->V83);
    const uint32_t *pt = buffer + VIP_STLB_OFFSET/4;
    assert(buffer[1] == (a->BusAddress.QuadPart + VIP_STLB_OFFSET + 1));
    assert(pt[0] == (a->BusAddress.QuadPart + VIP_CMD_OFFSET + 3));
    assert(pt[(VIP_OUT_OFFSET - VIP_CMD_OFFSET)/4096] == (a->BusAddress.QuadPart + VIP_OUT_OFFSET + 7));
    const uint32_t first = (VIP_NBG_GRAPH_VA - VIP_CMD_VA)/4096;
    assert(pt[first] == a->GraphAddress.QuadPart + 3);
    assert(pt[first+VIP_NBG_OUTPUT/4096] == a->GraphAddress.QuadPart + VIP_NBG_OUTPUT + 7);
    assert(pt[first+VIP_NBG_SNAPSHOT/4096] == 2);
    assert(buffer[VIP_ARENA_BYTES/4] == 0xfe01dc23u && graph[VIP_NBG_INPUT] == 0x71);
}

int main(void)
{
    Mock m = {0};
    NPU_ADAPTER a = {0};
    a.Regs = &m;
    a.Pdo = &a;
    a.Buffer = (uint8_t *)buffer;
    a.Graph = graph;
    a.BusAddress.QuadPart = 0x70000000;
    a.GraphAddress.QuadPart = 0x72000000;
    a.HandoffHz = m.rate = 240000000;
    m.regs[VIP_REG_CHIP_ID/4] = 0x9000;
    m.regs[VIP_REG_CHIP_REV/4] = 0x9202;
    m.regs[VIP_REG_CHIP_CUSTOMER_ID/4] = m.cid = 0x1000003b;
    m.regs[VIP_REG_HI_IDLE/4] = 0x7fffffffu;
    buffer[VIP_ARENA_BYTES/4] = 0xfe01dc23u;
    graph[VIP_NBG_INPUT] = 0x71;
    SUNXI_NPU_HW_IO io = MakeNpuIo(&a);
    SunxiNpuHwProbe(&io, &a.ChipInfo);
    assert(NpuChangePower(&a, true) == STATUS_SUCCESS);
    VerifyMappings(&a);
    for (unsigned i = 0; i < 1000; ++i) {
        a.GraphInfo.CommandBytes = 512;
        a.Coefficients.Count = 128;
        memset(a.VerifiedDepths, 0xff, sizeof(a.VerifiedDepths));
        a.NnInitialized = true;
        a.PendingMask = 8;
        a.LastIrqStatus = 4;
        const unsigned checks = m.checks, resets = m.resets;
        assert(NpuChangePower(&a, true) == STATUS_SUCCESS && m.checks == checks && m.resets == resets);
        assert(NpuChangePower(&a, false) == STATUS_SUCCESS && !a.Started);
        ClearState(&a);
        unsigned writes = m.writes;
        assert(NpuChangePower(&a, false) == STATUS_SUCCESS && m.writes == writes);
        memset(a.Buffer, 0xcc, VIP_ARENA_BYTES);
        assert(NpuChangePower(&a, true) == STATUS_SUCCESS && m.checks == checks+1);
        assert(m.resets == resets+3);
        ClearState(&a);
        VerifyMappings(&a);
    }
    puts("PASS 1000 D3/D0 cycles, idempotent callbacks, cache invalidation, private MMU and VidMm preservation");

    // An incomplete idle indication or outstanding DMA cannot authorize
    // recycling even if software thought the previous command was done.
    m.stuck = true;
    m.regs[VIP_REG_HI_IDLE/4] = 1;
    assert(NpuChangePower(&a, false) == STATUS_IO_DEVICE_ERROR);
    assert(a.Faulted && a.Started && a.DmaOutstanding);
    const unsigned checks = m.checks;
    assert(NpuChangePower(&a, true) == STATUS_IO_DEVICE_ERROR && m.checks == checks + 1);
    assert(a.Faulted && a.DmaOutstanding);
    m.stuck = false;
    assert(NpuChangePower(&a, true) == STATUS_SUCCESS);
    VerifyMappings(&a);
    a.DmaOutstanding = true;
    m.failSync = true;
    assert(NpuChangePower(&a, false) == STATUS_DEVICE_NOT_READY && a.Faulted && a.DmaOutstanding);
    m.failSync = false;
    assert(NpuChangePower(&a, false) == STATUS_SUCCESS && !a.DmaOutstanding && !a.Started);

    m.absent = true;
    const unsigned access = m.reads + m.writes;
    assert(NpuChangePower(&a, true) == STATUS_DEVICE_NOT_READY && !a.Started);
    m.absent = false;
    ++m.cid;
    assert(NpuChangePower(&a, true) == STATUS_DEVICE_CONFIGURATION_ERROR);
    --m.cid;
    ++m.rate;
    assert(NpuChangePower(&a, true) == STATUS_DEVICE_CONFIGURATION_ERROR);
    --m.rate;
    assert(access == m.reads + m.writes && !a.Started);
    const unsigned beforeMismatch = m.writes;
    m.regs[VIP_REG_CHIP_REV/4] = 0x9203;
    assert(NpuChangePower(&a, true) == STATUS_DEVICE_CONFIGURATION_ERROR && !a.Started);
    assert(m.writes == beforeMismatch);
    m.regs[VIP_REG_CHIP_REV/4] = 0x9202;
    m.replaceOnReset = true;
    assert(NpuChangePower(&a, true) == STATUS_DEVICE_CONFIGURATION_ERROR && !a.Started);
    assert(!(m.regs[VIP_REG_MMU_SEC_CTRL/4] & 1u));
    m.replaceOnReset = false;
    m.regs[VIP_REG_CHIP_REV/4] = 0x9202;
    m.badEnable = true;
    assert(NpuChangePower(&a, true) == STATUS_IO_DEVICE_ERROR && !a.Started);
    m.badEnable = false;
    a.GraphAddress.QuadPart += 8;
    assert(NpuChangePower(&a, true) == STATUS_CONFLICTING_ADDRESSES && !a.Started);
    a.GraphAddress.QuadPart -= 8;
    assert(NpuChangePower(&a, true) == STATUS_SUCCESS);
    VerifyMappings(&a);

    assert(NpuChangePower(&a, false) == STATUS_SUCCESS);
    const unsigned writes = m.writes;
    m.removeOnHandoff = true;
    assert(NpuChangePower(&a, true) == STATUS_DEVICE_NOT_READY && a.Removed && !a.Started);
    assert(NpuChangePower(&a, true) == STATUS_DEVICE_NOT_READY);
    assert(NpuChangePower(&a, false) == STATUS_SUCCESS && m.writes == writes);
    puts("PASS failed D3 retry, stuck DMA, partial idle, ACPI change, MMU failure and surprise removal");
}

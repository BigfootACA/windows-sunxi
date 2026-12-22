/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "npu_hw.h"

typedef struct {
    uint32_t regs[0x200];
    bool resetCompletes;
    bool stuckMmu;
    unsigned resets;
} MOCK_NPU;

static uint32_t MockRead(void *ctx, uint32_t off)
{
    MOCK_NPU *m = (MOCK_NPU *)ctx;
    assert((off & 3u) == 0u && off / 4u < 0x200u);
    return m->regs[off / 4u];
}

static void MockWrite(void *ctx, uint32_t off, uint32_t val)
{
    MOCK_NPU *m = (MOCK_NPU *)ctx;
    assert((off & 3u) == 0u && off / 4u < 0x200u);
    if (off == VIP_REG_RESET_CONTROL && val == 1) {
        ++m->resets;
        if (!m->stuckMmu) m->regs[VIP_REG_MMU_SEC_CTRL / 4] = 0;
    }
    if (off == VIP_REG_HI_CLOCK_CONTROL && m->resetCompletes) val |= VIP_CLK_IDLE_MASK;
    m->regs[off / 4u] = val;
}

static void MockDelay(void *ctx, uint32_t us)
{
    assert(ctx && us && us <= 50u);
}

int main(void)
{
    MOCK_NPU m;
    memset(&m, 0, sizeof(m));
    m.regs[VIP_REG_CHIP_ID / 4u] = 0x8000u;
    m.regs[VIP_REG_CHIP_REV / 4u] = 0x6205u;
    m.regs[VIP_REG_HI_IDLE / 4u] = 0x7FFFFFFFu;
    m.regs[VIP_REG_AXI_STATUS / 4u] = 0x11u;
    m.regs[VIP_REG_MMU_STATUS / 4u] = 0x22u;
    m.regs[VIP_REG_MMU_SEC_CTRL / 4u] = 0x21u;

    SUNXI_NPU_HW_IO io = { &m, MockRead, MockWrite, MockDelay };
    SUNXI_NPU_CHIP_INFO ci;
    SunxiNpuHwProbe(&io, &ci);
    assert(ci.ChipId == 0x8000u && ci.ChipRev == 0x6205u);
    assert(SunxiNpuHwIsIdle(&io));

    SUNXI_NPU_FAULT_DIAG diag;
    m.regs[0x380 / 4] = 0x12345000;
    m.regs[0x660 / 4] = 0x42;
    assert(VIP_INTR_AXI_BUS_ERROR == 0x80000000u && VIP_INTR_MMU_EXCEPTION == 0x40000000u);
    SunxiNpuHwReadFaultDiag(&io, &diag);
    assert(diag.MmuExcepAddr == 0x12345000 && diag.FeStatus == 0x42);
    m.regs[0x384 / 4] = 0;
    SunxiNpuHwReadFaultDiag(&io, &diag);
    assert(diag.AxiStatus == 0x11u && diag.MmuStatus == 0u && diag.MmuExcepAddr == 0u);

    uint32_t buf[32];
    uint32_t bytes = SunxiNpuHwBuildPingCmdBuf(buf, 32u, 5u);
    assert(bytes == 16u);
    assert(buf[1] == (5u | (1u << 6)));
    assert(buf[2] == VIP_FE_OP_END);

    ci.CustomerId = 42;
    assert(SunxiNpuHwMatches(&ci, 42));
    assert(!SunxiNpuHwMatches(&ci, 43));
    assert(SunxiNpuHwEventComplete(5, 1u << 5));
    assert(!SunxiNpuHwEventComplete(5, 0));
    assert(!SunxiNpuHwEventComplete(5, 1u << 4));
    assert(!SunxiNpuHwEventComplete(5, (1u << 5) | VIP_INTR_MMU_EXCEPTION));
    assert(!SunxiNpuHwEventComplete(30, 1u << 30));

    uint64_t offset = 0;
    assert(SunxiNpuSegmentOffset(4096, 4096, 8191, 0, 1, &offset) && offset == 4095);
    assert(!SunxiNpuSegmentOffset(4096, 4096, 4095, 0, 1, &offset));
    assert(!SunxiNpuSegmentOffset(4096, 4096, 8191, 0, 2, &offset));
    assert(!SunxiNpuSegmentOffset(4096, 4096, UINT64_MAX, 0, 2, &offset));

    assert(SunxiNpuSegmentOffset(4096, 4096, 4128, 64, 32, &offset) && offset == 96);
    assert(!SunxiNpuSegmentOffset(4096, 4096, 4128, UINT64_MAX, 32, &offset));
    assert(!SunxiNpuSegmentOffset(4096, 4096, 8191, 1, 1, &offset));
    assert(!SunxiNpuHwSoftReset(&io));
    assert(m.regs[VIP_REG_RESET_CONTROL / 4u] == 1);
    m.resetCompletes = true;
    assert(SunxiNpuHwSoftReset(&io));
    m.regs[VIP_REG_CHIP_ID / 4] = 0x9000;
    m.regs[VIP_REG_CHIP_REV / 4] = 0x9202;
    m.regs[VIP_REG_CHIP_CUSTOMER_ID / 4] = 0x1000003b;
    m.stuckMmu = true;
    m.regs[VIP_REG_MMU_SEC_CTRL / 4] = 0x21;
    assert(!SunxiNpuHwSoftReset(&io) && m.regs[VIP_REG_RESET_CONTROL / 4] == 1);
    m.stuckMmu = false;
    m.regs[VIP_REG_HI_IDLE / 4] = 1;
    assert(!SunxiNpuHwSoftReset(&io));
    m.regs[VIP_REG_HI_IDLE / 4] = 0x7fffffff;
    m.resets = 0;
    assert(SunxiNpuHwSoftReset(&io) && m.resets == 2);
    assert(m.regs[VIP_REG_PM_PULSE / 4] == 0x015a0880);
    puts("PASS: V83 reset rejects stale MMU and partial idle, IRQ and fault registers");
    assert(!SunxiNpuHwSubmitCmdBuf(&io, 0xfffffff8ULL, 16u));
    assert(SunxiNpuHwSubmitCmdBuf(&io, 0x50001000ULL, bytes));
    assert(m.regs[0x654u / 4u] == 0x50001000u);
    assert(m.regs[0x3a4u / 4u] == (VIP_FE_CTRL_ENABLE | 2u));

    SunxiNpuHwQuiesce(&io);
    assert(m.regs[VIP_REG_INTR_ENBL / 4u] == 0u);
    printf("test_npu_hw PASS\n");
    return 0;
}

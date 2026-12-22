/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "npu_hw.h"

void SunxiNpuHwProbe(const SUNXI_NPU_HW_IO *io, SUNXI_NPU_CHIP_INFO *info)
{
    if (!io || !io->Read32 || !info) return;
    info->ChipId     = io->Read32(io->Context, VIP_REG_CHIP_ID);
    info->ChipRev    = io->Read32(io->Context, VIP_REG_CHIP_REV);
    info->CustomerId = io->Read32(io->Context, VIP_REG_CHIP_CUSTOMER_ID);
    info->ProductId  = io->Read32(io->Context, VIP_REG_PRODUCT_ID);
    info->EcoId      = io->Read32(io->Context, VIP_REG_CHIP_ECO_ID);
    info->ChipDate   = io->Read32(io->Context, VIP_REG_CHIP_DATE);
}

void SunxiNpuHwReadFaultDiag(const SUNXI_NPU_HW_IO *io, SUNXI_NPU_FAULT_DIAG *diag)
{
    if (!io || !io->Read32 || !diag) return;
    diag->AxiStatus    = io->Read32(io->Context, VIP_REG_AXI_STATUS);
    diag->MmuStatus    = io->Read32(io->Context, VIP_REG_MMU_STATUS);
    diag->MmuExcepAddr = (diag->MmuStatus && diag->MmuStatus != 0xffffffffu)
        ? io->Read32(io->Context, VIP_REG_MMU_FAULT_ADDRESS) : 0;
    diag->IrqStatus = 0;
    diag->FeDmaAddress = io->Read32(io->Context, VIP_REG_FE_DMA_ADDRESS);
    diag->FeStatus     = io->Read32(io->Context, VIP_REG_FE_STATUS);
}

bool SunxiNpuHwMatches(const SUNXI_NPU_CHIP_INFO *info, uint32_t cid)
{
    return info && cid && cid != 0xffffffffu && info->CustomerId == cid &&
           info->ChipId && info->ChipId != 0xffffffffu &&
           info->ChipRev && info->ChipRev != 0xffffffffu;
}

bool SunxiNpuHwEventComplete(uint32_t eventId, uint32_t irq)
{
    return eventId < 30u && irq == (1u << eventId);
}

bool SunxiNpuSegmentOffset(uint64_t base, uint64_t size, uint64_t address,
    uint64_t transferOffset, uint64_t length, uint64_t *offset)
{
    if (!offset || !length || address < base || length > size) return false;
    uint64_t start = address - base;
    if (start > size - length || transferOffset > size - length - start) return false;
    *offset = start + transferOffset;
    return true;
}

void SunxiNpuHwQuiesce(const SUNXI_NPU_HW_IO *io)
{
    if (!io || !io->Write32) return;
    io->Write32(io->Context, VIP_REG_INTR_ENBL, 0u);
    io->Write32(io->Context, VIP_REG_FE_CMD_CTRL, 0u);
    io->Write32(io->Context, VIP_REG_HI_CLOCK_CONTROL,
                VIP_CLK_FSCALE_VAL(64u) | VIP_CLK_ISOLATE_GPU);
    io->Write32(io->Context, VIP_REG_RESET_CONTROL, 1u);
    if (io->Read32) (void)io->Read32(io->Context, VIP_REG_HI_CLOCK_CONTROL);
}

bool SunxiNpuHwSoftReset(const SUNXI_NPU_HW_IO *io)
{
    if (!io || !io->Read32 || !io->Write32 || !io->DelayUs) return false;
    void *ctx = io->Context;
    const bool v83 = io->Read32(ctx, VIP_REG_CHIP_ID) == 0x9000u &&
        io->Read32(ctx, VIP_REG_CHIP_REV) == 0x9202u &&
        io->Read32(ctx, VIP_REG_CHIP_CUSTOMER_ID) == 0x1000003bu;
    const uint32_t clock = v83 ? 0x00070900u : VIP_CLK_FSCALE_VAL(64u);
    unsigned passes = 0;
    io->Write32(ctx, VIP_REG_INTR_ENBL, 0);
    io->Write32(ctx, VIP_REG_FE_CMD_CTRL, 0);
    // Two clean reset cycles on A733. A lingering enabled MMU could still
    // be walking the old tables, even with FE idle and clocks stable.
    for (unsigned attempt = 0; attempt < 10; ++attempt) {
        if (v83) {
            io->Write32(ctx, VIP_REG_HI_CLOCK_CONTROL, clock);
            io->Write32(ctx, VIP_REG_PM_MODULE, 0);
            io->Write32(ctx, VIP_REG_PM_PULSE, 0x015a0881u);
            io->Write32(ctx, VIP_REG_PM_PULSE, 0x015a0880u);
            io->Write32(ctx, VIP_REG_HI_CLOCK_CONTROL, clock | VIP_CLK_FSCALE_CMD_LOAD);
            io->DelayUs(ctx, 5);
            io->Write32(ctx, VIP_REG_HI_CLOCK_CONTROL, clock);
            io->DelayUs(ctx, 20);
        }
        io->Write32(ctx, VIP_REG_HI_CLOCK_CONTROL, clock | VIP_CLK_ISOLATE_GPU);
        io->Write32(ctx, VIP_REG_RESET_CONTROL, 1);
        io->DelayUs(ctx, 20);
        io->Write32(ctx, VIP_REG_RESET_CONTROL, 0);
        io->DelayUs(ctx, 40);
        io->Write32(ctx, VIP_REG_HI_CLOCK_CONTROL, clock);
        io->DelayUs(ctx, 50);
        uint32_t control = io->Read32(ctx, VIP_REG_HI_CLOCK_CONTROL);
        uint32_t idle = io->Read32(ctx, VIP_REG_HI_IDLE);
        uint32_t mmu = io->Read32(ctx, VIP_REG_MMU_SEC_CTRL);
        if (control == 0xffffffffu || (control & VIP_CLK_IDLE_MASK) != VIP_CLK_IDLE_MASK ||
            (mmu & 1u) || idle == 0xffffffffu || !(idle & 1u) || (v83 && idle != 0x7fffffffu)) {
            passes = 0;
            continue;
        }
        if (v83 && ++passes < 2) continue;
        (void)io->Read32(ctx, VIP_REG_INTR_ACKNOWLEDGE);
        return true;
    }
    SunxiNpuHwQuiesce(io);
    return false;
}

bool SunxiNpuHwIsIdle(const SUNXI_NPU_HW_IO *io)
{
    if (!io || !io->Read32) return false;
    uint32_t idle = io->Read32(io->Context, VIP_REG_HI_IDLE);
    return idle != 0xffffffffu && (idle & 0x00000001u) != 0u; /* bit 0 = FE idle */
}

uint32_t SunxiNpuHwBuildPingCmdBuf(uint32_t *buf, uint32_t capacityDwords, uint32_t eventId)
{
    if (!buf || capacityDwords < 4u || eventId >= 30u) return 0u;
    /* 1. LOAD_STATE(AQEvent, 1): fire IRQ bit eventId from PE/FE */
    buf[0] = VIP_FE_OP_LOAD_STATE(VIP_STATE_EVENT, 1u);
    buf[1] = (eventId & 0x1Fu) | (1u << 6);
    /* 2. END: cleanly halt FE */
    buf[2] = VIP_FE_OP_END;
    buf[3] = 0u;
    return 16u;
}

bool SunxiNpuHwSubmitCmdBuf(const SUNXI_NPU_HW_IO *io, uint64_t cmdPhys, uint32_t cmdBytes)
{
    if (!io || !io->Write32) return false;
    if (cmdPhys == 0ULL || (cmdPhys & 7ULL) != 0ULL) return false;
    if (cmdBytes == 0u || (cmdBytes & 7u) != 0u || (cmdBytes / 8u) > 0xFFFFu) return false;
    if (cmdPhys > 0x100000000ULL - cmdBytes) return false;

    uint32_t prefetch = cmdBytes / 8u;
    io->Write32(io->Context, VIP_REG_FE_CMD_ADDR, (uint32_t)cmdPhys);
    io->Write32(io->Context, VIP_REG_FE_CMD_CTRL, VIP_FE_CTRL_ENABLE | VIP_FE_CTRL_PREFETCH(prefetch));
    return true;
}

uint32_t SunxiNpuHwAckIrq(const SUNXI_NPU_HW_IO *io)
{
    if (!io || !io->Read32) return 0u;
    return io->Read32(io->Context, VIP_REG_INTR_ACKNOWLEDGE);
}

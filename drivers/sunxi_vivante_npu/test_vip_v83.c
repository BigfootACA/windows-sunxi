/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "vip_v83.h"

static uint32_t arena[VIP_ARENA_BYTES / 4];
static uint32_t regs[1024];

static uint32_t Read(void *ctx, uint32_t offset)
{
    assert(offset < sizeof(regs));
    return ((uint32_t *)ctx)[offset / 4];
}

static void Write(void *ctx, uint32_t offset, uint32_t value)
{
    assert(offset < sizeof(regs));
    ((uint32_t *)ctx)[offset / 4] = value;
}

int main(void)
{
    SUNXI_NPU_CHIP_INFO id = {0};
    id.ChipId = 0x9000;
    id.ChipRev = 0x9202;
    id.CustomerId = 0x1000003b;
    assert(Vip83Identity(&id));
    id.ChipRev = 0x9003;
    assert(!Vip83Identity(&id));
    assert(!Vip83BuildTables(arena, 0xfffff000u));
    assert(!Vip83BuildTables(arena, 0x42000123u));
    assert(Vip83BuildTables(arena, 0x42000000u));
    assert(arena[0] == 0x42001009 && arena[1] == 0x42004001);
    const uint32_t *sram = arena + VIP_SRAM_OFFSET / 4;
    const uint32_t *dram = arena + VIP_STLB_OFFSET / 4;
    assert(sram[0] == 5 && sram[5] == 5 && !sram[6]);
    assert(dram[0] == 0x42008003 && dram[1] == 0x42009003 && dram[2] == 0x4200a003);
    assert(dram[3] == 0x4200b003 && dram[4] == 0x4200c007 && dram[5] == 0x4200d003);
    assert(dram[6] == 0x4200e003 && dram[7] == 0x4200f003 && dram[8] == 2);
    SUNXI_NPU_HW_IO io = {regs, Read, Write, NULL};
    assert(!Vip83Enable(&io, 0x42000000u));
    regs[1] = 1; // FE idle, streamers still active
    assert(SunxiNpuHwIsIdle(&io) && !Vip83Idle(&io));
    assert(!Vip83Enable(&io, 0x42000000u) && !regs[0x3b4 / 4]);
    regs[1] = 0x7ffffffe; // END outstanding
    assert(!Vip83Idle(&io));
    regs[1] = 0xffffffff;
    assert(!Vip83Idle(&io));
    regs[1] = 0x7fffffff;
    assert(Vip83Idle(&io));
    regs[0x388 / 4] = 0x21;
    assert(!Vip83Enable(&io, 0x42000000u) && !regs[0x3b4 / 4]);
    regs[0x388 / 4] = 0;
    regs[0x414 / 4] = 0x3c000001;
    assert(Vip83Enable(&io, 0x42000000u));
    assert(regs[0x414 / 4] == 0x3c000000 && regs[0x100 / 4] == 0x00140021);
    assert(!Vip83PrepareInit(arena, 30));
    const uint32_t *init = arena + VIP_CMD_OFFSET / 4;
    uint32_t initBytes = Vip83PrepareInit(arena, 7);
    assert(initBytes == 184 && init[1] == 0xffffff7fu);
    assert(init[31] == 0x701 && init[33] == 0x701);
    assert(init[37] == 0x400000 && init[39] == 0x30000701 && init[41] == 0x30000701);
    assert(init[43] == 0x47 && init[44] == VIP_FE_OP_END);
    puts("PASS: standalone init with short barrier, SRAM remap, full drain and its own event");
    assert(regs[0x3b4 / 4] == 0x420001 && regs[0x388 / 4] == 0x21);

    SUNXI_QCONV_WIDE op = {0};
    op.Width = op.Height = 8;
    op.InputZero = op.OutputZero = op.FilterZero = 128;
    op.ScaleBits = 0x3f000000u;
    memset(op.Filter, 128, sizeof(op.Filter));
    op.Filter[4] = 129;
    op.BiasBits = 3;
    op.Input[7] = 45;
    assert(Vip83OutputBytes(&op) == 36);
    uint32_t bytes = Vip83Prepare(arena, &op, 9, 0xa5);
    assert(bytes == 56 && !(bytes & 7));
    const uint32_t *cmd = arena + VIP_CMD_OFFSET / 4;
    const uint32_t *d = arena + VIP_DESC_OFFSET / 4;
    assert(cmd[0] == VIP_FE_OP_LOAD_STATE(0x3930u, 1) && cmd[1] == 0x0493e040);
    assert(cmd[bytes / 4 - 3] == 0x49 && cmd[bytes / 4 - 2] == VIP_FE_OP_END);
    assert(cmd[bytes / 4 - 9] == 0x01001001u);
    assert(d[0] == 0xa010004e && d[5] == (0x01002000u >> 6));
    assert(d[6] == 0x01003000u && d[7] == 0x01004000u);
    assert(d[8] >> 16 == 36 && d[16] == 0x00400008);
    assert(d[27] == 0x15000 && d[31] == 4 && d[35] == 0x7ffffff);
    assert(arena[VIP_COEF_OFFSET / 4 + 32] == 3);
    assert(((uint8_t *)arena)[VIP_INPUT_OFFSET + 7] == 45);
    assert(arena[VIP_OUT_OFFSET / 4] == 0xa5a5a5a5);
    op.ExtraChannels = 2;
    op.InputZero = 123;
    op.Input[191] = 201;
    op.Filter[13] = 126;
    op.Filter[26] = 131;
    assert(Vip83Prepare(arena, &op, 9, 0x33));
    assert(((d[0] >> 6) & 0x3fff) == 3 && d[16] == 0x00400008);
    assert(((uint8_t *)arena)[VIP_INPUT_OFFSET + 191] == 201);
    assert(arena[VIP_COEF_OFFSET / 4 + 32] == 13); // 3 + (1 - 2 + 3) * 5
    op.ExtraChannels = 15;
    memset(op.Filter, 0, sizeof(op.Filter));
    assert(Vip83Prepare(arena, &op, 9, 0x33));
    assert(arena[VIP_COEF_OFFSET / 4 + 7] > 3 * 512);
    assert(arena[VIP_COEF_OFFSET / 4 + 80] == (uint32_t)(3 - 144 * 128 * 5));
    op.Width = op.Height = 3;
    op.ExtraChannels = SUNXI_WIDE_CHANNELS - 1;
    assert(Vip83Prepare(arena, &op, 1, 0));
    const uint32_t bits = arena[VIP_COEF_OFFSET / 4 + 7];
    assert(bits > 9 * SUNXI_WIDE_WEIGHTS && bits <= (SUNXI_WIDE_WEIGHTS + 7u) * 12u);
    assert(arena[VIP_COEF_OFFSET / 4 + 16 + ((bits + 511) / 512) * 16] ==
           (uint32_t)(3 - SUNXI_WIDE_WEIGHTS * 128 * 5));
    VIP_COEFF_CACHE cache = {0};
    uint32_t *coef = &arena[VIP_COEF_OFFSET / 4];
    for (unsigned step = 0; step < 8; ++step) {
        if (step == 1) op.BiasBits += 32;
        if (step == 2) op.Filter[9 * SUNXI_WIDE_CHANNELS - 1] = 240;
        if (step == 3) op.InputZero = 113;
        if (step == 4) op.ExtraChannels = 10;
        if (step == 5) op.Input[12] = 44;
        if (step == 6) op.ScaleBits = 0x3f000000;
        if (step == 7) {
            memset(coef, 0, 4096);
            cache.Count = 0;
        }
        assert(Vip83PrepareCached(arena, &op, 1, 0, &cache));
        assert(cache.Count == 9u * SUNXI_QCONV_CHANNELS(&op));
        uint32_t saved[1024];
        memcpy(saved, coef, sizeof(saved));
        assert(Vip83Prepare(arena, &op, 2, 0));
        assert(!memcmp(saved, coef, sizeof(saved)));
    }
    puts("PASS: coefficient reuse, last-tap, depth, bias, zero point and MMU reset");
    op.ExtraChannels = SUNXI_WIDE_CHANNELS;
    assert(!Vip83Prepare(arena, &op, 1, 0));
    op.ExtraChannels = 2;
    op.Width = op.Height = 32;
    assert(!Vip83Prepare(arena, &op, 1, 0));
    op.ExtraChannels = 0;
    puts("PASS: RGB depth, bias correction, variable stream alignment and oversized inputs");
    op.Width = 32;
    for (unsigned rows = 3; rows <= 8; ++rows) {
        op.Height = rows;
        const unsigned physical = rows <= 6 ? 8 : rows;
        assert(Vip83OutputBytes(&op) == 30 * (rows - 2));
        assert(Vip83Prepare(arena, &op, 2, 0));
        assert((d[1] >> 19) == physical && (d[3] >> 19) == physical - 2);
        assert(d[16] >> 16 == physical * 32);
        for (unsigned i = rows * 32; i < physical * 32; ++i)
            assert(((uint8_t *)arena)[VIP_INPUT_OFFSET + i] == op.InputZero);
        op.ExtraChannels = 1;
        assert(Vip83Prepare(arena, &op, 2, 0));
        assert((d[1] >> 19) == rows && (d[16] >> 16) == 32 * rows);
        op.ExtraChannels = 0;
    }
    puts("PASS: short single-plane padding, cropped output size and multi-plane pitch");
    op.ScaleBits = 0x7f800000u;
    assert(!Vip83Prepare(arena, &op, 1, 0));
    puts("PASS: A733 PDMODE, page permissions, 192-byte NN descriptor and command stream");
}

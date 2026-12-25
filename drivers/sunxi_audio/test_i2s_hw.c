/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "i2s_hw.h"

typedef struct {
    uint32_t regs[SUNXI_I2S_REG_SIZE / 4u];
    uint32_t fifoWrites;
    uint32_t lastSample;
} MOCK_I2S;

static uint32_t MockRead32(void *ctx, uint32_t off)
{
    MOCK_I2S *m = (MOCK_I2S *)ctx;
    assert(off < SUNXI_I2S_REG_SIZE && (off & 3u) == 0u);
    return m->regs[off / 4u];
}

static void MockWrite32(void *ctx, uint32_t off, uint32_t val)
{
    MOCK_I2S *m = (MOCK_I2S *)ctx;
    assert(off < SUNXI_I2S_REG_SIZE && (off & 3u) == 0u);
    m->regs[off / 4u] = val;
    if (off == SUNXI_I2S_TXFIFO) {
        m->fifoWrites++;
        m->lastSample = val;
    }
}

int main(void)
{
    /* 1. Divider table checks */
    assert(SunxiI2sEncodeDiv(1u) == 1u);
    assert(SunxiI2sEncodeDiv(8u) == 5u);
    assert(SunxiI2sEncodeDiv(192u) == 15u);
    assert(SunxiI2sEncodeDiv(3u) == 0u);

    /* 2. A7Z HDMI I2S3: 24.576 MHz -> 48 kHz * 2 slots * 32 bits = 3.072 MHz (div 8 -> 5) */
    SUNXI_I2S_HW_PARAMS p = {
        .InputClockHz = 24576000u,
        .SampleRateHz = 48000u,
        .Channels = 2u,
        .Slots = 2u,
        .SlotBits = 32u,
        .SampleBits = 24u,
        .CodecMclkHz = 0u,
        .Master = true
    };
    SUNXI_I2S_REG_PLAN plan;
    assert(SunxiI2sComputeRegs(&p, &plan));
    assert(((plan.ClkDiv >> SUNXI_I2S_CLKDIV_BCLK_SHIFT) & 0xFu) == 5u);
    assert((plan.ClkDiv & SUNXI_I2S_CLKDIV_MCLKO_EN) == 0u);
    assert((plan.Fmt0 & 0x7u) == 7u); /* SW = 32-bit */
    assert(((plan.Fmt0 >> 4) & 0x7u) == 5u); /* SR = 24-bit */
    assert(((plan.Fmt0 >> 8) & 0x3FFu) == 31u); /* LRCK period = 2*32/2 - 1 = 31 */
    assert((plan.FifoCtl & SUNXI_I2S_FIFOCTL_HUB_EN) == 0u);
    assert(plan.Tx0ChSel == ((1u << 20) | (1u << 16) | 0x3u));
    assert(plan.Tx0ChMap0 == 0xFEDCBA98u);
    assert(plan.Tx0ChMap1 == 0x76543210u);

    /* 24 bits in 32 are at the top of a write, 16-bit samples in the low half */
    assert((plan.FifoCtl & SUNXI_I2S_FIFOCTL_TXIM) == 0u);
    SUNXI_I2S_HW_PARAMS p16 = p;
    p16.SampleBits = 16u;
    SUNXI_I2S_REG_PLAN plan16;
    assert(SunxiI2sComputeRegs(&p16, &plan16));
    assert((plan16.FifoCtl & SUNXI_I2S_FIFOCTL_TXIM) != 0u);

    /* 3. Hardware configure, start DMA, PIO write, stop */
    MOCK_I2S m;
    memset(&m, 0, sizeof(m));
    m.regs[SUNXI_I2S_FIFOSTA / 4u] = (16u << SUNXI_I2S_FIFOSTA_TXE_CNT_SHIFT);
    SUNXI_I2S_HW_IO io = { &m, MockRead32, MockWrite32 };
    assert(SunxiI2sHwConfigure(&io, &plan));
    assert((m.regs[SUNXI_I2S_CTL / 4u] & SUNXI_I2S_CTL_TXEN) == 0u);

    SunxiI2sHwStartTx(&io, true);
    assert((m.regs[SUNXI_I2S_CTL / 4u] & SUNXI_I2S_CTL_TXEN) != 0u);
    assert((m.regs[SUNXI_I2S_INTCTL / 4u] & SUNXI_I2S_INTCTL_TXDRQEN) != 0u);

    uint32_t samples[4] = { 0x112233u, 0x445566u, 0x778899u, 0xAABBCCu };
    assert(SunxiI2sHwWriteFifoPio(&io, samples, 4u, 4u) == 4u);
    assert(m.fifoWrites == 4u && m.lastSample == 0xAABBCCu);

    /* 16-bit stereo: one FIFO write per sample, left then right */
    const uint16_t pcm16[4] = { 0x1111u, 0x2222u, 0x3333u, 0x8444u };
    assert(SunxiI2sHwWriteFifoPio(&io, pcm16, 2u, 4u) == 4u);
    assert(m.fifoWrites == 8u && m.lastSample == 0x8444u);

    /* Pause keeps the FIFO and the counter, resume goes on */
    m.regs[SUNXI_I2S_TXCNT / 4u] = 77u;
    SunxiI2sHwPauseTx(&io);
    assert((m.regs[SUNXI_I2S_CTL / 4u] & SUNXI_I2S_CTL_TXEN) == 0u);
    assert((m.regs[SUNXI_I2S_INTCTL / 4u] & SUNXI_I2S_INTCTL_TXDRQEN) == 0u);
    SunxiI2sHwResumeTx(&io, true);
    assert((m.regs[SUNXI_I2S_CTL / 4u] & SUNXI_I2S_CTL_TXEN) != 0u);
    assert((m.regs[SUNXI_I2S_INTCTL / 4u] & SUNXI_I2S_INTCTL_TXDRQEN) != 0u);
    assert(SunxiI2sHwReadTxCount(&io) == 77u);

    SunxiI2sHwStopTx(&io);
    assert((m.regs[SUNXI_I2S_CTL / 4u] & SUNXI_I2S_CTL_TXEN) == 0u);
    assert((m.regs[SUNXI_I2S_INTCTL / 4u] & SUNXI_I2S_INTCTL_TXDRQEN) == 0u);

    printf("test_i2s_hw PASS\n");
    return 0;
}

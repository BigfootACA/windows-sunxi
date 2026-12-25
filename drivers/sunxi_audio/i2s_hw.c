/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "i2s_hw.h"

static const struct {
    uint32_t Div;
    uint32_t Val;
} SunxiI2sDivTable[] = {
    {   1u,  1u },
    {   2u,  2u },
    {   4u,  3u },
    {   6u,  4u },
    {   8u,  5u },
    {  12u,  6u },
    {  16u,  7u },
    {  24u,  8u },
    {  32u,  9u },
    {  48u, 10u },
    {  64u, 11u },
    {  96u, 12u },
    { 128u, 13u },
    { 176u, 14u },
    { 192u, 15u },
};

uint32_t SunxiI2sEncodeDiv(uint32_t divisor)
{
    for (uint32_t i = 0; i < (uint32_t)(sizeof(SunxiI2sDivTable) / sizeof(SunxiI2sDivTable[0])); ++i) {
        if (SunxiI2sDivTable[i].Div == divisor) {
            return SunxiI2sDivTable[i].Val;
        }
    }
    return 0u;
}

static uint32_t EncodeBitWidth(uint32_t bits)
{
    switch (bits) {
    case 16u: return 3u;
    case 20u: return 4u;
    case 24u: return 5u;
    case 32u: return 7u;
    default:  return 0u;
    }
}

bool SunxiI2sComputeRegs(const SUNXI_I2S_HW_PARAMS *p, SUNXI_I2S_REG_PLAN *plan)
{
    if (!p || !plan) return false;
    if (p->SampleRateHz == 0u || p->Channels < 2u || p->Channels > 8u || (p->Channels & 1u) != 0u) {
        return false;
    }
    if (p->Slots < p->Channels || p->Slots > 16u) return false;
    if (p->SlotBits != 16u && p->SlotBits != 32u) return false;
    if (p->SampleBits != 16u && p->SampleBits != 24u && p->SampleBits != 32u) return false;
    if (p->SampleBits > p->SlotBits) return false;

    const uint32_t sw = EncodeBitWidth(p->SlotBits);
    const uint32_t sr = EncodeBitWidth(p->SampleBits);
    if (!sw || !sr) return false;

    const uint64_t bclkHz = (uint64_t)p->SampleRateHz * p->Slots * p->SlotBits;
    if (bclkHz == 0ULL || p->InputClockHz == 0u || (p->InputClockHz % bclkHz) != 0ULL) {
        return false;
    }
    const uint32_t bclkDivVal = SunxiI2sEncodeDiv((uint32_t)(p->InputClockHz / bclkHz));
    if (bclkDivVal == 0u) {
        return false;
    }

    uint32_t mclkDivVal = 1u;
    uint32_t clkDiv = (bclkDivVal << SUNXI_I2S_CLKDIV_BCLK_SHIFT);
    if (p->CodecMclkHz > 0u) {
        if ((p->InputClockHz % p->CodecMclkHz) != 0u) return false;
        mclkDivVal = SunxiI2sEncodeDiv(p->InputClockHz / p->CodecMclkHz);
        if (mclkDivVal == 0u) return false;
        clkDiv |= (mclkDivVal << SUNXI_I2S_CLKDIV_MCLK_SHIFT) | SUNXI_I2S_CLKDIV_MCLKO_EN;
    } else {
        clkDiv |= (mclkDivVal << SUNXI_I2S_CLKDIV_MCLK_SHIFT);
    }

    /* CTL: standard I2S (MODE_SEL=1), SDO0..N enabled, master BCLK/LRCK if requested */
    uint32_t ctl = SUNXI_I2S_CTL_GEN | SUNXI_I2S_CTL_MODE_LJ | SUNXI_I2S_CTL_SDO0_EN;
    if (p->Channels > 2u) ctl |= SUNXI_I2S_CTL_SDO1_EN;
    if (p->Channels > 4u) ctl |= SUNXI_I2S_CTL_SDO2_EN;
    if (p->Channels > 6u) ctl |= SUNXI_I2S_CTL_SDO3_EN;
    if (p->Master) {
        ctl |= SUNXI_I2S_CTL_LRCK_OUT | SUNXI_I2S_CTL_BCLK_OUT;
    }

    /* FMT0: LRCK period = (slots * slot_bits / 2) - 1 for standard 50% duty I2S */
    const uint32_t lrckPeriod = (p->Slots * p->SlotBits) / 2u - 1u;
    if (lrckPeriod > 0x3FFu) return false;
    const uint32_t fmt0 =
        (sw << SUNXI_I2S_FMT0_SW_SHIFT) |
        (sr << SUNXI_I2S_FMT0_SR_SHIFT) |
        (lrckPeriod << SUNXI_I2S_FMT0_LRCK_PER_SHIFT);

    /* FMT1: MSB first, zero-pad unused LSBs */
    const uint32_t fmt1 = 0u;

    /* FIFOCTL: TX trigger level 0x40, RX trigger 0x0F. TXIM tells where the valid bits of
     * a write are: 16-bit samples come in the low half, 24 bits in 32 are at the top. */
    uint32_t fifoCtl = (0x40u << SUNXI_I2S_FIFOCTL_TXTL_SHIFT) |
                       (0x0Fu << SUNXI_I2S_FIFOCTL_RXTL_SHIFT);
    if (p->SampleBits == 16u) {
        fifoCtl |= SUNXI_I2S_FIFOCTL_TXIM;
    }

    /* CHCFG: TX & RX slot count minus 1 */
    const uint32_t chCfg = ((p->Slots - 1u) & 0x0Fu) | (((p->Slots - 1u) & 0x0Fu) << 4);

    /* TX0CHSEL: standard I2S 1-BCLK offset, channel count - 1, channel enable mask */
    const uint32_t chanMask = (1u << p->Channels) - 1u;
    const uint32_t tx0ChSel =
        (1u << SUNXI_I2S_TXCHSEL_OFFSET_SHIFT) |
        (((p->Channels - 1u) & 0x0Fu) << SUNXI_I2S_TXCHSEL_CHSEL_SHIFT) |
        (chanMask & 0xFFFFu);

    plan->Ctl = ctl;
    plan->Fmt0 = fmt0;
    plan->Fmt1 = fmt1;
    plan->FifoCtl = fifoCtl;
    plan->ClkDiv = clkDiv;
    plan->ChCfg = chCfg;
    plan->Tx0ChSel = tx0ChSel;
    plan->Tx0ChMap0 = 0xFEDCBA98u;
    plan->Tx0ChMap1 = 0x76543210u;
    return true;
}

bool SunxiI2sHwConfigure(const SUNXI_I2S_HW_IO *io, const SUNXI_I2S_REG_PLAN *plan)
{
    if (!io || !io->Read32 || !io->Write32 || !plan) return false;

    /* Stop TX/RX and mask DRQ before reconfiguring */
    io->Write32(io->Context, SUNXI_I2S_INTCTL, 0u);
    uint32_t ctl = io->Read32(io->Context, SUNXI_I2S_CTL);
    ctl &= ~(SUNXI_I2S_CTL_TXEN | SUNXI_I2S_CTL_RXEN);
    io->Write32(io->Context, SUNXI_I2S_CTL, ctl);

    /* Program format, clocks, channel routing */
    io->Write32(io->Context, SUNXI_I2S_FMT0, plan->Fmt0);
    io->Write32(io->Context, SUNXI_I2S_FMT1, plan->Fmt1);
    io->Write32(io->Context, SUNXI_I2S_CLKDIV, plan->ClkDiv);
    io->Write32(io->Context, SUNXI_I2S_CHCFG, plan->ChCfg);
    io->Write32(io->Context, SUNXI_I2S_TX0CHSEL, plan->Tx0ChSel);
    io->Write32(io->Context, SUNXI_I2S_TX0CHMAP0, plan->Tx0ChMap0);
    io->Write32(io->Context, SUNXI_I2S_TX0CHMAP1, plan->Tx0ChMap1);
    io->Write32(io->Context, SUNXI_I2S_RXCHSEL, plan->Tx0ChSel);
    io->Write32(io->Context, SUNXI_I2S_RXCHMAP3, 0x00000010u);

    /* Flush TX/RX FIFOs & reset sample counters */
    io->Write32(io->Context, SUNXI_I2S_FIFOCTL, plan->FifoCtl | SUNXI_I2S_FIFOCTL_FTX | SUNXI_I2S_FIFOCTL_FRX);
    io->Write32(io->Context, SUNXI_I2S_FIFOCTL, plan->FifoCtl);
    io->Write32(io->Context, SUNXI_I2S_TXCNT, 0u);
    io->Write32(io->Context, SUNXI_I2S_RXCNT, 0u);
    io->Write32(io->Context, SUNXI_I2S_INTSTA, 0xFFFFFFFFu);

    /* Apply CTL (GEN + mode + master + SDO0, TXEN stays off until StartTx) */
    io->Write32(io->Context, SUNXI_I2S_CTL, plan->Ctl & ~SUNXI_I2S_CTL_TXEN);
    return true;
}

void SunxiI2sHwStartTx(const SUNXI_I2S_HW_IO *io, bool useDma)
{
    if (!io || !io->Read32 || !io->Write32) return;

    /* Flush TX FIFO cleanly right before enabling TX */
    uint32_t fctl = io->Read32(io->Context, SUNXI_I2S_FIFOCTL);
    io->Write32(io->Context, SUNXI_I2S_FIFOCTL, fctl | SUNXI_I2S_FIFOCTL_FTX);
    io->Write32(io->Context, SUNXI_I2S_FIFOCTL, fctl & ~SUNXI_I2S_FIFOCTL_FTX);
    io->Write32(io->Context, SUNXI_I2S_TXCNT, 0u);

    if (useDma) {
        uint32_t intctl = io->Read32(io->Context, SUNXI_I2S_INTCTL);
        io->Write32(io->Context, SUNXI_I2S_INTCTL, intctl | SUNXI_I2S_INTCTL_TXDRQEN);
    }

    uint32_t ctl = io->Read32(io->Context, SUNXI_I2S_CTL);
    ctl &= ~SUNXI_I2S_CTL_OUT_MUTE;
    ctl |= SUNXI_I2S_CTL_GEN | SUNXI_I2S_CTL_TXEN;
    io->Write32(io->Context, SUNXI_I2S_CTL, ctl);
}

void SunxiI2sHwStopTx(const SUNXI_I2S_HW_IO *io)
{
    if (!io || !io->Read32 || !io->Write32) return;

    uint32_t intctl = io->Read32(io->Context, SUNXI_I2S_INTCTL);
    io->Write32(io->Context, SUNXI_I2S_INTCTL, intctl & ~SUNXI_I2S_INTCTL_TXDRQEN);

    uint32_t ctl = io->Read32(io->Context, SUNXI_I2S_CTL);
    io->Write32(io->Context, SUNXI_I2S_CTL, (ctl & ~SUNXI_I2S_CTL_TXEN) | SUNXI_I2S_CTL_OUT_MUTE);

    uint32_t fctl = io->Read32(io->Context, SUNXI_I2S_FIFOCTL);
    io->Write32(io->Context, SUNXI_I2S_FIFOCTL, fctl | SUNXI_I2S_FIFOCTL_FTX);
    io->Write32(io->Context, SUNXI_I2S_FIFOCTL, fctl & ~SUNXI_I2S_FIFOCTL_FTX);
}

void SunxiI2sHwPauseTx(const SUNXI_I2S_HW_IO *io)
{
    if (!io || !io->Read32 || !io->Write32) return;

    uint32_t intctl = io->Read32(io->Context, SUNXI_I2S_INTCTL);
    io->Write32(io->Context, SUNXI_I2S_INTCTL, intctl & ~SUNXI_I2S_INTCTL_TXDRQEN);
    uint32_t ctl = io->Read32(io->Context, SUNXI_I2S_CTL);
    io->Write32(io->Context, SUNXI_I2S_CTL, (ctl & ~SUNXI_I2S_CTL_TXEN) | SUNXI_I2S_CTL_OUT_MUTE);
}

void SunxiI2sHwResumeTx(const SUNXI_I2S_HW_IO *io, bool useDma)
{
    if (!io || !io->Read32 || !io->Write32) return;

    if (useDma) {
        uint32_t intctl = io->Read32(io->Context, SUNXI_I2S_INTCTL);
        io->Write32(io->Context, SUNXI_I2S_INTCTL, intctl | SUNXI_I2S_INTCTL_TXDRQEN);
    }
    uint32_t ctl = io->Read32(io->Context, SUNXI_I2S_CTL);
    ctl &= ~SUNXI_I2S_CTL_OUT_MUTE;
    io->Write32(io->Context, SUNXI_I2S_CTL, ctl | SUNXI_I2S_CTL_GEN | SUNXI_I2S_CTL_TXEN);
}

uint32_t SunxiI2sHwReadTxCount(const SUNXI_I2S_HW_IO *io)
{
    if (!io || !io->Read32) return 0u;
    return io->Read32(io->Context, SUNXI_I2S_TXCNT);
}

uint32_t SunxiI2sHwTxEmptySlots(const SUNXI_I2S_HW_IO *io)
{
    if (!io || !io->Read32) return 0u;
    uint32_t sta = io->Read32(io->Context, SUNXI_I2S_FIFOSTA);
    return (sta >> SUNXI_I2S_FIFOSTA_TXE_CNT_SHIFT) & SUNXI_I2S_FIFOSTA_TXE_CNT_MASK;
}

uint32_t SunxiI2sHwWriteFifoPio(
    const SUNXI_I2S_HW_IO *io,
    const void *samples,
    uint32_t sampleBytes,
    uint32_t maxSamples)
{
    if (!io || !io->Read32 || !io->Write32 || !samples || maxSamples == 0u) return 0u;
    if (sampleBytes != 2u && sampleBytes != 4u) return 0u;
    uint32_t avail = SunxiI2sHwTxEmptySlots(io);
    uint32_t n = (avail < maxSamples) ? avail : maxSamples;
    for (uint32_t i = 0; i < n; ++i) {
        const uint32_t value = (sampleBytes == 2u)
            ? ((const uint16_t *)samples)[i]
            : ((const uint32_t *)samples)[i];
        io->Write32(io->Context, SUNXI_I2S_TXFIFO, value);
    }
    return n;
}

void SunxiI2sHwStartRx(const SUNXI_I2S_HW_IO *io, bool useDma)
{
    if (!io || !io->Read32 || !io->Write32) return;

    uint32_t fctl = io->Read32(io->Context, SUNXI_I2S_FIFOCTL);
    io->Write32(io->Context, SUNXI_I2S_FIFOCTL, fctl | SUNXI_I2S_FIFOCTL_FRX);
    io->Write32(io->Context, SUNXI_I2S_FIFOCTL, fctl & ~SUNXI_I2S_FIFOCTL_FRX);
    io->Write32(io->Context, SUNXI_I2S_RXCNT, 0u);

    if (useDma) {
        uint32_t intctl = io->Read32(io->Context, SUNXI_I2S_INTCTL);
        io->Write32(io->Context, SUNXI_I2S_INTCTL, intctl | SUNXI_I2S_INTCTL_RXDRQEN);
    }

    uint32_t ctl = io->Read32(io->Context, SUNXI_I2S_CTL);
    io->Write32(io->Context, SUNXI_I2S_CTL, ctl | SUNXI_I2S_CTL_GEN | SUNXI_I2S_CTL_RXEN);
}

void SunxiI2sHwStopRx(const SUNXI_I2S_HW_IO *io)
{
    if (!io || !io->Read32 || !io->Write32) return;

    uint32_t intctl = io->Read32(io->Context, SUNXI_I2S_INTCTL);
    io->Write32(io->Context, SUNXI_I2S_INTCTL, intctl & ~SUNXI_I2S_INTCTL_RXDRQEN);

    uint32_t ctl = io->Read32(io->Context, SUNXI_I2S_CTL);
    io->Write32(io->Context, SUNXI_I2S_CTL, ctl & ~SUNXI_I2S_CTL_RXEN);

    uint32_t fctl = io->Read32(io->Context, SUNXI_I2S_FIFOCTL);
    io->Write32(io->Context, SUNXI_I2S_FIFOCTL, fctl | SUNXI_I2S_FIFOCTL_FRX);
    io->Write32(io->Context, SUNXI_I2S_FIFOCTL, fctl & ~SUNXI_I2S_FIFOCTL_FRX);
}

void SunxiI2sHwSetMute(const SUNXI_I2S_HW_IO *io, bool mute)
{
    if (!io || !io->Read32 || !io->Write32) return;
    uint32_t ctl = io->Read32(io->Context, SUNXI_I2S_CTL);
    if (mute) ctl |= SUNXI_I2S_CTL_OUT_MUTE;
    else      ctl &= ~SUNXI_I2S_CTL_OUT_MUTE;
    io->Write32(io->Context, SUNXI_I2S_CTL, ctl);
}

uint32_t SunxiI2sHwReadRxCount(const SUNXI_I2S_HW_IO *io)
{
    if (!io || !io->Read32) return 0u;
    return io->Read32(io->Context, SUNXI_I2S_RXCNT);
}

uint32_t SunxiI2sHwRxAvailSlots(const SUNXI_I2S_HW_IO *io)
{
    if (!io || !io->Read32) return 0u;
    return io->Read32(io->Context, SUNXI_I2S_FIFOSTA) & SUNXI_I2S_FIFOSTA_RXA_CNT_MASK;
}

uint32_t SunxiI2sHwReadFifoPio(
    const SUNXI_I2S_HW_IO *io,
    uint32_t *words,
    uint32_t maxWords)
{
    if (!io || !io->Read32 || !words || maxWords == 0u) return 0u;
    uint32_t avail = SunxiI2sHwRxAvailSlots(io);
    uint32_t n = (avail < maxWords) ? avail : maxWords;
    for (uint32_t i = 0; i < n; ++i) {
        words[i] = io->Read32(io->Context, SUNXI_I2S_RXFIFO);
    }
    return n;
}

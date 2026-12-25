/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#ifdef _KERNEL_MODE
#include <ntddk.h>
typedef UINT8  uint8_t;
typedef UINT16 uint16_t;
typedef UINT32 uint32_t;
typedef UINT64 uint64_t;
typedef BOOLEAN bool;
#ifndef true
#define true TRUE
#endif
#ifndef false
#define false FALSE
#endif
#else
#include <stdint.h>
#include <stdbool.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* Allwinner A733 (sun60iw2) / sun50i-h6 family I2S/PCM v2 register map (0xA0 bytes) */
#define SUNXI_I2S_REG_SIZE      0xA0u

#define SUNXI_I2S_CTL           0x00u
#define SUNXI_I2S_FMT0          0x04u
#define SUNXI_I2S_FMT1          0x08u
#define SUNXI_I2S_INTSTA        0x0Cu
#define SUNXI_I2S_RXFIFO        0x10u
#define SUNXI_I2S_FIFOCTL       0x14u
#define SUNXI_I2S_FIFOSTA       0x18u
#define SUNXI_I2S_INTCTL        0x1Cu
#define SUNXI_I2S_TXFIFO        0x20u
#define SUNXI_I2S_CLKDIV        0x24u
#define SUNXI_I2S_TXCNT         0x28u
#define SUNXI_I2S_RXCNT         0x2Cu
#define SUNXI_I2S_CHCFG         0x30u
#define SUNXI_I2S_TX0CHSEL      0x34u
#define SUNXI_I2S_TX1CHSEL      0x38u
#define SUNXI_I2S_TX2CHSEL      0x3Cu
#define SUNXI_I2S_TX3CHSEL      0x40u
#define SUNXI_I2S_TX0CHMAP0     0x44u /* channels 8..15 (0xFEDCBA98) */
#define SUNXI_I2S_TX0CHMAP1     0x48u /* channels 0..7  (0x76543210) */
#define SUNXI_I2S_TX1CHMAP0     0x4Cu
#define SUNXI_I2S_TX1CHMAP1     0x50u
#define SUNXI_I2S_TX2CHMAP0     0x54u
#define SUNXI_I2S_TX2CHMAP1     0x58u
#define SUNXI_I2S_TX3CHMAP0     0x5Cu
#define SUNXI_I2S_TX3CHMAP1     0x60u
#define SUNXI_I2S_RXCHSEL       0x64u
#define SUNXI_I2S_RXCHMAP0      0x68u
#define SUNXI_I2S_RXCHMAP1      0x6Cu
#define SUNXI_I2S_RXCHMAP2      0x70u
#define SUNXI_I2S_RXCHMAP3      0x74u

/* SUNXI_I2S_CTL bits */
#define SUNXI_I2S_CTL_GEN       (1u << 0)
#define SUNXI_I2S_CTL_RXEN      (1u << 1)
#define SUNXI_I2S_CTL_TXEN      (1u << 2)
#define SUNXI_I2S_CTL_LOOP      (1u << 3)
#define SUNXI_I2S_CTL_MODE_PCM  (0u << 4)
#define SUNXI_I2S_CTL_MODE_LJ   (1u << 4) /* I2S / Left-Justified */
#define SUNXI_I2S_CTL_MODE_RJ   (2u << 4)
#define SUNXI_I2S_CTL_OUT_MUTE  (1u << 6)
#define SUNXI_I2S_CTL_SDO0_EN   (1u << 8)
#define SUNXI_I2S_CTL_SDO1_EN   (1u << 9)
#define SUNXI_I2S_CTL_SDO2_EN   (1u << 10)
#define SUNXI_I2S_CTL_SDO3_EN   (1u << 11)
#define SUNXI_I2S_CTL_LRCK_OUT  (1u << 17)
#define SUNXI_I2S_CTL_BCLK_OUT  (1u << 18)

/* SUNXI_I2S_FMT0 bits */
#define SUNXI_I2S_FMT0_SW_SHIFT        0u
#define SUNXI_I2S_FMT0_SR_SHIFT        4u
#define SUNXI_I2S_FMT0_BCLK_POL        (1u << 7)
#define SUNXI_I2S_FMT0_LRCK_PER_SHIFT  8u
#define SUNXI_I2S_FMT0_LRCK_POL        (1u << 19)

/* SUNXI_I2S_FIFOCTL bits */
#define SUNXI_I2S_FIFOCTL_TXIM         (1u << 2)  /* 1: valid data at the LSB of a write */
#define SUNXI_I2S_FIFOCTL_RXTL_SHIFT   4u
#define SUNXI_I2S_FIFOCTL_TXTL_SHIFT   12u
#define SUNXI_I2S_FIFOCTL_FRX          (1u << 24)
#define SUNXI_I2S_FIFOCTL_FTX          (1u << 25)
#define SUNXI_I2S_FIFOCTL_HUB_EN       (1u << 31)  /* one write feeds every hub FIFO; never set for a single link */

/* SUNXI_I2S_FIFOSTA bits */
#define SUNXI_I2S_FIFOSTA_RXA_CNT_MASK  0xFFu
#define SUNXI_I2S_FIFOSTA_TXE_CNT_SHIFT 16u
#define SUNXI_I2S_FIFOSTA_TXE_CNT_MASK  0xFFu
#define SUNXI_I2S_TXFIFO_SAMPLES        128u

/* SUNXI_I2S_INTCTL bits */
#define SUNXI_I2S_INTCTL_RXDRQEN       (1u << 3)
#define SUNXI_I2S_INTCTL_TXDRQEN       (1u << 7)

/* SUNXI_I2S_CLKDIV bits */
#define SUNXI_I2S_CLKDIV_MCLK_SHIFT    0u
#define SUNXI_I2S_CLKDIV_BCLK_SHIFT    4u
#define SUNXI_I2S_CLKDIV_MCLKO_EN      (1u << 8)

/* SUNXI_I2S_TX0CHSEL bits (sun50i-h6 / sun60iw2 layout) */
#define SUNXI_I2S_TXCHSEL_CHSEL_SHIFT  16u
#define SUNXI_I2S_TXCHSEL_OFFSET_SHIFT 20u

typedef struct {
    void *Context;
    uint32_t (*Read32)(void *ctx, uint32_t offset);
    void (*Write32)(void *ctx, uint32_t offset, uint32_t val);
} SUNXI_I2S_HW_IO;

typedef struct {
    uint32_t InputClockHz;   /* Module clock from CCU/PEP (e.g. 24576000 or 22579200) */
    uint32_t SampleRateHz;   /* 44100, 48000, 96000, 192000 */
    uint32_t Channels;       /* 2, 4, 6, 8 */
    uint32_t Slots;          /* >= Channels, typically 2 */
    uint32_t SlotBits;       /* 16 or 32 */
    uint32_t SampleBits;     /* 16 or 24 */
    uint32_t CodecMclkHz;    /* 0 to disable MCLK output pin */
    bool Master;             /* TRUE: SoC drives BCLK/LRCK */
} SUNXI_I2S_HW_PARAMS;

typedef struct {
    uint32_t Ctl;
    uint32_t Fmt0;
    uint32_t Fmt1;
    uint32_t FifoCtl;
    uint32_t ClkDiv;
    uint32_t ChCfg;
    uint32_t Tx0ChSel;
    uint32_t Tx0ChMap0;
    uint32_t Tx0ChMap1;
} SUNXI_I2S_REG_PLAN;

/* Encode sun8i/sun50i/sun60i I2S divider (1..192) -> register value 1..15 (0 on invalid). */
uint32_t SunxiI2sEncodeDiv(uint32_t divisor);

/* Compute all I2S/PCM v2 register values for playback. */
bool SunxiI2sComputeRegs(const SUNXI_I2S_HW_PARAMS *params, SUNXI_I2S_REG_PLAN *plan);

/* Apply computed register plan (controller stays stopped until StartTx). */
bool SunxiI2sHwConfigure(const SUNXI_I2S_HW_IO *io, const SUNXI_I2S_REG_PLAN *plan);

/* Start or stop TX playback (enables/disables TXEN + TXDRQEN if useDma). */
void SunxiI2sHwStartTx(const SUNXI_I2S_HW_IO *io, bool useDma);
void SunxiI2sHwStopTx(const SUNXI_I2S_HW_IO *io);

/* Start or stop RX capture (enables/disables RXEN + RXDRQEN if useDma). */
void SunxiI2sHwStartRx(const SUNXI_I2S_HW_IO *io, bool useDma);
void SunxiI2sHwStopRx(const SUNXI_I2S_HW_IO *io);

/* Toggle hardware output mute bit. */
void SunxiI2sHwSetMute(const SUNXI_I2S_HW_IO *io, bool mute);

/* Read hardware TX/RX sample counters & FIFO slot counts. */
uint32_t SunxiI2sHwReadTxCount(const SUNXI_I2S_HW_IO *io);
uint32_t SunxiI2sHwReadRxCount(const SUNXI_I2S_HW_IO *io);
uint32_t SunxiI2sHwTxEmptySlots(const SUNXI_I2S_HW_IO *io);
uint32_t SunxiI2sHwRxAvailSlots(const SUNXI_I2S_HW_IO *io);

/* Stop and go on without losing what is in the TX FIFO. */
void SunxiI2sHwPauseTx(const SUNXI_I2S_HW_IO *io);
void SunxiI2sHwResumeTx(const SUNXI_I2S_HW_IO *io, bool useDma);

/* Write up to maxSamples samples of sampleBytes (2 or 4) via PIO, one FIFO
 * write each. Returns samples written. */
uint32_t SunxiI2sHwWriteFifoPio(
    const SUNXI_I2S_HW_IO *io,
    const void *samples,
    uint32_t sampleBytes,
    uint32_t maxSamples);
/* Read up to maxWords 32-bit samples via PIO. Returns words transferred. */
uint32_t SunxiI2sHwReadFifoPio(
    const SUNXI_I2S_HW_IO *io,
    uint32_t *words,
    uint32_t maxWords);

#ifdef __cplusplus
}
#endif

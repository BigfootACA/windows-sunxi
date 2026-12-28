/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#include "vin_hw.h"

/*
 * Allwinner A733 (sun60iw2) ISP600 hardware register programming and DRAM
 * parameter-load buffer construction.
 *
 * Register map & sun60iw2 default register image cross-checked against
 * radxa/allwinner-bsp (cubie-aiot-v1.4.8):
 *   drivers/vin/vin-isp/isp600/isp600_reg.h
 *   drivers/vin/vin-isp/isp600/isp600_reg_cfg.{h,c}
 *   drivers/vin/vin-isp/isp_default_tbl.h
 *   drivers/vin/vin-isp/sunxi_isp.c
 *
 * Pure C module (no Windows kernel dependencies) so host unit tests can
 * validate load-buffer generation, address encoding, and MMIO sequences.
 */

/* Physical register base on A733 (sun60iw2) */
#define ISP0_PHYS                       0x05900000u
#define ISP0_WINDOW_MIN                 0x0044u     /* direct top + AHB0 regs through SAVE_LOAD_ADDR */
#define ISP0_DT_WINDOW_SIZE             0x1300u

/* Direct MMIO register offsets (ISP0, id=0, sun60iw2) */
#define ISP600_TOP_CFG0_REG             0x000u
#define ISP600_VER_CFG_REG              0x010u
#define ISP600_MAX_WIDTH_REG            0x014u
#define ISP600_MODULE_FET_REG           0x018u

#define ISP600_AHB0_BASE                0x020u
#define ISP600_AHB0_CFG0_REG            (ISP600_AHB0_BASE + 0x000u)
#define ISP600_AHB0_LOAD_ADDR_REG       (ISP600_AHB0_BASE + 0x004u)
#define ISP600_AHB0_INT_BYPASS_REG      (ISP600_AHB0_BASE + 0x008u)
#define ISP600_AHB0_INT_STATUS_REG      (ISP600_AHB0_BASE + 0x00Cu)
#define ISP600_AHB0_INTER_STATUS0_REG   (ISP600_AHB0_BASE + 0x010u)
#define ISP600_AHB0_INTER_STATUS1_REG   (ISP600_AHB0_BASE + 0x014u)
#define ISP600_AHB0_INTER_STATUS2_REG   (ISP600_AHB0_BASE + 0x018u)
#define ISP600_AHB0_SAVE_ADDR_REG       (ISP600_AHB0_BASE + 0x01Cu)
#define ISP600_AHB0_SAVE_LOAD_ADDR_REG  (ISP600_AHB0_BASE + 0x020u)  /* sun60iw2 AHB reg */

/* ISP600_TOP_CFG0_REG bits */
#define ISP600_TOP_ISP_ENABLE           (1u << 0)
#define ISP600_TOP_ISP_MODE_OFFLINE     (1u << 1)   /* 0 = ONLINE, 1 = OFFLINE */
#define ISP600_TOP_CAP_EN               (1u << 2)
#define ISP600_TOP_VER_RD_EN            (1u << 3)
#define ISP600_TOP_SRAM_CLEAR           (1u << 4)

/* ISP600_AHB0_CFG0_REG bits */
#define ISP600_AHB_CAP_EN               (1u << 0)
#define ISP600_AHB_PARA_READY           (1u << 1)
#define ISP600_AHB_RSC_UPDATE           (1u << 8)
#define ISP600_AHB_GAMMA_UPDATE         (1u << 9)
#define ISP600_AHB_DRC_UPDATE           (1u << 10)
#define ISP600_AHB_D3D_UPDATE           (1u << 13)
#define ISP600_AHB_PLTM_UPDATE          (1u << 14)
#define ISP600_AHB_CEM_UPDATE           (1u << 15)
#define ISP600_AHB_MSC_UPDATE           (1u << 16)
#define ISP600_AHB_NR_MSC_UPDATE        (1u << 18)

/* ISP600_AHB0_INT_BYPASS / INT_STATUS bits */
#define ISP600_INT_FINISH               (1u << 0)
#define ISP600_INT_START                (1u << 1)
#define ISP600_INT_PARA_SAVE            (1u << 2)
#define ISP600_INT_PARA_LOAD            (1u << 3)
#define ISP600_INT_N_LINE_START         (1u << 4)
#define ISP600_INT_HB_SHORT             (1u << 9)
#define ISP600_INT_CFG_ERROR            (1u << 10)
#define ISP600_INT_FRAME_LOST           (1u << 11)
#define ISP600_INT_INTER_FIFO_FULL      (1u << 16)
#define ISP600_INT_WDMA_FIFO_FULL       (1u << 17)
#define ISP600_INT_WDMA_OVER_BND        (1u << 18)
#define ISP600_INT_RDMA_FIFO_FULL       (1u << 19)
#define ISP600_INT_LBC_ERROR            (1u << 20)
#define ISP600_INT_DDR_RW_ERROR         (1u << 21)
#define ISP600_INT_AHB_MBUS_W           (1u << 22)

#define ISP600_INT_ERRORS \
    (ISP600_INT_HB_SHORT | ISP600_INT_CFG_ERROR | ISP600_INT_FRAME_LOST | \
     ISP600_INT_INTER_FIFO_FULL | ISP600_INT_WDMA_FIFO_FULL | ISP600_INT_WDMA_OVER_BND | \
     ISP600_INT_RDMA_FIFO_FULL | ISP600_INT_LBC_ERROR | ISP600_INT_DDR_RW_ERROR | \
     ISP600_INT_AHB_MBUS_W)

#define ISP600_INT_ENABLE_DEFAULT \
    (ISP600_INT_PARA_LOAD | ISP600_INT_PARA_SAVE | ISP600_INT_ERRORS)

/* Byte offsets inside the 0x7700-byte ISP600 load DRAM buffer */
#define ISP600_LOAD_REG_BYTES           0x1000u
/* sun60iw2 RGB area follows the register, FE and Bayer sections.
 * ISP602 uses four additional near-black entries just before the 4 KiB
 * gamma bank. IMX214 tests verify both the shadow and saturation ends.
 * Keep RGB DRC disabled when using this load image. */
#define ISP600_GAMMA_PREFIX_WORDS       4u
#define ISP600_LOAD_GAMMA_BANK          (ISP600_LOAD_REG_BYTES + 0x1800u + 0x2600u + 0x200u)
#define ISP600_LOAD_GAMMA_OFFSET        (ISP600_LOAD_GAMMA_BANK - 4u * ISP600_GAMMA_PREFIX_WORDS)
#define ISP600_LOAD_GAMMA_WORDS         (ISP600_GAMMA_PREFIX_WORDS + 0x1000u / 4u)
#define ISP600_LOAD_REG_OFFSET          0x0100u
#define ISP600_LOAD_GLOBAL_CFG0         (ISP600_LOAD_REG_OFFSET + 0x000u) /* 0x100 */
#define ISP600_LOAD_GLOBAL_CFG1         (ISP600_LOAD_REG_OFFSET + 0x004u) /* 0x104 */
#define ISP600_LOAD_INPUT_SIZE          (ISP600_LOAD_REG_OFFSET + 0x020u) /* 0x120 */
#define ISP600_LOAD_VALID_SIZE          (ISP600_LOAD_REG_OFFSET + 0x024u) /* 0x124 */
#define ISP600_LOAD_VALID_START         (ISP600_LOAD_REG_OFFSET + 0x028u) /* 0x128 */
#define ISP600_LOAD_MODULE_BYPASS0      (ISP600_LOAD_REG_OFFSET + 0x030u) /* 0x130 */
#define ISP600_LOAD_MODULE_BYPASS1      (ISP600_LOAD_REG_OFFSET + 0x034u) /* 0x134 */
#define ISP600_LOAD_CH0_EXPAND_CFG0     (ISP600_LOAD_REG_OFFSET + 0x098u) /* 0x198 */
#define ISP600_LOAD_D3D_CFG0            (ISP600_LOAD_REG_OFFSET + 0x220u) /* 0x320 */

/*
 * Q8 WB gain offsets in the ISP600 load buffer, verified on ISP602 with
 * IMX214 test patterns. BSP isp_default_tbl.h words [232..234] hold
 *   0x3A0 = 0x010001c4 (Gr=256 [31:16], R=452 [15:0]),
 *   0x3A4 = 0x01a20100 (B=418 [31:16], Gb=256 [15:0]),
 *   0x3A8 = 0x00000fff (12-bit clip).
 */
#define ISP600_LOAD_WB_GAIN0            0x03A0u
#define ISP600_LOAD_WB_GAIN1            0x03A4u

/* Byte offset inside the 0x3400-byte ISP600 save_load DRAM buffer */
#define ISP600_SAVE_LOAD_RANDOM_SEED    0x0030u

/* ISP600_LOAD_MODULE_BYPASS1 bits */
#define ISP600_MOD1_WDR_STITCH_EN       (1u << 0)
#define ISP600_MOD1_DPC_EN              (1u << 1)
#define ISP600_MOD1_CTC_EN              (1u << 2)
#define ISP600_MOD1_GCA_EN              (1u << 3)
#define ISP600_MOD1_D2D_EN              (1u << 4)
#define ISP600_MOD1_D3D_EN              (1u << 5)
#define ISP600_MOD1_BLC_EN              (1u << 6)
#define ISP600_MOD1_WB_EN               (1u << 7)
#define ISP600_MOD1_DG_EN               (1u << 8)
#define ISP600_MOD1_RSC_EN              (1u << 9)
#define ISP600_MOD1_MSC_EN              (1u << 10)
#define ISP600_MOD1_PLTM_EN             (1u << 11)
#define ISP600_MOD1_LCA_EN              (1u << 12)
#define ISP600_MOD1_SHARP_EN            (1u << 13)
#define ISP600_MOD1_CCM_EN              (1u << 14)
#define ISP600_MOD1_CNR_EN              (1u << 15)
#define ISP600_MOD1_DRC_EN              (1u << 16)
#define ISP600_MOD1_GAMMA_EN            (1u << 17)
#define ISP600_MOD1_CEM_EN              (1u << 18)
#define ISP600_MOD1_AE_EN               (1u << 24)
#define ISP600_MOD1_AF_EN               (1u << 25)
#define ISP600_MOD1_AWB_EN              (1u << 26)
#define ISP600_MOD1_AFS_EN              (1u << 27)
#define ISP600_MOD1_HIST0_EN            (1u << 28)
#define ISP600_MOD1_HIST1_EN            (1u << 29)

/* Bayer phase values for GLOBAL_CFG0[2:0] and RANDOM_SEED[30:28] */
typedef enum {
    SunxiIspFmtBggr = 4u,
    SunxiIspFmtRggb = 5u,
    SunxiIspFmtGbrg = 6u,
    SunxiIspFmtGrbg = 7u
} SUNXI_ISP_BAYER_FMT;

typedef struct {
    uint32_t InputWidth;
    uint32_t InputHeight;
    uint32_t ValidWidth;
    uint32_t ValidHeight;
    uint32_t ValidHorStart;
    uint32_t ValidVerStart;
    SUNXI_ISP_BAYER_FMT BayerFmt;
    uint32_t InputBits;         /* 8, 10, 12, 14, or 16 (10 for IMX214 RAW10) */
    uint32_t OutputBits;        /* 12 for standard ISP600 pipeline */
    bool ExpandBlcEn;           /* CH0_EXPAND_CFG0.blc_en (default true: -64 10-bit BLC) */
    uint32_t ModuleBypass0;     /* default 0 (FE/WDR off) */
    uint32_t ModuleBypass1;     /* default ISP600_MOD1_WB_EN (0x80) */
    uint32_t SpeedMode;         /* default 3 (BSP sunxi_isp_set_load_ddr) */
    uint32_t LastBlankCycle;    /* default 5 (BSP sunxi_isp_set_load_ddr) */
} SUNXI_ISP_CFG;

typedef struct {
    uint32_t BigVer;
    uint32_t SmallVer;
    uint32_t RawVer;
    uint32_t MaxWidth;
    uint32_t MaxHeight;
    uint32_t Features;
} SUNXI_ISP_VERSION;

/* Fill cfg with safe sun60iw2 RAW10 BGGR defaults for width x height. */
void SunxiIspDefaultCfg(SUNXI_ISP_CFG *cfg, uint32_t width, uint32_t height);

/*
 * Build a complete 0x7700-byte ISP600 load DRAM buffer from the sun60iw2
 * default register table plus the requested geometry, Bayer phase, expand
 * bit-depths, and module bypass masks. DRAM LUT areas (0x1000..0x76FF) are
 * zero-initialized except for the optional sRGB gamma table.
 * Returns false on invalid parameters (leaving buffer untouched).
 */
bool SunxiIspBuildLoadBuf(
    uint32_t *loadBuf,
    uint32_t bufBytes,
    const SUNXI_ISP_CFG *cfg);

/*
 * Build the 0x3400-byte ISP600 save_load DRAM buffer (zeroed except
 * RANDOM_SEED.input_fmt at +0x030[30:28]).
 */
bool SunxiIspBuildSaveLoadBuf(
    uint32_t *saveLoadBuf,
    uint32_t bufBytes,
    SUNXI_ISP_BAYER_FMT bayerFmt);

/*
 * Update Q8 white-balance gains in an initialized ISP600 load buffer.
 * Clamps each gain to 12 bits [1..4095].
 */
bool SunxiIspSetWbGains(
    uint32_t *loadBuf,
    uint32_t bufBytes,
    uint32_t gainR,
    uint32_t gainGr,
    uint32_t gainGb,
    uint32_t gainB);

/* Serialized by the ISP interrupt lock. LoadIndex is the page currently
 * owned by hardware. Requests before PARA_LOAD coalesce on the other page. */
typedef struct {
    uint32_t LoadIndex;
    uint32_t Red, Green, Blue;
    uint32_t SettleLoads;
    bool Pending;
} SUNXI_ISP_WB_STATE;

/* Returns the first modified word for cache maintenance, or NULL if unchanged. */
uint32_t *SunxiIspStageWb(SUNXI_ISP_WB_STATE *state, void *workspace, uint32_t bytes,
                          uint32_t red, uint32_t green, uint32_t blue);
uint32_t SunxiIspAdvanceLoad(SUNXI_ISP_WB_STATE *state);

/* Default table inspection helpers for host unit tests. */
uint32_t SunxiIspDefaultTableCount(void);
uint32_t SunxiIspDefaultTableWord(uint32_t index);

/*
 * Read ISP0 version, max size, and feature registers.
 * Caller MUST guarantee PCK_VI and ISP clocks are enabled before calling!
 */
bool SunxiIspReadVersion(const SUNXI_VIN_HW_IO *io, SUNXI_ISP_VERSION *out);

/* Compare full sensor dimensions (before VIPP scaling) with the probed limits. */
bool SunxiIspFitsOnline(const SUNXI_ISP_VERSION *ver, uint32_t width, uint32_t height);

/* Program ISP0 AHB addresses, enable ONLINE mode, unmask IRQs, and start capture. */
bool SunxiIspStart(
    const SUNXI_VIN_HW_IO *io,
    const SUNXI_VIN_ISP600_ADDRS *addrs,
    uint32_t tableUpdateMask);

/* Stop ISP0 capture, disable & clear IRQs, and turn off top enable. */
void SunxiIspStop(const SUNXI_VIN_HW_IO *io);

/* Read and W1C ISP0 IRQ status; also reads/clears internal error regs when errors occur. */
uint32_t SunxiIspAckIrq(
    const SUNXI_VIN_HW_IO *io,
    uint32_t *inter0Out,
    uint32_t *inter1Out,
    uint32_t *inter2Out);

/* Switch LOAD_ADDR (if non-zero) and re-assert PARA_READY after PARA_LOAD_PD. */
void SunxiIspRearmParaLoad(
    const SUNXI_VIN_HW_IO *io,
    uint32_t nextLoadWords,
    uint32_t tableUpdateMask);

/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#include "vin_hw.h"

/*
 * Allwinner A733 (sun60iw2) VIPP200 (scaler00) hardware register programming
 * and DRAM parameter-load buffer construction.
 *
 * Cross-checked against radxa/allwinner-bsp (cubie-aiot-v1.4.8):
 *   drivers/vin/vin-vipp/vipp200/vipp200_reg_i.h
 *   drivers/vin/vin-vipp/vipp200/vipp200_reg.{h,c}
 *   drivers/vin/vin-vipp/sunxi_scaler.{h,c}
 *
 * Pure C module (no Windows kernel dependencies) for host unit testing.
 */

/* Physical register base on A733 (sun60iw2) */
#define VIPP0_PHYS                      0x05910000u
#define VIPP0_WINDOW_MIN                0x0054u     /* through CH0_REG_LOAD_ADDR (0x50) */
#define VIPP0_DT_WINDOW_SIZE            0x0400u
#define VIPP200_LOAD_BUF_BYTES          0x0400u

/* Direct MMIO register offsets (VIPP0, ch 0) */
#define VIPP200_TOP_EN_REG              0x000u
#define VIPP200_VER_REG                 0x008u
#define VIPP200_FEATURE_REG             0x00Cu
#define VIPP200_INT_BYPASS_REG          0x020u
#define VIPP200_INT_STATUS_REG          0x030u
#define VIPP200_INT_STATUS1_REG         0x034u
#define VIPP200_CH0_CTRL_REG            0x040u
#define VIPP200_CH0_REG_LOAD_ADDR_REG   0x050u

/* VIPP200_TOP_EN_REG bits */
#define VIPP200_TOP_CLK_GATING_EN       (1u << 0)
#define VIPP200_TOP_CAP_EN              (1u << 1)
#define VIPP200_TOP_WORK_MODE_OFFLINE   (1u << 4)   /* 0 = ONLINE, 1 = OFFLINE */
#define VIPP200_TOP_VER_EN              (1u << 7)

/* VIPP200_CH0_CTRL_REG bits */
#define VIPP200_CH_CAP_EN               (1u << 0)
#define VIPP200_CH_PARA_READY           (1u << 2)
#define VIPP200_CH_BYPASS_MODE          (1u << 4)

/* VIPP200_INT_BYPASS / INT_STATUS bits (channel 0 + top) */
#define VIPP200_INT_ID_LOST             (1u << 0)
#define VIPP200_INT_AHB_MBUS_W          (1u << 1)
#define VIPP200_INT_CHN0_REG_LOAD       (1u << 8)
#define VIPP200_INT_CHN0_FRAME_LOST     (1u << 9)
#define VIPP200_INT_CHN0_HBLANK_SHORT   (1u << 10)
#define VIPP200_INT_CHN0_PARA_NOT_READY (1u << 11)
#define VIPP200_INT_CHN0_HSHORT         (1u << 12)
#define VIPP200_INT_CHN0_VSHORT         (1u << 13)
#define VIPP200_INT_STATUS_ALL          0xFFFFFF03u
#define VIPP200_INT_CHN0_ERRORS \
    (VIPP200_INT_ID_LOST | VIPP200_INT_AHB_MBUS_W | \
     VIPP200_INT_CHN0_FRAME_LOST | VIPP200_INT_CHN0_HBLANK_SHORT | \
     VIPP200_INT_CHN0_PARA_NOT_READY | VIPP200_INT_CHN0_HSHORT | VIPP200_INT_CHN0_VSHORT)

/* Byte offsets inside the 0x400-byte VIPP200 load DRAM buffer */
#define VIPP200_LOAD_OFFSET             0x200u
#define VIPP200_LOAD_MODULE_EN          (VIPP200_LOAD_OFFSET + 0x000u) /* 0x200 */
#define VIPP200_LOAD_SC_CFG             (VIPP200_LOAD_OFFSET + 0x004u) /* 0x204 */
#define VIPP200_LOAD_SC_SIZE            (VIPP200_LOAD_OFFSET + 0x008u) /* 0x208 */
#define VIPP200_LOAD_MODE               (VIPP200_LOAD_OFFSET + 0x020u) /* 0x220 */
#define VIPP200_LOAD_CROP_START         (VIPP200_LOAD_OFFSET + 0x030u) /* 0x230 */
#define VIPP200_LOAD_CROP_SIZE          (VIPP200_LOAD_OFFSET + 0x034u) /* 0x234 */

/* VIPP200_LOAD_MODULE_EN bits */
#define VIPP200_MOD_SC_EN               (1u << 0)
#define VIPP200_MOD_CHROMA_DS_EN        (1u << 2)
#define VIPP200_MOD_YUV2RGB_EN          (1u << 3)
#define VIPP200_MOD_CGC_F2L_EN          (1u << 4)

/* VIPP200_LOAD_MODE bits (non-SUN55IW3 = SUN60IW2 layout, vipp200_reg_i.h) */
#define VIPP200_MODE_OUT_FMT_SHIFT      4u          /* [5:4] 0=YUV420, 1=YUV422 */
#define VIPP200_MODE_IN_FMT_YUV422      (1u << 6)   /* [6] 1=YUV422 input from ISP0 */
#define VIPP200_MODE_SC_OUT_FMT_SHIFT   7u          /* [7] 0=YUV420, 1=YUV422 */

typedef enum {
    SunxiVippFmtYuv420 = 0u,
    SunxiVippFmtYuv422 = 1u
} SUNXI_VIPP_FMT;

typedef struct {
    uint32_t InWidth;
    uint32_t InHeight;
    uint32_t CropLeft;
    uint32_t CropTop;
    uint32_t CropWidth;
    uint32_t CropHeight;
    uint32_t OutWidth;
    uint32_t OutHeight;
    SUNXI_VIPP_FMT OutFmt;
} SUNXI_VIPP_CFG;

/* Compute VIPP200 scaler weight_shift (matches BSP sunxi_scaler.c __scaler_w_shift). */
uint32_t SunxiVippCalcWeightShift(uint32_t xRatio, uint32_t yRatio);

/* Fill cfg for 1:1 or downscaled YUV420 (NV12) output without cropping. */
void SunxiVippDefaultCfg(
    SUNXI_VIPP_CFG *cfg,
    uint32_t inWidth,
    uint32_t inHeight,
    uint32_t outWidth,
    uint32_t outHeight);

/*
 * Build the 0x400-byte VIPP200 register-load DRAM buffer.
 * Returns false on invalid dimensions/crop/ratios (leaving buffer untouched).
 */
bool SunxiVippBuildLoadBuf(
    uint32_t *loadBuf,
    uint32_t bufBytes,
    const SUNXI_VIPP_CFG *cfg);

/* Read VIPP0 version and feature registers (caller guarantees PCK_VI & POST0 clk ON). */
bool SunxiVippReadVersion(
    const SUNXI_VIN_HW_IO *io,
    uint32_t *bigVerOut,
    uint32_t *smallVerOut,
    uint32_t *featureOut);

/* Program VIPP0 ONLINE mode with 4-byte-aligned <2^34 load DMA address and start capture. */
bool SunxiVippStart(const SUNXI_VIN_HW_IO *io, uint64_t loadDmaAddr);

/* Stop VIPP0 channel 0 and top capture/clock gating, disable & clear IRQs. */
void SunxiVippStop(const SUNXI_VIN_HW_IO *io);

/* Read and W1C VIPP0 IRQ status. */
uint32_t SunxiVippAckIrq(const SUNXI_VIN_HW_IO *io);

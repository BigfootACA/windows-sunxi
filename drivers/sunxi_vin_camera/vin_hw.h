/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#ifdef _KERNEL_MODE
#include <ntddk.h>
typedef UINT8  uint8_t;
typedef UINT16 uint16_t;
typedef UINT32 uint32_t;
typedef UINT64 uint64_t;
#ifndef __cplusplus
typedef BOOLEAN bool;
#ifndef true
#define true  TRUE
#define false FALSE
#endif
#endif
#else
#include <stdbool.h>
#include <stdint.h>
#endif

/*
 * Allwinner A733 (sun60iw2) CSIC: the DMA writer ("BK") and the CSIC_TOP input routing.
 *
 * Source: A733 User Manual V0.91 (TRM), section 16.1. Page numbers below are PDF pages
 * ("p."); the printed page label is the PDF page minus 20 (p.1047 is printed 1027).
 * Cross-check where the TRM leaves something open: Allwinner GPL BSP, github.com/radxa/
 * allwinner-bsp commit 65cfe558f1b1fee58e1f128378b98e3ac206500f (2026-11-17),
 * drivers/vin/vin-video/dma140/dma140_reg{_i.h,.c} (sun60iw2 builds dma140, see
 * drivers/vin/Makefile) and drivers/vin/vin-video/vin_video.c. Only register facts are
 * taken from it; every use is marked "BSP".
 */

/* ---- register windows (TRM p.872-873, 16.1.7) ------------------------------------------- */

#define CSIC_TOP_PHYS                0x05800800u   /* CSIC_TOP */
#define CSIC_DMA0_PHYS               0x05830000u   /* CSIC_DMA0; DMA1..5 at +0x1000 each */
#define CSIC_DMA_PHYS_STRIDE         0x1000u
#define CSIC_DMA_COUNT               6u
#define CSIC_DMA_WINDOW_MIN          0x2A4u        /* through CH0_PIXELS_ADD_VAL (0x2A0) */
#define CSIC_TOP_WINDOW_MIN          0x0B8u        /* through DMA5_INPUT_SEL (0xB4) */

/* ---- CSIC_DMA window: top block (TRM p.881-882, 16.1.7.5) ------------------------------- */

#define CSIC_DMA_TOP_REG             0x000u  /* p.1035-1036, default 0x7000_0000 */
#define CSIC_DMA_MUL_CH_CFG_REG      0x004u  /* p.1036-1037, default 0x0001_1000 */
#define CSIC_DMA_TOP_INT_EN_REG      0x100u  /* p.1041 */
#define CSIC_DMA_TOP_INT_STA_REG     0x104u  /* p.1041, W1C */
#define CSIC_DMA_FEATURE_REG         0x1F4u  /* p.1042, default 0x0000_0040 */

/* CSIC_DMA_TOP_REG fields (p.1035-1036) */
#define CSIC_DMA_TOP_BK_TOP_EN               (1u << 0)   /* module enable */
#define CSIC_DMA_TOP_FRM_RATE_CNT_EN         (1u << 1)
#define CSIC_DMA_TOP_FS_FRM_CNT_EN           (1u << 5)
#define CSIC_DMA_TOP_MIN_SDR_WR_SIZE_MASK    (3u << 8)   /* [9:8] 0: 256 B (forced with HFLIP) */
#define CSIC_DMA_TOP_FLIP_SIZE_SW            (1u << 28)  /* FLIP_SIZE_CFG_MODE  1: software */
#define CSIC_DMA_TOP_BUF_LENGTH_SW           (1u << 29)  /* BUF_LENGTH_CFG_MODE 1: software */
#define CSIC_DMA_TOP_VFLIP_BUF_ADDR_SW       (1u << 30)  /* VFLIP_BUF_ADDR_CFG_MODE 1: software */

/*
 * What this driver keeps in CSIC_DMA_TOP_REG (besides BK_TOP_EN): the strides it computed
 * (BUF_LENGTH software), flip size and vflip start address computed by the hardware (as
 * BSP vin_video.c vin_subdev_logic_s_stream sets both modes to 0), 256-byte minimum
 * writes, Fsync frame counter on (BSP csic_frame_cnt_enable).
 */
#define CSIC_DMA_TOP_DRIVER_CFG      (CSIC_DMA_TOP_BUF_LENGTH_SW | CSIC_DMA_TOP_FS_FRM_CNT_EN)

/* ---- CSIC_DMA window: channel 0 (TRM p.882-883; CH1..3 at +0x200 each) ------------------ */

#define CSIC_DMA_CH0_BASE                 0x200u
#define CSIC_DMA_CH_STRIDE                0x200u
#define CSIC_DMA_CH0_EN_REG               0x200u  /* p.1042 */
#define CSIC_DMA_CH0_CFG_REG              0x204u  /* p.1042-1045 */
#define CSIC_DMA_CH0_FRM_LOST_CNT_REG     0x208u  /* p.1045-1046 */
#define CSIC_DMA_CH0_FRM_MSK_CFG_REG      0x20Cu  /* p.1046 */
#define CSIC_DMA_CH0_HSIZE_REG            0x210u  /* p.1046, default 0x0500_0000 */
#define CSIC_DMA_CH0_VSIZE_REG            0x214u  /* p.1046-1047, default 0x02d0_0000 */
#define CSIC_DMA_CH0_VCROP_CFG_REG        0x218u  /* p.1047 */
#define CSIC_DMA_CH0_F0_BUFA_REG          0x220u  /* p.1047, Y / single plane */
#define CSIC_DMA_CH0_F0_BUFA_RESULT_REG   0x224u  /* p.1047, read-only (debug) */
#define CSIC_DMA_CH0_F1_BUFA_REG          0x228u  /* p.1048, Cb or CbCr */
#define CSIC_DMA_CH0_F1_BUFA_RESULT_REG   0x22Cu  /* p.1048, read-only */
#define CSIC_DMA_CH0_F2_BUFA_REG          0x230u  /* p.1048, Cr (3-plane only) */
#define CSIC_DMA_CH0_F2_BUFA_RESULT_REG   0x234u  /* p.1048, read-only */
#define CSIC_DMA_CH0_BUF_LEN_REG          0x238u  /* p.1049, default 0x0280_0500 */
#define CSIC_DMA_CH0_FLIP_SIZE_REG        0x23Cu  /* p.1049, default 0x02d0_0500 */
#define CSIC_DMA_CH0_CAP_STA_REG          0x24Cu  /* p.1049-1050, read-only */
#define CSIC_DMA_CH0_INT_EN_REG           0x250u  /* p.1050-1052 */
#define CSIC_DMA_CH0_INT_STA_REG          0x254u  /* p.1052-1053, W1C */
#define CSIC_DMA_CH0_LINE_CNT_REG         0x258u  /* p.1053 */
#define CSIC_DMA_CH0_PCLK_STAT_REG        0x270u  /* p.1054 */
#define CSIC_DMA_CH0_BUF_ADDR_FIFO0_ENTRY_REG 0x280u /* p.1054, FIFO mode only (not used) */
#define CSIC_DMA_CH0_BUF_TH_REG           0x28Cu  /* p.1055 */
#define CSIC_DMA_CH0_ABN_MSK_REG          0x298u  /* p.1056-1058 */
#define CSIC_DMA_CH0_PIXELS_ADD_EN_REG    0x29Cu  /* p.1058 */
#define CSIC_DMA_CH0_PIXELS_ADD_VAL_REG   0x2A0u  /* p.1058 */

/* CSIC_DMA_CH0_EN_REG (p.1042) */
#define CSIC_DMA_CH_EN_CAP_EN             (1u << 0)
#define CSIC_DMA_CH_EN_BUF_ADDR_FIFO_MODE (1u << 7)   /* 0: buffer address register mode */
#define CSIC_DMA_CH_EN_FRM_DROP_EN        (1u << 8)

/* CSIC_DMA_CH0_CAP_STA_REG (p.1049-1050): CAP_STA [0] capture in progress, FIELD_STA [2]. */
#define CSIC_DMA_CAP_STA_BUSY             (1u << 0)

/* CSIC_DMA_CH0_CFG_REG (p.1043-1045) */
#define CSIC_DMA_CFG_OUTPUT_FMT_SHIFT     16u         /* [19:16] */
#define CSIC_DMA_CFG_OUTPUT_FMT_MASK      (0xFu << 16)
#define CSIC_DMA_CFG_VFLIP_EN             (1u << 13)
#define CSIC_DMA_CFG_HFLIP_EN             (1u << 12)
#define CSIC_DMA_CFG_FIELD_EITHER         (2u << 10)  /* FIELD_SEL [11:10] 2: either field */

/*
 * OUTPUT_FMT codes (p.1043-1044). Their meaning depends on the input format the parser
 * delivers: RAW input (raw-8 0, raw-10 1, raw-12 2, ..., rgb565 8, rgb888 9, prgb888
 * 0xA), YUV422 / YUV420 input (UV combined: field 420 = 5, frame 420 = 6; VU combined:
 * field 420 = 9, frame 420 = 0xA). "Field" is what BSP vin_video.c uses for progressive
 * input (cfg.fmt = flag ? FRAME_* : FIELD_*, flag set only for interlaced fields).
 */
#define CSIC_DMA_FMT_RAW8                 0x0u
#define CSIC_DMA_FMT_RAW10                0x1u
#define CSIC_DMA_FMT_RGB565               0x8u
#define CSIC_DMA_FMT_FIELD_YUV420_UV      0x5u
#define CSIC_DMA_FMT_FIELD_YUV420_VU      0x9u

/* HSIZE / VSIZE (p.1046-1047): LEN [29:16], START [13:0], 14 bits each, in pixel units. */
#define CSIC_DMA_SIZE_LEN_SHIFT           16u
#define CSIC_DMA_SIZE_FIELD_MAX           0x3FFFu
/* BUF_LEN (p.1049): BUF_LEN_C [31:16], BUF_LEN (Y) [15:0], bytes per line. */
#define CSIC_DMA_BUF_LEN_C_SHIFT          16u
#define CSIC_DMA_BUF_LEN_MAX              0xFFFFu
/* FLIP_SIZE (p.1049): VER_LEN [29:16] lines, VALID_LEN [14:0] pixel components. */
#define CSIC_DMA_FLIP_VER_LEN_SHIFT       16u
#define CSIC_DMA_FLIP_VALID_LEN_MAX       0x7FFFu

/*
 * F0/F1/F2_BUFA (p.1047-1048) are 32-bit fields; the TRM gives no unit. BSP dma140_reg.c
 * (ADDR_BIT_R_SHIFT 2, __csic_dma_buffer_address) writes addr >> 2 and reads it back << 2:
 * word addresses, so the DMA reaches 2^34 bytes and every plane starts 4-byte aligned.
 */
#define CSIC_DMA_ADDR_SHIFT               2u
#define CSIC_DMA_ADDR_LIMIT               (1ull << 34)

/* CH0_INT_EN / CH0_INT_STA bit numbers (p.1050-1053); EN bit n enables STA bit n. */
#define CSIC_DMA_INT_CD                   (1u << 0)   /* capture done */
#define CSIC_DMA_INT_FD                   (1u << 1)   /* frame done */
#define CSIC_DMA_INT_FIFO_OF              (1u << 2)   /* FIFO 0 overflow */
#define CSIC_DMA_INT_LC                   (1u << 5)   /* line counter reached */
#define CSIC_DMA_INT_LI_OF                (1u << 6)   /* line information FIFO overflow (BSP: HB_OF) */
#define CSIC_DMA_INT_VS                   (1u << 7)   /* vsync: buffer address latched for this frame */
#define CSIC_DMA_INT_BUF_ADDR_FIFO        (1u << 13)
#define CSIC_DMA_INT_STORED_FRM_CNT       (1u << 14)
#define CSIC_DMA_INT_FRM_LOST             (1u << 15)  /* frame came while the last one was processed */
#define CSIC_DMA_INT_LBC_HBLKMIN          (1u << 16)
#define CSIC_DMA_INT_BUF_ADDR_UNDERFLOW   (1u << 17)
#define CSIC_DMA_INT_BUF_ADDR_OVERFLOW    (1u << 18)
#define CSIC_DMA_INT_PIXEL_MISS           (1u << 19)
#define CSIC_DMA_INT_PIXEL_REDUNDANT      (1u << 20)
#define CSIC_DMA_INT_LINE_MISS            (1u << 21)
#define CSIC_DMA_INT_LINE_REDUNDANT       (1u << 22)
#define CSIC_DMA_INT_LACK_HBLANK          (1u << 23)
#define CSIC_DMA_INT_ALL                  0x00FFE0E7u /* every defined bit; [31:24], [12:8], [4:3] reserved */

/* What this driver logs as a lost or damaged frame (enabled while the DMA runs). */
#define CSIC_DMA_INT_ERRORS               (CSIC_DMA_INT_FIFO_OF | CSIC_DMA_INT_LI_OF | \
                                           CSIC_DMA_INT_FRM_LOST | CSIC_DMA_INT_BUF_ADDR_UNDERFLOW | \
                                           CSIC_DMA_INT_BUF_ADDR_OVERFLOW | CSIC_DMA_INT_PIXEL_MISS | \
                                           CSIC_DMA_INT_PIXEL_REDUNDANT | CSIC_DMA_INT_LINE_MISS | \
                                           CSIC_DMA_INT_LINE_REDUNDANT | CSIC_DMA_INT_LACK_HBLANK)

/* ---- CSIC_TOP window (TRM p.873-874, 16.1.7.2) ------------------------------------------ */

#define CSIC_TOP_EN_REG                   0x000u  /* p.891-892 */
#define CSIC_TOP_ISP0_INPUT0_SEL_REG      0x030u  /* p.895-896 */
#define CSIC_TOP_ISP_INPUT_SEL_REG(isp, ch) (0x030u + 0x10u * (isp) + 4u * (ch))  /* p.873-874 */
#define CSIC_TOP_DMA0_INPUT_SEL_REG       0x0A0u  /* p.915 */
#define CSIC_TOP_DMA_INPUT_SEL_REG(dma)   (0x0A0u + 4u * (dma))                   /* p.874 */
/*
 * ISPn_INPUTm_SEL [3:0] = 4 * parser + parser channel (p.896, p.900).
 * DMAn_INPUT_SEL  [3:0] = 4 * ISP + ISP channel (p.915). Only ISP0 exists; ISP1/2/3 are
 * pass-through channels (notes on p.900 and p.915): the raw path this driver uses.
 */
#define CSIC_TOP_SEL_MASK                 0xFu

/* ---- driver interface ------------------------------------------------------------------- */

/* VIN pixel format enum (also the START_STREAM ABI value) */
typedef enum {
    SunxiVinFmtYuyv   = 0u,   /* packed bytes through the RAW-8 writer (parser in raw mode) */
    SunxiVinFmtNv12   = 1u,
    SunxiVinFmtNv21   = 2u,
    SunxiVinFmtRgb565 = 3u,
    SunxiVinFmtRaw10  = 4u    /* one pixel per 16-bit word (BSP buf_len_y = width * 2) */
} SUNXI_VIN_FORMAT;

typedef struct {
    void *Context;
    uint32_t (*Read32)(void *ctx, uint32_t offset);
    void (*Write32)(void *ctx, uint32_t offset, uint32_t val);
} SUNXI_VIN_HW_IO;

typedef struct {
    uint32_t Width;     /* pixels */
    uint32_t Height;    /* lines */
    uint32_t RoiX;      /* first pixel / line taken from the parser output */
    uint32_t RoiY;
    uint32_t StrideY;   /* bytes per line, luma / single plane */
    uint32_t StrideC;   /* bytes per line, CbCr plane (NV12 / NV21) */
    SUNXI_VIN_FORMAT Format;
    bool HFlip;
    bool VFlip;
} SUNXI_VIN_CFG;

/* How the writer counts a format. */
typedef struct {
    uint32_t OutputFmt;          /* CSIC_DMA_FMT_* */
    uint32_t UnitsPerPixel;      /* HSIZE "pixel units" (p.866, 16.1.5.4) per image pixel */
    uint32_t ComponentsPerPixel; /* FLIP_SIZE VALID_LEN components per image pixel (BSP flip_mul) */
    uint32_t BytesPerPixelY;     /* minimum StrideY = Width * this */
    bool TwoPlanes;              /* F1 = interleaved CbCr (FIFO1, p.866 table 16-5), StrideC >= Width */
} SUNXI_VIN_FORMAT_INFO;

bool SunxiVinFormatInfo(SUNXI_VIN_FORMAT fmt, SUNXI_VIN_FORMAT_INFO *info);
/* CH0_CFG value for a format; 0 and *ok = false for an unknown format. */
uint32_t SunxiVinEncodeFormatCfg(SUNXI_VIN_FORMAT fmt, bool hflip, bool vflip, bool *ok);
/* Stops the writer, then programs CSIC_DMA_TOP_REG (module off), CFG, sizes and strides. */
bool SunxiVinHwConfigure(const SUNXI_VIN_HW_IO *io, const SUNXI_VIN_CFG *cfg);
/* F0/F1_BUFA. false (nothing written) unless both are 4-byte aligned and below 2^34. */
bool SunxiVinHwSetBuffer(const SUNXI_VIN_HW_IO *io, uint64_t lumaDma, uint64_t chromaDma);
/* Module on, status cleared, interrupts on (VS, FD, errors; CD too if !continuous), capture on. */
void SunxiVinHwStart(const SUNXI_VIN_HW_IO *io, bool continuous);
/*
 * CAP_EN = 0 only. In video capture the writer still finishes the frame it is in and then
 * raises CD (p.1052, CD_INT_EN): memory stays in use until SunxiVinHwCaptureBusy is false.
 */
void SunxiVinHwStopCapture(const SUNXI_VIN_HW_IO *io);
/* CH0_CAP_STA.CAP_STA: a frame is being captured. */
bool SunxiVinHwCaptureBusy(const SUNXI_VIN_HW_IO *io);
/* Everything off: CAP_EN, interrupts, BK_TOP_EN; status cleared. */
void SunxiVinHwStop(const SUNXI_VIN_HW_IO *io);
/* Reads and write-1-clears CH0_INT_STA; returns the bits that were set. */
uint32_t SunxiVinHwAckIrq(const SUNXI_VIN_HW_IO *io);
/*
 * CSIC_TOP: DMA dma takes pass-through ISP isp (1..3) channel ispCh, fed by parser parser
 * channel parserCh. Never routes through ISP0 (the real ISP). false (nothing written) on
 * an index out of range.
 */
bool SunxiVinTopRoute(const SUNXI_VIN_HW_IO *top, uint32_t dma, uint32_t isp, uint32_t ispCh,
                      uint32_t parser, uint32_t parserCh);
/*
 * CSIC_TOP: Route parser channel parserCh -> real hardware ISP0 channel ispCh ->
 * VIPP/DMA dma. false (nothing written) on an index out of range.
 */
bool SunxiVinTopRouteIsp0(const SUNXI_VIN_HW_IO *top, uint32_t dma, uint32_t ispCh,
                          uint32_t parser, uint32_t parserCh);
/* DMA index (0..5) of a CSIC_DMA window from its physical base; false if it is none. */
bool SunxiVinDmaIndexFromPhys(uint64_t phys, uint32_t *dma);

/* ISP600 on sun60iw2, single input. BSP 65cfe558, drivers/vin/vin-isp:
 * isp600/isp600_reg_cfg.h (sizes), sunxi_isp.c (ISP_600 buffer order).
 * These are byte offsets in a private DMA allocation, never MMIO offsets. */
#define VIN_ISP600_SAVE_BYTES       0x6A00u
#define VIN_ISP600_SHARED_BYTES     0x3400u
#define VIN_ISP600_IMAGE_BYTES      0x7700u
#define VIN_ISP600_TEMPLATE_OFFSET  (VIN_ISP600_SAVE_BYTES + VIN_ISP600_SHARED_BYTES)
#define VIN_ISP600_LOAD0_OFFSET     (VIN_ISP600_TEMPLATE_OFFSET + VIN_ISP600_IMAGE_BYTES)
#define VIN_ISP600_LOAD1_OFFSET     (VIN_ISP600_LOAD0_OFFSET + VIN_ISP600_IMAGE_BYTES)
#define VIN_ISP600_WORKSPACE_BYTES  (VIN_ISP600_LOAD1_OFFSET + VIN_ISP600_IMAGE_BYTES)

typedef struct {
    uint32_t SaveWords;
    uint32_t SharedWords;
    uint32_t LoadWords[2];
} SUNXI_VIN_ISP600_ADDRS;

/* Require a single device-visible span inside the 32-bit VIN aperture.
 * The caller owns the mapping and synchronizes access with the ISP. */
bool SunxiVinIsp600Addresses(uint64_t deviceBase, uint64_t bytes, SUNXI_VIN_ISP600_ADDRS *out);

/* Update geometry in one inactive, pre-populated ISP600 load image.
 * Preserve Bayer phase and reserved bits. Failure leaves the image intact. */
bool SunxiVinIsp600Crop(uint32_t *image, uint32_t imageBytes, uint32_t inputWidth, uint32_t inputHeight,
                        uint32_t left, uint32_t top, uint32_t width, uint32_t height);

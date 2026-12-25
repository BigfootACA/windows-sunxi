/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "vin_hw.h"

/* Register and field sources: vin_hw.h. */

bool SunxiVinIsp600Addresses(uint64_t deviceBase, uint64_t bytes, SUNXI_VIN_ISP600_ADDRS *out)
{
    /* BSP isp600_reg_cfg.c programs all three AHB address types in words.
     * Check the end of the second image before computing any offsets. */
    if (!out || !deviceBase || (deviceBase & 3u) || bytes < VIN_ISP600_WORKSPACE_BYTES ||
        deviceBase > (1ull << 32) - VIN_ISP600_WORKSPACE_BYTES)
        return false;
    out->SaveWords = (uint32_t)(deviceBase >> 2);
    out->SharedWords = (uint32_t)((deviceBase + VIN_ISP600_SAVE_BYTES) >> 2);
    out->LoadWords[0] = (uint32_t)((deviceBase + VIN_ISP600_LOAD0_OFFSET) >> 2);
    out->LoadWords[1] = (uint32_t)((deviceBase + VIN_ISP600_LOAD1_OFFSET) >> 2);
    return true;
}

bool SunxiVinIsp600Crop(uint32_t *image, uint32_t imageBytes, uint32_t inputWidth, uint32_t inputHeight,
                        uint32_t left, uint32_t top, uint32_t width, uint32_t height)
{
    /* BSP isp600_reg.h and bsp_isp_set_size: pixel counts, not last indices.
     * Keep whole 2x2 Bayer cells in this fixed-phase path. */
    if (!image || imageBytes < VIN_ISP600_IMAGE_BYTES || !width || !height ||
        inputWidth > 0x3FFFu || inputHeight > 0x3FFFu || left > 0x1FFFu || top > 0x1FFFu ||
        ((left | top | width | height) & 1u) || width > inputWidth || height > inputHeight ||
        left > inputWidth - width || top > inputHeight - height)
        return false;
    /* Load register area at byte 0x100 in the image, followed by relative
     * offsets 0x20 (input), 0x24 (valid size), 0x28 (valid origin). */
    image[0x120u / 4] = (image[0x120u / 4] & 0xC000C000u) | inputWidth | (inputHeight << 16);
    image[0x124u / 4] = (image[0x124u / 4] & 0xC000C000u) | width | (height << 16);
    image[0x128u / 4] = (image[0x128u / 4] & 0xE000E000u) | left | (top << 16);
    return true;
}

bool SunxiVinFormatInfo(SUNXI_VIN_FORMAT fmt, SUNXI_VIN_FORMAT_INFO *info)
{
    SUNXI_VIN_FORMAT_INFO i = { 0u, 0u, 0u, 0u, false };
    if (!info) return false;
    switch (fmt) {
    case SunxiVinFmtYuyv:
        /*
         * No YUV422 packed output exists (p.1043-1044: YUV input is written planar or
         * UV combined only). YUYV bytes pass the RAW-8 writer as components, so a line
         * is 2 * Width components (p.866: RAW pixel unit = one component).
         */
        i.OutputFmt = CSIC_DMA_FMT_RAW8; i.UnitsPerPixel = 2u; i.ComponentsPerPixel = 2u;
        i.BytesPerPixelY = 2u; i.TwoPlanes = false;
        break;
    case SunxiVinFmtNv12:
        /* Y in FIFO0, CbCr in FIFO1 (p.866 table 16-5); BSP: hor_len = width, flip_mul 2. */
        i.OutputFmt = CSIC_DMA_FMT_FIELD_YUV420_UV; i.UnitsPerPixel = 1u; i.ComponentsPerPixel = 2u;
        i.BytesPerPixelY = 1u; i.TwoPlanes = true;
        break;
    case SunxiVinFmtNv21:
        i.OutputFmt = CSIC_DMA_FMT_FIELD_YUV420_VU; i.UnitsPerPixel = 1u; i.ComponentsPerPixel = 2u;
        i.BytesPerPixelY = 1u; i.TwoPlanes = true;
        break;
    case SunxiVinFmtRgb565:
        /* RAW-input table code 8; BSP: buf_len_y = width * 2, hor_len = width, flip_mul 2. */
        i.OutputFmt = CSIC_DMA_FMT_RGB565; i.UnitsPerPixel = 1u; i.ComponentsPerPixel = 2u;
        i.BytesPerPixelY = 2u; i.TwoPlanes = false;
        break;
    case SunxiVinFmtRaw10:
        /* BSP: buf_len_y = width * 2 (one 16-bit word per pixel), hor_len = width, flip_mul 1. */
        i.OutputFmt = CSIC_DMA_FMT_RAW10; i.UnitsPerPixel = 1u; i.ComponentsPerPixel = 1u;
        i.BytesPerPixelY = 2u; i.TwoPlanes = false;
        break;
    default:
        return false;
    }
    *info = i;
    return true;
}

uint32_t SunxiVinEncodeFormatCfg(SUNXI_VIN_FORMAT fmt, bool hflip, bool vflip, bool *ok)
{
    SUNXI_VIN_FORMAT_INFO info;
    const bool known = SunxiVinFormatInfo(fmt, &info);
    if (ok) *ok = known;
    if (!known) return 0u;
    uint32_t cfg = (info.OutputFmt << CSIC_DMA_CFG_OUTPUT_FMT_SHIFT) | CSIC_DMA_CFG_FIELD_EITHER;
    if (hflip) cfg |= CSIC_DMA_CFG_HFLIP_EN;
    if (vflip) cfg |= CSIC_DMA_CFG_VFLIP_EN;
    return cfg;
}

static void Wr(const SUNXI_VIN_HW_IO *io, uint32_t off, uint32_t val)
{
    io->Write32(io->Context, off, val);
}

bool SunxiVinHwConfigure(const SUNXI_VIN_HW_IO *io, const SUNXI_VIN_CFG *cfg)
{
    SUNXI_VIN_FORMAT_INFO info;
    bool ok = false;
    if (!io || !io->Write32 || !cfg || !SunxiVinFormatInfo(cfg->Format, &info)) return false;
    if (cfg->Width == 0u || cfg->Height == 0u || cfg->Width > 8191u || cfg->Height > 8191u) return false;

    const uint64_t horLen = (uint64_t)cfg->Width * info.UnitsPerPixel;
    const uint64_t horStart = (uint64_t)cfg->RoiX * info.UnitsPerPixel;
    const uint64_t validLen = (uint64_t)cfg->Width * info.ComponentsPerPixel;
    const uint64_t rowY = (uint64_t)cfg->Width * info.BytesPerPixelY;
    if (horLen > CSIC_DMA_SIZE_FIELD_MAX || horStart > CSIC_DMA_SIZE_FIELD_MAX ||
        cfg->RoiY > CSIC_DMA_SIZE_FIELD_MAX || validLen > CSIC_DMA_FLIP_VALID_LEN_MAX) {
        return false;
    }
    if (cfg->StrideY < rowY || cfg->StrideY > CSIC_DMA_BUF_LEN_MAX) return false;
    uint32_t strideC = cfg->StrideY;        /* one plane: BSP writes buf_len_c = buf_len_y */
    if (info.TwoPlanes) {
        if (cfg->StrideC < cfg->Width || cfg->StrideC > CSIC_DMA_BUF_LEN_MAX) return false;   /* Width/2 CbCr pairs */
        strideC = cfg->StrideC;
    }
    const uint32_t chCfg = SunxiVinEncodeFormatCfg(cfg->Format, cfg->HFlip, cfg->VFlip, &ok);
    if (!ok) return false;

    /* Writer off before anything changes (p.1042 CAP_EN, p.1036 BK_TOP_EN). */
    Wr(io, CSIC_DMA_CH0_EN_REG, 0u);
    Wr(io, CSIC_DMA_CH0_INT_EN_REG, 0u);
    Wr(io, CSIC_DMA_TOP_REG, CSIC_DMA_TOP_DRIVER_CFG);
    Wr(io, CSIC_DMA_MUL_CH_CFG_REG, 0u);            /* one channel */
    Wr(io, CSIC_DMA_CH0_CFG_REG, chCfg);
    Wr(io, CSIC_DMA_CH0_FRM_MSK_CFG_REG, 0u);       /* no frame masked */
    Wr(io, CSIC_DMA_CH0_VCROP_CFG_REG, 0u);
    Wr(io, CSIC_DMA_CH0_HSIZE_REG, ((uint32_t)horLen << CSIC_DMA_SIZE_LEN_SHIFT) | (uint32_t)horStart);
    Wr(io, CSIC_DMA_CH0_VSIZE_REG, (cfg->Height << CSIC_DMA_SIZE_LEN_SHIFT) | cfg->RoiY);
    Wr(io, CSIC_DMA_CH0_BUF_LEN_REG, (strideC << CSIC_DMA_BUF_LEN_C_SHIFT) | cfg->StrideY);
    /* Read-only while FLIP_SIZE_CFG_MODE = 0 (hardware); written like BSP csic_dma_flip_size. */
    Wr(io, CSIC_DMA_CH0_FLIP_SIZE_REG, (cfg->Height << CSIC_DMA_FLIP_VER_LEN_SHIFT) | (uint32_t)validLen);
    Wr(io, CSIC_DMA_CH0_F2_BUFA_REG, 0u);           /* no third plane */
    Wr(io, CSIC_DMA_CH0_ABN_MSK_REG, 0u);
    Wr(io, CSIC_DMA_CH0_PIXELS_ADD_EN_REG, 0u);
    Wr(io, CSIC_DMA_CH0_INT_STA_REG, CSIC_DMA_INT_ALL);
    return true;
}

bool SunxiVinHwSetBuffer(const SUNXI_VIN_HW_IO *io, uint64_t lumaDma, uint64_t chromaDma)
{
    const uint64_t align = (1ull << CSIC_DMA_ADDR_SHIFT) - 1u;
    if (!io || !io->Write32) return false;
    if ((lumaDma & align) || (chromaDma & align) || lumaDma >= CSIC_DMA_ADDR_LIMIT ||
        chromaDma >= CSIC_DMA_ADDR_LIMIT) {
        return false;
    }
    Wr(io, CSIC_DMA_CH0_F0_BUFA_REG, (uint32_t)(lumaDma >> CSIC_DMA_ADDR_SHIFT));
    Wr(io, CSIC_DMA_CH0_F1_BUFA_REG, (uint32_t)(chromaDma >> CSIC_DMA_ADDR_SHIFT));
    return true;
}

void SunxiVinHwStart(const SUNXI_VIN_HW_IO *io, bool continuous)
{
    if (!io || !io->Write32) return;
    /* BSP vin_video.c order: addresses (caller), module on, clear status, interrupts, CAP_EN. */
    Wr(io, CSIC_DMA_TOP_REG, CSIC_DMA_TOP_DRIVER_CFG | CSIC_DMA_TOP_BK_TOP_EN);
    Wr(io, CSIC_DMA_CH0_INT_STA_REG, CSIC_DMA_INT_ALL);
    uint32_t mask = CSIC_DMA_INT_VS | CSIC_DMA_INT_FD | CSIC_DMA_INT_ERRORS;
    if (!continuous) mask |= CSIC_DMA_INT_CD;
    Wr(io, CSIC_DMA_CH0_INT_EN_REG, mask);
    Wr(io, CSIC_DMA_CH0_EN_REG, CSIC_DMA_CH_EN_CAP_EN);   /* register mode, no drop */
}

void SunxiVinHwStopCapture(const SUNXI_VIN_HW_IO *io)
{
    if (!io || !io->Write32) return;
    Wr(io, CSIC_DMA_CH0_EN_REG, 0u);
}

bool SunxiVinHwCaptureBusy(const SUNXI_VIN_HW_IO *io)
{
    if (!io || !io->Read32) return false;
    return (io->Read32(io->Context, CSIC_DMA_CH0_CAP_STA_REG) & CSIC_DMA_CAP_STA_BUSY) != 0u;
}

void SunxiVinHwStop(const SUNXI_VIN_HW_IO *io)
{
    if (!io || !io->Write32) return;
    Wr(io, CSIC_DMA_CH0_EN_REG, 0u);
    Wr(io, CSIC_DMA_CH0_INT_EN_REG, 0u);
    Wr(io, CSIC_DMA_TOP_REG, CSIC_DMA_TOP_DRIVER_CFG);
    Wr(io, CSIC_DMA_CH0_INT_STA_REG, CSIC_DMA_INT_ALL);
}

uint32_t SunxiVinHwAckIrq(const SUNXI_VIN_HW_IO *io)
{
    if (!io || !io->Read32 || !io->Write32) return 0u;
    const uint32_t sta = io->Read32(io->Context, CSIC_DMA_CH0_INT_STA_REG) & CSIC_DMA_INT_ALL;
    if (sta != 0u) Wr(io, CSIC_DMA_CH0_INT_STA_REG, sta);
    return sta;
}

bool SunxiVinTopRoute(const SUNXI_VIN_HW_IO *top, uint32_t dma, uint32_t isp, uint32_t ispCh,
                      uint32_t parser, uint32_t parserCh)
{
    if (!top || !top->Write32) return false;
    if (dma >= CSIC_DMA_COUNT || isp < 1u || isp > 3u || ispCh > 3u || parser > 3u || parserCh > 3u) return false;
    Wr(top, CSIC_TOP_ISP_INPUT_SEL_REG(isp, ispCh), (parser * 4u + parserCh) & CSIC_TOP_SEL_MASK);
    Wr(top, CSIC_TOP_DMA_INPUT_SEL_REG(dma), (isp * 4u + ispCh) & CSIC_TOP_SEL_MASK);
    return true;
}

bool SunxiVinTopRouteIsp0(const SUNXI_VIN_HW_IO *top, uint32_t dma, uint32_t ispCh,
                          uint32_t parser, uint32_t parserCh)
{
    if (!top || !top->Write32) return false;
    if (dma >= CSIC_DMA_COUNT || ispCh > 3u || parser > 3u || parserCh > 3u) return false;
    Wr(top, CSIC_TOP_ISP_INPUT_SEL_REG(0u, ispCh), (parser * 4u + parserCh) & CSIC_TOP_SEL_MASK);
    Wr(top, CSIC_TOP_DMA_INPUT_SEL_REG(dma), ispCh & CSIC_TOP_SEL_MASK);
    return true;
}

bool SunxiVinDmaIndexFromPhys(uint64_t phys, uint32_t *dma)
{
    if (!dma || phys < CSIC_DMA0_PHYS) return false;
    const uint64_t off = phys - CSIC_DMA0_PHYS;
    if ((off % CSIC_DMA_PHYS_STRIDE) != 0u || off / CSIC_DMA_PHYS_STRIDE >= CSIC_DMA_COUNT) return false;
    *dma = (uint32_t)(off / CSIC_DMA_PHYS_STRIDE);
    return true;
}

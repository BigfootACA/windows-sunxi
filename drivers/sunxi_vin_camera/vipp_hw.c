/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "vipp_hw.h"

#ifdef _KERNEL_MODE
#include <ntddk.h>
#define VIPP_MEMSET(dst, val, len) RtlFillMemory((dst), (len), (val))
#else
#include <string.h>
#define VIPP_MEMSET(dst, val, len) memset((dst), (val), (len))
#endif

#define VIPP_MIN_IN_WIDTH       192u
#define VIPP_MIN_IN_HEIGHT      128u
#define VIPP_MAX_WIDTH          4224u
#define VIPP_MAX_HEIGHT         4224u
#define VIPP_MIN_OUT_WIDTH      16u
#define VIPP_MIN_OUT_HEIGHT     10u
#define VIPP_MIN_RATIO          256u
#define VIPP_MAX_RATIO          4096u
#define VIPP_ADDR_SHIFT         2u
#define VIPP_ADDR_LIMIT         (1ull << 34)

static uint32_t Rd(const SUNXI_VIN_HW_IO *io, uint32_t off)
{
    return (io && io->Read32) ? io->Read32(io->Context, off) : 0u;
}

static void Wr(const SUNXI_VIN_HW_IO *io, uint32_t off, uint32_t val)
{
    if (io && io->Write32) io->Write32(io->Context, off, val);
}

static void ClrSet(const SUNXI_VIN_HW_IO *io, uint32_t off, uint32_t mask, uint32_t val)
{
    const uint32_t cur = Rd(io, off);
    Wr(io, off, (cur & ~mask) | (val & mask));
}

static int AbsInt(int v)
{
    return (v < 0) ? -v : v;
}

uint32_t SunxiVippCalcWeightShift(uint32_t xRatio, uint32_t yRatio)
{
    /* BSP sunxi_scaler.c __scaler_w_shift (VIPP_200 branch). */
    const int xr = (int)(xRatio >> 8) + 1;
    const int yr = (int)(yRatio >> 8) + 1;
    int weightShiftBak = 0;
    int weightShift;

    for (weightShift = 17; weightShift > 0; --weightShift) {
        int sumWeight = 0;
        for (int m = 0; m <= xr; ++m) {
            for (int n = 0; n <= yr; ++n) {
                const int dy = (int)yRatio - AbsInt((n << 8) - (yr << 7));
                const int dx = (int)xRatio - AbsInt((m << 8) - (xr << 7));
                sumWeight += (dy * dx) >> (weightShift + 8);
            }
        }
        if (sumWeight > 0 && sumWeight < 256) {
            weightShiftBak = weightShift;
        }
        if (sumWeight > 255 && sumWeight < 486) {
            break;
        }
    }
    if (weightShift == 0) {
        weightShift = weightShiftBak;
    }
    return (uint32_t)weightShift;
}

void SunxiVippDefaultCfg(
    SUNXI_VIPP_CFG *cfg,
    uint32_t inWidth,
    uint32_t inHeight,
    uint32_t outWidth,
    uint32_t outHeight)
{
    if (!cfg) return;
    cfg->InWidth = inWidth;
    cfg->InHeight = inHeight;
    cfg->CropLeft = 0u;
    cfg->CropTop = 0u;
    cfg->CropWidth = inWidth;
    cfg->CropHeight = inHeight;
    cfg->OutWidth = outWidth;
    cfg->OutHeight = outHeight;
    cfg->OutFmt = SunxiVippFmtYuv420;
}

bool SunxiVippBuildLoadBuf(
    uint32_t *loadBuf,
    uint32_t bufBytes,
    const SUNXI_VIPP_CFG *cfg)
{
    if (!loadBuf || !cfg || bufBytes < VIPP200_LOAD_BUF_BYTES) return false;
    if (cfg->InWidth < VIPP_MIN_IN_WIDTH || cfg->InWidth > VIPP_MAX_WIDTH ||
        cfg->InHeight < VIPP_MIN_IN_HEIGHT || cfg->InHeight > VIPP_MAX_HEIGHT) {
        return false;
    }
    if (cfg->OutWidth < VIPP_MIN_OUT_WIDTH || cfg->OutWidth > cfg->CropWidth ||
        cfg->OutHeight < VIPP_MIN_OUT_HEIGHT || cfg->OutHeight > cfg->CropHeight) {
        return false;
    }
    if (cfg->CropWidth == 0u || cfg->CropHeight == 0u ||
        cfg->CropLeft > cfg->InWidth || cfg->CropTop > cfg->InHeight ||
        cfg->CropWidth > cfg->InWidth - cfg->CropLeft ||
        cfg->CropHeight > cfg->InHeight - cfg->CropTop) {
        return false;
    }
    if ((cfg->CropLeft & 1u) || (cfg->CropWidth & 1u) || (cfg->CropHeight & 1u) ||
        (cfg->OutWidth & 1u) || (cfg->OutHeight & 1u)) {
        return false;
    }
    if (cfg->OutFmt != SunxiVippFmtYuv420 && cfg->OutFmt != SunxiVippFmtYuv422) {
        return false;
    }

    const uint32_t xRatio = (256u * cfg->CropWidth) / cfg->OutWidth;
    const uint32_t yRatio = (256u * cfg->CropHeight) / cfg->OutHeight;
    if (xRatio < VIPP_MIN_RATIO || xRatio > VIPP_MAX_RATIO ||
        yRatio < VIPP_MIN_RATIO || yRatio > VIPP_MAX_RATIO) {
        return false;
    }

    const uint32_t wShift = SunxiVippCalcWeightShift(xRatio, yRatio);

    VIPP_MEMSET(loadBuf, 0, VIPP200_LOAD_BUF_BYTES);

    /*
     * VIPP200 on sun60iw2 has MAX_OSD_NUM == 0, so the scaler itself performs
     * YUV422 -> YUV420 vertical chroma downsampling even at 1:1 (xRatio=yRatio=256).
     */
    loadBuf[VIPP200_LOAD_MODULE_EN / 4u] = VIPP200_MOD_SC_EN;
    loadBuf[VIPP200_LOAD_SC_CFG / 4u] =
        (xRatio & 0x1FFFu) |
        ((yRatio & 0x1FFFu) << 14u) |
        ((wShift & 0x1Fu) << 27u);
    loadBuf[VIPP200_LOAD_SC_SIZE / 4u] =
        (cfg->OutWidth & 0x1FFFu) |
        ((cfg->OutHeight & 0x1FFFu) << 16u);
    loadBuf[VIPP200_LOAD_MODE / 4u] =
        (((uint32_t)cfg->OutFmt & 0x3u) << VIPP200_MODE_OUT_FMT_SHIFT) |
        VIPP200_MODE_IN_FMT_YUV422 |
        (((uint32_t)cfg->OutFmt & 0x1u) << VIPP200_MODE_SC_OUT_FMT_SHIFT);
    loadBuf[VIPP200_LOAD_CROP_START / 4u] =
        (cfg->CropLeft & 0x1FFFu) |
        ((cfg->CropTop & 0x1FFFu) << 16u);
    loadBuf[VIPP200_LOAD_CROP_SIZE / 4u] =
        (cfg->CropWidth & 0x1FFFu) |
        ((cfg->CropHeight & 0x1FFFu) << 16u);
    return true;
}

bool SunxiVippReadVersion(
    const SUNXI_VIN_HW_IO *io,
    uint32_t *bigVerOut,
    uint32_t *smallVerOut,
    uint32_t *featureOut)
{
    if (!io || !io->Read32 || !io->Write32) return false;
    ClrSet(io, VIPP200_TOP_EN_REG, VIPP200_TOP_VER_EN, VIPP200_TOP_VER_EN);
    const uint32_t ver = Rd(io, VIPP200_VER_REG);
    const uint32_t feat = Rd(io, VIPP200_FEATURE_REG);
    ClrSet(io, VIPP200_TOP_EN_REG, VIPP200_TOP_VER_EN, 0u);
    if (bigVerOut) *bigVerOut = (ver >> 12u) & 0xFFFu;
    if (smallVerOut) *smallVerOut = ver & 0xFFFu;
    if (featureOut) *featureOut = feat;
    return true;
}

bool SunxiVippStart(const SUNXI_VIN_HW_IO *io, uint64_t loadDmaAddr)
{
    if (!io || !io->Read32 || !io->Write32) return false;
    if (loadDmaAddr == 0u || (loadDmaAddr & 3u) != 0u || loadDmaAddr >= VIPP_ADDR_LIMIT) {
        return false;
    }

    /* Stop channel 0 & top before reconfiguring (BSP sunxi_scaler_logic_s_stream). */
    Wr(io, VIPP200_CH0_CTRL_REG, 0u);
    ClrSet(io, VIPP200_TOP_EN_REG, VIPP200_TOP_CAP_EN, 0u);

    /* ONLINE mode (work_mode = 0), top clock gating enabled. */
    ClrSet(io, VIPP200_TOP_EN_REG,
           VIPP200_TOP_WORK_MODE_OFFLINE | VIPP200_TOP_CLK_GATING_EN,
           VIPP200_TOP_CLK_GATING_EN);

    /* Clear pending status & unmask channel 0 error IRQs. */
    Wr(io, VIPP200_INT_STATUS_REG, VIPP200_INT_STATUS_ALL);
    Wr(io, VIPP200_INT_BYPASS_REG, VIPP200_INT_CHN0_ERRORS);

    /* Point channel 0 at the 0x400-byte load buffer (word address). */
    Wr(io, VIPP200_CH0_REG_LOAD_ADDR_REG, (uint32_t)(loadDmaAddr >> VIPP_ADDR_SHIFT));

    /* Enable top capture, mark params ready, then enable channel 0 capture. */
    ClrSet(io, VIPP200_TOP_EN_REG, VIPP200_TOP_CAP_EN, VIPP200_TOP_CAP_EN);
    ClrSet(io, VIPP200_CH0_CTRL_REG, VIPP200_CH_PARA_READY, VIPP200_CH_PARA_READY);
    ClrSet(io, VIPP200_CH0_CTRL_REG, VIPP200_CH_CAP_EN, VIPP200_CH_CAP_EN);
    return true;
}

void SunxiVippStop(const SUNXI_VIN_HW_IO *io)
{
    if (!io || !io->Read32 || !io->Write32) return;
    /* BSP vipp_chn_cap_disable_para_notready: clear both bits in one write. */
    ClrSet(io, VIPP200_CH0_CTRL_REG, VIPP200_CH_CAP_EN | VIPP200_CH_PARA_READY, 0u);
    ClrSet(io, VIPP200_TOP_EN_REG, VIPP200_TOP_CAP_EN | VIPP200_TOP_CLK_GATING_EN, 0u);
    Wr(io, VIPP200_INT_BYPASS_REG, 0u);
    Wr(io, VIPP200_INT_STATUS_REG, VIPP200_INT_STATUS_ALL);
}

uint32_t SunxiVippAckIrq(const SUNXI_VIN_HW_IO *io)
{
    if (!io || !io->Read32 || !io->Write32) return 0u;
    const uint32_t sta = Rd(io, VIPP200_INT_STATUS_REG) & VIPP200_INT_STATUS_ALL;
    if (sta != 0u) {
        Wr(io, VIPP200_INT_STATUS_REG, sta);
    }
    return sta;
}

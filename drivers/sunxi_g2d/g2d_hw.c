/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "g2d_hw.h"
#include "blit_validate.h"

/*
 * G2D mixer path used by every mixer job (one frame, no RCQ):
 *
 *   V0 (video layer, any format) --+                 +--> CSC2 (YUV->RGB) --> WB --> memory
 *                                  +--> VSU? --> BLD +
 *   UI2 (RGB layer, blend only) ---+  (pipe 0 = V0, pipe 1 = UI2)
 *
 * Fill: V0 describes the destination rectangle with its fill colour enabled
 * (V0 then reads no memory). Copy / scale / CSC: V0 reads the source.
 * Blend: V0 = background (pipe 0, bottom), UI2 = foreground (pipe 1, top);
 * the Porter-Duff "source" is pipe 1.
 *
 * Each job first resets the mixer (AHB reset low then high), so every
 * register not written below is back at its reset value.
 *
 * Alpha: the blender implements non-premultiplied Porter-Duff unless a pipe
 * is flagged premultiplied (BLD_PREMUL) and the output is kept
 * premultiplied (BLD_OUT_COLOR bit 0). The layer attribute's premul field
 * is NOT that flag: it makes the layer multiply its colour by its alpha
 * (measured on the A7Z), so it stays 0. RGB jobs treat every surface as
 * premultiplied, the Windows convention (DWM, D2D): a blend then computes
 * Cs + Cd (1 - As), and a single-layer copy or fill over the blender's
 * transparent fill is bit exact, including pixels whose alpha is 0 (BGRX
 * surfaces). YUV sources are blended unflagged, as in the BSP.
 */

typedef struct {
    uint32_t HwFmt;
    uint32_t Bpp;    /* bytes per pixel of plane 0 */
    bool     Yuv;
    bool     Yuv420; /* chroma half width and half height (NV12/NV21) */
} G2D_FMT_INFO;

static bool LookupFormat(uint32_t fmt, G2D_FMT_INFO *info)
{
    switch (fmt) {
    case SUNXI_G2D_FMT_BGRA8:
        info->HwFmt = SUNXI_G2D_HWFMT_ARGB8888; info->Bpp = 4u; info->Yuv = false; info->Yuv420 = false;
        return true;
    case SUNXI_G2D_FMT_RGB565:
        info->HwFmt = SUNXI_G2D_HWFMT_RGB565; info->Bpp = 2u; info->Yuv = false; info->Yuv420 = false;
        return true;
    case SUNXI_G2D_FMT_NV12:
        info->HwFmt = SUNXI_G2D_HWFMT_NV12; info->Bpp = 1u; info->Yuv = true; info->Yuv420 = true;
        return true;
    case SUNXI_G2D_FMT_NV21:
        info->HwFmt = SUNXI_G2D_HWFMT_NV21; info->Bpp = 1u; info->Yuv = true; info->Yuv420 = true;
        return true;
    case SUNXI_G2D_FMT_YUYV:
        info->HwFmt = SUNXI_G2D_HWFMT_YUYV; info->Bpp = 2u; info->Yuv = true; info->Yuv420 = false;
        return true;
    default:
        return false;
    }
}

static uint32_t PackSize(uint32_t w, uint32_t h)
{
    return (((h - 1u) & 0x1FFFu) << 16) | ((w - 1u) & 0x1FFFu);
}

static bool DimOk(uint32_t w, uint32_t h, uint32_t max)
{
    return w != 0u && h != 0u && w <= max && h <= max;
}

static void W(const SUNXI_G2D_HW_IO *io, uint32_t off, uint32_t val)
{
    io->Write32(io->Context, off, val);
}

static uint32_t Lo32(uint64_t a) { return (uint32_t)(a & 0xFFFFFFFFULL); }
static uint32_t Hi8(uint64_t a)  { return (uint32_t)((a >> 32) & 0xFFULL); }

/* Porter-Duff factors in BLD_CTRL: [3:0] source colour, [11:8] destination
 * colour, [19:16] source alpha, [27:24] destination alpha; factor 0 = 0,
 * 1 = 1, 2 = the other layer's alpha, 3 = 1 - the other layer's alpha.
 * Source = pipe 1 (top), destination = pipe 0 (bottom). */
static uint32_t EncodePorterDuff(SUNXI_G2D_BLEND_MODE mode)
{
    switch (mode) {
    case SunxiG2dBlendSrc:     return 0x00010001u; /* Fs = 1,      Fd = 0 */
    case SunxiG2dBlendSrcOver: return 0x03010301u; /* Fs = 1,      Fd = 1 - As */
    case SunxiG2dBlendDstOver: return 0x01030103u; /* Fs = 1 - Ad, Fd = 1 */
    case SunxiG2dBlendSrcIn:   return 0x00020002u; /* Fs = Ad,     Fd = 0 */
    case SunxiG2dBlendDstIn:   return 0x02000200u; /* Fs = 0,      Fd = As */
    case SunxiG2dBlendAdd:     return 0x01010101u; /* Fs = 1,      Fd = 1 */
    default:                   return 0x03010301u;
    }
}

/*
 * Limited-range YCbCr to full-range RGB, coefficients x 1024 (13-bit signed
 * fields), constants in pixel units x 1024 (20-bit signed fields). Rows are
 * R, G, B; columns Y, Cb, Cr, constant. Computed from
 *   R = 255/219 (Y-16)                      + 255/224 * 2(1-Kr) (Cr-128)
 *   G = 255/219 (Y-16) - 255/224 * 2(1-Kb)Kb/Kg (Cb-128)
 *                      - 255/224 * 2(1-Kr)Kr/Kg (Cr-128)
 *   B = 255/219 (Y-16) + 255/224 * 2(1-Kb) (Cb-128)
 * with Kr, Kb = 0.299, 0.114 (BT.601) or 0.2126, 0.0722 (BT.709), each
 * coefficient rounded, then constant = -(16 cY + 128 cCb + 128 cCr) from
 * the rounded values (test_g2d_hw.c recomputes this in floating point).
 */
static const int32_t kYuvToRgb601[12] = {
    1192,    0, 1634, -228224,
    1192, -401, -832,  138752,
    1192, 2066,    0, -283520,
};
static const int32_t kYuvToRgb709[12] = {
    1192,    0, 1836, -254080,
    1192, -218, -546,   78720,
    1192, 2163,    0, -295936,
};

void SunxiG2dHwCscYuvToRgb(bool bt709, uint32_t out[12])
{
    const int32_t *m = bt709 ? kYuvToRgb709 : kYuvToRgb601;
    for (uint32_t i = 0u; i < 12u; ++i) out[i] = (uint32_t)m[i];
}

/* 4-tap linear interpolation for phase p of 32: taps {0, 64-2p, 2p, 0}. */
static uint32_t LinearTap(uint32_t p)
{
    return ((2u * p) << 16) | ((64u - 2u * p) << 8);
}

uint32_t SunxiG2dHwReadVersion(const SUNXI_G2D_HW_IO *io)
{
    if (!io || !io->Read32) return 0u;
    return io->Read32(io->Context, SUNXI_G2D_VERSION);
}

void SunxiG2dHwResetAll(const SUNXI_G2D_HW_IO *io)
{
    if (!io || !io->Write32) return;
    W(io, SUNXI_G2D_AHB_RST, 0u);
    W(io, SUNXI_G2D_SCLK_GATE, SUNXI_G2D_GATE_MIXER | SUNXI_G2D_GATE_ROT);
    W(io, SUNXI_G2D_HCLK_GATE, SUNXI_G2D_GATE_MIXER | SUNXI_G2D_GATE_ROT);
    W(io, SUNXI_G2D_AHB_RST, SUNXI_G2D_RST_MIXER_RELEASE | SUNXI_G2D_RST_ROT_RELEASE);
    W(io, SUNXI_G2D_MCLK_GATE, SUNXI_G2D_MCLK_GATE_EN);
    W(io, SUNXI_G2D_MIXER_INT, SUNXI_G2D_MIXER_INT_FINISH);
    W(io, SUNXI_G2D_ROT_INT, SUNXI_G2D_ROT_INT_FINISH);
}

void SunxiG2dHwQuiesce(const SUNXI_G2D_HW_IO *io)
{
    if (!io || !io->Write32) return;
    W(io, SUNXI_G2D_MIXER_INT, SUNXI_G2D_MIXER_INT_FINISH);
    W(io, SUNXI_G2D_ROT_INT, SUNXI_G2D_ROT_INT_FINISH);
    W(io, SUNXI_G2D_MIXER_CTL, 0u);
    W(io, SUNXI_G2D_ROT_CTL, 0u);
    W(io, SUNXI_G2D_AHB_RST, 0u);
    W(io, SUNXI_G2D_MCLK_GATE, 0u);
    W(io, SUNXI_G2D_SCLK_GATE, 0u);
    W(io, SUNXI_G2D_HCLK_GATE, 0u);
}

/* Reset the mixer only (the rotator keeps running), keep its clocks on. */
static void MixerReset(const SUNXI_G2D_HW_IO *io)
{
    W(io, SUNXI_G2D_SCLK_GATE, SUNXI_G2D_GATE_MIXER | SUNXI_G2D_GATE_ROT);
    W(io, SUNXI_G2D_HCLK_GATE, SUNXI_G2D_GATE_MIXER | SUNXI_G2D_GATE_ROT);
    W(io, SUNXI_G2D_MCLK_GATE, SUNXI_G2D_MCLK_GATE_EN);
    W(io, SUNXI_G2D_AHB_RST, SUNXI_G2D_RST_ROT_RELEASE);
    W(io, SUNXI_G2D_AHB_RST, SUNXI_G2D_RST_MIXER_RELEASE | SUNXI_G2D_RST_ROT_RELEASE);
    /* Layers and units the job does not use stay off. */
    W(io, SUNXI_G2D_V0_ATTR, 0u);
    W(io, SUNXI_G2D_UI0_BASE + SUNXI_G2D_UI_ATTR, 0u);
    W(io, SUNXI_G2D_UI1_BASE + SUNXI_G2D_UI_ATTR, 0u);
    W(io, SUNXI_G2D_UI2_BASE + SUNXI_G2D_UI_ATTR, 0u);
    W(io, SUNXI_G2D_VSU_CTRL, 0u);
    W(io, SUNXI_G2D_BLD_CS_CTRL, 0u);
    W(io, SUNXI_G2D_BLD_PREMUL, 0u);
    W(io, SUNXI_G2D_BLD_CK_CTRL, 0u);
}

/* V0 reading one image (plane 0 at addr0, optional chroma plane at addr1). */
static void SetV0(const SUNXI_G2D_HW_IO *io, uint32_t attr, uint32_t w, uint32_t h,
                  uint32_t pitch0, uint64_t addr0, uint32_t pitch1, uint64_t addr1)
{
    const uint32_t size = PackSize(w, h);
    W(io, SUNXI_G2D_V0_ATTR, attr);
    W(io, SUNXI_G2D_V0_MEM, size);
    W(io, SUNXI_G2D_V0_COOR, 0u);
    W(io, SUNXI_G2D_V0_PITCH0, pitch0);
    W(io, SUNXI_G2D_V0_PITCH1, pitch1);
    W(io, SUNXI_G2D_V0_PITCH2, 0u);
    W(io, SUNXI_G2D_V0_LADDR0, Lo32(addr0));
    W(io, SUNXI_G2D_V0_LADDR1, Lo32(addr1));
    W(io, SUNXI_G2D_V0_LADDR2, 0u);
    W(io, SUNXI_G2D_V0_HADDR, Hi8(addr0) | (Hi8(addr1) << 8));
    W(io, SUNXI_G2D_V0_WINSIZE, size);
}

static void SetUi(const SUNXI_G2D_HW_IO *io, uint32_t base, uint32_t attr, uint32_t w,
                  uint32_t h, uint32_t pitch, uint64_t addr)
{
    const uint32_t size = PackSize(w, h);
    W(io, base + SUNXI_G2D_UI_ATTR, attr);
    W(io, base + SUNXI_G2D_UI_MEM, size);
    W(io, base + SUNXI_G2D_UI_COOR, 0u);
    W(io, base + SUNXI_G2D_UI_PITCH, pitch);
    W(io, base + SUNXI_G2D_UI_LADDR, Lo32(addr));
    W(io, base + SUNXI_G2D_UI_HADDR, Hi8(addr));
    W(io, base + SUNXI_G2D_UI_WINSIZE, size);
}

/* Blender: pipe 0 always, pipe 1 when twoInputs; output size w x h. */
static void SetBlender(const SUNXI_G2D_HW_IO *io, uint32_t w, uint32_t h, bool twoInputs,
                       uint32_t ctrl, bool yuvSource)
{
    const uint32_t premul = yuvSource ? 0u : (twoInputs ? 3u : 1u);
    const uint32_t size = PackSize(w, h);
    W(io, SUNXI_G2D_BLD_EN_CTRL, SUNXI_G2D_BLD_P0_EN | SUNXI_G2D_BLD_P0_FCEN |
                                 (twoInputs ? SUNXI_G2D_BLD_P1_EN : 0u));
    W(io, SUNXI_G2D_BLD_FILLC(0), yuvSource ? SUNXI_G2D_BLD_YUV_BLACK : 0u);
    W(io, SUNXI_G2D_BLD_FILLC(1), yuvSource ? SUNXI_G2D_BLD_YUV_BLACK : 0u);
    W(io, SUNXI_G2D_BLD_MEM_SIZE(0), size);
    W(io, SUNXI_G2D_BLD_MEM_COOR(0), 0u);
    W(io, SUNXI_G2D_BLD_MEM_SIZE(1), twoInputs ? size : 0u);
    W(io, SUNXI_G2D_BLD_MEM_COOR(1), 0u);
    W(io, SUNXI_G2D_BLD_BK_COLOR, 0u);
    W(io, SUNXI_G2D_BLD_OUT_SIZE, size);
    W(io, SUNXI_G2D_BLD_CTRL, ctrl);
    W(io, SUNXI_G2D_BLD_PREMUL, premul);
    W(io, SUNXI_G2D_BLD_OUT_COLOR, yuvSource ? SUNXI_G2D_BLD_OUT_YUV : SUNXI_G2D_BLD_OUT_PREMUL);
    W(io, SUNXI_G2D_BLD_ROP_CTRL, SUNXI_G2D_BLD_ROP_DEFAULT);
    W(io, SUNXI_G2D_BLD_ROP_CH3_INDEX0, SUNXI_G2D_BLD_ROP_CH3_DEFAULT);
}

static void SetWriteBack(const SUNXI_G2D_HW_IO *io, uint32_t hwFmt, uint32_t w, uint32_t h,
                         uint32_t pitch0, uint64_t addr0)
{
    W(io, SUNXI_G2D_WB_ATTR, hwFmt & 0x3Fu);
    W(io, SUNXI_G2D_WB_SIZE, PackSize(w, h));
    W(io, SUNXI_G2D_WB_PITCH0, pitch0);
    W(io, SUNXI_G2D_WB_PITCH1, 0u);
    W(io, SUNXI_G2D_WB_PITCH2, 0u);
    W(io, SUNXI_G2D_WB_LADDR0, Lo32(addr0));
    W(io, SUNXI_G2D_WB_HADDR0, Hi8(addr0));
    W(io, SUNXI_G2D_WB_LADDR1, 0u);
    W(io, SUNXI_G2D_WB_HADDR1, 0u);
    W(io, SUNXI_G2D_WB_LADDR2, 0u);
    W(io, SUNXI_G2D_WB_HADDR2, 0u);
}

static void MixerStart(const SUNXI_G2D_HW_IO *io)
{
    W(io, SUNXI_G2D_MIXER_INT, SUNXI_G2D_MIXER_INT_FINISH | SUNXI_G2D_MIXER_INT_FINISH_EN);
    W(io, SUNXI_G2D_MIXER_CTL, SUNXI_G2D_MIXER_CTL_START);
}

/* Scaler for V0 -> blender: input inW x inH of the given format, output outW x outH. */
static void SetScaler(const SUNXI_G2D_HW_IO *io, const G2D_FMT_INFO *f, uint32_t inW,
                      uint32_t inH, uint32_t outW, uint32_t outH)
{
    const uint32_t yh = (uint32_t)(((uint64_t)inW << SUNXI_G2D_VSU_STEP_FRAC_BITS) / outW);
    const uint32_t yv = (uint32_t)(((uint64_t)inH << SUNXI_G2D_VSU_STEP_FRAC_BITS) / outH);
    uint32_t cw, ch, chStep, cvStep, cvPhase;

    /* Chroma siting of video (H.264/HEVC chroma_sample_loc_type 0, MPEG-2,
     * BT.601 4:2:2): horizontally co-sited with the even luma column, so
     * the horizontal phase is 0; 4:2:0 vertically between two luma rows,
     * a phase of -1/4 chroma row (12.20 fixed point). Measured on the
     * board with VE-decoded frames: both phases at -1/4 (the BSP's
     * choice) shifts chroma right by 1/4 chroma pixel. */
    if (f->Yuv420) {
        cw = (inW + 1u) >> 1; ch = (inH + 1u) >> 1;
        chStep = yh; cvStep = yv;           /* half-resolution chroma */
        cvPhase = 0xFFFC0000u;
    } else if (f->Yuv) {                    /* packed 4:2:2 */
        cw = (inW + 1u) >> 1; ch = inH;
        chStep = yh; cvStep = yv << 1;
        cvPhase = 0u;
    } else {
        cw = inW; ch = inH;
        chStep = yh << 1; cvStep = yv << 1;
        cvPhase = 0u;
    }

    W(io, SUNXI_G2D_VSU_OUT_SIZE, PackSize(outW, outH));
    W(io, SUNXI_G2D_VSU_GLB_ALPHA, 0xFFu);
    W(io, SUNXI_G2D_VSU_Y_SIZE, PackSize(inW, inH));
    W(io, SUNXI_G2D_VSU_Y_HSTEP, yh << 1);
    W(io, SUNXI_G2D_VSU_Y_VSTEP, yv << 1);
    W(io, SUNXI_G2D_VSU_Y_HPHASE, 0u);
    W(io, SUNXI_G2D_VSU_Y_VPHASE, 0u);
    W(io, SUNXI_G2D_VSU_C_SIZE, PackSize(cw, ch));
    W(io, SUNXI_G2D_VSU_C_HSTEP, chStep);
    W(io, SUNXI_G2D_VSU_C_VSTEP, cvStep);
    W(io, SUNXI_G2D_VSU_C_HPHASE, 0u);
    W(io, SUNXI_G2D_VSU_C_VPHASE, cvPhase);
    /* The coefficient RAM is CPU-accessible only while COEF_ACCESS is set,
     * and the scaler uses it only after COEF_ACCESS is cleared again. */
    const uint32_t ctrl = SUNXI_G2D_VSU_EN | (f->Yuv420 ? SUNXI_G2D_VSU_FILTER_YUV : 0u);
    W(io, SUNXI_G2D_VSU_CTRL, ctrl | SUNXI_G2D_VSU_COEF_ACCESS);
    for (uint32_t p = 0u; p < SUNXI_G2D_VSU_PHASES; ++p) {
        const uint32_t tap = LinearTap(p);
        W(io, SUNXI_G2D_VSU_Y_HCOEF(p), tap);
        W(io, SUNXI_G2D_VSU_Y_VCOEF(p), tap);
        W(io, SUNXI_G2D_VSU_C_HCOEF(p), tap);
    }
    W(io, SUNXI_G2D_VSU_CTRL, ctrl);
}

bool SunxiG2dHwStartFill(const SUNXI_G2D_HW_IO *io, const SUNXI_G2D_FILL_DESC *desc)
{
    G2D_FMT_INFO f;
    if (!io || !io->Write32 || !desc) return false;
    if (!DimOk(desc->Width, desc->Height, SUNXI_G2D_MAX_DIM)) return false;
    if (desc->DstPitch == 0u || desc->DstPhys == 0u) return false;
    if (!LookupFormat(desc->Format, &f) || f.Yuv) return false;

    const uint64_t dst = desc->DstPhys + (uint64_t)desc->DstY * desc->DstPitch +
                         (uint64_t)desc->DstX * f.Bpp;

    MixerReset(io);
    /* V0 covers the destination rectangle and supplies the colour itself. */
    SetV0(io, SUNXI_G2D_LAY_ATTR_EN | SUNXI_G2D_LAY_FILL_EN | (f.HwFmt << SUNXI_G2D_LAY_FMT_SHIFT) |
              (0xFFu << SUNXI_G2D_LAY_GALPHA_SHIFT),
          desc->Width, desc->Height, desc->DstPitch, dst, 0u, 0u);
    W(io, SUNXI_G2D_V0_FILLC, desc->FillArgb);
    SetBlender(io, desc->Width, desc->Height, false, EncodePorterDuff(SunxiG2dBlendSrcOver), false);
    SetWriteBack(io, f.HwFmt, desc->Width, desc->Height, desc->DstPitch, dst);
    MixerStart(io);
    return true;
}

bool SunxiG2dHwStartBlit(const SUNXI_G2D_HW_IO *io, const SUNXI_G2D_BLIT_DESC *desc)
{
    G2D_FMT_INFO f;
    if (!io || !io->Write32 || !desc) return false;
    if (!DimOk(desc->Width, desc->Height, SUNXI_G2D_MAX_DIM)) return false;
    if (desc->SrcPitch == 0u || desc->DstPitch == 0u || desc->SrcPhys == 0u || desc->DstPhys == 0u) return false;
    if (!LookupFormat(desc->Format, &f) || f.Yuv) return false;

    const uint64_t src = desc->SrcPhys + (uint64_t)desc->SrcY * desc->SrcPitch +
                         (uint64_t)desc->SrcX * f.Bpp;
    const uint64_t dst = desc->DstPhys + (uint64_t)desc->DstY * desc->DstPitch +
                         (uint64_t)desc->DstX * f.Bpp;

    MixerReset(io);
    SetV0(io, SUNXI_G2D_LAY_ATTR_EN | (f.HwFmt << SUNXI_G2D_LAY_FMT_SHIFT) |
              (0xFFu << SUNXI_G2D_LAY_GALPHA_SHIFT),
          desc->Width, desc->Height, desc->SrcPitch, src, 0u, 0u);
    /* SRCOVER onto the blender's transparent-black pipe-0 fill = exact copy. */
    SetBlender(io, desc->Width, desc->Height, false, EncodePorterDuff(SunxiG2dBlendSrcOver), false);
    SetWriteBack(io, f.HwFmt, desc->Width, desc->Height, desc->DstPitch, dst);
    MixerStart(io);
    return true;
}

bool SunxiG2dHwStartBlend(const SUNXI_G2D_HW_IO *io, const SUNXI_G2D_BLEND_DESC *desc)
{
    G2D_FMT_INFO f;
    if (!io || !io->Write32 || !desc) return false;
    if (!DimOk(desc->Width, desc->Height, SUNXI_G2D_MAX_DIM)) return false;
    if (!desc->SrcPhys || !desc->BgPhys || !desc->DstPhys ||
        !desc->SrcPitch || !desc->BgPitch || !desc->DstPitch) return false;
    if (!LookupFormat(desc->Format, &f) || f.Yuv) return false;
    if (desc->UseGlobalAlpha > 2u) return false;

    uint32_t alphaMode = SUNXI_G2D_LAY_ALPHA_PIXEL;
    if (desc->UseGlobalAlpha == 1u)      alphaMode = SUNXI_G2D_LAY_ALPHA_GLOBAL;
    else if (desc->UseGlobalAlpha == 2u) alphaMode = SUNXI_G2D_LAY_ALPHA_MIXED;

    MixerReset(io);
    /* Background: V0 -> pipe 0 (bottom). */
    SetV0(io, SUNXI_G2D_LAY_ATTR_EN | (f.HwFmt << SUNXI_G2D_LAY_FMT_SHIFT) |
              (0xFFu << SUNXI_G2D_LAY_GALPHA_SHIFT),
          desc->Width, desc->Height, desc->BgPitch, desc->BgPhys, 0u, 0u);
    /* Foreground: UI2 -> pipe 1 (top). */
    SetUi(io, SUNXI_G2D_UI2_BASE,
          SUNXI_G2D_LAY_ATTR_EN | alphaMode | (f.HwFmt << SUNXI_G2D_LAY_FMT_SHIFT) |
              ((uint32_t)desc->GlobalAlpha << SUNXI_G2D_LAY_GALPHA_SHIFT),
          desc->Width, desc->Height, desc->SrcPitch, desc->SrcPhys);
    SetBlender(io, desc->Width, desc->Height, true, EncodePorterDuff(desc->Mode), false);
    SetWriteBack(io, f.HwFmt, desc->Width, desc->Height, desc->DstPitch, desc->DstPhys);
    MixerStart(io);
    return true;
}

bool SunxiG2dHwStartScaleCsc(const SUNXI_G2D_HW_IO *io, const SUNXI_G2D_SCALE_CSC_DESC *desc)
{
    G2D_FMT_INFO s, d;
    if (!io || !io->Write32 || !desc) return false;
    if (!DimOk(desc->SrcWidth, desc->SrcHeight, SUNXI_G2D_MAX_DIM)) return false;
    if (!DimOk(desc->DstWidth, desc->DstHeight, SUNXI_G2D_MAX_DIM)) return false;
    if (!desc->SrcPhys0 || !desc->DstPhys0 || !desc->SrcPitch0 || !desc->DstPitch0) return false;
    if (!LookupFormat(desc->SrcFormat, &s) || !LookupFormat(desc->DstFormat, &d)) return false;
    /* Output is RGB only (the write-back of YUV is not implemented). */
    if (d.Yuv) return false;
    if (s.Yuv420 && (!desc->SrcPhys1 || !desc->SrcPitch1)) return false;

    const bool scale = desc->SrcWidth != desc->DstWidth || desc->SrcHeight != desc->DstHeight;
    const bool useVsu = scale || s.Yuv;
    if (useVsu) {
        /* Larger reductions and wider inputs need the V0 coarse decimator first. */
        if (desc->SrcWidth > SUNXI_G2D_VSU_MAX_IN_WIDTH) return false;
        if (desc->SrcWidth >= 8u * desc->DstWidth || desc->SrcHeight >= 4u * desc->DstHeight) return false;
    }

    MixerReset(io);
    SetV0(io, SUNXI_G2D_LAY_ATTR_EN | (s.HwFmt << SUNXI_G2D_LAY_FMT_SHIFT) |
              (0xFFu << SUNXI_G2D_LAY_GALPHA_SHIFT),
          desc->SrcWidth, desc->SrcHeight, desc->SrcPitch0, desc->SrcPhys0,
          s.Yuv420 ? desc->SrcPitch1 : 0u, s.Yuv420 ? desc->SrcPhys1 : 0u);
    if (useVsu) SetScaler(io, &s, desc->SrcWidth, desc->SrcHeight, desc->DstWidth, desc->DstHeight);

    /* A YUV source is blended in YUV, then CSC2 turns the blender output into RGB. */
    SetBlender(io, desc->DstWidth, desc->DstHeight, false, EncodePorterDuff(SunxiG2dBlendSrcOver), s.Yuv);
    if (s.Yuv) {
        uint32_t m[12];
        SunxiG2dHwCscYuvToRgb(desc->Bt709, m);
        for (uint32_t i = 0u; i < 12u; ++i) W(io, SUNXI_G2D_BLD_CSC(2u, i), m[i]);
        W(io, SUNXI_G2D_BLD_CS_CTRL, 1u << 2);
    }
    SetWriteBack(io, d.HwFmt, desc->DstWidth, desc->DstHeight, desc->DstPitch0, desc->DstPhys0);
    MixerStart(io);
    return true;
}

bool SunxiG2dHwStartRotate(const SUNXI_G2D_HW_IO *io, const SUNXI_G2D_ROT_DESC *desc)
{
    G2D_FMT_INFO f;
    if (!io || !io->Write32 || !desc) return false;
    if (!DimOk(desc->SrcWidth, desc->SrcHeight, SUNXI_G2D_MAX_ROT_DIM)) return false;
    if (desc->SrcPitch == 0u || desc->DstPitch == 0u || desc->SrcPhys == 0u || desc->DstPhys == 0u) return false;
    if (!LookupFormat(desc->Format, &f) || f.Yuv) return false;

    uint32_t ctl = SUNXI_G2D_ROT_CTL_MODE_ROT;
    uint32_t outW = desc->SrcWidth;
    uint32_t outH = desc->SrcHeight;
    switch (desc->Mode) {
    case SunxiG2dRot0:   break;
    case SunxiG2dRot90:  ctl |= 1u << SUNXI_G2D_ROT_CTL_DEGREE_SHIFT; outW = desc->SrcHeight; outH = desc->SrcWidth; break;
    case SunxiG2dRot180: ctl |= 2u << SUNXI_G2D_ROT_CTL_DEGREE_SHIFT; break;
    case SunxiG2dRot270: ctl |= 3u << SUNXI_G2D_ROT_CTL_DEGREE_SHIFT; outW = desc->SrcHeight; outH = desc->SrcWidth; break;
    case SunxiG2dFlipH:  ctl |= SUNXI_G2D_ROT_CTL_HFLIP; break;
    case SunxiG2dFlipV:  ctl |= SUNXI_G2D_ROT_CTL_VFLIP; break;
    default: return false;
    }

    /* Clocks on, rotator through a reset; the mixer is left as it is. */
    W(io, SUNXI_G2D_SCLK_GATE, SUNXI_G2D_GATE_MIXER | SUNXI_G2D_GATE_ROT);
    W(io, SUNXI_G2D_HCLK_GATE, SUNXI_G2D_GATE_MIXER | SUNXI_G2D_GATE_ROT);
    W(io, SUNXI_G2D_MCLK_GATE, SUNXI_G2D_MCLK_GATE_EN);
    W(io, SUNXI_G2D_AHB_RST, SUNXI_G2D_RST_MIXER_RELEASE);
    W(io, SUNXI_G2D_AHB_RST, SUNXI_G2D_RST_MIXER_RELEASE | SUNXI_G2D_RST_ROT_RELEASE);

    W(io, SUNXI_G2D_ROT_CTL, ctl);
    W(io, SUNXI_G2D_ROT_IFMT, f.HwFmt & 0x3Fu);
    W(io, SUNXI_G2D_ROT_ISIZE, PackSize(desc->SrcWidth, desc->SrcHeight));
    W(io, SUNXI_G2D_ROT_IPITCH0, desc->SrcPitch);
    W(io, SUNXI_G2D_ROT_ILADDR0, Lo32(desc->SrcPhys));
    W(io, SUNXI_G2D_ROT_IHADDR0, Hi8(desc->SrcPhys));
    W(io, SUNXI_G2D_ROT_OSIZE, PackSize(outW, outH));
    W(io, SUNXI_G2D_ROT_OPITCH0, desc->DstPitch);
    W(io, SUNXI_G2D_ROT_OLADDR0, Lo32(desc->DstPhys));
    W(io, SUNXI_G2D_ROT_OHADDR0, Hi8(desc->DstPhys));

    W(io, SUNXI_G2D_ROT_INT, SUNXI_G2D_ROT_INT_FINISH_EN);
    W(io, SUNXI_G2D_ROT_CTL, ctl | SUNXI_G2D_ROT_CTL_START);
    return true;
}

uint32_t SunxiG2dHwAckIrq(const SUNXI_G2D_HW_IO *io)
{
    uint32_t mask = 0u;
    if (!io || !io->Read32 || !io->Write32) return 0u;

    const uint32_t mint = io->Read32(io->Context, SUNXI_G2D_MIXER_INT);
    if (mint & SUNXI_G2D_MIXER_INT_FINISH) {
        /* Clear the flag, keep the enable bit as it was. */
        W(io, SUNXI_G2D_MIXER_INT, mint);
        mask |= 1u;
    }

    const uint32_t rint = io->Read32(io->Context, SUNXI_G2D_ROT_INT);
    if (rint & SUNXI_G2D_ROT_INT_FINISH) {
        W(io, SUNXI_G2D_ROT_INT, rint);
        mask |= 2u;
    }
    return mask;
}

/* ---- Video path (interface 2): planar YUV, rectangles, YUV output ---- */

typedef struct {
    uint32_t HwFmt;
    uint32_t Bpp0;      /* bytes per pixel of plane 0 */
    uint32_t Planes;    /* 1 packed / RGB, 2 semi-planar, 3 planar */
    uint32_t CShiftX;   /* chroma subsampling, log2 */
    uint32_t CShiftY;
    bool     Yuv;
    bool     SwapUV;    /* plane 1 holds V (YV12): give the hardware U first */
} G2D_VFMT;

static bool LookupVideoFormat(uint32_t fmt, G2D_VFMT *v)
{
    static const struct { uint32_t Id; G2D_VFMT F; } kTable[] = {
        { SUNXI_G2D_FMT_BGRA8,  { SUNXI_G2D_HWFMT_ARGB8888, 4u, 1u, 0u, 0u, false, false } },
        { SUNXI_G2D_FMT_RGBA8,  { SUNXI_G2D_HWFMT_ABGR8888, 4u, 1u, 0u, 0u, false, false } },
        { SUNXI_G2D_FMT_RGB24,  { SUNXI_G2D_HWFMT_RGB888,   3u, 1u, 0u, 0u, false, false } },
        { SUNXI_G2D_FMT_RGB565, { SUNXI_G2D_HWFMT_RGB565,   2u, 1u, 0u, 0u, false, false } },
        { SUNXI_G2D_FMT_YUYV,   { SUNXI_G2D_HWFMT_YUYV,     2u, 1u, 1u, 0u, true,  false } },
        { SUNXI_G2D_FMT_UYVY,   { SUNXI_G2D_HWFMT_UYVY,     2u, 1u, 1u, 0u, true,  false } },
        { SUNXI_G2D_FMT_YVYU,   { SUNXI_G2D_HWFMT_YVYU,     2u, 1u, 1u, 0u, true,  false } },
        { SUNXI_G2D_FMT_VYUY,   { SUNXI_G2D_HWFMT_VYUY,     2u, 1u, 1u, 0u, true,  false } },
        { SUNXI_G2D_FMT_NV16,   { SUNXI_G2D_HWFMT_NV16,     1u, 2u, 1u, 0u, true,  false } },
        { SUNXI_G2D_FMT_NV61,   { SUNXI_G2D_HWFMT_NV61,     1u, 2u, 1u, 0u, true,  false } },
        { SUNXI_G2D_FMT_I422,   { SUNXI_G2D_HWFMT_YUV422P,  1u, 3u, 1u, 0u, true,  false } },
        { SUNXI_G2D_FMT_NV12,   { SUNXI_G2D_HWFMT_NV12,     1u, 2u, 1u, 1u, true,  false } },
        { SUNXI_G2D_FMT_NV21,   { SUNXI_G2D_HWFMT_NV21,     1u, 2u, 1u, 1u, true,  false } },
        { SUNXI_G2D_FMT_I420,   { SUNXI_G2D_HWFMT_YUV420P,  1u, 3u, 1u, 1u, true,  false } },
        { SUNXI_G2D_FMT_YV12,   { SUNXI_G2D_HWFMT_YUV420P,  1u, 3u, 1u, 1u, true,  true  } },
        { SUNXI_G2D_FMT_BGRX8,  { SUNXI_G2D_HWFMT_XRGB8888, 4u, 1u, 0u, 0u, false, false } },
        { SUNXI_G2D_FMT_RGBX8,  { SUNXI_G2D_HWFMT_XBGR8888, 4u, 1u, 0u, 0u, false, false } },
        { SUNXI_G2D_FMT_ABGR8,  { SUNXI_G2D_HWFMT_RGBA8888, 4u, 1u, 0u, 0u, false, false } },
        { SUNXI_G2D_FMT_ARGB8,  { SUNXI_G2D_HWFMT_BGRA8888, 4u, 1u, 0u, 0u, false, false } },
        { SUNXI_G2D_FMT_BGR24,  { SUNXI_G2D_HWFMT_BGR888,   3u, 1u, 0u, 0u, false, false } },
        { SUNXI_G2D_FMT_BGR565, { SUNXI_G2D_HWFMT_BGR565,   2u, 1u, 0u, 0u, false, false } },
        { SUNXI_G2D_FMT_BGRA4,  { SUNXI_G2D_HWFMT_ARGB4444, 2u, 1u, 0u, 0u, false, false } },
        { SUNXI_G2D_FMT_BGR5A1, { SUNXI_G2D_HWFMT_ARGB1555, 2u, 1u, 0u, 0u, false, false } },
        /*
         * Not here (2026-12-12, board): RGB10A2 / BGR10A2 (0x15 / 0x14), Y8
         * (0x30), NV24 / NV42 / I444 (0x31-0x33). Programmed like the formats
         * above, every job with one of them on V0 never completes (G2D job
         * timeout). Refused until the extra programming they need is known.
         */
    };
    for (uint32_t i = 0u; i < sizeof(kTable) / sizeof(kTable[0]); ++i) {
        if (kTable[i].Id == fmt) { *v = kTable[i].F; return true; }
    }
    return false;
}

/*
 * Colour conversion rows (R/Y, G/U, B/V) x {c0, c1, c2, constant},
 * coefficients x 1024, constants in pixel units x 1024; RGB is full range.
 * Generated from Kr/Kb: BT.601 0.299/0.114, BT.709 0.2126/0.0722, BT.2020
 * 0.2627/0.0593. The limited-range BT.601/709 YUV -> RGB rows equal the
 * ones above; BT.601 RGB -> limited YUV equals the BSP (263, 516, 100).
 * Index: [colour space][full range].
 */
static const int32_t kVideoYuvToRgb[3][2][12] = {
    { { 1192, 0, 1634, -228224, 1192, -401, -832, 138752, 1192, 2066, 0, -283520 },
      { 1024, 0, 1436, -183808, 1024, -352, -731, 138624, 1024, 1815, 0, -232320 } },
    { { 1192, 0, 1836, -254080, 1192, -218, -546, 78720, 1192, 2163, 0, -295936 },
      { 1024, 0, 1613, -206464, 1024, -192, -479, 85888, 1024, 1900, 0, -243200 } },
    { { 1192, 0, 1719, -239104, 1192, -192, -666, 90752, 1192, 2193, 0, -299776 },
      { 1024, 0, 1510, -193280, 1024, -169, -585, 96512, 1024, 1927, 0, -246656 } },
};
static const int32_t kVideoRgbToYuv[3][2][12] = {
    { { 263, 516, 100, 16384, -152, -298, 450, 131072, 450, -377, -73, 131072 },
      { 306, 601, 117, 0, -173, -339, 512, 131072, 512, -429, -83, 131072 } },
    { { 187, 629, 63, 16384, -103, -347, 450, 131072, 450, -409, -41, 131072 },
      { 218, 732, 74, 0, -117, -395, 512, 131072, 512, -465, -47, 131072 } },
    { { 231, 596, 52, 16384, -126, -324, 450, 131072, 450, -414, -36, 131072 },
      { 269, 694, 61, 0, -143, -369, 512, 131072, 512, -471, -41, 131072 } },
};

void SunxiG2dHwCscTable(bool toRgb, SUNXI_G2D_COLOR_SPACE cs, bool fullRange, uint32_t out[12])
{
    const uint32_t c = (uint32_t)cs > 2u ? 0u : (uint32_t)cs;
    const int32_t *m = toRgb ? kVideoYuvToRgb[c][fullRange ? 1 : 0] : kVideoRgbToYuv[c][fullRange ? 1 : 0];
    for (uint32_t i = 0u; i < 12u; ++i) out[i] = (uint32_t)m[i];
}

/* The three plane addresses of a surface's rectangle, in hardware order (U before V). */
static bool VideoPlanes(const SUNXI_G2D_VIDEO_SURFACE *s, const G2D_VFMT *f, uint64_t addr[3],
                        uint32_t pitch[3])
{
    if (s->W == 0u || s->H == 0u || s->Width > SUNXI_G2D_MAX_DIM || s->Height > SUNXI_G2D_MAX_DIM ||
        s->X > s->Width || s->W > s->Width - s->X || s->Y > s->Height || s->H > s->Height - s->Y) {
        return false;
    }
    if (f->Yuv && (((s->X | s->W) & ((1u << f->CShiftX) - 1u)) || ((s->Y | s->H) & ((1u << f->CShiftY) - 1u)))) {
        return false;
    }
    for (uint32_t i = 0u; i < 3u; ++i) { addr[i] = 0u; pitch[i] = 0u; }
    if (!s->Phys[0] || !s->Pitch[0] || s->Pitch[0] < s->Width * f->Bpp0) return false;
    addr[0] = s->Phys[0] + (uint64_t)s->Y * s->Pitch[0] + (uint64_t)s->X * f->Bpp0;
    pitch[0] = s->Pitch[0];
    if (f->Planes == 1u) return true;

    const uint32_t cx = s->X >> f->CShiftX, cy = s->Y >> f->CShiftY;
    const uint32_t cbpp = f->Planes == 2u ? 2u : 1u;   /* interleaved UV pair or one sample */
    for (uint32_t p = 1u; p < f->Planes; ++p) {
        const uint32_t from = (f->SwapUV && f->Planes == 3u) ? 3u - p : p;
        if (!s->Phys[from] || !s->Pitch[from]) return false;
        addr[p] = s->Phys[from] + (uint64_t)cy * s->Pitch[from] + (uint64_t)cx * cbpp;
        pitch[p] = s->Pitch[from];
    }
    return true;
}

/* Scaler for the video path: input inW x inH (after coarse decimation) to outW x outH. */
static void SetVideoScaler(const SUNXI_G2D_HW_IO *io, const G2D_VFMT *f, uint32_t inW, uint32_t inH,
                           uint32_t outW, uint32_t outH)
{
    const uint32_t yh = (uint32_t)(((uint64_t)inW << SUNXI_G2D_VSU_STEP_FRAC_BITS) / outW);
    const uint32_t yv = (uint32_t)(((uint64_t)inH << SUNXI_G2D_VSU_STEP_FRAC_BITS) / outH);
    /* Chroma plane size and step: subsampled planes step at the luma rate
     * over half as many samples; RGB and full-resolution chroma use 2x. */
    const uint32_t cw = f->Yuv ? (inW + (1u << f->CShiftX) - 1u) >> f->CShiftX : inW;
    const uint32_t ch = f->Yuv ? (inH + (1u << f->CShiftY) - 1u) >> f->CShiftY : inH;
    const uint32_t chStep = (f->Yuv && f->CShiftX) ? yh : yh << 1;
    const uint32_t cvStep = (f->Yuv && f->CShiftY) ? yv : yv << 1;
    /* Chroma sited with the even luma column (phase 0) and, for 4:2:0,
     * between two luma rows (-1/4 chroma row), as SetScaler. */
    const uint32_t cvPhase = (f->Yuv && f->CShiftY) ? 0xFFFC0000u : 0u;

    W(io, SUNXI_G2D_VSU_OUT_SIZE, PackSize(outW, outH));
    W(io, SUNXI_G2D_VSU_GLB_ALPHA, 0xFFu);
    W(io, SUNXI_G2D_VSU_Y_SIZE, PackSize(inW, inH));
    W(io, SUNXI_G2D_VSU_Y_HSTEP, yh << 1);
    W(io, SUNXI_G2D_VSU_Y_VSTEP, yv << 1);
    W(io, SUNXI_G2D_VSU_Y_HPHASE, 0u);
    W(io, SUNXI_G2D_VSU_Y_VPHASE, 0u);
    W(io, SUNXI_G2D_VSU_C_SIZE, PackSize(cw, ch));
    W(io, SUNXI_G2D_VSU_C_HSTEP, chStep);
    W(io, SUNXI_G2D_VSU_C_VSTEP, cvStep);
    W(io, SUNXI_G2D_VSU_C_HPHASE, 0u);
    W(io, SUNXI_G2D_VSU_C_VPHASE, cvPhase);
    const uint32_t ctrl = SUNXI_G2D_VSU_EN | ((f->Yuv && f->Planes > 1u) ? SUNXI_G2D_VSU_FILTER_YUV : 0u);
    W(io, SUNXI_G2D_VSU_CTRL, ctrl | SUNXI_G2D_VSU_COEF_ACCESS);
    for (uint32_t p = 0u; p < SUNXI_G2D_VSU_PHASES; ++p) {
        const uint32_t tap = LinearTap(p);
        W(io, SUNXI_G2D_VSU_Y_HCOEF(p), tap);
        W(io, SUNXI_G2D_VSU_Y_VCOEF(p), tap);
        W(io, SUNXI_G2D_VSU_C_HCOEF(p), tap);
    }
    W(io, SUNXI_G2D_VSU_CTRL, ctrl);
}

bool SunxiG2dHwStartVideo(const SUNXI_G2D_HW_IO *io, const SUNXI_G2D_VIDEO_DESC *desc)
{
    G2D_VFMT s, d;
    uint64_t sa[3], da[3];
    uint32_t sp[3], dp[3];
    if (!io || !io->Write32 || !desc) return false;
    if (!LookupVideoFormat(desc->Src.Format, &s) || !LookupVideoFormat(desc->Dst.Format, &d)) return false;
    if ((uint32_t)desc->ColorSpace > 2u) return false;
    if (!VideoPlanes(&desc->Src, &s, sa, sp) || !VideoPlanes(&desc->Dst, &d, da, dp)) return false;

    const uint32_t inW = desc->Src.W, inH = desc->Src.H, outW = desc->Dst.W, outH = desc->Dst.H;
    const bool scale = inW != outW || inH != outH;
    /* The VSU sits on the V0 path: any YUV source and any scaling go through it. */
    const bool useVsu = scale || s.Yuv;

    /* Coarse decimation in V0 before the VSU (BSP g2d_ovl_v_calc_coarse):
     * horizontally when shrinking 8x or more or when the input is wider
     * than the VSU takes, vertically when shrinking 4x or more. */
    uint32_t midW = inW, midH = inH;
    bool hds = false, vds = false;
    if (useVsu) {
        if (outW > SUNXI_G2D_VSU_MAX_OUT_WIDTH) return false;
        if (inW >= 8u * outW) { midW = 8u * outW; hds = true; }
        if (midW > SUNXI_G2D_VSU_MAX_IN_WIDTH) { midW = SUNXI_G2D_VSU_MAX_IN_WIDTH; hds = true; }
        if (inH >= 4u * outH) { midH = 4u * outH; vds = true; }
        if (midW >= 8u * outW || midH >= 4u * outH) return false;
    }

    MixerReset(io);
    const uint32_t attr = SUNXI_G2D_LAY_ATTR_EN | (s.HwFmt << SUNXI_G2D_LAY_FMT_SHIFT) |
                          (0xFFu << SUNXI_G2D_LAY_GALPHA_SHIFT) |
                          ((desc->Flags & SUNXI_G2D_VIDEO_OPAQUE) ? SUNXI_G2D_LAY_ALPHA_GLOBAL : 0u);
    const uint32_t size = PackSize(inW, inH);
    W(io, SUNXI_G2D_V0_ATTR, attr);
    W(io, SUNXI_G2D_V0_MEM, size);
    W(io, SUNXI_G2D_V0_COOR, 0u);
    W(io, SUNXI_G2D_V0_PITCH0, sp[0]);
    W(io, SUNXI_G2D_V0_PITCH1, sp[1]);
    W(io, SUNXI_G2D_V0_PITCH2, sp[2]);
    W(io, SUNXI_G2D_V0_LADDR0, Lo32(sa[0]));
    W(io, SUNXI_G2D_V0_LADDR1, Lo32(sa[1]));
    W(io, SUNXI_G2D_V0_LADDR2, Lo32(sa[2]));
    W(io, SUNXI_G2D_V0_HADDR, Hi8(sa[0]) | (Hi8(sa[1]) << 8) | (Hi8(sa[2]) << 16));
    W(io, SUNXI_G2D_V0_WINSIZE, size);
    if (hds) {
        const uint32_t luma = (midW << 16) | inW;
        const uint32_t chroma = (s.Yuv && s.CShiftX) ? ((midW << 15) | ((inW + 1u) >> 1)) : luma;
        W(io, SUNXI_G2D_V0_HDS0, luma);
        W(io, SUNXI_G2D_V0_HDS1, chroma);
    }
    if (vds) {
        const uint32_t luma = (midH << 16) | inH;
        const uint32_t chroma = (s.Yuv && s.CShiftY) ? ((midH << 15) | ((inH + 1u) >> 1)) : luma;
        W(io, SUNXI_G2D_V0_VDS0, luma);
        W(io, SUNXI_G2D_V0_VDS1, chroma);
    }
    if (useVsu) SetVideoScaler(io, &s, midW, midH, outW, outH);

    /* A YUV source is blended in YUV (as SunxiG2dHwStartScaleCsc); an RGB
     * source in RGB. CSC2 at the blender output converts when the two
     * sides differ. */
    SetBlender(io, outW, outH, false, EncodePorterDuff(SunxiG2dBlendSrcOver), s.Yuv);
    if (s.Yuv != d.Yuv) {
        uint32_t m[12];
        const bool full = s.Yuv ? (desc->Flags & SUNXI_G2D_VIDEO_SRC_FULL_RANGE) != 0u
                                : (desc->Flags & SUNXI_G2D_VIDEO_DST_FULL_RANGE) != 0u;
        SunxiG2dHwCscTable(s.Yuv, desc->ColorSpace, full, m);
        for (uint32_t i = 0u; i < 12u; ++i) W(io, SUNXI_G2D_BLD_CSC(2u, i), m[i]);
        W(io, SUNXI_G2D_BLD_CS_CTRL, 1u << 2);
    }

    W(io, SUNXI_G2D_WB_ATTR, d.HwFmt & 0x3Fu);
    W(io, SUNXI_G2D_WB_SIZE, PackSize(outW, outH));
    W(io, SUNXI_G2D_WB_PITCH0, dp[0]);
    W(io, SUNXI_G2D_WB_PITCH1, dp[1]);
    W(io, SUNXI_G2D_WB_PITCH2, dp[2]);
    W(io, SUNXI_G2D_WB_LADDR0, Lo32(da[0]));
    W(io, SUNXI_G2D_WB_HADDR0, Hi8(da[0]));
    W(io, SUNXI_G2D_WB_LADDR1, Lo32(da[1]));
    W(io, SUNXI_G2D_WB_HADDR1, Hi8(da[1]));
    W(io, SUNXI_G2D_WB_LADDR2, Lo32(da[2]));
    W(io, SUNXI_G2D_WB_HADDR2, Hi8(da[2]));   /* plane 2's own high bits (the BSP uses plane 1's) */
    MixerStart(io);
    return true;
}

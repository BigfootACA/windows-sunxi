/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "de352_hw_planes_internal.hxx"
#include "de352_scaler_tables.h"
#include "../gpu/gpu_bo.hxx"

namespace sunxi_de352_hw {

/* DE352 top channel-to-core & port-to-channel mux offsets (verified from de_top.c). */
static constexpr ULONG kDeVch2CoreMux   = 0x008028u;
static constexpr ULONG kDeUch2CoreMux   = 0x00802Cu;
static constexpr ULONG kDePort2ChnMuxV2 = 0x008030u; /* + disp * 4 */

/* OVL VI (ovl_v_reg) register offsets relative to OVL base. */
static constexpr ULONG kOvlVCtl        = 0x00u;
static constexpr ULONG kOvlVMbSize     = 0x04u;
static constexpr ULONG kOvlVMbCoor     = 0x08u;
static constexpr ULONG kOvlVPitch0     = 0x0Cu;
static constexpr ULONG kOvlVPitch1     = 0x10u;
static constexpr ULONG kOvlVPitch2     = 0x14u;
static constexpr ULONG kOvlVTopLaddr0  = 0x18u;
static constexpr ULONG kOvlVTopLaddr1  = 0x1Cu;
static constexpr ULONG kOvlVTopLaddr2  = 0x20u;
static constexpr ULONG kOvlVBotLaddr0  = 0x24u;
static constexpr ULONG kOvlVBotLaddr1  = 0x28u;
static constexpr ULONG kOvlVBotLaddr2  = 0x2Cu;
static constexpr ULONG kOvlVTopHaddr0  = 0xD0u;
static constexpr ULONG kOvlVTopHaddr1  = 0xD4u;
static constexpr ULONG kOvlVTopHaddr2  = 0xD8u;
static constexpr ULONG kOvlVBotHaddr0  = 0xDCu;
static constexpr ULONG kOvlVBotHaddr1  = 0xE0u;
static constexpr ULONG kOvlVBotHaddr2  = 0xE4u;
static constexpr ULONG kOvlVWinSize    = 0xE8u;

/* OVL UI (ovl_u_reg) register offsets relative to OVL base (kOvlUCtl in internal header). */
static constexpr ULONG kOvlUMbSize     = 0x04u;
static constexpr ULONG kOvlUMbCoor     = 0x08u;
static constexpr ULONG kOvlUPitch      = 0x0Cu;
static constexpr ULONG kOvlUTopLaddr   = 0x10u;
static constexpr ULONG kOvlUBotLaddr   = 0x14u;
static constexpr ULONG kOvlUFcolor     = 0x18u;
static constexpr ULONG kOvlUTopHaddr   = 0x80u;
static constexpr ULONG kOvlUBotHaddr   = 0x84u;
static constexpr ULONG kOvlUWinSize    = 0x88u;

/* TFBD (ovl_v_tfbd_reg) register offsets relative to TFBD base (de_tfbd_type.h). */
static constexpr ULONG kTfbdCtrl       = 0x00u;
static constexpr ULONG kTfbdSrcSize    = 0x04u;
static constexpr ULONG kTfbdCropCoor   = 0x08u;
static constexpr ULONG kTfbdCropSize   = 0x0Cu;
static constexpr ULONG kTfbdYLaddr     = 0x10u;
static constexpr ULONG kTfbdUvLaddr    = 0x14u;
static constexpr ULONG kTfbdHaddr      = 0x18u;
static constexpr ULONG kTfbdOvlSize    = 0x1Cu;
static constexpr ULONG kTfbdOvlCoor    = 0x20u;
static constexpr ULONG kTfbdFc         = 0x24u;
static constexpr ULONG kTfbdBgc        = 0x28u;
static constexpr ULONG kTfbdFmtSeq     = 0x30u;

/* CCSC (10-bit channel CSC, struct csc_reg) offsets relative to CSC base. */
static constexpr ULONG kCscCtl         = 0x00u;
static constexpr ULONG kCscD0          = 0x04u;
static constexpr ULONG kCscD1          = 0x08u;
static constexpr ULONG kCscD2          = 0x0Cu;
static constexpr ULONG kCscC0          = 0x10u; /* 4 dwords */
static constexpr ULONG kCscC1          = 0x20u; /* 4 dwords */
static constexpr ULONG kCscC2          = 0x30u; /* 4 dwords */
static constexpr ULONG kCscAlpha       = 0x40u;

/* ASU (VI0 scaler) register offsets relative to scaler base (0x104000). */
static constexpr ULONG kAsuCtl         = 0x000u;
static constexpr ULONG kAsuGlbAlpha    = 0x004u;
static constexpr ULONG kAsuScaleMode   = 0x010u;
static constexpr ULONG kAsuDiretThr    = 0x020u;
static constexpr ULONG kAsuPeakingEn   = 0x030u;
static constexpr ULONG kAsuOutSize     = 0x040u;
static constexpr ULONG kAsuCropHorz    = 0x044u;
static constexpr ULONG kAsuYSize       = 0x050u;
static constexpr ULONG kAsuYHStep      = 0x054u;
static constexpr ULONG kAsuYVStep      = 0x058u;
static constexpr ULONG kAsuYHPhase     = 0x060u;
static constexpr ULONG kAsuYVPhase0    = 0x064u;
static constexpr ULONG kAsuYVPhase1    = 0x068u;
static constexpr ULONG kAsuCSize       = 0x070u;
static constexpr ULONG kAsuCHStep      = 0x074u;
static constexpr ULONG kAsuCVStep      = 0x078u;
static constexpr ULONG kAsuCHPhase     = 0x080u;
static constexpr ULONG kAsuCVPhase0    = 0x084u;
static constexpr ULONG kAsuCVPhase1    = 0x088u;
static constexpr ULONG kAsuYHCoef0     = 0x100u;
static constexpr ULONG kAsuYHCoef1     = 0x200u;
static constexpr ULONG kAsuYVCoef      = 0x300u;
static constexpr ULONG kAsuCHCoef0     = 0x400u;
static constexpr ULONG kAsuCHCoef1     = 0x500u;
static constexpr ULONG kAsuCVCoef      = 0x600u;

/* VSU8 (VI1/UI0/UI1/UI3 scaler) register offsets relative to scaler base. */
static constexpr ULONG kVsu8Ctl        = 0x000u;
static constexpr ULONG kVsu8ScaleMode  = 0x010u;
static constexpr ULONG kVsu8OutSize    = 0x040u;
static constexpr ULONG kVsu8GlbAlpha   = 0x044u;
static constexpr ULONG kVsu8YInSize    = 0x080u;
static constexpr ULONG kVsu8YHStep     = 0x088u;
static constexpr ULONG kVsu8YVStep     = 0x08Cu;
static constexpr ULONG kVsu8YHPhase    = 0x090u;
static constexpr ULONG kVsu8YVPhase    = 0x098u;
static constexpr ULONG kVsu8CInSize    = 0x0C0u;
static constexpr ULONG kVsu8CHStep     = 0x0C8u;
static constexpr ULONG kVsu8CVStep     = 0x0CCu;
static constexpr ULONG kVsu8CHPhase    = 0x0D0u;
static constexpr ULONG kVsu8CVPhase    = 0x0D8u;
static constexpr ULONG kVsu8YHCoef     = 0x200u;
static constexpr ULONG kVsu8YVCoef     = 0x400u;
static constexpr ULONG kVsu8CHCoef     = 0x600u;

/* BLD (bld_reg) register offsets relative to BLD base (kBldEn/kBldRoutCtl in internal header). */
static constexpr ULONG kBldPremulCtl   = 0x84u;
static constexpr ULONG kBldBgColor     = 0x88u;
static constexpr ULONG kBldOutSize     = 0x8Cu;
static constexpr ULONG kBldBlendCtl0   = 0x90u;
static constexpr ULONG kBldOutCtl      = 0xFCu;

static constexpr ULONG kCursorStrideBytes = DE352_MAX_CURSOR_DIM * 4u;
static constexpr SIZE_T kCursorBufBytes   = static_cast<SIZE_T>(DE352_MAX_CURSOR_DIM) * kCursorStrideBytes;

static ULONG ChannelTypeId(DE352_CHANNEL_ID ch)
{
    switch (ch) {
    case De352ChanVi0: return 0u;
    case De352ChanVi1: return 1u;
    case De352ChanUi0: return 0u;
    case De352ChanUi1: return 1u;
    case De352ChanUi3: return 3u;
    }
    return 0u;
}

static VOID ProgramChannelMux(PUCHAR de, ULONG dispIndex, const DE352_HW_PLANE_REG &hp)
{
    const ULONG typeId = ChannelTypeId(hp.channel);

    /* 1. DE_PORT2CHN_MUX_V2 (0x8030 + disp * 4): map BLD port -> chn_type_id + (is_vi ? 0 : 8). */
    const ULONG p2cOff = kDePort2ChnMuxV2 + dispIndex * 4u;
    const ULONG portShift = hp.bld_port * 4u;
    const ULONG encodedChn = typeId + (hp.is_vi ? 0u : 8u);
    ULONG p2c = Rd32(de, p2cOff);
    p2c = (p2c & ~(0xFu << portShift)) | ((encodedChn & 0xFu) << portShift);
    Wr32(de, p2cOff, p2c);

    /* 2. DE_VCH2CORE_MUX (0x8028) / DE_UCH2CORE_MUX (0x802C): map chn_type_id -> dispIndex. */
    const ULONG c2cOff = hp.is_vi ? kDeVch2CoreMux : kDeUch2CoreMux;
    const ULONG chnShift = typeId * 4u;
    ULONG c2c = Rd32(de, c2cOff);
    c2c = (c2c & ~(0xFu << chnShift)) | ((dispIndex & 0xFu) << chnShift);
    Wr32(de, c2cOff, c2c);
}

static VOID ProgramChannelCsc(PUCHAR de, const DE352_HW_PLANE_REG &hp)
{
    const ULONG base = hp.csc_base;
    if (!base) return;
    if (!hp.csc_en) {
        Wr32(de, base + kCscCtl, 0u);
        return;
    }

    /*
     * ITU-R BT.709 / BT.601 YCbCr -> Full-range RGB (0..255) matrices in
     * DE352 10-bit CCSC Q17 (1.0 = 0x20000) 20-bit two's complement format:
     *   d0/d1/d2 = 10-bit unsigned pre-subtraction offsets (Studio Y = 64 = 0x40,
     *              Full Y = 0, Cb/Cr = 512 = 0x200).
     */
    struct CscMat {
        ULONG d[3];
        ULONG c0[4];
        ULONG c1[4];
        ULONG c2[4];
    };
    static constexpr CscMat kBt709Lim = {
        { 0x040u, 0x200u, 0x200u },
        { 0x02542Au, 0x000000u, 0x0395E2u, 0u },
        { 0x02542Au, 0x0F92D1u, 0x0EEF27u, 0u },
        { 0x02542Au, 0x04398Du, 0x000000u, 0u },
    };
    static constexpr CscMat kBt709Full = {
        { 0x000u, 0x200u, 0x200u },
        { 0x020000u, 0x000000u, 0x03264Cu, 0u },
        { 0x020000u, 0x0FA017u, 0x0F1052u, 0u },
        { 0x020000u, 0x03B611u, 0x000000u, 0u },
    };
    static constexpr CscMat kBt601Lim = {
        { 0x040u, 0x200u, 0x200u },
        { 0x02542Au, 0x000000u, 0x03312Au, 0u },
        { 0x02542Au, 0x0F376Bu, 0x0E5FC3u, 0u },
        { 0x02542Au, 0x0408D3u, 0x000000u, 0u },
    };
    static constexpr CscMat kBt601Full = {
        { 0x000u, 0x200u, 0x200u },
        { 0x020000u, 0x000000u, 0x02CDD3u, 0u },
        { 0x020000u, 0x0F4FCDu, 0x0E925Du, 0u },
        { 0x020000u, 0x038B44u, 0x000000u, 0u },
    };

    const CscMat *m = &kBt709Lim;
    switch (hp.csc_mode) {
    case De352CscBt709Full:    m = &kBt709Full; break;
    case De352CscBt601Limited: m = &kBt601Lim;  break;
    case De352CscBt601Full:    m = &kBt601Full; break;
    case De352CscBt709Limited:
    default:                   m = &kBt709Lim;  break;
    }

    Wr32(de, base + kCscD0, m->d[0]);
    Wr32(de, base + kCscD1, m->d[1]);
    Wr32(de, base + kCscD2, m->d[2]);
    for (ULONG k = 0u; k < 4u; ++k) {
        Wr32(de, base + kCscC0 + k * 4u, m->c0[k]);
        Wr32(de, base + kCscC1 + k * 4u, m->c1[k]);
        Wr32(de, base + kCscC2 + k * 4u, m->c2[k]);
    }
    Wr32(de, base + kCscAlpha, 0u);
    Wr32(de, base + kCscCtl, 1u);
}

static VOID ProgramChannelScaler(PUCHAR de, const DE352_HW_PLANE_REG &hp)
{
    const ULONG base = hp.scaler_base;
    if (!base) return;
    if (!hp.scale_en) {
        Wr32(de, base, 0u); /* ASU ctl or VSU8 ctl = 0 (bypass) */
        return;
    }

    if (hp.is_asu) {
        Wr32(de, base + kAsuGlbAlpha,  hp.global_alpha);
        Wr32(de, base + kAsuScaleMode, ((hp.scale_lb_mode & 1u) << 16) | (hp.scale_mode & 3u));
        Wr32(de, base + kAsuDiretThr,  0x00280414u);
        Wr32(de, base + kAsuPeakingEn, 0u);
        Wr32(de, base + kAsuOutSize,   hp.scale_out_size);
        Wr32(de, base + kAsuCropHorz,  0u);

        Wr32(de, base + kAsuYSize,     hp.scale_y_in_size);
        Wr32(de, base + kAsuYHStep,    hp.scale_y_hstep);
        Wr32(de, base + kAsuYVStep,    hp.scale_y_vstep);
        Wr32(de, base + kAsuYHPhase,   hp.scale_y_hphase);
        Wr32(de, base + kAsuYVPhase0,  hp.scale_y_vphase);
        Wr32(de, base + kAsuYVPhase1,  0u);

        Wr32(de, base + kAsuCSize,     hp.scale_c_in_size);
        Wr32(de, base + kAsuCHStep,    hp.scale_c_hstep);
        Wr32(de, base + kAsuCVStep,    hp.scale_c_vstep);
        Wr32(de, base + kAsuCHPhase,   hp.scale_c_hphase);
        Wr32(de, base + kAsuCVPhase0,  hp.scale_c_vphase);
        Wr32(de, base + kAsuCVPhase1,  0u);

        const ULONG yhOff = De352ScalerCoeffBandOffset(hp.scale_y_hstep);
        const ULONG yvOff = De352ScalerCoeffBandOffset(hp.scale_y_vstep);
        const ULONG chOff = De352ScalerCoeffBandOffset(hp.scale_c_hstep);
        const ULONG cvOff = De352ScalerCoeffBandOffset(hp.scale_c_vstep);
        const uint32_t *yvTab = hp.scale_lb_mode ? kDe352FirLinear_4Tap : (kDe352FirLan2_4Tap + yvOff);
        const uint32_t *cvTab = hp.scale_lb_mode ? kDe352FirLinear_4Tap
                              : (hp.is_yuv ? (kDe352FirCubic_4Tap + cvOff) : (kDe352FirLan2_4Tap + cvOff));

        for (ULONG p = 0u; p < DE352_SCALER_PHASES; ++p) {
            Wr32(de, base + kAsuYHCoef0 + p * 4u, kDe352FirLan3_8TapLeft[yhOff + p]);
            Wr32(de, base + kAsuYHCoef1 + p * 4u, kDe352FirLan3_8TapRight[yhOff + p]);
            Wr32(de, base + kAsuYVCoef  + p * 4u, yvTab[p]);
            Wr32(de, base + kAsuCHCoef0 + p * 4u, kDe352FirLan3_8TapLeft[chOff + p]);
            Wr32(de, base + kAsuCHCoef1 + p * 4u, kDe352FirLan3_8TapRight[chOff + p]);
            Wr32(de, base + kAsuCVCoef  + p * 4u, cvTab[p]);
        }
        Wr32(de, base + kAsuCtl, 0x111u); /* y_en | c_en | win_en */
    } else {
        Wr32(de, base + kVsu8ScaleMode, hp.scale_mode & 1u);
        Wr32(de, base + kVsu8OutSize,   hp.scale_out_size);
        Wr32(de, base + kVsu8GlbAlpha,  hp.global_alpha);

        Wr32(de, base + kVsu8YInSize,   hp.scale_y_in_size);
        Wr32(de, base + kVsu8YHStep,    hp.scale_y_hstep & ~1u);
        Wr32(de, base + kVsu8YVStep,    hp.scale_y_vstep & ~1u);
        Wr32(de, base + kVsu8YHPhase,   hp.scale_y_hphase & ~1u);
        Wr32(de, base + kVsu8YVPhase,   hp.scale_y_vphase & ~1u);

        Wr32(de, base + kVsu8CInSize,   hp.scale_c_in_size);
        Wr32(de, base + kVsu8CHStep,    hp.scale_c_hstep & ~1u);
        Wr32(de, base + kVsu8CVStep,    hp.scale_c_vstep & ~1u);
        Wr32(de, base + kVsu8CHPhase,   hp.scale_c_hphase & ~1u);
        Wr32(de, base + kVsu8CVPhase,   hp.scale_c_vphase & ~1u);

        const ULONG yhOff = De352ScalerCoeffBandOffset(hp.scale_y_hstep);
        const ULONG yvOff = De352ScalerCoeffBandOffset(hp.scale_y_vstep);
        const ULONG chOff = De352ScalerCoeffBandOffset(hp.scale_c_hstep);
        const uint32_t *chTab = hp.is_yuv ? (kDe352FirCubic_4Tap + chOff) : (kDe352FirLan2_4Tap + chOff);
        for (ULONG p = 0u; p < DE352_SCALER_PHASES; ++p) {
            Wr32(de, base + kVsu8YHCoef + p * 4u, kDe352FirLan2_4Tap[yhOff + p]);
            Wr32(de, base + kVsu8YVCoef + p * 4u, kDe352FirLan2_4Tap[yvOff + p]);
            Wr32(de, base + kVsu8CHCoef + p * 4u, chTab[p]);
        }
        Wr32(de, base + kVsu8Ctl, 1u);
    }
}

static VOID DisableUnusedDispChannels(PUCHAR de, const DE352_PLANE_PLAN *plan)
{
    bool used[8] = {};
    for (ULONG i = 0; i < plan->pipe_count; ++i) {
        const ULONG ch = static_cast<ULONG>(plan->pipes[i].channel);
        if (ch < 8u) used[ch] = true;
    }

    if (plan->disp_index == 0u) {
        const DE352_CHANNEL_ID disp0Chans[4] = {
            De352ChanVi0, De352ChanVi1, De352ChanUi0, De352ChanUi1
        };
        for (ULONG i = 0; i < 4u; ++i) {
            if (!used[static_cast<ULONG>(disp0Chans[i])]) {
                Wr32(de, De352ChannelOvlBase(disp0Chans[i]), 0u);
                Wr32(de, De352ChannelCscBase(disp0Chans[i]), 0u);
                Wr32(de, De352ChannelScalerBase(disp0Chans[i]), 0u);
                const ULONG tfbd = De352ChannelTfbdBase(disp0Chans[i]);
                if (tfbd != 0u) Wr32(de, tfbd + kTfbdCtrl, 0u);
            }
        }
    } else {
        if (!used[static_cast<ULONG>(De352ChanUi3)]) {
            Wr32(de, De352ChannelOvlBase(De352ChanUi3), 0u);
            Wr32(de, De352ChannelCscBase(De352ChanUi3), 0u);
            Wr32(de, De352ChannelScalerBase(De352ChanUi3), 0u);
        }
    }
}

static ULONG BuildPlaneList(
    ULONG dispIndex,
    ULONG outWidth,
    ULONG outHeight,
    ULONGLONG primaryPhys,
    ULONG primaryPitch,
    const DE352_PLANE_DESC *overlays,
    ULONG overlayCount,
    const SUNXI_HW_CURSOR *cursor,
    DE352_PLANE_DESC *outPlanes,
    bool primaryTfbc16x4 = false,
    DE352_PIXEL_FORMAT primaryFmt = De352FmtXrgb8888)
{
    ULONG count = 0u;
    bool chUsed[8] = {};

    /* Primary scanout plane at z = 0:
     * - disp0: UI0 for <=2560 px or linear; VI0 (4096 px line buffer) for >2560 px TFBD.
     * - disp1: UI3 (linear only). */
    const DE352_CHANNEL_ID primaryCh =
        (dispIndex == 0u) ? ((primaryTfbc16x4 && outWidth > 2560u) ? De352ChanVi0 : De352ChanUi0)
                          : De352ChanUi3;
    DE352_PLANE_DESC &pri = outPlanes[count++];
    RtlZeroMemory(&pri, sizeof(pri));
    pri.enabled = true;
    pri.channel = primaryCh;
    pri.format = primaryFmt;
    pri.z_order = 0u;
    pri.global_alpha = 255u;
    pri.ignore_pixel_alpha = true;
    pri.premultiplied = false;
    pri.src_x = 0u;
    pri.src_y = 0u;
    pri.src_w = outWidth;
    pri.src_h = outHeight;
    pri.dst_x = 0;
    pri.dst_y = 0;
    pri.dst_w = outWidth;
    pri.dst_h = outHeight;
    pri.phys_addr[0] = primaryPhys;
    pri.pitch[0] = primaryPitch;
    pri.tfbc_16x4 = primaryTfbc16x4 && (dispIndex == 0u);
    pri.fb_width = outWidth;
    pri.fb_height = outHeight;
    chUsed[static_cast<ULONG>(primaryCh)] = true;

    /* Reserve UI1 on disp0 if the hardware cursor is active. */
    const bool cursorActive = (dispIndex == 0u) && cursor && cursor->Allocated &&
                              cursor->HasShape && cursor->Visible &&
                              cursor->Width > 0u && cursor->Height > 0u &&
                              cursor->Phys.QuadPart > 0;
    if (cursorActive) {
        chUsed[static_cast<ULONG>(De352ChanUi1)] = true;
    }

    /* Append enabled MPO overlay planes (VI0/VI1 and UI1 when cursor isn't occupying UI1). */
    if (overlays && overlayCount > 0u) {
        const ULONG maxOv = (overlayCount > DE352_MAX_PLANES_PER_DISP) ? DE352_MAX_PLANES_PER_DISP : overlayCount;
        for (ULONG i = 0; i < maxOv && count < DE352_MAX_PLANES_PER_DISP; ++i) {
            if (!overlays[i].enabled) continue;
            const ULONG ch = static_cast<ULONG>(overlays[i].channel);
            if (ch >= 8u || chUsed[ch]) continue;
            chUsed[ch] = true;
            outPlanes[count++] = overlays[i];
        }
    }

    /* Append hardware cursor on UI1 at top z-order. */
    if (cursorActive && count < DE352_MAX_PLANES_PER_DISP) {
        DE352_PLANE_DESC &curPlane = outPlanes[count++];
        RtlZeroMemory(&curPlane, sizeof(curPlane));
        curPlane.enabled = true;
        curPlane.channel = De352ChanUi1;
        curPlane.format = De352FmtArgb8888;
        curPlane.z_order = 100u; /* Always above primary and video/MPO overlays */
        curPlane.global_alpha = 255u;
        curPlane.ignore_pixel_alpha = false;
        curPlane.premultiplied = false;
        curPlane.src_x = 0u;
        curPlane.src_y = 0u;
        curPlane.src_w = cursor->Width;
        curPlane.src_h = cursor->Height;
        curPlane.dst_x = cursor->X - cursor->HotX;
        curPlane.dst_y = cursor->Y - cursor->HotY;
        curPlane.dst_w = cursor->Width;
        curPlane.dst_h = cursor->Height;
        curPlane.phys_addr[0] = static_cast<ULONGLONG>(cursor->Phys.QuadPart);
        curPlane.pitch[0] = kCursorStrideBytes;
    }

    return count;
}

} // namespace sunxi_de352_hw

VOID De352HwApplyPlanePlan(PUCHAR de, const DE352_PLANE_PLAN *plan)
{
    using namespace sunxi_de352_hw;

    if (!de || !plan || plan->pipe_count == 0u || plan->pipe_count > DE352_MAX_PLANES_PER_DISP) {
        return;
    }

    /* 1. Program channel/port mux and OVL registers for every active pipe. */
    for (ULONG i = 0; i < plan->pipe_count; ++i) {
        const DE352_HW_PLANE_REG &hp = plan->pipes[i];
        if (!hp.active) continue;

        ProgramChannelMux(de, plan->disp_index, hp);

        const ULONG ovl = hp.ovl_base;
        if (hp.tfbd_en && hp.tfbd_base != 0u) {
            /* Mutual exclusion (de_channel.c:715): disable OVL layers before enabling TFBD. */
            if (hp.is_vi) {
                Wr32(de, ovl + kOvlVCtl, 0u);
                Wr32(de, ovl + 0x30u,    0u);
                Wr32(de, ovl + 0x60u,    0u);
                Wr32(de, ovl + 0x90u,    0u);
            } else {
                Wr32(de, ovl + kOvlUCtl, 0u);
                Wr32(de, ovl + 0x20u,    0u);
                Wr32(de, ovl + 0x40u,    0u);
                Wr32(de, ovl + 0x60u,    0u);
            }
            const ULONG tfbd = hp.tfbd_base;
            Wr32(de, tfbd + kTfbdSrcSize,  hp.tfbd_src_size);
            Wr32(de, tfbd + kTfbdCropCoor, hp.tfbd_crop_coor);
            Wr32(de, tfbd + kTfbdCropSize, hp.tfbd_crop_size);
            Wr32(de, tfbd + kTfbdYLaddr,   hp.tfbd_y_laddr);
            Wr32(de, tfbd + kTfbdUvLaddr,  0u);
            Wr32(de, tfbd + kTfbdHaddr,    hp.tfbd_haddr);
            Wr32(de, tfbd + kTfbdOvlSize,  hp.tfbd_ovl_size);
            Wr32(de, tfbd + kTfbdOvlCoor,  hp.tfbd_ovl_coor);
            Wr32(de, tfbd + kTfbdFc,       0u);
            Wr32(de, tfbd + kTfbdBgc,      0xFF000000u);
            Wr32(de, tfbd + kTfbdFmtSeq,   hp.tfbd_fmt_seq);
            Wr32(de, tfbd + kTfbdCtrl,     hp.tfbd_ctrl);
        } else {
            /* Ensure TFBD is disabled on this channel before programming linear OVL. */
            if (hp.tfbd_base != 0u) {
                Wr32(de, hp.tfbd_base + kTfbdCtrl, 0u);
            }
            if (hp.is_vi) {
                Wr32(de, ovl + kOvlVMbSize,    hp.mbsize);
                Wr32(de, ovl + kOvlVMbCoor,    0u);
                Wr32(de, ovl + kOvlVPitch0,    hp.pitch0);
                Wr32(de, ovl + kOvlVPitch1,    hp.pitch1);
                Wr32(de, ovl + kOvlVPitch2,    0u);
                Wr32(de, ovl + kOvlVTopLaddr0, hp.laddr0);
                Wr32(de, ovl + kOvlVTopLaddr1, hp.laddr1);
                Wr32(de, ovl + kOvlVTopLaddr2, 0u);
                Wr32(de, ovl + kOvlVBotLaddr0, 0u);
                Wr32(de, ovl + kOvlVBotLaddr1, 0u);
                Wr32(de, ovl + kOvlVBotLaddr2, 0u);
                Wr32(de, ovl + kOvlVTopHaddr0, hp.haddr0);
                Wr32(de, ovl + kOvlVTopHaddr1, hp.haddr1);
                Wr32(de, ovl + kOvlVTopHaddr2, 0u);
                Wr32(de, ovl + kOvlVBotHaddr0, 0u);
                Wr32(de, ovl + kOvlVBotHaddr1, 0u);
                Wr32(de, ovl + kOvlVBotHaddr2, 0u);
                Wr32(de, ovl + kOvlVWinSize,   hp.win_size);
                /* Disable sub-layers 1..3 */
                Wr32(de, ovl + 0x30u, 0u);
                Wr32(de, ovl + 0x60u, 0u);
                Wr32(de, ovl + 0x90u, 0u);
                Wr32(de, ovl + kOvlVCtl,       hp.attctl);
            } else {
                Wr32(de, ovl + kOvlUMbSize,   hp.mbsize);
                Wr32(de, ovl + kOvlUMbCoor,   0u);
                Wr32(de, ovl + kOvlUPitch,    hp.pitch0);
                Wr32(de, ovl + kOvlUTopLaddr, hp.laddr0);
                Wr32(de, ovl + kOvlUBotLaddr, 0u);
                Wr32(de, ovl + kOvlUFcolor,   0u);
                Wr32(de, ovl + kOvlUTopHaddr, hp.haddr0);
                Wr32(de, ovl + kOvlUBotHaddr, 0u);
                Wr32(de, ovl + kOvlUWinSize,  hp.win_size);
                /* Disable sub-layers 1..3 */
                Wr32(de, ovl + 0x20u, 0u);
                Wr32(de, ovl + 0x40u, 0u);
                Wr32(de, ovl + 0x60u, 0u);
                Wr32(de, ovl + kOvlUCtl,      hp.attctl);
            }
        }

        /* Program per-channel ASU/VSU8 scaler and 10-bit YUV->RGB CCSC. */
        ProgramChannelScaler(de, hp);
        ProgramChannelCsc(de, hp);
    }

    /* 2. Disable unused OVL channels on this display core. */
    DisableUnusedDispChannels(de, plan);

    /* 3. Program BLD per-pipe geometry, routing, blending mode, and enable bits. */
    const ULONG bld = plan->bld_base;
    const ULONG outSize = ((plan->out_height - 1u) << 16) | (plan->out_width - 1u);

    for (ULONG p = 0; p < plan->pipe_count; ++p) {
        const DE352_HW_PLANE_REG &hp = plan->pipes[p];
        Wr32(de, bld + p * 0x10u + 0x04u, (p == 0u) ? 0xFF000000u : 0u);
        Wr32(de, bld + p * 0x10u + 0x08u, hp.bld_in_size);
        Wr32(de, bld + p * 0x10u + 0x0Cu, hp.bld_in_coord);
        Wr32(de, bld + kBldBlendCtl0 + p * 4u, DE352_BLD_MODE_SRCOVER);
    }

    Wr32(de, bld + kBldRoutCtl,   plan->bld_rout_ctl);
    Wr32(de, bld + kBldPremulCtl, plan->bld_premul_ctl);
    Wr32(de, bld + kBldBgColor,   0u);
    Wr32(de, bld + kBldOutSize,   outSize);
    Wr32(de, bld + kBldOutCtl,    0u);
    Wr32(de, bld + kBldEn,        plan->bld_en);
    KeMemoryBarrier();
}

NTSTATUS De352CursorInit(SUNXI_HW_CURSOR *cur)
{
    using namespace sunxi_de352_hw;

    if (!cur) return STATUS_INVALID_PARAMETER;
    if (cur->Allocated && cur->Pixels) return STATUS_SUCCESS;

    RtlZeroMemory(cur, sizeof(*cur));
    PHYSICAL_ADDRESS low = {}, high = {}, boundary = {};
    high.QuadPart = 0xFFFFFFFFLL;
    PVOID mem = MmAllocateContiguousMemorySpecifyCache(kCursorBufBytes, low, high, boundary, MmWriteCombined);
    if (!mem) return STATUS_INSUFFICIENT_RESOURCES;

    PHYSICAL_ADDRESS pa = MmGetPhysicalAddress(mem);
    if (pa.QuadPart <= 0 || static_cast<ULONGLONG>(pa.QuadPart) > 0x100000000ULL - kCursorBufBytes) {
        MmFreeContiguousMemory(mem);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    RtlZeroMemory(mem, kCursorBufBytes);
    KeMemoryBarrier();

    cur->Pixels = static_cast<UCHAR *>(mem);
    cur->Phys = pa;
    cur->Bytes = kCursorBufBytes;
    cur->Allocated = true;
    /* If DE0 is already translating through sunxi_iommu, identity-map the 16 KiB cursor buffer. */
    if (SunxiGpuDisplayTranslating()) {
        (void)SunxiGpuIommuMapIdentity(static_cast<ULONGLONG>(pa.QuadPart), kCursorBufBytes);
    }
    return STATUS_SUCCESS;
}

VOID De352CursorDestroy(SUNXI_HW_CURSOR *cur)
{
    if (!cur) return;
    if (cur->Pixels) {
        MmFreeContiguousMemory(cur->Pixels);
    }
    RtlZeroMemory(cur, sizeof(*cur));
}

NTSTATUS De352CursorSetShape(SUNXI_HW_CURSOR *cur, const DXGKARG_SETPOINTERSHAPE *shape)
{
    if (!cur || !shape || !cur->Allocated || !cur->Pixels) {
        return STATUS_INVALID_PARAMETER;
    }
    if (!shape->pPixels || shape->Width == 0u || shape->Height == 0u ||
        shape->Width > DE352_MAX_CURSOR_DIM || shape->Height > DE352_MAX_CURSOR_DIM) {
        return STATUS_INVALID_PARAMETER;
    }

    ULONG cursorType = 0xFFFFFFFFu;
    if (shape->Flags.Monochrome) {
        cursorType = 0u;
    } else if (shape->Flags.Color) {
        cursorType = 1u;
    } else if (shape->Flags.MaskedColor) {
        cursorType = 2u;
    } else {
        return STATUS_NOT_SUPPORTED;
    }

    if (!De352ConvertCursorToArgb(
            cursorType,
            shape->Width,
            shape->Height,
            shape->Pitch,
            static_cast<const uint8_t *>(shape->pPixels),
            reinterpret_cast<uint32_t *>(cur->Pixels))) {
        return STATUS_INVALID_PARAMETER;
    }

    KeMemoryBarrier();
    cur->Width = shape->Width;
    cur->Height = shape->Height;
    cur->HotX = static_cast<LONG>(shape->XHot);
    cur->HotY = static_cast<LONG>(shape->YHot);
    cur->HasShape = true;
    return STATUS_SUCCESS;
}

VOID De352CursorSetPosition(SUNXI_HW_CURSOR *cur, const DXGKARG_SETPOINTERPOSITION *pos)
{
    if (!cur || !pos) return;
    cur->Visible = (pos->Flags.Visible != 0);
    if (cur->Visible) {
        cur->X = pos->X;
        cur->Y = pos->Y;
    }
}

NTSTATUS De352ComposeSourcePlanes(
    PUCHAR de,
    ULONG dispIndex,
    ULONG outWidth,
    ULONG outHeight,
    ULONGLONG primaryPhys,
    ULONG primaryPitch,
    const DE352_PLANE_DESC *overlays,
    ULONG overlayCount,
    const SUNXI_HW_CURSOR *cursor,
    bool primaryTfbc16x4,
    DE352_PIXEL_FORMAT primaryFmt)
{
    using namespace sunxi_de352_hw;

    if (!de || dispIndex > 1u || outWidth == 0u || outHeight == 0u || !primaryPhys || !primaryPitch) {
        return STATUS_INVALID_PARAMETER;
    }

    DE352_PLANE_DESC planes[DE352_MAX_PLANES_PER_DISP] = {};
    const ULONG count = BuildPlaneList(
        dispIndex, outWidth, outHeight, primaryPhys, primaryPitch,
        overlays, overlayCount, cursor, planes, primaryTfbc16x4, primaryFmt);

    DE352_PLANE_PLAN plan = {};
    if (!De352PlanPlanes(dispIndex, outWidth, outHeight, planes, count, &plan)) {
        return STATUS_INVALID_PARAMETER;
    }

    De352HwApplyPlanePlan(de, &plan);
    return STATUS_SUCCESS;
}

NTSTATUS De352MpoValidateOverlays(
    ULONG dispIndex,
    ULONG outWidth,
    ULONG outHeight,
    ULONGLONG primaryPhys,
    ULONG primaryPitch,
    const DE352_PLANE_DESC *overlays,
    ULONG overlayCount)
{
    using namespace sunxi_de352_hw;

    if (dispIndex > 1u || outWidth == 0u || outHeight == 0u || !primaryPhys || !primaryPitch) {
        return STATUS_INVALID_PARAMETER;
    }
    if (overlayCount > DE352_MAX_PLANES_PER_DISP) return STATUS_INVALID_PARAMETER;

    DE352_PLANE_DESC planes[DE352_MAX_PLANES_PER_DISP] = {};
    const ULONG count = BuildPlaneList(
        dispIndex, outWidth, outHeight, primaryPhys, primaryPitch,
        overlays, overlayCount, nullptr, planes);

    DE352_PLANE_PLAN plan = {};
    return De352PlanPlanes(dispIndex, outWidth, outHeight, planes, count, &plan)
               ? STATUS_SUCCESS
               : STATUS_NOT_SUPPORTED;
}

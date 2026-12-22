/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "de352_awonder.hxx"

namespace {

/* DE352 AWonder 1.1 MMIO block bases (relative to DE base 0x05000000). */
constexpr ULONG kDisp0DebandBase = 0x287000u; /* Disp0 (0x280000 + 0x7000) */
constexpr ULONG kDisp1DebandBase = 0x2A7000u; /* Disp1 (0x2A0000 + 0x7000) */
constexpr ULONG kVi0SharpBase    = 0x106000u; /* VI0   (0x100000 + 0x6000) */
constexpr ULONG kVi0SnrBase      = 0x106400u; /* VI0   (0x100000 + 0x6400) */
constexpr ULONG kVi0CdcBase      = 0x108000u; /* VI0   (0x100000 + 0x8000) */
constexpr ULONG kUi0CdcBase      = 0x1C8000u; /* UI0   (0x1C0000 + 0x8000) */
constexpr ULONG kVi0FcmBase      = 0x111000u; /* VI0   (0x100000 + 0x11000) */

/* Deband register offsets (struct deband_reg). */
constexpr ULONG kDbCtl        = 0x00u;
constexpr ULONG kDbSize       = 0x04u;
constexpr ULONG kDbCs         = 0x08u;
constexpr ULONG kDbOutBits    = 0x0Cu;
constexpr ULONG kDbStep       = 0x10u;
constexpr ULONG kDbEdge       = 0x14u;
constexpr ULONG kDbVminSteps  = 0x20u;
constexpr ULONG kDbVfilt0     = 0x24u;
constexpr ULONG kDbVfilt1     = 0x28u;
constexpr ULONG kDbHminSteps  = 0x30u;
constexpr ULONG kDbHfilt0     = 0x34u;
constexpr ULONG kDbHfilt1     = 0x38u;
constexpr ULONG kDbErrDiffW   = 0x40u;
constexpr ULONG kDbRandDither = 0x50u;
constexpr ULONG kDbDemoHorz   = 0x60u;
constexpr ULONG kDbDemoVert   = 0x64u;

/* Sharp register offsets (struct sharp_reg). */
constexpr ULONG kShCtl        = 0x00u;
constexpr ULONG kShSize       = 0x04u;
constexpr ULONG kShStrengths  = 0x10u;
constexpr ULONG kShExtrema    = 0x14u;
constexpr ULONG kShEdgeAdap   = 0x18u;
constexpr ULONG kShOvershoot  = 0x1Cu;
constexpr ULONG kShD0Boost    = 0x20u;
constexpr ULONG kShCoring     = 0x24u;
constexpr ULONG kShDetail0W   = 0x28u;
constexpr ULONG kShHorzSmooth = 0x2Cu;
constexpr ULONG kShDemoHorz   = 0x30u;
constexpr ULONG kShDemoVert   = 0x34u;
constexpr ULONG kShGauss0     = 0x40u;
constexpr ULONG kShGauss1     = 0x44u;
constexpr ULONG kShGauss2     = 0x48u;
constexpr ULONG kShGauss3     = 0x4Cu;

/* SNR register offsets (struct snr_reg). */
constexpr ULONG kSnrCtl       = 0x00u;
constexpr ULONG kSnrSize      = 0x04u;
constexpr ULONG kSnrStrength  = 0x08u;
constexpr ULONG kSnrLineDet   = 0x0Cu;
constexpr ULONG kSnrDemoHorz  = 0x10u;
constexpr ULONG kSnrDemoVert  = 0x14u;

/* CDC register offsets (struct cdc_reg). */
constexpr ULONG kCdcCtl       = 0x00u;
constexpr ULONG kCdcSize      = 0x04u;
constexpr ULONG kCdcDynMode   = 0x100u;
constexpr ULONG kCdcLut0Base  = 0x1000u; /* 729 entries: (r%2==0, g%2==0, b%2==0): 9x9x9 */
constexpr ULONG kCdcLut1Base  = 0x1C00u; /* 648 entries: (r%2==0, g%2==0, b%2==1): 9x9x8 */
constexpr ULONG kCdcLut2Base  = 0x2800u; /* 648 entries: (r%2==0, g%2==1, b%2==0): 9x8x9 */
constexpr ULONG kCdcLut3Base  = 0x3400u; /* 576 entries: (r%2==0, g%2==1, b%2==1): 9x8x8 */
constexpr ULONG kCdcLut4Base  = 0x4000u; /* 648 entries: (r%2==1, g%2==0, b%2==0): 8x9x9 */
constexpr ULONG kCdcLut5Base  = 0x4C00u; /* 576 entries: (r%2==1, g%2==0, b%2==1): 8x9x8 */
constexpr ULONG kCdcLut6Base  = 0x5800u; /* 576 entries: (r%2==1, g%2==1, b%2==0): 8x8x9 */
constexpr ULONG kCdcLut7Base  = 0x6400u; /* 512 entries: (r%2==1, g%2==1, b%2==1): 8x8x8 */
constexpr ULONG kCdcCurveBase = 0x7000u; /* 1024 entries: [9:0]=low, [25:16]=high */

/* FCM register offsets (struct fcm_reg). */
constexpr ULONG kFcmCtl       = 0x00u;
constexpr ULONG kFcmSize      = 0x08u;

inline ULONG Rd32(PUCHAR base, ULONG off)
{
    return READ_REGISTER_ULONG(reinterpret_cast<volatile ULONG *>(base + off));
}

inline VOID Wr32(PUCHAR base, ULONG off, ULONG val)
{
    WRITE_REGISTER_ULONG(reinterpret_cast<volatile ULONG *>(base + off), val);
}

inline LONG ClampLong(LONG v, LONG lo, LONG hi)
{
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

inline ULONG PackDemoRange(ULONG size, ULONG startPct, ULONG endPct)
{
    if (startPct > 100u) startPct = 100u;
    if (endPct > 100u) endPct = 100u;
    if (endPct < startPct) endPct = startPct;
    const ULONG s = (size * startPct) / 100u;
    const ULONG e = (size * endPct) / 100u;
    return (s & 0x1FFFu) | ((e & 0x1FFFu) << 16);
}

/* Official Allwinner DE352 Sharp LTI & PEAK level tables (levels 0..9). */
static constexpr UCHAR kSharpLti[10][3] = {
    {  0,  0,  0 },
    {  2,  2,  2 },
    {  2,  4,  4 },
    {  4,  4,  8 },
    {  8,  8,  8 },
    {  8, 16, 16 },
    { 16, 16, 16 },
    { 16, 32, 32 },
    { 32, 32, 32 },
    { 64, 64, 64 },
};

static constexpr UCHAR kSharpPeak[10][3] = {
    { 16, 16,  0 },
    { 16, 16,  2 },
    { 16, 16,  4 },
    { 16, 16,  8 },
    { 16, 16, 12 },
    { 16, 16, 16 },
    { 24, 24, 24 },
    { 32, 32, 32 },
    { 48, 48, 48 },
    { 64, 64, 64 },
};

/*
 * Program a complete 17x17x17 3D LUT (4,913 vertices across 8 interleaved
 * parity banks) into DE352 CDC hardware using pure Q8 integer arithmetic.
 * Vertex coordinate (ir, ig, ib) in 0..16 maps to 10-bit input (i * 1023 + 8) / 16.
 * Packed 30-bit entry: [29:20] = R10, [19:10] = G10, [9:0] = B10.
 */
VOID ProgramCdc3dLut(PUCHAR de, ULONG cdcBase, BOOLEAN supportGtm, ULONG outWidth, ULONG outHeight, const SUNXI_DE352_AWONDER_STATE *st)
{
    static constexpr ULONG kBankBase[8] = {
        kCdcLut0Base, kCdcLut1Base, kCdcLut2Base, kCdcLut3Base,
        kCdcLut4Base, kCdcLut5Base, kCdcLut6Base, kCdcLut7Base
    };
    static constexpr ULONG kDimG[8] = { 9u, 9u, 8u, 8u, 9u, 9u, 8u, 8u };
    static constexpr ULONG kDimB[8] = { 9u, 8u, 9u, 8u, 9u, 8u, 9u, 8u };

    LONG gainR = 256, gainG = 256, gainB = 256;
    LONG contrast = 256, sat = 256;
    switch (st->CdcLutPreset) {
    case DE352_AWONDER_LUT_WARM:
        gainR = 282; gainG = 256; gainB = 218;
        break;
    case DE352_AWONDER_LUT_COOL:
        gainR = 224; gainG = 256; gainB = 282;
        break;
    case DE352_AWONDER_LUT_VIVID:
        contrast = 292; sat = 320;
        break;
    case DE352_AWONDER_LUT_CUSTOM:
        gainR    = ClampLong(static_cast<LONG>(st->CdcGainRQ8), 64, 512);
        gainG    = ClampLong(static_cast<LONG>(st->CdcGainGQ8), 64, 512);
        gainB    = ClampLong(static_cast<LONG>(st->CdcGainBQ8), 64, 512);
        contrast = ClampLong(static_cast<LONG>(st->CdcContrastQ8), 128, 384);
        sat      = ClampLong(static_cast<LONG>(st->CdcSaturationQ8), 0, 512);
        break;
    case DE352_AWONDER_LUT_IDENTITY:
    default:
        break;
    }

    const ULONG ctl = 1u | ((supportGtm && st->CdcGtmEn) ? (1u << 4) : 0u);
    /* Enable CDC clock/module first so LUT SRAM banks are clocked during write */
    Wr32(de, cdcBase + kCdcCtl, ctl);

    if (supportGtm) {
        const ULONG sizeReg = ((outWidth - 1u) & 0x1FFFu) | (((outHeight - 1u) & 0x1FFFu) << 16);
        Wr32(de, cdcBase + kCdcSize, sizeReg);
        Wr32(de, cdcBase + kCdcDynMode, 0u);
    }

    for (ULONG ir = 0u; ir < 17u; ++ir) {
        const LONG rIn = static_cast<LONG>((ir * 1023u + 8u) / 16u);
        for (ULONG ig = 0u; ig < 17u; ++ig) {
            const LONG gIn = static_cast<LONG>((ig * 1023u + 8u) / 16u);
            for (ULONG ib = 0u; ib < 17u; ++ib) {
                const LONG bIn = static_cast<LONG>((ib * 1023u + 8u) / 16u);

                /* Contrast around midpoint 512 */
                LONG r = 512 + (((rIn - 512) * contrast) >> 8);
                LONG g = 512 + (((gIn - 512) * contrast) >> 8);
                LONG b = 512 + (((bIn - 512) * contrast) >> 8);

                /* Saturation around BT.709 luma (54*R + 183*G + 19*B) >> 8 */
                if (sat != 256) {
                    const LONG luma = (54 * r + 183 * g + 19 * b + 128) >> 8;
                    r = luma + (((r - luma) * sat) >> 8);
                    g = luma + (((g - luma) * sat) >> 8);
                    b = luma + (((b - luma) * sat) >> 8);
                }

                /* Per-channel white-balance gain */
                r = (r * gainR + 128) >> 8;
                g = (g * gainG + 128) >> 8;
                b = (b * gainB + 128) >> 8;

                const ULONG r10 = static_cast<ULONG>(ClampLong(r, 0, 1023));
                const ULONG g10 = static_cast<ULONG>(ClampLong(g, 0, 1023));
                const ULONG b10 = static_cast<ULONG>(ClampLong(b, 0, 1023));
                const ULONG packed = (r10 << 20) | (g10 << 10) | b10;

                const ULONG bank = ((ir & 1u) << 2) | ((ig & 1u) << 1) | (ib & 1u);
                const ULONG idx = ((ir >> 1) * kDimG[bank] + (ig >> 1)) * kDimB[bank] + (ib >> 1);
                Wr32(de, cdcBase + kBankBase[bank] + idx * 4u, packed);
            }
        }
    }

    if (supportGtm && st->CdcGtmEn) {
        /* 1024-entry identity-with-mild-shoulder GTM curve */
        for (ULONG i = 0u; i < 1024u; ++i) {
            const ULONG lo = i;
            const ULONG hi = i;
            Wr32(de, cdcBase + kCdcCurveBase + i * 4u, (lo & 0x3FFu) | ((hi & 0x3FFu) << 16));
        }
    }

    Wr32(de, cdcBase + kCdcCtl, ctl);
}

} /* namespace */

VOID De352AwonderInitDefault(SUNXI_DE352_AWONDER_STATE *st)
{
    if (!st) return;
    RtlZeroMemory(st, sizeof(*st));
    st->DemoLeftPct      = 0u;
    st->DemoRightPct     = 100u;
    st->DemoTopPct       = 0u;
    st->DemoBottomPct    = 100u;
    st->DebandOutputBits = 8u;
    st->DebandColorSpace = 0u; /* RGB */
    st->DebandStepTh     = 16u;
    st->DebandEdgeTh     = 16u;
    st->DebandDitherEn   = 1u;
    st->SharpLtiLevel    = 0u;
    st->SharpPeakLevel   = 0u;
    st->SnrStrengthY     = 0u;
    st->SnrStrengthU     = 0u;
    st->SnrStrengthV     = 0u;
    st->SnrLineThHor     = 16u;
    st->SnrLineThVer     = 16u;
    st->CdcLutPreset     = DE352_AWONDER_LUT_BYPASS;
    st->CdcTargetUi0     = 0u;
    st->CdcGainRQ8       = 256u;
    st->CdcGainGQ8       = 256u;
    st->CdcGainBQ8       = 256u;
    st->CdcContrastQ8    = 256u;
    st->CdcSaturationQ8  = 256u;
    st->CdcGtmEn         = 0u;
}

VOID De352AwonderApply(
    PUCHAR de,
    ULONG dispIndex,
    ULONG outWidth,
    ULONG outHeight,
    const SUNXI_DE352_AWONDER_STATE *st)
{
    if (!de || dispIndex > 1u || !st || outWidth == 0u || outHeight == 0u) return;

    const ULONG sizeReg = ((outWidth - 1u) & 0x1FFFu) | (((outHeight - 1u) & 0x1FFFu) << 16);
    const ULONG demoH = PackDemoRange(outWidth, st->DemoLeftPct, st->DemoRightPct);
    const ULONG demoV = PackDemoRange(outHeight, st->DemoTopPct, st->DemoBottomPct);

    /* 1. Disp0/1 Debanding (0x287000 / 0x2A7000) */
    const ULONG dbBase = (dispIndex == 0u) ? kDisp0DebandBase : kDisp1DebandBase;
    if (st->EnableMask & DE352_AWONDER_MOD_DEBAND) {
        Wr32(de, dbBase + kDbSize, sizeReg);
        Wr32(de, dbBase + kDbCs, st->DebandColorSpace & 0x3u);
        Wr32(de, dbBase + kDbOutBits, (st->DebandOutputBits == 10u) ? 10u : 8u);
        Wr32(de, dbBase + kDbStep, st->DebandStepTh & 0x3Fu);
        Wr32(de, dbBase + kDbEdge, st->DebandEdgeTh & 0x3Fu);
        Wr32(de, dbBase + kDbVminSteps, (4u) | (16u << 16));
        Wr32(de, dbBase + kDbVfilt0, 0x00100010u);
        Wr32(de, dbBase + kDbVfilt1, 0x00080010u);
        Wr32(de, dbBase + kDbHminSteps, (4u) | (16u << 16));
        Wr32(de, dbBase + kDbHfilt0, (16u) | (16u << 16));
        Wr32(de, dbBase + kDbHfilt1, 0x00080010u);
        Wr32(de, dbBase + kDbErrDiffW, 0x00040004u);
        Wr32(de, dbBase + kDbRandDither, (st->DebandDitherEn ? 1u : 0u) | (2u << 4));
        Wr32(de, dbBase + kDbDemoHorz, demoH);
        Wr32(de, dbBase + kDbDemoVert, demoV);
        ULONG ctl = 0x1111u; /* H/V luma + chroma deband enable */
        if (st->DemoEnableMask & DE352_AWONDER_MOD_DEBAND) ctl |= (1u << 16);
        Wr32(de, dbBase + kDbCtl, ctl);
    } else {
        Wr32(de, dbBase + kDbCtl, 0u);
    }

    /* Following VI0/UI0 engines apply to primary display (dispIndex == 0). */
    if (dispIndex == 0u) {
        /* 2. VI0 Edge Sharpness / LTI / Peaking (0x106000) */
        if (st->EnableMask & DE352_AWONDER_MOD_SHARP) {
            const ULONG ltiIdx  = (st->SharpLtiLevel < 10u) ? st->SharpLtiLevel : 9u;
            const ULONG peakIdx = (st->SharpPeakLevel < 10u) ? st->SharpPeakLevel : 9u;
            const ULONG strengths =
                static_cast<ULONG>(kSharpLti[ltiIdx][0]) |
                (static_cast<ULONG>(kSharpLti[ltiIdx][1]) << 8) |
                (static_cast<ULONG>(kSharpLti[ltiIdx][2]) << 16);
            const ULONG d0Boost =
                static_cast<ULONG>(kSharpPeak[peakIdx][2]) |
                (static_cast<ULONG>(kSharpPeak[peakIdx][1]) << 8) |
                (static_cast<ULONG>(kSharpPeak[peakIdx][0]) << 16);

            Wr32(de, kVi0SharpBase + kShSize, sizeReg);
            Wr32(de, kVi0SharpBase + kShStrengths, strengths);
            Wr32(de, kVi0SharpBase + kShExtrema, 0x00000005u);
            Wr32(de, kVi0SharpBase + kShEdgeAdap, 0x00060810u);
            Wr32(de, kVi0SharpBase + kShOvershoot, 0x00200020u);
            Wr32(de, kVi0SharpBase + kShD0Boost, d0Boost);
            Wr32(de, kVi0SharpBase + kShCoring, 0x00020002u);
            Wr32(de, kVi0SharpBase + kShDetail0W, 0x00000028u);
            Wr32(de, kVi0SharpBase + kShHorzSmooth, 0x00000006u);
            Wr32(de, kVi0SharpBase + kShDemoHorz, demoH);
            Wr32(de, kVi0SharpBase + kShDemoVert, demoV);
            Wr32(de, kVi0SharpBase + kShGauss0, 0x00031D40u);
            Wr32(de, kVi0SharpBase + kShGauss1, 0x020A1E2Cu);
            Wr32(de, kVi0SharpBase + kShGauss2, 0x040E1C24u);
            Wr32(de, kVi0SharpBase + kShGauss3, 0x0911181Cu);
            ULONG ctl = 1u;
            if (st->DemoEnableMask & DE352_AWONDER_MOD_SHARP) ctl |= (1u << 16);
            Wr32(de, kVi0SharpBase + kShCtl, ctl);
        } else {
            Wr32(de, kVi0SharpBase + kShCtl, 0u);
        }

        /* 3. VI0 Spatial Noise Reduction (0x106400) */
        if (st->EnableMask & DE352_AWONDER_MOD_SNR) {
            const ULONG sy = (st->SnrStrengthY <= 31u) ? st->SnrStrengthY : 31u;
            const ULONG su = (st->SnrStrengthU <= 31u) ? st->SnrStrengthU : 31u;
            const ULONG sv = (st->SnrStrengthV <= 31u) ? st->SnrStrengthV : 31u;
            Wr32(de, kVi0SnrBase + kSnrSize, sizeReg);
            Wr32(de, kVi0SnrBase + kSnrStrength, (sv & 0x1Fu) | ((su & 0x1Fu) << 8) | ((sy & 0x1Fu) << 16));
            Wr32(de, kVi0SnrBase + kSnrLineDet, (st->SnrLineThHor & 0xFFu) | ((st->SnrLineThVer & 0xFFu) << 16));
            Wr32(de, kVi0SnrBase + kSnrDemoHorz, demoH);
            Wr32(de, kVi0SnrBase + kSnrDemoVert, demoV);
            ULONG ctl = 1u;
            if (st->DemoEnableMask & DE352_AWONDER_MOD_SNR) ctl |= (1u << 1);
            Wr32(de, kVi0SnrBase + kSnrCtl, ctl);
        } else {
            Wr32(de, kVi0SnrBase + kSnrCtl, 0u);
        }

        /* 4. VI0 / UI0 CDC 17x17x17 3D LUT + GTM (0x108000 / 0x1C8000) */
        if ((st->EnableMask & DE352_AWONDER_MOD_CDC_LUT) && st->CdcLutPreset != DE352_AWONDER_LUT_BYPASS) {
            if (st->CdcTargetUi0 == 0u || st->CdcTargetUi0 == 2u) {
                ProgramCdc3dLut(de, kVi0CdcBase, TRUE, outWidth, outHeight, st);
            } else {
                Wr32(de, kVi0CdcBase + kCdcCtl, 0u);
            }
            if (st->CdcTargetUi0 == 1u || st->CdcTargetUi0 == 2u) {
                ProgramCdc3dLut(de, kUi0CdcBase, FALSE, outWidth, outHeight, st);
            } else {
                Wr32(de, kUi0CdcBase + kCdcCtl, 0u);
            }
        } else {
            Wr32(de, kVi0CdcBase + kCdcCtl, 0u);
            Wr32(de, kUi0CdcBase + kCdcCtl, 0u);
        }

        /* 5. VI0 Fresh Color Management (0x111000) */
        if (st->EnableMask & DE352_AWONDER_MOD_FCM) {
            Wr32(de, kVi0FcmBase + kFcmSize, sizeReg);
            Wr32(de, kVi0FcmBase + kFcmCtl, 1u);
        } else {
            Wr32(de, kVi0FcmBase + kFcmCtl, 0u);
        }
    }

    KeMemoryBarrier();
}

VOID De352AwonderQueryMmio(
    PUCHAR de,
    ULONG dispIndex,
    SUNXI_DE352_AWONDER_MMIO *out)
{
    if (!de || dispIndex > 1u || !out) return;
    RtlZeroMemory(out, sizeof(*out));
    const ULONG dbBase = (dispIndex == 0u) ? kDisp0DebandBase : kDisp1DebandBase;
    out->DebandCtl  = Rd32(de, dbBase + kDbCtl);
    out->DebandSize = Rd32(de, dbBase + kDbSize);
    if (dispIndex == 0u) {
        out->SharpCtl       = Rd32(de, kVi0SharpBase + kShCtl);
        out->SharpStrengths = Rd32(de, kVi0SharpBase + kShStrengths);
        out->SharpD0Boost   = Rd32(de, kVi0SharpBase + kShD0Boost);
        out->SnrCtl         = Rd32(de, kVi0SnrBase + kSnrCtl);
        out->SnrStrength    = Rd32(de, kVi0SnrBase + kSnrStrength);
        out->CdcVi0Ctl      = Rd32(de, kVi0CdcBase + kCdcCtl);
        out->CdcUi0Ctl      = Rd32(de, kUi0CdcBase + kCdcCtl);
        out->CdcLutSample0  = Rd32(de, kVi0CdcBase + kCdcLut0Base + 0u * 4u);
        out->CdcLutSampleMid = Rd32(de, kVi0CdcBase + kCdcLut0Base + 364u * 4u);
        out->CdcLutSampleMax = Rd32(de, kVi0CdcBase + kCdcLut0Base + 728u * 4u);
        out->FcmCtl         = Rd32(de, kVi0FcmBase + kFcmCtl);
    }
}

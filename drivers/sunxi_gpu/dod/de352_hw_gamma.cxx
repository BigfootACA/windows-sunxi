/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "de352_hw_planes_internal.hxx"

namespace sunxi_de352_hw {

/* DE352 per-display hardware Gamma LUT (1024x10-bit) + 3x4 Color Matrix (Q10 20-bit signed). */
static constexpr ULONG kDeGamma0Base   = 0x289000u; /* Disp0 (0x280000 + 0x9000) */
static constexpr ULONG kDeGamma1Base   = 0x2A9000u; /* Disp1 (0x2A0000 + 0x9000) */
static constexpr ULONG kGammaCmEn      = 0x000u;    /* bit 0: 3x4 color matrix enable */
static constexpr ULONG kGammaCmSize    = 0x004u;    /* [28:16]=h-1, [12:0]=w-1 */
static constexpr ULONG kGammaCmC00     = 0x010u;    /* 12 consecutive dwords: c00..c03, c10..c13, c20..c23 */
static constexpr ULONG kGammaCtl       = 0x040u;    /* bit 0: 1024x10-bit gamma LUT enable */
static constexpr ULONG kGammaTab       = 0x100u;    /* 1024 dwords: [29:20]=R10, [19:10]=G10, [9:0]=B10 */

/* Zero-FP pure integer IEEE-754 float -> signed Q16 fixed-point (1.0 = 65536). */
static LONGLONG FloatPtrToQ16(const float *pf)
{
    ULONG bits = 0u;
    RtlCopyMemory(&bits, pf, sizeof(bits));
    const ULONG sign = bits >> 31;
    const ULONG exp  = (bits >> 23) & 0xFFu;
    const ULONG frac = bits & 0x7FFFFFu;
    if (exp == 0xFFu) {
        if (frac != 0u) return 0LL; /* NaN -> 0 */
        return sign ? (-512LL * 65536LL) : (512LL * 65536LL);
    }
    if (exp == 0u) return 0LL; /* zero or subnormal */

    const ULONGLONG mant = (1ULL << 23) | static_cast<ULONGLONG>(frac);
    const LONG shift = static_cast<LONG>(exp) - 127 - 7; /* 2^(e - 23 + 16) */
    ULONGLONG mag = 0ULL;
    if (shift >= 0) {
        if (shift >= 15) {
            mag = 512ULL * 65536ULL;
        } else {
            mag = mant << shift;
            if (mag > 512ULL * 65536ULL) mag = 512ULL * 65536ULL;
        }
    } else {
        const ULONG rsh = static_cast<ULONG>(-shift);
        if (rsh >= 25u) {
            mag = 0ULL;
        } else {
            mag = (mant + (1ULL << (rsh - 1u))) >> rsh;
        }
    }
    return sign ? -static_cast<LONGLONG>(mag) : static_cast<LONGLONG>(mag);
}

static ULONG Q16ToUnorm10(LONGLONG q16)
{
    if (q16 <= 0LL) return 0u;
    if (q16 >= 65536LL) return 1023u;
    return static_cast<ULONG>((q16 * 1023LL + 32768LL) >> 16);
}

static ULONG Q16ToSigned20Q10(LONGLONG q16)
{
    LONGLONG q10 = (q16 >= 0LL) ? ((q16 + 32LL) >> 6) : -(((-q16) + 32LL) >> 6);
    if (q10 > 524287LL)  q10 = 524287LL;
    if (q10 < -524288LL) q10 = -524288LL;
    return static_cast<ULONG>(q10) & 0xFFFFFu;
}

static ULONG PackGammaRgb10(ULONG r10, ULONG g10, ULONG b10)
{
    return ((r10 & 0x3FFu) << 20) | ((g10 & 0x3FFu) << 10) | (b10 & 0x3FFu);
}

static VOID FillIdentityLut(ULONG lut[DE352_GAMMA_LUT_LEN])
{
    for (ULONG i = 0u; i < DE352_GAMMA_LUT_LEN; ++i) {
        lut[i] = PackGammaRgb10(i, i, i);
    }
}

static VOID FillIdentityCm(ULONG cm[12])
{
    RtlZeroMemory(cm, sizeof(ULONG) * 12u);
    cm[0]  = 0x400u; /* c00 = 1.0 (Q10) */
    cm[3]  = 0x200u; /* c03 = 0.5 rounding */
    cm[5]  = 0x400u; /* c11 = 1.0 */
    cm[7]  = 0x200u; /* c13 = 0.5 rounding */
    cm[10] = 0x400u; /* c22 = 1.0 */
    cm[11] = 0x200u; /* c23 = 0.5 rounding */
}

static bool MatrixIsIdentityQ10(const ULONG cm[12])
{
    return cm[0] == 0x400u && cm[1] == 0u && cm[2] == 0u && cm[3] == 0x200u &&
           cm[4] == 0u && cm[5] == 0x400u && cm[6] == 0u && cm[7] == 0x200u &&
           cm[8] == 0u && cm[9] == 0u && cm[10] == 0x400u && cm[11] == 0x200u;
}

static VOID BuildLutFromDxgiRgb4096(const D3DDDI_DXGI_RGB *tbl4096, ULONG outLut[DE352_GAMMA_LUT_LEN])
{
    for (ULONG i = 0u; i < DE352_GAMMA_LUT_LEN; ++i) {
        const ULONG idx = (i * 4095u + 511u) / 1023u;
        const ULONG r10 = Q16ToUnorm10(FloatPtrToQ16(&tbl4096[idx].Red));
        const ULONG g10 = Q16ToUnorm10(FloatPtrToQ16(&tbl4096[idx].Green));
        const ULONG b10 = Q16ToUnorm10(FloatPtrToQ16(&tbl4096[idx].Blue));
        outLut[i] = PackGammaRgb10(r10, g10, b10);
    }
}

} // namespace sunxi_de352_hw

NTSTATUS De352GammaSetRamp(SUNXI_HW_GAMMA *gamma, const D3DKMDT_GAMMA_RAMP *ramp)
{
    using namespace sunxi_de352_hw;

    if (!gamma || !ramp) return STATUS_INVALID_PARAMETER;

    switch (ramp->Type) {
    case D3DDDI_GAMMARAMP_UNINITIALIZED:
    case D3DDDI_GAMMARAMP_DEFAULT:
        gamma->Type = D3DDDI_GAMMARAMP_DEFAULT;
        gamma->LutEnabled = false;
        gamma->CmEnabled = false;
        FillIdentityLut(gamma->Lut);
        FillIdentityCm(gamma->CmCoeff);
        gamma->UpdateCount++;
        return STATUS_SUCCESS;

    case D3DDDI_GAMMARAMP_RGB256x3x16: {
        if (!ramp->Data.pRgb256x3x16 || ramp->DataSize < sizeof(D3DDDI_GAMMA_RAMP_RGB256x3x16)) {
            return STATUS_INVALID_PARAMETER;
        }
        const auto *rgb = ramp->Data.pRgb256x3x16;
        for (ULONG i = 0u; i < DE352_GAMMA_LUT_LEN; ++i) {
            const ULONG pos = i * 255u;
            const ULONG i0  = pos / 1023u;
            const ULONG rem = pos % 1023u;
            const ULONG i1  = (i0 < 255u) ? (i0 + 1u) : 255u;

            const ULONG r16 = (static_cast<ULONG>(rgb->Red[i0])   * (1023u - rem) + static_cast<ULONG>(rgb->Red[i1])   * rem + 511u) / 1023u;
            const ULONG g16 = (static_cast<ULONG>(rgb->Green[i0]) * (1023u - rem) + static_cast<ULONG>(rgb->Green[i1]) * rem + 511u) / 1023u;
            const ULONG b16 = (static_cast<ULONG>(rgb->Blue[i0])  * (1023u - rem) + static_cast<ULONG>(rgb->Blue[i1])  * rem + 511u) / 1023u;

            const ULONG r10 = (r16 * 1023u + 32767u) / 65535u;
            const ULONG g10 = (g16 * 1023u + 32767u) / 65535u;
            const ULONG b10 = (b16 * 1023u + 32767u) / 65535u;
            gamma->Lut[i] = PackGammaRgb10(r10, g10, b10);
        }
        gamma->Type = D3DDDI_GAMMARAMP_RGB256x3x16;
        gamma->LutEnabled = true;
        gamma->CmEnabled = false;
        FillIdentityCm(gamma->CmCoeff);
        gamma->UpdateCount++;
        return STATUS_SUCCESS;
    }

    case D3DDDI_GAMMARAMP_DXGI_1: {
        if (!ramp->Data.pDxgi1 || ramp->DataSize < sizeof(D3DDDI_GAMMA_RAMP_DXGI_1)) {
            return STATUS_INVALID_PARAMETER;
        }
        const auto *dx = ramp->Data.pDxgi1;
        const LONGLONG scR = FloatPtrToQ16(&dx->Scale.Red);
        const LONGLONG scG = FloatPtrToQ16(&dx->Scale.Green);
        const LONGLONG scB = FloatPtrToQ16(&dx->Scale.Blue);
        const LONGLONG ofR = FloatPtrToQ16(&dx->Offset.Red);
        const LONGLONG ofG = FloatPtrToQ16(&dx->Offset.Green);
        const LONGLONG ofB = FloatPtrToQ16(&dx->Offset.Blue);

        /*
         * Windows 11 DXGI in 8-bpc SDR fullscreen reports NumGammaControlPoints=256
         * and forwards DXGI_GAMMA_CONTROL into D3DDDI_GAMMARAMP_DXGI_1 with only
         * GammaCurve[0..255] populated and GammaCurve[256..1024] == 0.0f.
         * Detect 256-point vs full 1025-point payloads so both span 0..1023 cleanly.
         */
        bool hasLowNonZero = false;
        for (ULONG j = 1u; j < 256u; ++j) {
            if (FloatPtrToQ16(&dx->GammaCurve[j].Red) != 0LL ||
                FloatPtrToQ16(&dx->GammaCurve[j].Green) != 0LL ||
                FloatPtrToQ16(&dx->GammaCurve[j].Blue) != 0LL) {
                hasLowNonZero = true;
                break;
            }
        }
        bool allHighZero = true;
        if (hasLowNonZero) {
            for (ULONG j = 256u; j < 1025u; ++j) {
                if (FloatPtrToQ16(&dx->GammaCurve[j].Red) != 0LL ||
                    FloatPtrToQ16(&dx->GammaCurve[j].Green) != 0LL ||
                    FloatPtrToQ16(&dx->GammaCurve[j].Blue) != 0LL) {
                    allHighZero = false;
                    break;
                }
            }
        }
        const ULONG srcMaxIdx = (hasLowNonZero && allHighZero) ? 255u : 1024u;

        for (ULONG i = 0u; i < DE352_GAMMA_LUT_LEN; ++i) {
            const ULONG pos = i * srcMaxIdx;
            const ULONG i0  = pos / 1023u;
            const ULONG rem = pos % 1023u;
            const ULONG i1  = (i0 < srcMaxIdx) ? (i0 + 1u) : srcMaxIdx;

            const LONGLONG r0 = FloatPtrToQ16(&dx->GammaCurve[i0].Red);
            const LONGLONG g0 = FloatPtrToQ16(&dx->GammaCurve[i0].Green);
            const LONGLONG b0 = FloatPtrToQ16(&dx->GammaCurve[i0].Blue);
            const LONGLONG r1 = FloatPtrToQ16(&dx->GammaCurve[i1].Red);
            const LONGLONG g1 = FloatPtrToQ16(&dx->GammaCurve[i1].Green);
            const LONGLONG b1 = FloatPtrToQ16(&dx->GammaCurve[i1].Blue);

            const LONGLONG cR = (r0 * static_cast<LONGLONG>(1023u - rem) + r1 * static_cast<LONGLONG>(rem)) / 1023LL;
            const LONGLONG cG = (g0 * static_cast<LONGLONG>(1023u - rem) + g1 * static_cast<LONGLONG>(rem)) / 1023LL;
            const LONGLONG cB = (b0 * static_cast<LONGLONG>(1023u - rem) + b1 * static_cast<LONGLONG>(rem)) / 1023LL;

            const LONGLONG vR = ((cR * scR) >> 16) + ofR;
            const LONGLONG vG = ((cG * scG) >> 16) + ofG;
            const LONGLONG vB = ((cB * scB) >> 16) + ofB;
            gamma->Lut[i] = PackGammaRgb10(Q16ToUnorm10(vR), Q16ToUnorm10(vG), Q16ToUnorm10(vB));
        }
        gamma->Type = D3DDDI_GAMMARAMP_DXGI_1;
        gamma->LutEnabled = true;
        gamma->CmEnabled = false;
        FillIdentityCm(gamma->CmCoeff);
        gamma->UpdateCount++;
        return STATUS_SUCCESS;
    }

#if (DXGKDDI_INTERFACE_VERSION >= DXGKDDI_INTERFACE_VERSION_WDDM2_3)
    case D3DDDI_GAMMARAMP_MATRIX_3x4: {
        if (!ramp->Data.p3x4 || ramp->DataSize < sizeof(D3DKMDT_3x4_COLORSPACE_TRANSFORM)) {
            return STATUS_INVALID_PARAMETER;
        }
        const auto *m34 = ramp->Data.p3x4;
        LONGLONG mult = FloatPtrToQ16(&m34->ScalarMultiplier);
        if (mult <= 0LL) mult = 65536LL;
        for (ULONG row = 0u; row < 3u; ++row) {
            for (ULONG col = 0u; col < 3u; ++col) {
                const LONGLONG c = (FloatPtrToQ16(&m34->ColorMatrix3x4[row][col]) * mult) >> 16;
                gamma->CmCoeff[row * 4u + col] = Q16ToSigned20Q10(c);
            }
            const LONGLONG offQ16 = (FloatPtrToQ16(&m34->ColorMatrix3x4[row][3]) * mult) >> 16;
            const LONGLONG offPixQ10 = ((offQ16 * 1023LL) >> 6) + 0x200LL;
            LONGLONG clamped = offPixQ10;
            if (clamped > 524287LL)  clamped = 524287LL;
            if (clamped < -524288LL) clamped = -524288LL;
            gamma->CmCoeff[row * 4u + 3u] = static_cast<ULONG>(clamped) & 0xFFFFFu;
        }
        BuildLutFromDxgiRgb4096(m34->LookupTable1D, gamma->Lut);
        gamma->Type = D3DDDI_GAMMARAMP_MATRIX_3x4;
        gamma->LutEnabled = true;
        gamma->CmEnabled = !MatrixIsIdentityQ10(gamma->CmCoeff);
        gamma->UpdateCount++;
        return STATUS_SUCCESS;
    }
#endif

#if (DXGKDDI_INTERFACE_VERSION >= DXGKDDI_INTERFACE_VERSION_WDDM2_6)
    case D3DDDI_GAMMARAMP_MATRIX_V2: {
        if (!ramp->Data.pMatrixV2 || ramp->DataSize < sizeof(D3DKMDT_COLORSPACE_TRANSFORM_MATRIX_V2)) {
            return STATUS_INVALID_PARAMETER;
        }
        const auto *mv2 = ramp->Data.pMatrixV2;
        if (mv2->StageControlColorMatrix3x3 == D3DKMDT_COLORSPACE_TRANSFORM_STAGE_CONTROL_ENABLE) {
            for (ULONG row = 0u; row < 3u; ++row) {
                for (ULONG col = 0u; col < 3u; ++col) {
                    gamma->CmCoeff[row * 4u + col] = Q16ToSigned20Q10(FloatPtrToQ16(&mv2->ColorMatrix3x3[row][col]));
                }
                gamma->CmCoeff[row * 4u + 3u] = 0x200u;
            }
            gamma->CmEnabled = !MatrixIsIdentityQ10(gamma->CmCoeff);
        } else if (mv2->StageControlColorMatrix3x3 == D3DKMDT_COLORSPACE_TRANSFORM_STAGE_CONTROL_BYPASS) {
            FillIdentityCm(gamma->CmCoeff);
            gamma->CmEnabled = false;
        }
        if (mv2->StageControlLookupTable1DRegamma == D3DKMDT_COLORSPACE_TRANSFORM_STAGE_CONTROL_ENABLE) {
            BuildLutFromDxgiRgb4096(mv2->LookupTable1DRegamma, gamma->Lut);
            gamma->LutEnabled = true;
        } else if (mv2->StageControlLookupTable1DRegamma == D3DKMDT_COLORSPACE_TRANSFORM_STAGE_CONTROL_BYPASS) {
            FillIdentityLut(gamma->Lut);
            gamma->LutEnabled = false;
        }
        gamma->Type = D3DDDI_GAMMARAMP_MATRIX_V2;
        gamma->UpdateCount++;
        return STATUS_SUCCESS;
    }
#endif

    default:
        return STATUS_NOT_SUPPORTED;
    }
}

VOID De352GammaApply(PUCHAR de, ULONG dispIndex, ULONG outWidth, ULONG outHeight, const SUNXI_HW_GAMMA *gamma)
{
    using namespace sunxi_de352_hw;

    if (!de || dispIndex > 1u || !gamma) return;
    const ULONG base = (dispIndex == 0u) ? kDeGamma0Base : kDeGamma1Base;

    if (gamma->CmEnabled && outWidth > 0u && outHeight > 0u) {
        const ULONG cmSize = (((outHeight - 1u) & 0x1FFFu) << 16) | ((outWidth - 1u) & 0x1FFFu);
        Wr32(de, base + kGammaCmSize, cmSize);
        for (ULONG i = 0u; i < 12u; ++i) {
            Wr32(de, base + kGammaCmC00 + i * 4u, gamma->CmCoeff[i]);
        }
        Wr32(de, base + kGammaCmEn, 1u);
    } else {
        Wr32(de, base + kGammaCmEn, 0u);
    }

    if (gamma->LutEnabled) {
        for (ULONG i = 0u; i < DE352_GAMMA_LUT_LEN; ++i) {
            Wr32(de, base + kGammaTab + i * 4u, gamma->Lut[i]);
        }
        Wr32(de, base + kGammaCtl, 1u);
    } else {
        Wr32(de, base + kGammaCtl, 0u);
    }
    KeMemoryBarrier();
}

VOID De352QueryLiveDisplayRegs(
    PUCHAR de,
    ULONG dispIndex,
    ULONG *outUi1Ctl,
    ULONG *outBldEn,
    ULONG *outBldRout,
    ULONG *outGammaCtl,
    ULONG *outCmEn,
    ULONG outLutSamples[8],
    ULONG outCmDiag[3])
{
    using namespace sunxi_de352_hw;

    if (!de || dispIndex > 1u) return;
    const ULONG bldBase   = (dispIndex == 0u) ? DE352_BLD0_BASE : DE352_BLD1_BASE;
    const ULONG gammaBase = (dispIndex == 0u) ? kDeGamma0Base   : kDeGamma1Base;

    if (outUi1Ctl)   *outUi1Ctl   = (dispIndex == 0u) ? Rd32(de, DE352_OVL_UI1_BASE + kOvlUCtl) : 0u;
    if (outBldEn)    *outBldEn    = Rd32(de, bldBase + kBldEn);
    if (outBldRout)  *outBldRout  = Rd32(de, bldBase + kBldRoutCtl);
    if (outGammaCtl) *outGammaCtl = Rd32(de, gammaBase + kGammaCtl);
    if (outCmEn)     *outCmEn     = Rd32(de, gammaBase + kGammaCmEn);
    if (outLutSamples) {
        static constexpr ULONG kIdx[8] = { 0u, 128u, 256u, 384u, 512u, 640u, 768u, 1023u };
        for (ULONG k = 0u; k < 8u; ++k) {
            outLutSamples[k] = Rd32(de, gammaBase + kGammaTab + kIdx[k] * 4u);
        }
    }
    if (outCmDiag) {
        outCmDiag[0] = Rd32(de, gammaBase + kGammaCmC00 + 0u * 4u);
        outCmDiag[1] = Rd32(de, gammaBase + kGammaCmC00 + 5u * 4u);
        outCmDiag[2] = Rd32(de, gammaBase + kGammaCmC00 + 10u * 4u);
    }
}

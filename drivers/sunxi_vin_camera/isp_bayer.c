/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "isp_bayer.h"

#if defined(_MSC_VER)
#define ISP_INLINE __inline
#else
#define ISP_INLINE inline
#endif

#if (defined(_M_ARM64) || defined(__aarch64__)) && !defined(SUNXI_ISP_DISABLE_NEON)
#define SUNXI_ISP_USE_NEON 1
void SunxiIspPreprocessRowNeon(
    const uint16_t *srcRowM2, const uint16_t *srcRow0, const uint16_t *srcRowP2,
    const uint16_t *lscX, int16_t *dstPrep, uint32_t count,
    uint32_t shift, uint32_t blackLevel, uint32_t effEven, uint32_t effOdd,
    uint32_t baseLscY, bool enableDpc);
#else
#define SUNXI_ISP_USE_NEON 0
#endif

/* Unified row kernels implemented in isp_bayer_neon.c (NEON on ARM64, scalar elsewhere). */
void SunxiIspDemosaicRowKernel(
    const int16_t *rM2, const int16_t *rM1, const int16_t *r0,
    const int16_t *rP1, const int16_t *rP2,
    uint8_t *dstYRow, uint8_t *dstURow, uint8_t *dstVRow,
    uint32_t count, bool isRedRow, bool firstIsGreen,
    bool enableCcm, bool useBt709, int32_t contrastQ8, int32_t brightOffset,
    const uint8_t *srgbLut);
void SunxiIspDownscale3To2RowKernel(
    const uint16_t *rowEvenY, const uint16_t *rowOddY,
    const uint16_t *lscX,
    uint8_t *dstYRow, uint8_t *dstURow, uint8_t *dstVRow,
    uint32_t count, uint32_t orderBits, uint32_t shift, uint32_t blackLevel,
    uint32_t effR, uint32_t effG, uint32_t effB, uint32_t baseLscY,
    bool enableCcm, bool useBt709, int32_t contrastQ8, int32_t brightOffset,
    const uint8_t *srgbLut);
void SunxiIspSharpenRowKernel(
    const uint8_t *yPrev, const uint8_t *yCur, const uint8_t *yNext,
    uint8_t *dstY, uint32_t count, uint32_t effSharpen, uint32_t coring);
void SunxiIspChromaRowKernel(
    const uint8_t *uRow0, const uint8_t *uRow1,
    const uint8_t *vRow0, const uint8_t *vRow1,
    uint8_t *dstUv, uint32_t chromaCount, uint32_t effChroma, int32_t satQ8);

/* Exact IEC 61966-2-1 10-bit linear (0..1023) -> 8-bit sRGB (0..255) static const LUT. */
static const uint8_t g_SrgbLut[1024] = {
      0u,  3u,  6u, 10u, 13u, 15u, 18u, 20u, 22u, 23u, 25u, 27u, 28u, 30u, 31u, 32u,
     34u, 35u, 36u, 37u, 38u, 39u, 40u, 41u, 42u, 43u, 44u, 45u, 46u, 47u, 48u, 49u,
     49u, 50u, 51u, 52u, 53u, 53u, 54u, 55u, 56u, 56u, 57u, 58u, 58u, 59u, 60u, 61u,
     61u, 62u, 62u, 63u, 64u, 64u, 65u, 66u, 66u, 67u, 67u, 68u, 68u, 69u, 70u, 70u,
     71u, 71u, 72u, 72u, 73u, 73u, 74u, 74u, 75u, 76u, 76u, 77u, 77u, 78u, 78u, 79u,
     79u, 79u, 80u, 80u, 81u, 81u, 82u, 82u, 83u, 83u, 84u, 84u, 85u, 85u, 85u, 86u,
     86u, 87u, 87u, 88u, 88u, 88u, 89u, 89u, 90u, 90u, 91u, 91u, 91u, 92u, 92u, 93u,
     93u, 93u, 94u, 94u, 95u, 95u, 95u, 96u, 96u, 97u, 97u, 97u, 98u, 98u, 98u, 99u,
     99u, 99u,100u,100u,101u,101u,101u,102u,102u,102u,103u,103u,103u,104u,104u,104u,
    105u,105u,106u,106u,106u,107u,107u,107u,108u,108u,108u,109u,109u,109u,110u,110u,
    110u,110u,111u,111u,111u,112u,112u,112u,113u,113u,113u,114u,114u,114u,115u,115u,
    115u,115u,116u,116u,116u,117u,117u,117u,118u,118u,118u,118u,119u,119u,119u,120u,
    120u,120u,121u,121u,121u,121u,122u,122u,122u,123u,123u,123u,123u,124u,124u,124u,
    125u,125u,125u,125u,126u,126u,126u,126u,127u,127u,127u,128u,128u,128u,128u,129u,
    129u,129u,129u,130u,130u,130u,130u,131u,131u,131u,131u,132u,132u,132u,133u,133u,
    133u,133u,134u,134u,134u,134u,135u,135u,135u,135u,136u,136u,136u,136u,137u,137u,
    137u,137u,138u,138u,138u,138u,138u,139u,139u,139u,139u,140u,140u,140u,140u,141u,
    141u,141u,141u,142u,142u,142u,142u,143u,143u,143u,143u,143u,144u,144u,144u,144u,
    145u,145u,145u,145u,146u,146u,146u,146u,146u,147u,147u,147u,147u,148u,148u,148u,
    148u,148u,149u,149u,149u,149u,150u,150u,150u,150u,150u,151u,151u,151u,151u,152u,
    152u,152u,152u,152u,153u,153u,153u,153u,153u,154u,154u,154u,154u,155u,155u,155u,
    155u,155u,156u,156u,156u,156u,156u,157u,157u,157u,157u,157u,158u,158u,158u,158u,
    158u,159u,159u,159u,159u,159u,160u,160u,160u,160u,160u,161u,161u,161u,161u,161u,
    162u,162u,162u,162u,162u,163u,163u,163u,163u,163u,164u,164u,164u,164u,164u,165u,
    165u,165u,165u,165u,166u,166u,166u,166u,166u,167u,167u,167u,167u,167u,168u,168u,
    168u,168u,168u,168u,169u,169u,169u,169u,169u,170u,170u,170u,170u,170u,171u,171u,
    171u,171u,171u,171u,172u,172u,172u,172u,172u,173u,173u,173u,173u,173u,173u,174u,
    174u,174u,174u,174u,175u,175u,175u,175u,175u,175u,176u,176u,176u,176u,176u,177u,
    177u,177u,177u,177u,177u,178u,178u,178u,178u,178u,178u,179u,179u,179u,179u,179u,
    179u,180u,180u,180u,180u,180u,181u,181u,181u,181u,181u,181u,182u,182u,182u,182u,
    182u,182u,183u,183u,183u,183u,183u,183u,184u,184u,184u,184u,184u,184u,185u,185u,
    185u,185u,185u,185u,186u,186u,186u,186u,186u,186u,187u,187u,187u,187u,187u,187u,
    188u,188u,188u,188u,188u,188u,189u,189u,189u,189u,189u,189u,190u,190u,190u,190u,
    190u,190u,191u,191u,191u,191u,191u,191u,191u,192u,192u,192u,192u,192u,192u,193u,
    193u,193u,193u,193u,193u,194u,194u,194u,194u,194u,194u,194u,195u,195u,195u,195u,
    195u,195u,196u,196u,196u,196u,196u,196u,197u,197u,197u,197u,197u,197u,197u,198u,
    198u,198u,198u,198u,198u,199u,199u,199u,199u,199u,199u,199u,200u,200u,200u,200u,
    200u,200u,200u,201u,201u,201u,201u,201u,201u,202u,202u,202u,202u,202u,202u,202u,
    203u,203u,203u,203u,203u,203u,203u,204u,204u,204u,204u,204u,204u,204u,205u,205u,
    205u,205u,205u,205u,206u,206u,206u,206u,206u,206u,206u,207u,207u,207u,207u,207u,
    207u,207u,208u,208u,208u,208u,208u,208u,208u,209u,209u,209u,209u,209u,209u,209u,
    210u,210u,210u,210u,210u,210u,210u,211u,211u,211u,211u,211u,211u,211u,212u,212u,
    212u,212u,212u,212u,212u,212u,213u,213u,213u,213u,213u,213u,213u,214u,214u,214u,
    214u,214u,214u,214u,215u,215u,215u,215u,215u,215u,215u,216u,216u,216u,216u,216u,
    216u,216u,216u,217u,217u,217u,217u,217u,217u,217u,218u,218u,218u,218u,218u,218u,
    218u,219u,219u,219u,219u,219u,219u,219u,219u,220u,220u,220u,220u,220u,220u,220u,
    221u,221u,221u,221u,221u,221u,221u,221u,222u,222u,222u,222u,222u,222u,222u,222u,
    223u,223u,223u,223u,223u,223u,223u,224u,224u,224u,224u,224u,224u,224u,224u,225u,
    225u,225u,225u,225u,225u,225u,225u,226u,226u,226u,226u,226u,226u,226u,227u,227u,
    227u,227u,227u,227u,227u,227u,228u,228u,228u,228u,228u,228u,228u,228u,229u,229u,
    229u,229u,229u,229u,229u,229u,230u,230u,230u,230u,230u,230u,230u,230u,231u,231u,
    231u,231u,231u,231u,231u,231u,232u,232u,232u,232u,232u,232u,232u,232u,233u,233u,
    233u,233u,233u,233u,233u,233u,234u,234u,234u,234u,234u,234u,234u,234u,235u,235u,
    235u,235u,235u,235u,235u,235u,236u,236u,236u,236u,236u,236u,236u,236u,236u,237u,
    237u,237u,237u,237u,237u,237u,237u,238u,238u,238u,238u,238u,238u,238u,238u,239u,
    239u,239u,239u,239u,239u,239u,239u,239u,240u,240u,240u,240u,240u,240u,240u,240u,
    241u,241u,241u,241u,241u,241u,241u,241u,241u,242u,242u,242u,242u,242u,242u,242u,
    242u,243u,243u,243u,243u,243u,243u,243u,243u,243u,244u,244u,244u,244u,244u,244u,
    244u,244u,245u,245u,245u,245u,245u,245u,245u,245u,245u,246u,246u,246u,246u,246u,
    246u,246u,246u,246u,247u,247u,247u,247u,247u,247u,247u,247u,248u,248u,248u,248u,
    248u,248u,248u,248u,248u,249u,249u,249u,249u,249u,249u,249u,249u,249u,250u,250u,
    250u,250u,250u,250u,250u,250u,250u,251u,251u,251u,251u,251u,251u,251u,251u,251u,
    252u,252u,252u,252u,252u,252u,252u,252u,252u,253u,253u,253u,253u,253u,253u,253u,
    253u,253u,254u,254u,254u,254u,254u,254u,254u,254u,254u,255u,255u,255u,255u,255u
};

/* Horizontal tile width (divides 1920 & 3840 evenly; 1280 = 5*240+80; stack < 5 KB). */
#define ISP_TILE_W 240u

void SunxiIspDefaultParams(SUNXI_ISP_PARAMS *params)
{
    if (!params) return;
    params->Order = SunxiBayerBggr;
    params->RawShift = 0xFFFFFFFFu;
    params->BlackLevel = 64u;
    params->GainR = 256u;
    params->GainG = 256u;
    params->GainB = 256u;
    params->EnableCcm = true;
    params->EnableLsc = true;
    params->EnableDpc = true;
    params->EnableSharpen = true;
    params->UseBt709 = true;
    params->LscStrength = 96u;
    params->SharpenStrength = 48u;
    params->ChromaDenoise = 64u;
    params->AnalogGain16 = 16u;
    params->Brightness = 0;
    params->Contrast = 100u;
    params->Saturation = 100u;
}

static ISP_INLINE int32_t ArithShiftRight32(int32_t v, uint32_t s)
{
    const int32_t bias = 1 << 24;
    return ((v + bias) >> s) - (bias >> s);
}

static ISP_INLINE uint32_t ClampU32(uint32_t v, uint32_t lo, uint32_t hi)
{
    return (v < lo) ? lo : ((v > hi) ? hi : v);
}

static ISP_INLINE int32_t ClampI32(int32_t v, int32_t lo, int32_t hi)
{
    return (v < lo) ? lo : ((v > hi) ? hi : v);
}

static ISP_INLINE int16_t Clamp10S16(int32_t v)
{
    return (v < 0) ? 0 : ((v > 1023) ? 1023 : (int16_t)v);
}

static ISP_INLINE uint32_t Clamp10U32(uint32_t v)
{
    return (v > 1023u) ? 1023u : v;
}

static ISP_INLINE uint8_t ClampU8Range(int32_t v, int32_t lo, int32_t hi)
{
    return (v < lo) ? (uint8_t)lo : ((v > hi) ? (uint8_t)hi : (uint8_t)v);
}

/* Parity-preserving coordinate mirror for Bayer borders (valid for all even len >= 4). */
static ISP_INLINE uint32_t MirrorCoord(int32_t c, int32_t len)
{
    if (c < 0) c = -c;
    if (c >= len) c = 2 * len - 2 - c;
    if (c < 0) c = -c;
    if (c >= len) c = len - 2 + (c & 1);
    return (uint32_t)c;
}

uint32_t SunxiIspDetectRawShift(
    const uint8_t *srcRaw, uint32_t srcW, uint32_t srcH, uint32_t srcStrideBytes)
{
    if (!srcRaw || srcW == 0u || srcH == 0u) return 0u;
    uint32_t maxVal = 0u;
    const uint32_t stepY = (srcH > 64u) ? (srcH / 32u) : 1u;
    const uint32_t stepX = (srcW > 64u) ? (srcW / 32u) : 1u;
    for (uint32_t y = 0u; y < srcH; y += stepY) {
        const uint16_t *row = (const uint16_t *)(srcRaw + (size_t)y * srcStrideBytes);
        for (uint32_t x = 0u; x < srcW; x += stepX) {
            if (row[x] > maxVal) maxVal = row[x];
        }
    }
    return (maxVal > 1023u) ? 6u : 0u;
}

static ISP_INLINE void RowPhase(
    SUNXI_BAYER_ORDER order, uint32_t y, bool *isRedRow, bool *firstIsGreen)
{
    const uint32_t oy = y & 1u;
    switch (order) {
    case SunxiBayerBggr: *isRedRow = (oy != 0u); *firstIsGreen = (oy != 0u); break;
    case SunxiBayerGbrg: *isRedRow = (oy != 0u); *firstIsGreen = (oy == 0u); break;
    case SunxiBayerGrbg: *isRedRow = (oy == 0u); *firstIsGreen = (oy == 0u); break;
    case SunxiBayerRggb:
    default:             *isRedRow = (oy == 0u); *firstIsGreen = (oy != 0u); break;
    }
}

static ISP_INLINE void ExtractCell(
    uint32_t orderBits,
    uint32_t p00, uint32_t p01, uint32_t p10, uint32_t p11,
    uint32_t *outR, uint32_t *outG1, uint32_t *outG2, uint32_t *outB)
{
    switch (orderBits & 3u) {
    case SunxiBayerBggr: *outB = p00; *outG1 = p01; *outG2 = p10; *outR = p11; break;
    case SunxiBayerGbrg: *outG1 = p00; *outB = p01; *outR = p10; *outG2 = p11; break;
    case SunxiBayerGrbg: *outG1 = p00; *outR = p01; *outB = p10; *outG2 = p11; break;
    case SunxiBayerRggb:
    default:             *outR = p00; *outG1 = p01; *outG2 = p10; *outB = p11; break;
    }
}

typedef struct _ISP_DERIVED {
    uint32_t Shift, Black, Norm, EffR, EffG, EffB;
    uint32_t Cx, Cy, LscStrength;
    uint64_t MaxR2, LscScaleQ32;
    uint32_t EffSharpen, SharpenCoring, EffChroma;
    int32_t ContrastQ8, BrightOffset, SatQ8;
    bool EnableCcm, EnableLsc, EnableDpc, UseBt709;
    SUNXI_BAYER_ORDER Order;
} ISP_DERIVED;

static void ComputeDerived(
    const SUNXI_ISP_PARAMS *p, uint32_t srcW, uint32_t srcH, uint32_t shift, ISP_DERIVED *d)
{
    const uint32_t black = (p->BlackLevel < 512u) ? p->BlackLevel : 0u;
    const uint32_t norm = (black > 0u)
        ? ((1023u * 256u + (1023u - black) / 2u) / (1023u - black)) : 256u;
    const uint32_t g16 = (p->AnalogGain16 == 0u) ? 16u : ClampU32(p->AnalogGain16, 16u, 256u);

    d->Shift = shift;
    d->Black = black;
    d->Norm = norm;
    d->EffR = (norm * p->GainR + 128u) >> 8;
    d->EffG = (norm * p->GainG + 128u) >> 8;
    d->EffB = (norm * p->GainB + 128u) >> 8;
    d->Cx = srcW >> 1;
    d->Cy = srcH >> 1;
    d->MaxR2 = (uint64_t)d->Cx * d->Cx + (uint64_t)d->Cy * d->Cy;
    if (d->MaxR2 == 0u) d->MaxR2 = 1u;
    d->LscStrength = (p->EnableLsc && p->LscStrength > 0u) ? ClampU32(p->LscStrength, 0u, 512u) : 0u;
    d->EnableLsc = (d->LscStrength > 0u);
    d->LscScaleQ32 = d->EnableLsc ? (((uint64_t)d->LscStrength << 32) / d->MaxR2) : 0u;
    d->EnableCcm = p->EnableCcm;
    d->EnableDpc = p->EnableDpc;
    d->UseBt709 = p->UseBt709;
    d->Order = p->Order;

    if (p->EnableSharpen && p->SharpenStrength > 0u) {
        d->EffSharpen = ClampU32((p->SharpenStrength * 64u) / (48u + g16), 0u, 512u);
        d->SharpenCoring = 2u + (g16 >> 5);
    } else {
        d->EffSharpen = 0u;
        d->SharpenCoring = 0u;
    }
    d->EffChroma = (p->ChromaDenoise > 0u)
        ? ClampU32(p->ChromaDenoise + ((p->ChromaDenoise * (g16 - 16u)) >> 6), 0u, 256u)
        : 0u;
    d->ContrastQ8 = (int32_t)((ClampU32(p->Contrast, 0u, 200u) * 256u + 50u) / 100u);
    d->BrightOffset = (ClampI32(p->Brightness, -100, 100) * 110) / 100;
    d->SatQ8 = (int32_t)((ClampU32(p->Saturation, 0u, 200u) * 256u + 50u) / 100u);
}

static ISP_INLINE void Rgb10ToYuv8Scalar(
    int32_t r10, int32_t g10, int32_t b10, const ISP_DERIVED *d,
    uint8_t *outY, uint8_t *outU, uint8_t *outV)
{
    if (d->EnableCcm) {
        const int32_t rr = Clamp10S16(ArithShiftRight32(1638 * r10 - 512 * g10 - 102 * b10 + 512, 10u));
        const int32_t gg = Clamp10S16(ArithShiftRight32(-184 * r10 + 1516 * g10 - 308 * b10 + 512, 10u));
        const int32_t bb = Clamp10S16(ArithShiftRight32( -41 * r10 - 430 * g10 + 1495 * b10 + 512, 10u));
        r10 = rr; g10 = gg; b10 = bb;
    }
    const int32_t r8 = (int32_t)g_SrgbLut[r10];
    const int32_t g8 = (int32_t)g_SrgbLut[g10];
    const int32_t b8 = (int32_t)g_SrgbLut[b10];
    int32_t y, u, v;
    if (d->UseBt709) {
        y = ((47 * r8 + 157 * g8 + 16 * b8 + 128) >> 8) + 16;
        u = ArithShiftRight32(-26 * r8 - 86 * g8 + 112 * b8 + 128, 8u) + 128;
        v = ArithShiftRight32(112 * r8 - 102 * g8 - 10 * b8 + 128, 8u) + 128;
    } else {
        y = ((66 * r8 + 129 * g8 + 25 * b8 + 128) >> 8) + 16;
        u = ArithShiftRight32(-38 * r8 - 74 * g8 + 112 * b8 + 128, 8u) + 128;
        v = ArithShiftRight32(112 * r8 - 94 * g8 - 18 * b8 + 128, 8u) + 128;
    }
    if (d->ContrastQ8 != 256 || d->BrightOffset != 0) {
        y = 126 + ArithShiftRight32((y - 126) * d->ContrastQ8 + 128, 8u) + d->BrightOffset;
    }
    *outY = ClampU8Range(y, 16, 235);
    *outU = ClampU8Range(u, 16, 240);
    *outV = ClampU8Range(v, 16, 240);
}

static ISP_INLINE void PreprocessScalarRange(
    const uint16_t *row0, const uint16_t *rowM2, const uint16_t *rowP2,
    uint32_t srcW, int32_t xStart, uint32_t iBegin, uint32_t iEnd,
    const uint16_t *lscX, uint32_t effEven, uint32_t effOdd, uint32_t baseLscY,
    const ISP_DERIVED *d, int16_t *dstPrep)
{
    for (uint32_t i = iBegin; i < iEnd; ++i) {
        const int32_t x = xStart + (int32_t)i;
        const uint32_t xc = MirrorCoord(x, (int32_t)srcW);
        uint32_t val = ((uint32_t)row0[xc] >> d->Shift) & 0x3FFu;

        if (d->EnableDpc) {
            const uint32_t n0 = ((uint32_t)row0[MirrorCoord(x - 2, (int32_t)srcW)] >> d->Shift) & 0x3FFu;
            const uint32_t n1 = ((uint32_t)row0[MirrorCoord(x + 2, (int32_t)srcW)] >> d->Shift) & 0x3FFu;
            const uint32_t n2 = ((uint32_t)rowM2[xc] >> d->Shift) & 0x3FFu;
            const uint32_t n3 = ((uint32_t)rowP2[xc] >> d->Shift) & 0x3FFu;
            uint32_t minN = n0, maxN = n0;
            if (n1 < minN) minN = n1;
            if (n1 > maxN) maxN = n1;
            if (n2 < minN) minN = n2;
            if (n2 > maxN) maxN = n2;
            if (n3 < minN) minN = n3;
            if (n3 > maxN) maxN = n3;
            const uint32_t thresh = 80u + ((maxN - minN) >> 1) + (maxN >> 3);
            if (val > maxN + thresh || val + thresh < minN) {
                val = (n0 + n1 + n2 + n3 + 2u) >> 2;
            }
        }

        const uint32_t lin = (val > d->Black) ? (val - d->Black) : 0u;
        const uint32_t eff = ((i & 1u) == 0u) ? effEven : effOdd;
        const uint32_t gain = d->EnableLsc
            ? ((eff * (baseLscY + (uint32_t)lscX[i]) + 128u) >> 8)
            : eff;
        dstPrep[i] = (int16_t)Clamp10U32((lin * gain + 128u) >> 8);
    }
}

static void PreprocessRowDispatch(
    const uint8_t *srcRaw, uint32_t srcW, uint32_t srcH, uint32_t srcStrideBytes,
    int32_t sy, int32_t xStart, uint32_t count, uint32_t padCount,
    const uint16_t *lscX, const ISP_DERIVED *d, int16_t *dstPrep)
{
    const uint32_t y0 = MirrorCoord(sy, (int32_t)srcH);
    const uint32_t ym2 = MirrorCoord(sy - 2, (int32_t)srcH);
    const uint32_t yp2 = MirrorCoord(sy + 2, (int32_t)srcH);
    const int32_t dy = (int32_t)y0 - (int32_t)d->Cy;
    const uint32_t baseLscY = d->EnableLsc
        ? (256u + (uint32_t)(((uint64_t)((int64_t)dy * dy) * d->LscScaleQ32) >> 32))
        : 256u;

    bool isRedRow = false, firstIsGreen = false;
    RowPhase(d->Order, y0, &isRedRow, &firstIsGreen);
    const uint32_t effColor = isRedRow ? d->EffR : d->EffB;
    const uint32_t effEven = firstIsGreen ? d->EffG : effColor;
    const uint32_t effOdd  = firstIsGreen ? effColor : d->EffG;

    const uint16_t *row0  = (const uint16_t *)(srcRaw + (size_t)y0 * srcStrideBytes);
    const uint16_t *rowM2 = (const uint16_t *)(srcRaw + (size_t)ym2 * srcStrideBytes);
    const uint16_t *rowP2 = (const uint16_t *)(srcRaw + (size_t)yp2 * srcStrideBytes);

#if SUNXI_ISP_USE_NEON
    const uint32_t neonStart = (xStart < 2) ? (uint32_t)(((2 - xStart) + 7) & ~7) : 0u;
    const uint32_t maxSafe = (srcW >= 2u && (int32_t)(srcW - 2u) > xStart)
        ? (uint32_t)((int32_t)(srcW - 2u) - xStart) : 0u;
    const uint32_t neonLimit = (count < maxSafe) ? count : maxSafe;
    const uint32_t neonEnd = (neonLimit > neonStart)
        ? (neonStart + ((neonLimit - neonStart) & ~7u)) : neonStart;
    if (neonEnd > neonStart) {
        if (neonStart > 0u) {
            PreprocessScalarRange(row0, rowM2, rowP2, srcW, xStart, 0u, neonStart,
                                  lscX, effEven, effOdd, baseLscY, d, dstPrep);
        }
        const int32_t xOff = xStart + (int32_t)neonStart;
        SunxiIspPreprocessRowNeon(
            rowM2 + xOff, row0 + xOff, rowP2 + xOff,
            d->EnableLsc ? (lscX + neonStart) : NULL,
            dstPrep + neonStart, neonEnd - neonStart,
            d->Shift, d->Black, effEven, effOdd, baseLscY, d->EnableDpc);
        if (neonEnd < count) {
            PreprocessScalarRange(row0, rowM2, rowP2, srcW, xStart, neonEnd, count,
                                  lscX, effEven, effOdd, baseLscY, d, dstPrep);
        }
        for (uint32_t i = count; i < padCount; ++i) dstPrep[i] = 0;
        return;
    }
#endif

    PreprocessScalarRange(row0, rowM2, rowP2, srcW, xStart, 0u, count,
                          lscX, effEven, effOdd, baseLscY, d, dstPrep);
    for (uint32_t i = count; i < padCount; ++i) dstPrep[i] = 0;
}

static ISP_INLINE void ClampTileRowEdges(
    uint8_t *yRow, uint8_t *uRow, uint8_t *vRow, uint32_t tx, uint32_t tw, uint32_t dstW)
{
    const uint32_t cw = tw >> 1;
    if (tx == 0u) {
        yRow[1] = yRow[2];
        uRow[0] = uRow[1];
        vRow[0] = vRow[1];
    }
    if (tx + tw == dstW) {
        yRow[2u + tw] = yRow[1u + tw];
        uRow[1u + cw] = uRow[cw];
        vRow[1u + cw] = vRow[cw];
    }
}

static void Process1To1Band(
    const uint8_t *srcRaw, uint32_t srcW, uint32_t srcH, uint32_t srcStrideBytes,
    uint8_t *dstY, uint8_t *dstUv, uint32_t dstStrideY, uint32_t dstStrideUv,
    uint32_t bandY0, uint32_t bandY1, const ISP_DERIVED *d)
{
    int16_t prepRing[5][264];
    uint16_t lscX[264];
    uint8_t yRing[3][256];
    uint8_t uRows[2][136];
    uint8_t vRows[2][136];

    for (uint32_t tx = 0u; tx < srcW; tx += ISP_TILE_W) {
        const uint32_t tw = ((srcW - tx) < ISP_TILE_W) ? (srcW - tx) : ISP_TILE_W;
        const uint32_t demW = tw + 4u;
        const uint32_t prepW = tw + 8u;
        const uint32_t demW16 = (demW + 15u) & ~15u;
        const uint32_t padPrep = demW16 + 4u;
        const uint32_t demRun = SUNXI_ISP_USE_NEON ? demW16 : demW;
        const int32_t xStart = (int32_t)tx - 4;

        if (d->EnableLsc) {
            for (uint32_t i = 0u; i < padPrep; ++i) {
                const uint32_t xc = MirrorCoord(xStart + (int32_t)i, (int32_t)srcW);
                const int32_t dx = (int32_t)xc - (int32_t)d->Cx;
                lscX[i] = (uint16_t)(((uint64_t)((int64_t)dx * dx) * d->LscScaleQ32) >> 32);
            }
        }

        const int32_t rStart = (bandY0 > 0u) ? ((int32_t)bandY0 - 1) : 0;
        const int32_t rEnd = (bandY1 < srcH) ? (int32_t)bandY1 : ((int32_t)srcH - 1);

        for (int32_t k = -2; k <= 2; ++k) {
            const int32_t sy = rStart + k;
            const uint32_t slot = (uint32_t)((sy + 1000000) % 5);
            PreprocessRowDispatch(
                srcRaw, srcW, srcH, srcStrideBytes, sy, xStart, prepW, padPrep, lscX, d, prepRing[slot]);
        }

        uint8_t *yPrev = yRing[0], *yCur = yRing[1], *yNext = yRing[2];
        bool havePrev = false;

        for (int32_t r = rStart; r <= rEnd; ++r) {
            if (r > rStart) {
                const int32_t syNew = r + 2;
                const uint32_t slotNew = (uint32_t)((syNew + 1000000) % 5);
                PreprocessRowDispatch(
                    srcRaw, srcW, srcH, srcStrideBytes, syNew, xStart, prepW, padPrep, lscX, d, prepRing[slotNew]);
            }

            const int16_t *pM2 = prepRing[(uint32_t)((r - 2 + 1000000) % 5)] + 2;
            const int16_t *pM1 = prepRing[(uint32_t)((r - 1 + 1000000) % 5)] + 2;
            const int16_t *p0  = prepRing[(uint32_t)((r     + 1000000) % 5)] + 2;
            const int16_t *pP1 = prepRing[(uint32_t)((r + 1 + 1000000) % 5)] + 2;
            const int16_t *pP2 = prepRing[(uint32_t)((r + 2 + 1000000) % 5)] + 2;

            bool isRedRow = false, firstIsGreen = false;
            RowPhase(d->Order, (uint32_t)r, &isRedRow, &firstIsGreen);

            uint8_t *uDst = uRows[(uint32_t)r & 1u];
            uint8_t *vDst = vRows[(uint32_t)r & 1u];
            uint8_t *yDst = havePrev ? yNext : ((bandY0 == 0u) ? yCur : yPrev);

            SunxiIspDemosaicRowKernel(
                pM2, pM1, p0, pP1, pP2, yDst, uDst, vDst, demRun,
                isRedRow, firstIsGreen, d->EnableCcm, d->UseBt709,
                d->ContrastQ8, d->BrightOffset, g_SrgbLut);
            ClampTileRowEdges(yDst, uDst, vDst, tx, tw, srcW);

            if (!havePrev) {
                if (bandY0 == 0u) {
                    for (uint32_t i = 0u; i < demW; ++i) yPrev[i] = yCur[i];
                }
                havePrev = true;
                continue;
            }
            if (r == (int32_t)bandY0 && bandY0 > 0u) {
                uint8_t *tmp = yCur; yCur = yNext; yNext = tmp;
                continue;
            }

            const uint32_t outRow = (uint32_t)(r - 1);
            if (outRow >= bandY0 && outRow < bandY1) {
                SunxiIspSharpenRowKernel(
                    yPrev + 2, yCur + 2, yNext + 2,
                    dstY + (size_t)outRow * dstStrideY + tx, tw, d->EffSharpen, d->SharpenCoring);
            }
            if (((uint32_t)r & 1u) != 0u && (uint32_t)r >= bandY0 && (uint32_t)r < bandY1) {
                SunxiIspChromaRowKernel(
                    uRows[0] + 1, uRows[1] + 1, vRows[0] + 1, vRows[1] + 1,
                    dstUv + (size_t)((uint32_t)r >> 1) * dstStrideUv + tx, tw >> 1, d->EffChroma, d->SatQ8);
            }

            uint8_t *oldPrev = yPrev; yPrev = yCur; yCur = yNext; yNext = oldPrev;
        }

        if (bandY1 == srcH) {
            SunxiIspSharpenRowKernel(
                yPrev + 2, yCur + 2, yCur + 2,
                dstY + (size_t)(srcH - 1u) * dstStrideY + tx, tw, d->EffSharpen, d->SharpenCoring);
        }
    }
}

static ISP_INLINE void RawRgbToYuv8(
    uint32_t rRaw, uint32_t gRaw, uint32_t bRaw, uint32_t lscGain,
    const ISP_DERIVED *d, uint8_t *outY, uint8_t *outU, uint8_t *outV)
{
    const uint32_t rLin = (rRaw > d->Black) ? (rRaw - d->Black) : 0u;
    const uint32_t gLin = (gRaw > d->Black) ? (gRaw - d->Black) : 0u;
    const uint32_t bLin = (bRaw > d->Black) ? (bRaw - d->Black) : 0u;
    const uint32_t gR = d->EnableLsc ? ((d->EffR * lscGain + 128u) >> 8) : d->EffR;
    const uint32_t gG = d->EnableLsc ? ((d->EffG * lscGain + 128u) >> 8) : d->EffG;
    const uint32_t gB = d->EnableLsc ? ((d->EffB * lscGain + 128u) >> 8) : d->EffB;

    Rgb10ToYuv8Scalar(
        (int32_t)Clamp10U32((rLin * gR + 128u) >> 8),
        (int32_t)Clamp10U32((gLin * gG + 128u) >> 8),
        (int32_t)Clamp10U32((bLin * gB + 128u) >> 8),
        d, outY, outU, outV);
}

static ISP_INLINE void SampleDownscale2x2Cell(
    const uint16_t *row0, const uint16_t *row1,
    uint32_t sx0, uint32_t sy0, uint32_t lscGain, const ISP_DERIVED *d,
    uint8_t *outY, uint8_t *outU, uint8_t *outV)
{
    const uint32_t p00 = ((uint32_t)row0[sx0] >> d->Shift) & 0x3FFu;
    const uint32_t p01 = ((uint32_t)row0[sx0 + 1u] >> d->Shift) & 0x3FFu;
    const uint32_t p10 = ((uint32_t)row1[sx0] >> d->Shift) & 0x3FFu;
    const uint32_t p11 = ((uint32_t)row1[sx0 + 1u] >> d->Shift) & 0x3FFu;
    uint32_t rRaw = 0u, g1 = 0u, g2 = 0u, bRaw = 0u;
    const uint32_t cellOrder = (uint32_t)d->Order ^ ((sy0 & 1u) << 1) ^ (sx0 & 1u);
    ExtractCell(cellOrder, p00, p01, p10, p11, &rRaw, &g1, &g2, &bRaw);
    RawRgbToYuv8(rRaw, (g1 + g2 + 1u) >> 1, bRaw, lscGain, d, outY, outU, outV);
}

static ISP_INLINE void SampleDownscaleBox(
    const uint8_t *srcRaw, uint32_t srcStrideBytes,
    uint32_t sx0, uint32_t sx1, uint32_t sy0, uint32_t sy1,
    uint32_t lscGain, const ISP_DERIVED *d,
    uint8_t *outY, uint8_t *outU, uint8_t *outV)
{
    if (sx1 - sx0 == 2u && sy1 - sy0 == 2u) {
        const uint16_t *row0 = (const uint16_t *)(srcRaw + (size_t)sy0 * srcStrideBytes);
        const uint16_t *row1 = (const uint16_t *)(srcRaw + (size_t)(sy0 + 1u) * srcStrideBytes);
        SampleDownscale2x2Cell(row0, row1, sx0, sy0, lscGain, d, outY, outU, outV);
        return;
    }

    uint32_t sumR = 0u, sumG = 0u, sumB = 0u, cntR = 0u, cntG = 0u, cntB = 0u;
    for (uint32_t sy = sy0; sy < sy1; ++sy) {
        const uint16_t *row = (const uint16_t *)(srcRaw + (size_t)sy * srcStrideBytes);
        bool isRedRow = false, firstIsGreen = false;
        RowPhase(d->Order, sy, &isRedRow, &firstIsGreen);
        for (uint32_t sx = sx0; sx < sx1; ++sx) {
            const uint32_t val = ((uint32_t)row[sx] >> d->Shift) & 0x3FFu;
            if (((sx & 1u) == 0u) == firstIsGreen) { sumG += val; ++cntG; }
            else if (isRedRow)                     { sumR += val; ++cntR; }
            else                                   { sumB += val; ++cntB; }
        }
    }
    RawRgbToYuv8(
        cntR ? ((sumR + cntR / 2u) / cntR) : 0u,
        cntG ? ((sumG + cntG / 2u) / cntG) : 0u,
        cntB ? ((sumB + cntB / 2u) / cntB) : 0u,
        lscGain, d, outY, outU, outV);
}

static void ProcessDownscale3To2Band(
    const uint8_t *srcRaw, uint32_t srcStrideBytes,
    uint8_t *dstY, uint8_t *dstUv, uint32_t dstW,
    uint32_t dstStrideY, uint32_t dstStrideUv,
    uint32_t bandY0, uint32_t bandY1, const ISP_DERIVED *d)
{
    uint16_t lscX[ISP_TILE_W];
    uint8_t uRows[2][136], vRows[2][136];

    for (uint32_t tx = 0u; tx < dstW; tx += ISP_TILE_W) {
        const uint32_t tw = ((dstW - tx) < ISP_TILE_W) ? (dstW - tx) : ISP_TILE_W;
        const uint32_t cw = tw >> 1;
        const uint32_t sxTileStart = (tx >> 1) * 3u;
        uint16_t lscLeft0 = 0u, lscLeft1 = 0u, lscRight0 = 0u, lscRight1 = 0u;

        if (d->EnableLsc) {
            for (uint32_t i = 0u; i < tw; ++i) {
                const uint32_t dx = tx + i;
                const uint32_t sx0 = (dx >> 1) * 3u + (dx & 1u);
                const int32_t cx = (int32_t)(sx0 + 1u) - (int32_t)d->Cx;
                lscX[i] = (uint16_t)(((uint64_t)((int64_t)cx * cx) * d->LscScaleQ32) >> 32);
            }
            if (tx > 0u) {
                const int32_t c0 = (int32_t)(sxTileStart - 2u) - (int32_t)d->Cx;
                const int32_t c1 = (int32_t)(sxTileStart - 1u) - (int32_t)d->Cx;
                lscLeft0 = (uint16_t)(((uint64_t)((int64_t)c0 * c0) * d->LscScaleQ32) >> 32);
                lscLeft1 = (uint16_t)(((uint64_t)((int64_t)c1 * c1) * d->LscScaleQ32) >> 32);
            }
            if (tx + tw < dstW) {
                const uint32_t sxR = ((tx + tw) >> 1) * 3u;
                const int32_t c0 = (int32_t)(sxR + 1u) - (int32_t)d->Cx;
                const int32_t c1 = (int32_t)(sxR + 2u) - (int32_t)d->Cx;
                lscRight0 = (uint16_t)(((uint64_t)((int64_t)c0 * c0) * d->LscScaleQ32) >> 32);
                lscRight1 = (uint16_t)(((uint64_t)((int64_t)c1 * c1) * d->LscScaleQ32) >> 32);
            }
        }

        for (uint32_t y = bandY0; y < bandY1; y += 2u) {
            uint8_t *yOut0 = dstY + (size_t)y * dstStrideY + tx;
            uint8_t *yOut1 = yOut0 + dstStrideY;

            for (uint32_t rSub = 0u; rSub < 2u; ++rSub) {
                const uint32_t dy = y + rSub;
                const uint32_t sy0 = (dy >> 1) * 3u + (dy & 1u);
                const int32_t cy = (int32_t)(sy0 + 1u) - (int32_t)d->Cy;
                const uint32_t baseLscY = d->EnableLsc
                    ? (256u + (uint32_t)(((uint64_t)((int64_t)cy * cy) * d->LscScaleQ32) >> 32))
                    : 256u;
                const uint16_t *row0 = (const uint16_t *)(srcRaw + (size_t)sy0 * srcStrideBytes);
                const uint16_t *row1 = (const uint16_t *)(srcRaw + (size_t)(sy0 + 1u) * srcStrideBytes);
                const uint16_t *rowEvenY = ((sy0 & 1u) == 0u) ? row0 : row1;
                const uint16_t *rowOddY  = ((sy0 & 1u) == 0u) ? row1 : row0;
                uint8_t *yRowOut = (rSub == 0u) ? yOut0 : yOut1;
                uint8_t *uRow = uRows[rSub], *vRow = vRows[rSub];

                if (tx > 0u) {
                    uint8_t yt, u0, v0, u1, v1;
                    SampleDownscale2x2Cell(row0, row1, sxTileStart - 3u, sy0, baseLscY + lscLeft0, d, &yt, &u0, &v0);
                    SampleDownscale2x2Cell(row0, row1, sxTileStart - 2u, sy0, baseLscY + lscLeft1, d, &yt, &u1, &v1);
                    uRow[0] = (uint8_t)(((uint32_t)u0 + (uint32_t)u1 + 1u) >> 1);
                    vRow[0] = (uint8_t)(((uint32_t)v0 + (uint32_t)v1 + 1u) >> 1);
                }

                SunxiIspDownscale3To2RowKernel(
                    rowEvenY + sxTileStart, rowOddY + sxTileStart,
                    d->EnableLsc ? lscX : NULL,
                    yRowOut, uRow + 1, vRow + 1, tw,
                    (uint32_t)d->Order, d->Shift, d->Black,
                    d->EffR, d->EffG, d->EffB, baseLscY,
                    d->EnableCcm, d->UseBt709, d->ContrastQ8, d->BrightOffset, g_SrgbLut);

                if (tx + tw < dstW) {
                    const uint32_t sxR = ((tx + tw) >> 1) * 3u;
                    uint8_t yt, u0, v0, u1, v1;
                    SampleDownscale2x2Cell(row0, row1, sxR, sy0, baseLscY + lscRight0, d, &yt, &u0, &v0);
                    SampleDownscale2x2Cell(row0, row1, sxR + 1u, sy0, baseLscY + lscRight1, d, &yt, &u1, &v1);
                    uRow[1u + cw] = (uint8_t)(((uint32_t)u0 + (uint32_t)u1 + 1u) >> 1);
                    vRow[1u + cw] = (uint8_t)(((uint32_t)v0 + (uint32_t)v1 + 1u) >> 1);
                } else {
                    uRow[1u + cw] = uRow[cw];
                    vRow[1u + cw] = vRow[cw];
                }
                if (tx == 0u) {
                    uRow[0] = uRow[1];
                    vRow[0] = vRow[1];
                }
            }
            SunxiIspChromaRowKernel(
                uRows[0] + 1, uRows[1] + 1, vRows[0] + 1, vRows[1] + 1,
                dstUv + (size_t)(y >> 1) * dstStrideUv + tx, cw, d->EffChroma, d->SatQ8);
        }
    }
}

static ISP_INLINE void ComputeDownscaleSpan(
    uint32_t dCoord, uint32_t srcLen, uint32_t dstLen, uint32_t *outS0, uint32_t *outS1)
{
    uint32_t s0 = (dCoord * srcLen) / dstLen;
    uint32_t s1 = ((dCoord + 1u) * srcLen + dstLen - 1u) / dstLen;
    if (s1 - s0 < 2u) {
        if (s0 + 2u <= srcLen) s1 = s0 + 2u;
        else { s1 = srcLen; s0 = srcLen - 2u; }
    }
    *outS0 = s0;
    *outS1 = s1;
}

static void ProcessDownscaleBand(
    const uint8_t *srcRaw, uint32_t srcW, uint32_t srcH, uint32_t srcStrideBytes,
    uint8_t *dstY, uint8_t *dstUv, uint32_t dstW, uint32_t dstH,
    uint32_t dstStrideY, uint32_t dstStrideUv,
    uint32_t bandY0, uint32_t bandY1, const ISP_DERIVED *d)
{
    if (srcW * 2u == dstW * 3u && srcH * 2u == dstH * 3u) {
        ProcessDownscale3To2Band(
            srcRaw, srcStrideBytes, dstY, dstUv, dstW,
            dstStrideY, dstStrideUv, bandY0, bandY1, d);
        return;
    }

    uint16_t sx0Arr[ISP_TILE_W + 4u], sx1Arr[ISP_TILE_W + 4u], lscX[ISP_TILE_W + 4u];
    uint8_t uRows[2][136], vRows[2][136];

    for (uint32_t tx = 0u; tx < dstW; tx += ISP_TILE_W) {
        const uint32_t tw = ((dstW - tx) < ISP_TILE_W) ? (dstW - tx) : ISP_TILE_W;
        const uint32_t cw = tw >> 1;
        const uint32_t hasLeft = (tx > 0u) ? 2u : 0u;
        const uint32_t hasRight = (tx + tw < dstW) ? 2u : 0u;
        const uint32_t totalX = hasLeft + tw + hasRight;

        for (uint32_t k = 0u; k < totalX; ++k) {
            const uint32_t dx = tx - hasLeft + k;
            uint32_t s0, s1;
            ComputeDownscaleSpan(dx, srcW, dstW, &s0, &s1);
            sx0Arr[k] = (uint16_t)s0;
            sx1Arr[k] = (uint16_t)s1;
            if (d->EnableLsc) {
                const int32_t cx = (int32_t)((s0 + s1) >> 1) - (int32_t)d->Cx;
                lscX[k] = (uint16_t)(((uint64_t)((int64_t)cx * cx) * d->LscScaleQ32) >> 32);
            } else {
                lscX[k] = 0u;
            }
        }

        for (uint32_t y = bandY0; y < bandY1; y += 2u) {
            uint8_t *yOut0 = dstY + (size_t)y * dstStrideY + tx;
            uint8_t *yOut1 = yOut0 + dstStrideY;

            for (uint32_t rSub = 0u; rSub < 2u; ++rSub) {
                const uint32_t dy = y + rSub;
                uint32_t sy0, sy1;
                ComputeDownscaleSpan(dy, srcH, dstH, &sy0, &sy1);
                const int32_t cy = (int32_t)((sy0 + sy1) >> 1) - (int32_t)d->Cy;
                const uint32_t baseLscY = d->EnableLsc
                    ? (256u + (uint32_t)(((uint64_t)((int64_t)cy * cy) * d->LscScaleQ32) >> 32))
                    : 256u;
                uint8_t *yRowOut = (rSub == 0u) ? yOut0 : yOut1;
                uint8_t *uRow = uRows[rSub], *vRow = vRows[rSub];

                if (hasLeft) {
                    uint8_t yt, u0, v0, u1, v1;
                    SampleDownscaleBox(srcRaw, srcStrideBytes, sx0Arr[0], sx1Arr[0], sy0, sy1, baseLscY + lscX[0], d, &yt, &u0, &v0);
                    SampleDownscaleBox(srcRaw, srcStrideBytes, sx0Arr[1], sx1Arr[1], sy0, sy1, baseLscY + lscX[1], d, &yt, &u1, &v1);
                    uRow[0] = (uint8_t)(((uint32_t)u0 + (uint32_t)u1 + 1u) >> 1);
                    vRow[0] = (uint8_t)(((uint32_t)v0 + (uint32_t)v1 + 1u) >> 1);
                }
                for (uint32_t i = 0u; i < tw; i += 2u) {
                    const uint32_t k0 = hasLeft + i;
                    uint8_t u0, v0, u1, v1;
                    SampleDownscaleBox(srcRaw, srcStrideBytes, sx0Arr[k0], sx1Arr[k0], sy0, sy1, baseLscY + lscX[k0], d, &yRowOut[i], &u0, &v0);
                    SampleDownscaleBox(srcRaw, srcStrideBytes, sx0Arr[k0 + 1u], sx1Arr[k0 + 1u], sy0, sy1, baseLscY + lscX[k0 + 1u], d, &yRowOut[i + 1u], &u1, &v1);
                    uRow[1u + (i >> 1)] = (uint8_t)(((uint32_t)u0 + (uint32_t)u1 + 1u) >> 1);
                    vRow[1u + (i >> 1)] = (uint8_t)(((uint32_t)v0 + (uint32_t)v1 + 1u) >> 1);
                }
                if (hasRight) {
                    const uint32_t kr = hasLeft + tw;
                    uint8_t yt, u0, v0, u1, v1;
                    SampleDownscaleBox(srcRaw, srcStrideBytes, sx0Arr[kr], sx1Arr[kr], sy0, sy1, baseLscY + lscX[kr], d, &yt, &u0, &v0);
                    SampleDownscaleBox(srcRaw, srcStrideBytes, sx0Arr[kr + 1u], sx1Arr[kr + 1u], sy0, sy1, baseLscY + lscX[kr + 1u], d, &yt, &u1, &v1);
                    uRow[1u + cw] = (uint8_t)(((uint32_t)u0 + (uint32_t)u1 + 1u) >> 1);
                    vRow[1u + cw] = (uint8_t)(((uint32_t)v0 + (uint32_t)v1 + 1u) >> 1);
                } else {
                    uRow[1u + cw] = uRow[cw];
                    vRow[1u + cw] = vRow[cw];
                }
                if (!hasLeft) {
                    uRow[0] = uRow[1];
                    vRow[0] = vRow[1];
                }
            }
            SunxiIspChromaRowKernel(
                uRows[0] + 1, uRows[1] + 1, vRows[0] + 1, vRows[1] + 1,
                dstUv + (size_t)(y >> 1) * dstStrideUv + tx, cw, d->EffChroma, d->SatQ8);
        }
    }
}

static void CollectBandStats(
    const uint8_t *srcRaw, uint32_t srcW, uint32_t srcH, uint32_t srcStrideBytes,
    const uint8_t *dstY, uint32_t dstW, uint32_t dstH, uint32_t dstStrideY,
    uint32_t bandY0, uint32_t bandY1, const ISP_DERIVED *d, SUNXI_ISP_STATS *statsOut)
{
    const uint32_t blocksX = dstW >> 1, blocksY = dstH >> 1;
    const uint32_t cx0 = blocksX >> 2, cx1 = blocksX - cx0;
    const uint32_t cy0 = blocksY >> 2, cy1 = blocksY - cy0;
    const bool oneToOne = (dstW == srcW && dstH == srcH);

    uint64_t sumY = 0u, sumLinearY = 0u, sumW = 0u, sumR = 0u, sumG = 0u, sumB = 0u;
    uint32_t clipped = 0u, sampled = 0u, awbValid = 0u;

    for (uint32_t by = bandY0 >> 1; by < (bandY1 >> 1); ++by) {
        if ((by & 3u) != 0u) continue;
        const uint32_t dy = by << 1;
        const uint32_t sy = oneToOne ? dy : (((dy * srcH) / dstH) & ~1u);
        const uint16_t *row0 = (const uint16_t *)(srcRaw + (size_t)sy * srcStrideBytes);
        const uint16_t *row1 = (const uint16_t *)(srcRaw + (size_t)(sy + 1u) * srcStrideBytes);
        const uint8_t *yRow = dstY + (size_t)dy * dstStrideY;
        const bool inCenterY = (by >= cy0 && by < cy1);

        for (uint32_t bx = 0u; bx < blocksX; bx += 4u) {
            const uint32_t dx = bx << 1;
            const uint32_t sx = oneToOne ? dx : (((dx * srcW) / dstW) & ~1u);
            uint32_t rawR = 0u, rawG1 = 0u, rawG2 = 0u, rawB = 0u;
            ExtractCell(
                (uint32_t)d->Order,
                ((uint32_t)row0[sx] >> d->Shift) & 0x3FFu,
                ((uint32_t)row0[sx + 1u] >> d->Shift) & 0x3FFu,
                ((uint32_t)row1[sx] >> d->Shift) & 0x3FFu,
                ((uint32_t)row1[sx + 1u] >> d->Shift) & 0x3FFu,
                &rawR, &rawG1, &rawG2, &rawB);
            const uint32_t rawG = (rawG1 + rawG2) >> 1;
            const uint32_t rLin = Clamp10U32((((rawR > d->Black) ? (rawR - d->Black) : 0u) * d->Norm + 128u) >> 8);
            const uint32_t gLin = Clamp10U32((((rawG > d->Black) ? (rawG - d->Black) : 0u) * d->Norm + 128u) >> 8);
            const uint32_t bLin = Clamp10U32((((rawB > d->Black) ? (rawB - d->Black) : 0u) * d->Norm + 128u) >> 8);
            const uint32_t linY = (54u * rLin + 183u * gLin + 19u * bLin + 128u) >> 8;

            const uint32_t w = (inCenterY && bx >= cx0 && bx < cx1) ? 2u : 1u;
            sumY += (uint64_t)yRow[dx] * w;
            sumLinearY += (uint64_t)linY * w;
            sumW += w;

            if (rawR >= 980u || rawG >= 980u || rawB >= 980u) {
                ++clipped;
            } else if (rLin > 48u && gLin > 48u && bLin > 48u) {
                sumR += rLin; sumG += gLin; sumB += bLin;
                ++awbValid;
            }
            ++sampled;
        }
    }

    statsOut->DetectedShift = d->Shift;
    statsOut->SampledBlocks = sampled;
    statsOut->AwbValidBlocks = awbValid;
    statsOut->SumY = sumY;
    statsOut->SumLinearY = sumLinearY;
    statsOut->SumWeight = sumW;
    statsOut->SumR = sumR;
    statsOut->SumG = sumG;
    statsOut->SumB = sumB;
    statsOut->ClippedBlocks = clipped;
    statsOut->MeanY = (sampled > 0u && sumW > 0u) ? (uint32_t)(sumY / sumW) : 0u;
    statsOut->MeanLinearY = (sampled > 0u && sumW > 0u) ? (uint32_t)(sumLinearY / sumW) : 0u;
    statsOut->ClippedPct = (sampled > 0u) ? ((clipped * 100u) / sampled) : 0u;
    statsOut->MeanR = (awbValid > 0u) ? (uint32_t)(sumR / awbValid) : 0u;
    statsOut->MeanG = (awbValid > 0u) ? (uint32_t)(sumG / awbValid) : 0u;
    statsOut->MeanB = (awbValid > 0u) ? (uint32_t)(sumB / awbValid) : 0u;
}

bool SunxiIspBayer10ToNv12Band(
    const uint8_t *srcRaw, uint32_t srcW, uint32_t srcH, uint32_t srcStrideBytes,
    uint8_t *dstY, uint8_t *dstUv, uint32_t dstW, uint32_t dstH,
    uint32_t dstStrideY, uint32_t dstStrideUv,
    uint32_t bandY0, uint32_t bandY1,
    const SUNXI_ISP_PARAMS *params, SUNXI_ISP_STATS *statsOut)
{
    if (!srcRaw || !dstY || !dstUv || srcW < 4u || srcH < 4u || dstW < 2u || dstH < 2u) return false;
    if ((srcW & 1u) || (srcH & 1u) || (dstW & 1u) || (dstH & 1u)) return false;
    if (dstW > srcW || dstH > srcH) return false;
    if (srcStrideBytes < srcW * 2u || dstStrideY < dstW || dstStrideUv < dstW) return false;
    if ((bandY0 & 1u) || (bandY1 & 1u) || bandY0 >= bandY1 || bandY1 > dstH) return false;

    SUNXI_ISP_PARAMS p;
    if (params) p = *params;
    else SunxiIspDefaultParams(&p);

    const uint32_t shift = (p.RawShift == 0xFFFFFFFFu)
        ? SunxiIspDetectRawShift(srcRaw, srcW, srcH, srcStrideBytes)
        : (p.RawShift & 15u);

    ISP_DERIVED d;
    ComputeDerived(&p, srcW, srcH, shift, &d);

    if (dstW == srcW && dstH == srcH) {
        Process1To1Band(
            srcRaw, srcW, srcH, srcStrideBytes,
            dstY, dstUv, dstStrideY, dstStrideUv, bandY0, bandY1, &d);
    } else {
        ProcessDownscaleBand(
            srcRaw, srcW, srcH, srcStrideBytes,
            dstY, dstUv, dstW, dstH, dstStrideY, dstStrideUv, bandY0, bandY1, &d);
    }

    if (statsOut) {
        CollectBandStats(
            srcRaw, srcW, srcH, srcStrideBytes,
            dstY, dstW, dstH, dstStrideY, bandY0, bandY1, &d, statsOut);
    }
    return true;
}

void SunxiIspMergeStats(
    SUNXI_ISP_STATS *dst, const SUNXI_ISP_STATS *bands, uint32_t count)
{
    if (!dst) return;
    SUNXI_ISP_STATS zero = { 0 };
    *dst = zero;
    if (!bands || count == 0u) return;

    uint64_t sumY = 0u, sumLinearY = 0u, sumW = 0u, sumR = 0u, sumG = 0u, sumB = 0u;
    uint32_t clipped = 0u, sampled = 0u, awbValid = 0u;
    uint32_t shift = bands[0].DetectedShift;

    for (uint32_t i = 0u; i < count; ++i) {
        const SUNXI_ISP_STATS *b = &bands[i];
        if (b->SampledBlocks == 0u) continue;
        shift = b->DetectedShift;
        sampled += b->SampledBlocks;
        awbValid += b->AwbValidBlocks;
        if (b->SumWeight > 0u) {
            sumY += b->SumY; sumLinearY += b->SumLinearY; sumW += b->SumWeight;
            sumR += b->SumR; sumG += b->SumG; sumB += b->SumB;
            clipped += b->ClippedBlocks;
        } else {
            sumY += (uint64_t)b->MeanY * b->SampledBlocks;
            sumLinearY += (uint64_t)b->MeanLinearY * b->SampledBlocks;
            sumW += b->SampledBlocks;
            sumR += (uint64_t)b->MeanR * b->AwbValidBlocks;
            sumG += (uint64_t)b->MeanG * b->AwbValidBlocks;
            sumB += (uint64_t)b->MeanB * b->AwbValidBlocks;
            clipped += (b->ClippedPct * b->SampledBlocks + 50u) / 100u;
        }
    }

    dst->DetectedShift = shift;
    dst->SampledBlocks = sampled;
    dst->AwbValidBlocks = awbValid;
    dst->SumY = sumY; dst->SumLinearY = sumLinearY; dst->SumWeight = sumW;
    dst->SumR = sumR; dst->SumG = sumG; dst->SumB = sumB;
    dst->ClippedBlocks = clipped;
    if (sampled > 0u && sumW > 0u) {
        dst->MeanY = (uint32_t)(sumY / sumW);
        dst->MeanLinearY = (uint32_t)(sumLinearY / sumW);
        dst->ClippedPct = (clipped * 100u) / sampled;
    }
    if (awbValid > 0u) {
        dst->MeanR = (uint32_t)(sumR / awbValid);
        dst->MeanG = (uint32_t)(sumG / awbValid);
        dst->MeanB = (uint32_t)(sumB / awbValid);
    }
}

bool SunxiIspBayer10ToNv12(
    const uint8_t *srcRaw, uint32_t srcW, uint32_t srcH, uint32_t srcStrideBytes,
    uint8_t *dstY, uint8_t *dstUv, uint32_t dstW, uint32_t dstH,
    uint32_t dstStrideY, uint32_t dstStrideUv,
    const SUNXI_ISP_PARAMS *params, SUNXI_ISP_STATS *statsOut)
{
    return SunxiIspBayer10ToNv12Band(
        srcRaw, srcW, srcH, srcStrideBytes,
        dstY, dstUv, dstW, dstH, dstStrideY, dstStrideUv,
        0u, dstH, params, statsOut);
}

void SunxiIspGenerateTestPatternNv12(
    uint8_t *dstY, uint8_t *dstUv,
    uint32_t width, uint32_t height,
    uint32_t strideY, uint32_t strideUv,
    uint32_t frameIndex)
{
    static const uint8_t kBars[8][3] = {
        {235u, 128u, 128u}, {210u,  16u, 146u}, {170u, 166u,  16u}, {145u,  54u,  34u},
        {106u, 202u, 222u}, { 81u,  90u, 240u}, { 41u, 240u, 110u}, { 16u, 128u, 128u}
    };
    const uint32_t barX = (frameIndex * 16u) % (width > 64u ? width - 64u : 1u);
    for (uint32_t y = 0u; y < height; ++y) {
        uint8_t *rowY = dstY + (size_t)y * strideY;
        const bool inBoxY = (y >= height / 2u - 16u && y < height / 2u + 16u);
        for (uint32_t x = 0u; x < width; ++x) {
            if (inBoxY && x >= barX && x < barX + 64u) {
                rowY[x] = 235u;
            } else {
                uint32_t idx = (x * 8u) / width;
                if (idx > 7u) idx = 7u;
                rowY[x] = kBars[idx][0];
            }
        }
    }
    for (uint32_t y = 0u; y < height / 2u; ++y) {
        uint8_t *rowUv = dstUv + (size_t)y * strideUv;
        for (uint32_t x = 0u; x < width; x += 2u) {
            uint32_t idx = (x * 8u) / width;
            if (idx > 7u) idx = 7u;
            rowUv[x]      = kBars[idx][1];
            rowUv[x + 1u] = kBars[idx][2];
        }
    }
}

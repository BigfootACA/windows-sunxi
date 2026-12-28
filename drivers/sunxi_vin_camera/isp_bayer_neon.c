/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "isp_bayer.h"

#if defined(_MSC_VER)
#define ISP_INLINE __inline
#else
#define ISP_INLINE inline
#endif

static ISP_INLINE int32_t KernelArithShiftRight32(int32_t v, uint32_t s)
{
    const int32_t bias = 1 << 24;
    return ((v + bias) >> s) - (bias >> s);
}

static ISP_INLINE int16_t KernelClamp10S16(int32_t v)
{
    if (v < 0) return 0;
    if (v > 1023) return 1023;
    return (int16_t)v;
}

static ISP_INLINE uint8_t KernelClampU8Range(int32_t v, int32_t lo, int32_t hi)
{
    if (v < lo) return (uint8_t)lo;
    if (v > hi) return (uint8_t)hi;
    return (uint8_t)v;
}

#if (defined(_M_ARM64) || defined(__aarch64__)) && !defined(SUNXI_ISP_DISABLE_NEON)

#if defined(_M_ARM64)
#include <arm64_neon.h>
/* WDK 10.0.26100.0 km\crt\arm64_neon.h omits vqtbl4q_u8 and vqtbx1q_u8 even
 * though MSVC 19.x implements neon_tbl4_qq8 and neon_tbx1_qq8 natively. */
#ifndef vqtbl4q_u8
__n128 neon_tbl4_qq8(__n128x4 reglist, __n128 src2);
#define vqtbl4q_u8(src1, src2) neon_tbl4_qq8((src1), (src2))
#endif
#ifndef vqtbx1q_u8
__n128 neon_tbx1_qq8(__n128 src1, __n128 reglist, __n128 src2);
#define vqtbx1q_u8(src1, src2, src3) neon_tbx1_qq8((src1), (src2), (src3))
#endif
#else
#include <arm_neon.h>
#endif

bool SunxiIspHasNeon(void)
{
    return true;
}

static ISP_INLINE uint16x8_t UnpackRaw10(
    const uint16_t *ptr, int16x8_t vNegShift, uint16x8_t vMask10)
{
    return vandq_u16(vshlq_u16(vld1q_u16(ptr), vNegShift), vMask10);
}

/* SQRDMULH rounds a signed product divided by 2^15. Shifting a 10-bit
 * value by 5 and its Q8 gain by 2 gives (value * gain + 128) >> 8.
 * The dispatchers bound gains so both operands fit signed 16-bit lanes. */
static ISP_INLINE int16x8_t ApplyGainQ8(uint16x8_t value, int16x8_t gainX4)
{
    return vqrdmulhq_s16(vreinterpretq_s16_u16(vshlq_n_u16(value, 5)), gainX4);
}

static ISP_INLINE int16x8_t ScaleGainQ8(int16x8_t gainX4, uint16x8_t lsc)
{
    return vshlq_n_s16(ApplyGainQ8(lsc, gainX4), 2);
}

void SunxiIspPreprocessRowNeon(
    const uint16_t *srcRowM2, const uint16_t *srcRow0, const uint16_t *srcRowP2,
    const uint16_t *lscX, int16_t *dstPrep, uint32_t count,
    uint32_t shift, uint32_t blackLevel, uint32_t effEven, uint32_t effOdd,
    uint32_t baseLscY, bool enableDpc)
{
    const int16x8_t vNegShift = vdupq_n_s16((int16_t)(-(int32_t)(shift & 15u)));
    const uint16x8_t vMask10 = vdupq_n_u16(0x03FFu);
    const uint16x8_t vBlack = vdupq_n_u16((uint16_t)blackLevel);
    const uint16x8_t vBaseLscY = vdupq_n_u16((uint16_t)baseLscY);
    const uint16x8_t vThreshBase = vdupq_n_u16(80u);
    const uint32_t pair = (effEven & 0xffffu) | (effOdd << 16u);
    const int16x8_t vEff = vreinterpretq_s16_u32(vdupq_n_u32(pair << 2u));

    if (count < 8u) return;
    const uint32_t sh = shift & 15u;
    uint16x8_t prevVal = vdupq_n_u16(0u);
    uint16x8_t curVal = UnpackRaw10(srcRow0, vNegShift, vMask10);
    if (enableDpc) {
        prevVal = vsetq_lane_u16((uint16_t)(((uint32_t)srcRow0[-2] >> sh) & 0x3FFu), prevVal, 6);
        prevVal = vsetq_lane_u16((uint16_t)(((uint32_t)srcRow0[-1] >> sh) & 0x3FFu), prevVal, 7);
    }

    for (uint32_t i = 0u; i + 8u <= count; i += 8u) {
        uint16x8_t val = curVal;
        uint16x8_t nextVal = vdupq_n_u16(0u);
        if (i + 16u <= count) {
            nextVal = UnpackRaw10(srcRow0 + i + 8u, vNegShift, vMask10);
        } else if (enableDpc) {
            nextVal = vsetq_lane_u16((uint16_t)(((uint32_t)srcRow0[i + 8u] >> sh) & 0x3FFu), nextVal, 0);
            nextVal = vsetq_lane_u16((uint16_t)(((uint32_t)srcRow0[i + 9u] >> sh) & 0x3FFu), nextVal, 1);
        }

        if (enableDpc) {
            const uint16x8_t n0 = vextq_u16(prevVal, curVal, 6);
            const uint16x8_t n1 = vextq_u16(curVal, nextVal, 2);
            const uint16x8_t n2 = UnpackRaw10(srcRowM2 + i, vNegShift, vMask10);
            const uint16x8_t n3 = UnpackRaw10(srcRowP2 + i, vNegShift, vMask10);

            const uint16x8_t minN = vminq_u16(vminq_u16(n0, n1), vminq_u16(n2, n3));
            const uint16x8_t maxN = vmaxq_u16(vmaxq_u16(n0, n1), vmaxq_u16(n2, n3));
            const uint16x8_t diffN = vsubq_u16(maxN, minN);
            const uint16x8_t thresh = vsraq_n_u16(vsraq_n_u16(vThreshBase, diffN, 1), maxN, 3);

            const uint16x8_t isHot = vcgtq_u16(val, vaddq_u16(maxN, thresh));
            const uint16x8_t isDead = vcltq_u16(vaddq_u16(val, thresh), minN);
            const uint16x8_t isDef = vorrq_u16(isHot, isDead);
            const uint16x8_t sumN = vaddq_u16(vaddq_u16(n0, n1), vaddq_u16(n2, n3));
            const uint16x8_t avgN = vrshrq_n_u16(sumN, 2);
            val = vbslq_u16(isDef, avgN, val);
        }
        prevVal = curVal;
        curVal = nextVal;

        val = vqsubq_u16(val, vBlack);

        int16x8_t vGain = vEff;
        if (lscX != NULL) {
            const uint16x8_t vLsc = vaddq_u16(vld1q_u16(lscX + i), vBaseLscY);
            vGain = ScaleGainQ8(vEff, vLsc);
        }
        const int16x8_t scaled = ApplyGainQ8(val, vGain);
        const uint16x8_t vOut = vminq_u16(vreinterpretq_u16_s16(scaled), vMask10);
        vst1q_s16(dstPrep + i, vreinterpretq_s16_u16(vOut));
    }
}

static ISP_INLINE void LoadEvOd(const int16_t *row, int16x8_t *ev, int16x8_t *od)
{
    const int16x8x2_t pair = vld2q_s16(row);
    *ev = pair.val[0];
    *od = pair.val[1];
}

static ISP_INLINE void StoreInterleavedU8(uint8_t *dst, uint8x8_t a, uint8x8_t b)
{
    uint8x8x2_t pair;
    pair.val[0] = a;
    pair.val[1] = b;
    vst2_u8(dst, pair);
}

static ISP_INLINE int16x8_t Clamp10Vec(int16x8_t v)
{
    return vmaxq_s16(vdupq_n_s16(0), vminq_s16(vdupq_n_s16(1023), v));
}

/* The Malvar filters use the same two-pixel Laplacian at R/B and
 * the same diagonal correction for both directions at G. Keep them
 * in 16-bit lanes. The largest positive numerator is 28 * 1023. */
static ISP_INLINE void FilterAtRb(
    int16x8_t c, int16x8_t h, int16x8_t v, int16x8_t diag,
    int16x8_t h2, int16x8_t v2, int16x8_t *green, int16x8_t *opposite)
{
    const int16x8_t lap = vsubq_s16(vshlq_n_s16(c, 2), vaddq_s16(h2, v2));
    const int16x8_t g = vaddq_s16(lap, vshlq_n_s16(vaddq_s16(h, v), 1));
    const int16x8_t d = vmlaq_n_s16(vshlq_n_s16(diag, 2), lap, 3);
    *green = Clamp10Vec(vrshrq_n_s16(g, 3));
    *opposite = Clamp10Vec(vrshrq_n_s16(d, 4));
}

static ISP_INLINE void FilterAtG(
    int16x8_t c, int16x8_t h, int16x8_t v, int16x8_t diag,
    int16x8_t h2, int16x8_t v2, int16x8_t *horizontal, int16x8_t *vertical)
{
    const int16x8_t sum = vaddq_s16(diag, vaddq_s16(h2, v2));
    const int16x8_t base = vsubq_s16(vmulq_n_s16(c, 10), vshlq_n_s16(sum, 1));
    const int16x8_t x = vaddq_s16(vmlaq_n_s16(base, v2, 3), vshlq_n_s16(h, 3));
    const int16x8_t y = vaddq_s16(vmlaq_n_s16(base, h2, 3), vshlq_n_s16(v, 3));
    *horizontal = Clamp10Vec(vrshrq_n_s16(x, 4));
    *vertical = Clamp10Vec(vrshrq_n_s16(y, 4));
}

static ISP_INLINE int16x8_t CcmDotVec(
    int16x8_t r, int16x8_t g, int16x8_t b, int16_t c0, int16_t c1, int16_t c2)
{
    int32x4_t lo = vmull_n_s16(vget_low_s16(r), c0);
    lo = vmlal_n_s16(lo, vget_low_s16(g), c1);
    lo = vmlal_n_s16(lo, vget_low_s16(b), c2);

    int32x4_t hi = vmull_n_s16(vget_high_s16(r), c0);
    hi = vmlal_n_s16(hi, vget_high_s16(g), c1);
    hi = vmlal_n_s16(hi, vget_high_s16(b), c2);

    return Clamp10Vec(vcombine_s16(vqrshrn_n_s32(lo, 10), vqrshrn_n_s32(hi, 10)));
}

/* Exact compressed form of g_SrgbLut. Starting at 16 each successive
 * sample rises by zero or one. In a group of 16, bit j-1 records the
 * rise from j-1 to j. Three TBL lookups plus prefix popcounts cover
 * 16 lanes at once, avoiding 48 scalar extractions per RGB vector.
 * The first 16 entries use the original table via TBX. */
static const uint8_t kSrgbBase[64] = {
    0x00, 0x22, 0x31, 0x3d, 0x47, 0x4f, 0x56, 0x5d, 0x63, 0x69, 0x6e, 0x73, 0x78, 0x7d, 0x81, 0x85,
    0x89, 0x8d, 0x91, 0x94, 0x98, 0x9b, 0x9e, 0xa2, 0xa5, 0xa8, 0xab, 0xae, 0xb1, 0xb3, 0xb6, 0xb9,
    0xbc, 0xbe, 0xc1, 0xc3, 0xc6, 0xc8, 0xcb, 0xcd, 0xcf, 0xd2, 0xd4, 0xd6, 0xd8, 0xda, 0xdd, 0xdf,
    0xe1, 0xe3, 0xe5, 0xe7, 0xe9, 0xeb, 0xed, 0xef, 0xf1, 0xf2, 0xf4, 0xf6, 0xf8, 0xfa, 0xfc, 0xfd
};
static const uint8_t kSrgbStepLo[64] = {
    0x00, 0xff, 0xef, 0x6d, 0xaa, 0xaa, 0xa5, 0x4a, 0x4a, 0x92, 0x92, 0x92, 0x22, 0x88, 0x44, 0x22,
    0x42, 0x44, 0x08, 0x22, 0x08, 0x42, 0x21, 0x10, 0x08, 0x08, 0x08, 0x08, 0x10, 0x21, 0x82, 0x08,
    0x20, 0x02, 0x10, 0x82, 0x10, 0x04, 0x40, 0x08, 0x02, 0x40, 0x20, 0x08, 0x04, 0x01, 0x80, 0x40,
    0x40, 0x20, 0x20, 0x20, 0x20, 0x20, 0x40, 0x80, 0x00, 0x01, 0x02, 0x08, 0x10, 0x40, 0x00, 0x02
};
static const uint8_t kSrgbStepHi[64] = {
    0x00, 0x7f, 0x76, 0x35, 0x55, 0x4a, 0x52, 0x49, 0x12, 0x24, 0x24, 0x48, 0x11, 0x44, 0x24, 0x22,
    0x44, 0x08, 0x11, 0x44, 0x11, 0x08, 0x04, 0x42, 0x21, 0x21, 0x41, 0x42, 0x04, 0x08, 0x20, 0x02,
    0x08, 0x41, 0x08, 0x40, 0x08, 0x01, 0x20, 0x04, 0x01, 0x20, 0x10, 0x04, 0x02, 0x01, 0x00, 0x40,
    0x20, 0x20, 0x20, 0x20, 0x20, 0x40, 0x40, 0x00, 0x01, 0x02, 0x04, 0x08, 0x20, 0x00, 0x01, 0x04
};

static ISP_INLINE uint8x16_t LookupSrgb16(int16x8_t even, int16x8_t odd, const uint8_t *lut)
{
    const uint16x8_t a = vreinterpretq_u16_s16(even), b = vreinterpretq_u16_s16(odd);
    const uint8x16_t index = vcombine_u8(vshrn_n_u16(a, 4), vshrn_n_u16(b, 4));
    const uint8x16_t pos = vandq_u8(vcombine_u8(vmovn_u16(a), vmovn_u16(b)), vdupq_n_u8(15));
    const uint8x16_t base = vqtbl4q_u8(vld1q_u8_x4(kSrgbBase), index);
    const uint8x16_t lo = vqtbl4q_u8(vld1q_u8_x4(kSrgbStepLo), index);
    const uint8x16_t hi = vqtbl4q_u8(vld1q_u8_x4(kSrgbStepHi), index);
    /* Keep the first pos step bits by shifting away the unused ones.
     * The high byte contributes nothing when its shift is at least 8. */
    const uint8x16_t lowShift = vqsubq_u8(vdupq_n_u8(8), pos);
    const uint8x16_t highShift = vsubq_u8(vdupq_n_u8(16), pos);
    const uint8x16_t lowCount = vcntq_u8(vshlq_u8(lo, vreinterpretq_s8_u8(lowShift)));
    const uint8x16_t highCount = vcntq_u8(vshlq_u8(hi, vreinterpretq_s8_u8(highShift)));
    const uint8x16_t value = vaddq_u8(base, vaddq_u8(lowCount, highCount));
    return vqtbx1q_u8(value, vld1q_u8(lut), vcombine_u8(vqmovn_u16(a), vqmovn_u16(b)));
}

static ISP_INLINE void ApplyCcm(int16x8_t *r, int16x8_t *g, int16x8_t *b)
{
    const int16x8_t rr = CcmDotVec(*r, *g, *b, 1638, -512, -102);
    const int16x8_t gg = CcmDotVec(*r, *g, *b, -184, 1516, -308);
    const int16x8_t bb = CcmDotVec(*r, *g, *b,  -41, -430, 1495);
    *r = rr; *g = gg; *b = bb;
}

static ISP_INLINE void SrgbToYuv8Vec(
    uint8x8_t red, uint8x8_t green, uint8x8_t blue, bool useBt709, int32_t contrastQ8, int32_t brightOffset,
    uint8x8_t *outY, uint8x8_t *outU, uint8x8_t *outV)
{
    /* Byte widening multiply-accumulate avoids six separate extends per
     * 16 pixels. U and V are in [-112,112] before adding the 128 offset.
     * Unsigned wrapping is exact here: the high byte of a negative sum is
     * its signed rounded result modulo 256, then the bias restores sign. */
    uint16x8_t y = vmull_u8(red, vdup_n_u8(useBt709 ? 47u : 66u));
    y = vmlal_u8(y, green, vdup_n_u8(useBt709 ? 157u : 129u));
    y = vmlal_u8(y, blue, vdup_n_u8(useBt709 ? 16u : 25u));

    uint16x8_t u = vmull_u8(blue, vdup_n_u8(112u));
    u = vmlsl_u8(u, red, vdup_n_u8(useBt709 ? 26u : 38u));
    u = vmlsl_u8(u, green, vdup_n_u8(useBt709 ? 86u : 74u));

    uint16x8_t v = vmull_u8(red, vdup_n_u8(112u));
    v = vmlsl_u8(v, green, vdup_n_u8(useBt709 ? 102u : 94u));
    v = vmlsl_u8(v, blue, vdup_n_u8(useBt709 ? 10u : 18u));

    uint8x8_t luma = vadd_u8(vrshrn_n_u16(y, 8), vdup_n_u8(16u));
    if (contrastQ8 != 256 || brightOffset != 0) {
        const int16x8_t d = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(luma)), vdupq_n_s16(126));
        const int16x8_t scaled = vqrdmulhq_s16(vshlq_n_s16(d, 2), vdupq_n_s16((int16_t)(contrastQ8 * 32)));
        luma = vqmovun_s16(vaddq_s16(scaled, vdupq_n_s16((int16_t)(126 + brightOffset))));
        luma = vmax_u8(vdup_n_u8(16u), vmin_u8(vdup_n_u8(235u), luma));
    }
    *outY = luma;
    *outU = vadd_u8(vrshrn_n_u16(u, 8), vdup_n_u8(128u));
    *outV = vadd_u8(vrshrn_n_u16(v, 8), vdup_n_u8(128u));
}

static ISP_INLINE void Convert16(
    int16x8_t rEv, int16x8_t gEv, int16x8_t bEv, int16x8_t rOd, int16x8_t gOd, int16x8_t bOd,
    bool enableCcm, bool useBt709, int32_t contrastQ8, int32_t brightOffset, const uint8_t *lut,
    uint8_t *dstY, uint8_t *dstU, uint8_t *dstV)
{
    if (enableCcm) {
        ApplyCcm(&rEv, &gEv, &bEv);
        ApplyCcm(&rOd, &gOd, &bOd);
    }
    const uint8x16_t r = LookupSrgb16(rEv, rOd, lut);
    const uint8x16_t g = LookupSrgb16(gEv, gOd, lut);
    const uint8x16_t b = LookupSrgb16(bEv, bOd, lut);
    uint8x8_t yEv, uEv, vEv, yOd, uOd, vOd;
    SrgbToYuv8Vec(vget_low_u8(r), vget_low_u8(g), vget_low_u8(b),
                  useBt709, contrastQ8, brightOffset, &yEv, &uEv, &vEv);
    SrgbToYuv8Vec(vget_high_u8(r), vget_high_u8(g), vget_high_u8(b),
                  useBt709, contrastQ8, brightOffset, &yOd, &uOd, &vOd);
    StoreInterleavedU8(dstY, yEv, yOd);
    vst1_u8(dstU, vrhadd_u8(uEv, uOd));
    vst1_u8(dstV, vrhadd_u8(vEv, vOd));
}

void SunxiIspDemosaicRowKernel(
    const int16_t *rM2, const int16_t *rM1, const int16_t *r0,
    const int16_t *rP1, const int16_t *rP2,
    uint8_t *dstYRow, uint8_t *dstURow, uint8_t *dstVRow,
    uint32_t count, bool isRedRow, bool firstIsGreen,
    bool enableCcm, bool useBt709, int32_t contrastQ8, int32_t brightOffset,
    const uint8_t *srgbLut)
{
    if (count < 16u) return;

    int16x8_t cEv, cOd, nEv, nOd, sEv, sOd;
    LoadEvOd(r0, &cEv, &cOd);
    LoadEvOd(rM1, &nEv, &nOd);
    LoadEvOd(rP1, &sEv, &sOd);
    const int16x8_t vZero = vdupq_n_s16(0);
    int16x8_t prevCEv = vsetq_lane_s16(r0[-2], vZero, 7);
    int16x8_t prevCOd = vsetq_lane_s16(r0[-1], vZero, 7);
    int16x8_t vEv = vaddq_s16(nEv, sEv), vOd = vaddq_s16(nOd, sOd);
    int16x8_t prevVOd = vsetq_lane_s16((int16_t)(rM1[-1] + rP1[-1]), vZero, 7);

    for (uint32_t x = 0u; x + 16u <= count; x += 16u) {
        int16x8_t nextCEv, nextCOd, nextNEv, nextNOd, nextSEv, nextSOd;
        if (x + 32u <= count) {
            LoadEvOd(r0 + x + 16u, &nextCEv, &nextCOd);
            LoadEvOd(rM1 + x + 16u, &nextNEv, &nextNOd);
            LoadEvOd(rP1 + x + 16u, &nextSEv, &nextSOd);
        } else {
            nextCEv = vsetq_lane_s16(r0[x + 16u], vZero, 0);
            nextCOd = vsetq_lane_s16(r0[x + 17u], vZero, 0);
            nextNEv = vsetq_lane_s16(rM1[x + 16u], vZero, 0);
            nextNOd = vZero;
            nextSEv = vsetq_lane_s16(rP1[x + 16u], vZero, 0);
            nextSOd = vZero;
        }

        const int16x8_t w2Ev = vextq_s16(prevCEv, cEv, 7);
        const int16x8_t wEv  = vextq_s16(prevCOd, cOd, 7);
        const int16x8_t eOd  = vextq_s16(cEv, nextCEv, 1);
        const int16x8_t e2Od = vextq_s16(cOd, nextCOd, 1);
        const int16x8_t nextVEv = vaddq_s16(nextNEv, nextSEv);
        const int16x8_t nextVOd = vaddq_s16(nextNOd, nextSOd);
        const int16x8_t diagEv = vaddq_s16(vextq_s16(prevVOd, vOd, 7), vOd);
        const int16x8_t diagOd = vaddq_s16(vEv, vextq_s16(vEv, nextVEv, 1));
        const int16x8_t hEv = vaddq_s16(wEv, cOd);
        const int16x8_t hOd = vaddq_s16(cEv, eOd);
        const int16x8_t h2Ev = vaddq_s16(w2Ev, eOd);
        const int16x8_t h2Od = vaddq_s16(wEv, e2Od);

        int16x8_t n2Ev, n2Od, s2Ev, s2Od;
        LoadEvOd(rM2 + x, &n2Ev, &n2Od);
        LoadEvOd(rP2 + x, &s2Ev, &s2Od);
        const int16x8_t v2Ev = vaddq_s16(n2Ev, s2Ev);
        const int16x8_t v2Od = vaddq_s16(n2Od, s2Od);

        int16x8_t rEv, gEv, bEv, rOd, gOd, bOd;
        if (!firstIsGreen) {
            int16x8_t gAtEv, dAtEv, hAtOd, vAtOd;
            FilterAtRb(cEv, hEv, vEv, diagEv, h2Ev, v2Ev, &gAtEv, &dAtEv);
            FilterAtG(cOd, hOd, vOd, diagOd, h2Od, v2Od, &hAtOd, &vAtOd);
            if (isRedRow) {
                rEv = cEv;   gEv = gAtEv; bEv = dAtEv;
                rOd = hAtOd; gOd = cOd;   bOd = vAtOd;
            } else {
                rEv = dAtEv; gEv = gAtEv; bEv = cEv;
                rOd = vAtOd; gOd = cOd;   bOd = hAtOd;
            }
        } else {
            int16x8_t hAtEv, vAtEv, gAtOd, dAtOd;
            FilterAtG(cEv, hEv, vEv, diagEv, h2Ev, v2Ev, &hAtEv, &vAtEv);
            FilterAtRb(cOd, hOd, vOd, diagOd, h2Od, v2Od, &gAtOd, &dAtOd);
            if (isRedRow) {
                rEv = hAtEv; gEv = cEv;   bEv = vAtEv;
                rOd = cOd;   gOd = gAtOd; bOd = dAtOd;
            } else {
                rEv = vAtEv; gEv = cEv;   bEv = hAtEv;
                rOd = dAtOd; gOd = gAtOd; bOd = cOd;
            }
        }

        prevCEv = cEv; prevCOd = cOd; cEv = nextCEv; cOd = nextCOd;
        prevVOd = vOd; vEv = nextVEv; vOd = nextVOd;

        Convert16(rEv, gEv, bEv, rOd, gOd, bOd,
                  enableCcm, useBt709, contrastQ8, brightOffset, srgbLut,
                  dstYRow + x, dstURow + (x >> 1), dstVRow + (x >> 1));
    }
}

static ISP_INLINE int16x8_t ApplyObLscGainNeon(
    uint16x8_t raw, uint16x8_t vBlack, int16x8_t gainX4, uint16x8_t vMask10)
{
    const int16x8_t scaled = ApplyGainQ8(vqsubq_u16(raw, vBlack), gainX4);
    return vminq_s16(scaled, vreinterpretq_s16_u16(vMask10));
}

static ISP_INLINE void Rgb10ToYuv8ScalarTail(
    int32_t r10, int32_t g10, int32_t b10,
    bool enableCcm, bool useBt709, int32_t contrastQ8, int32_t brightOffset,
    const uint8_t *srgbLut, uint8_t *outY, uint8_t *outU, uint8_t *outV)
{
    if (enableCcm) {
        const int32_t rr = KernelClamp10S16(KernelArithShiftRight32(1638 * r10 - 512 * g10 - 102 * b10 + 512, 10u));
        const int32_t gg = KernelClamp10S16(KernelArithShiftRight32(-184 * r10 + 1516 * g10 - 308 * b10 + 512, 10u));
        const int32_t bb = KernelClamp10S16(KernelArithShiftRight32( -41 * r10 - 430 * g10 + 1495 * b10 + 512, 10u));
        r10 = rr; g10 = gg; b10 = bb;
    }
    const int32_t r8 = (int32_t)srgbLut[r10];
    const int32_t g8 = (int32_t)srgbLut[g10];
    const int32_t b8 = (int32_t)srgbLut[b10];
    int32_t y, u, v;
    if (useBt709) {
        y = ((47 * r8 + 157 * g8 + 16 * b8 + 128) >> 8) + 16;
        u = KernelArithShiftRight32(-26 * r8 - 86 * g8 + 112 * b8 + 128, 8u) + 128;
        v = KernelArithShiftRight32(112 * r8 - 102 * g8 - 10 * b8 + 128, 8u) + 128;
    } else {
        y = ((66 * r8 + 129 * g8 + 25 * b8 + 128) >> 8) + 16;
        u = KernelArithShiftRight32(-38 * r8 - 74 * g8 + 112 * b8 + 128, 8u) + 128;
        v = KernelArithShiftRight32(112 * r8 - 94 * g8 - 18 * b8 + 128, 8u) + 128;
    }
    if (contrastQ8 != 256 || brightOffset != 0) {
        y = 126 + KernelArithShiftRight32((y - 126) * contrastQ8 + 128, 8u) + brightOffset;
    }
    *outY = KernelClampU8Range(y, 16, 235);
    *outU = KernelClampU8Range(u, 16, 240);
    *outV = KernelClampU8Range(v, 16, 240);
}

void SunxiIspDownscale3To2RowKernel(
    const uint16_t *rowEvenY, const uint16_t *rowOddY,
    const uint16_t *lscX,
    uint8_t *dstYRow, uint8_t *dstURow, uint8_t *dstVRow,
    uint32_t count, uint32_t orderBits, uint32_t shift, uint32_t blackLevel,
    uint32_t effR, uint32_t effG, uint32_t effB, uint32_t baseLscY,
    bool enableCcm, bool useBt709, int32_t contrastQ8, int32_t brightOffset,
    const uint8_t *srgbLut)
{
    const int16x8_t vNegShift = vdupq_n_s16((int16_t)(-(int32_t)(shift & 15u)));
    const uint16x8_t vMask10 = vdupq_n_u16(0x03FFu);
    const uint16x8_t vBlack = vdupq_n_u16((uint16_t)blackLevel);
    const int16x8_t vEffR = vdupq_n_s16((int16_t)(effR << 2));
    const int16x8_t vEffG = vdupq_n_s16((int16_t)(effG << 2));
    const int16x8_t vEffB = vdupq_n_s16((int16_t)(effB << 2));
    const uint16x8_t vBaseLscY = vdupq_n_u16((uint16_t)baseLscY);
    static const uint16_t kEvenLane[8] = {
        0xFFFFu, 0u, 0xFFFFu, 0u, 0xFFFFu, 0u, 0xFFFFu, 0u
    };
    const uint16x8_t vEvenLaneMask = vld1q_u16(kEvenLane);
    const uint32_t ord = orderBits & 3u;

    const uint32_t maxEff = SUNXI_ISP_NEON_MAX_GAIN_Q8(lscX != NULL);
    const uint32_t vectorEnd = (effR <= maxEff && effG <= maxEff && effB <= maxEff) ? count : 0u;
    uint32_t x = 0u;
    for (; x + 16u <= vectorEnd; x += 16u) {
        const uint32_t sx = (x >> 1) * 3u;
        const uint16x8x3_t rE = vld3q_u16(rowEvenY + sx);
        const uint16x8x3_t rO = vld3q_u16(rowOddY + sx);

        const uint16x8_t e0 = vandq_u16(vshlq_u16(rE.val[0], vNegShift), vMask10);
        const uint16x8_t e1 = vandq_u16(vshlq_u16(rE.val[1], vNegShift), vMask10);
        const uint16x8_t e2 = vandq_u16(vshlq_u16(rE.val[2], vNegShift), vMask10);
        const uint16x8_t o0 = vandq_u16(vshlq_u16(rO.val[0], vNegShift), vMask10);
        const uint16x8_t o1 = vandq_u16(vshlq_u16(rO.val[1], vNegShift), vMask10);
        const uint16x8_t o2 = vandq_u16(vshlq_u16(rO.val[2], vNegShift), vMask10);

        const uint16x8_t p00Ev = vbslq_u16(vEvenLaneMask, e0, e1);
        const uint16x8_t p01Ev = vbslq_u16(vEvenLaneMask, e1, e0);
        const uint16x8_t p10Ev = vbslq_u16(vEvenLaneMask, o0, o1);
        const uint16x8_t p11Ev = vbslq_u16(vEvenLaneMask, o1, o0);

        const uint16x8_t p00Od = vbslq_u16(vEvenLaneMask, e2, e1);
        const uint16x8_t p01Od = vbslq_u16(vEvenLaneMask, e1, e2);
        const uint16x8_t p10Od = vbslq_u16(vEvenLaneMask, o2, o1);
        const uint16x8_t p11Od = vbslq_u16(vEvenLaneMask, o1, o2);

        uint16x8_t rRawEv, gRawEv, bRawEv, rRawOd, gRawOd, bRawOd;
        if (ord == 0u) {
            bRawEv = p00Ev; gRawEv = vrhaddq_u16(p01Ev, p10Ev); rRawEv = p11Ev;
            bRawOd = p00Od; gRawOd = vrhaddq_u16(p01Od, p10Od); rRawOd = p11Od;
        } else if (ord == 1u) {
            gRawEv = vrhaddq_u16(p00Ev, p11Ev); bRawEv = p01Ev; rRawEv = p10Ev;
            gRawOd = vrhaddq_u16(p00Od, p11Od); bRawOd = p01Od; rRawOd = p10Od;
        } else if (ord == 2u) {
            gRawEv = vrhaddq_u16(p00Ev, p11Ev); rRawEv = p01Ev; bRawEv = p10Ev;
            gRawOd = vrhaddq_u16(p00Od, p11Od); rRawOd = p01Od; bRawOd = p10Od;
        } else {
            rRawEv = p00Ev; gRawEv = vrhaddq_u16(p01Ev, p10Ev); bRawEv = p11Ev;
            rRawOd = p00Od; gRawOd = vrhaddq_u16(p01Od, p10Od); bRawOd = p11Od;
        }

        int16x8_t gREv = vEffR, gGEv = vEffG, gBEv = vEffB;
        int16x8_t gROd = vEffR, gGOd = vEffG, gBOd = vEffB;
        if (lscX != NULL) {
            const uint16x8x2_t lPair = vld2q_u16(lscX + x);
            const uint16x8_t lscEv = vaddq_u16(lPair.val[0], vBaseLscY);
            const uint16x8_t lscOd = vaddq_u16(lPair.val[1], vBaseLscY);
            gREv = ScaleGainQ8(vEffR, lscEv);
            gGEv = ScaleGainQ8(vEffG, lscEv);
            gBEv = ScaleGainQ8(vEffB, lscEv);
            gROd = ScaleGainQ8(vEffR, lscOd);
            gGOd = ScaleGainQ8(vEffG, lscOd);
            gBOd = ScaleGainQ8(vEffB, lscOd);
        }

        const int16x8_t r10Ev = ApplyObLscGainNeon(rRawEv, vBlack, gREv, vMask10);
        const int16x8_t g10Ev = ApplyObLscGainNeon(gRawEv, vBlack, gGEv, vMask10);
        const int16x8_t b10Ev = ApplyObLscGainNeon(bRawEv, vBlack, gBEv, vMask10);
        const int16x8_t r10Od = ApplyObLscGainNeon(rRawOd, vBlack, gROd, vMask10);
        const int16x8_t g10Od = ApplyObLscGainNeon(gRawOd, vBlack, gGOd, vMask10);
        const int16x8_t b10Od = ApplyObLscGainNeon(bRawOd, vBlack, gBOd, vMask10);

        Convert16(r10Ev, g10Ev, b10Ev, r10Od, g10Od, b10Od,
                  enableCcm, useBt709, contrastQ8, brightOffset, srgbLut,
                  dstYRow + x, dstURow + (x >> 1), dstVRow + (x >> 1));
    }

    const uint32_t sh = shift & 15u;
    for (; x + 2u <= count; x += 2u) {
        uint8_t uPair[2], vPair[2];
        const uint32_t sxBase = (x >> 1) * 3u;
        for (uint32_t k = 0u; k < 2u; ++k) {
            const uint32_t sx0 = sxBase + k;
            const uint32_t sxEv = (sx0 & 1u) ? (sx0 + 1u) : sx0;
            const uint32_t sxOd = (sx0 & 1u) ? sx0 : (sx0 + 1u);
            const uint32_t p00 = ((uint32_t)rowEvenY[sxEv] >> sh) & 0x3FFu;
            const uint32_t p01 = ((uint32_t)rowEvenY[sxOd] >> sh) & 0x3FFu;
            const uint32_t p10 = ((uint32_t)rowOddY[sxEv] >> sh) & 0x3FFu;
            const uint32_t p11 = ((uint32_t)rowOddY[sxOd] >> sh) & 0x3FFu;
            uint32_t rRaw, gRaw, bRaw;
            if (ord == 0u)      { bRaw = p00; gRaw = (p01 + p10 + 1u) >> 1; rRaw = p11; }
            else if (ord == 1u) { gRaw = (p00 + p11 + 1u) >> 1; bRaw = p01; rRaw = p10; }
            else if (ord == 2u) { gRaw = (p00 + p11 + 1u) >> 1; rRaw = p01; bRaw = p10; }
            else                { rRaw = p00; gRaw = (p01 + p10 + 1u) >> 1; bRaw = p11; }

            const uint32_t rLin = (rRaw > blackLevel) ? (rRaw - blackLevel) : 0u;
            const uint32_t gLin = (gRaw > blackLevel) ? (gRaw - blackLevel) : 0u;
            const uint32_t bLin = (bRaw > blackLevel) ? (bRaw - blackLevel) : 0u;
            uint32_t gR = effR, gG = effG, gB = effB;
            if (lscX != NULL) {
                const uint32_t lsc = baseLscY + (uint32_t)lscX[x + k];
                gR = (effR * lsc + 128u) >> 8;
                gG = (effG * lsc + 128u) >> 8;
                gB = (effB * lsc + 128u) >> 8;
            }
            const uint32_t r10 = ((rLin * gR + 128u) >> 8);
            const uint32_t g10 = ((gLin * gG + 128u) >> 8);
            const uint32_t b10 = ((bLin * gB + 128u) >> 8);
            Rgb10ToYuv8ScalarTail(
                (int32_t)(r10 > 1023u ? 1023u : r10),
                (int32_t)(g10 > 1023u ? 1023u : g10),
                (int32_t)(b10 > 1023u ? 1023u : b10),
                enableCcm, useBt709, contrastQ8, brightOffset, srgbLut,
                &dstYRow[x + k], &uPair[k], &vPair[k]);
        }
        dstURow[x >> 1] = (uint8_t)(((uint32_t)uPair[0] + (uint32_t)uPair[1] + 1u) >> 1);
        dstVRow[x >> 1] = (uint8_t)(((uint32_t)vPair[0] + (uint32_t)vPair[1] + 1u) >> 1);
    }
}

void SunxiIspSharpenRowKernel(
    const uint8_t *yPrev, const uint8_t *yCur, const uint8_t *yNext,
    uint8_t *dstY, uint32_t count, uint32_t effSharpen, uint32_t coring)
{
    if (effSharpen == 0u) {
        for (uint32_t i = 0u; i < count; ++i) dstY[i] = yCur[i];
        return;
    }
    const int16x8_t vCoring = vdupq_n_s16((int16_t)coring);
    const int16x8_t vNegCoring = vdupq_n_s16(-(int16_t)coring);
    const int16x8_t vMaxDet = vdupq_n_s16(48);
    const int16x8_t vMinDet = vdupq_n_s16(-48);
    const int16x8_t vLo = vdupq_n_s16(16);
    const int16x8_t vHi = vdupq_n_s16(235);
    const int16_t sGain = (int16_t)(effSharpen > 512u ? 512u : effSharpen);

    uint32_t i = 0u;
    for (; i + 8u <= count; i += 8u) {
        const uint16x8_t vertical = vaddl_u8(vld1_u8(yPrev + i), vld1_u8(yNext + i));
        const uint16x8_t horizontal = vaddl_u8(vld1_u8(yCur + i - 1), vld1_u8(yCur + i + 1));
        const int16x8_t blur = vreinterpretq_s16_u16(vrshrq_n_u16(vaddq_u16(vertical, horizontal), 2));
        const int16x8_t cur = vreinterpretq_s16_u16(vmovl_u8(vld1_u8(yCur + i)));
        const int16x8_t diff = vsubq_s16(cur, blur);
        const int16x8_t core = vmaxq_s16(vNegCoring, vminq_s16(diff, vCoring));
        const int16x8_t det = vmaxq_s16(vMinDet, vminq_s16(vsubq_s16(diff, core), vMaxDet));
        const int16x8_t y = vsraq_n_s16(cur, vmulq_n_s16(det, sGain), 7);
        vst1_u8(dstY + i, vqmovun_s16(vmaxq_s16(vLo, vminq_s16(vHi, y))));
    }

    for (; i < count; ++i) {
        const int32_t idx = (int32_t)i;
        const int32_t blur = ((int32_t)yPrev[idx] + (int32_t)yNext[idx] +
                              (int32_t)yCur[idx - 1] + (int32_t)yCur[idx + 1] + 2) >> 2;
        const int32_t diff = (int32_t)yCur[idx] - blur;
        int32_t det = 0;
        if (diff > (int32_t)coring) {
            det = diff - (int32_t)coring;
            if (det > 48) det = 48;
        } else if (diff < -(int32_t)coring) {
            det = diff + (int32_t)coring;
            if (det < -48) det = -48;
        }
        const int32_t delta = KernelArithShiftRight32(det * (int32_t)sGain, 7u);
        dstY[idx] = KernelClampU8Range((int32_t)yCur[idx] + delta, 16, 235);
    }
}

static ISP_INLINE uint8x8_t Chroma8(const uint8_t *a, const uint8_t *b, int16_t gain, int32_t satQ8)
{
    const uint8x8_t center = vrhadd_u8(vld1_u8(a), vld1_u8(b));
    int16x8_t c = vreinterpretq_s16_u16(vmovl_u8(center));
    if (gain) {
        const uint8x8_t left = vrhadd_u8(vld1_u8(a - 1), vld1_u8(b - 1));
        const uint8x8_t right = vrhadd_u8(vld1_u8(a + 1), vld1_u8(b + 1));
        /* floor((left + 2*center + right + 2) / 4) exactly. */
        const uint8x8_t smooth = vrhadd_u8(vhadd_u8(left, right), center);
        const int16x8_t delta = vreinterpretq_s16_u16(vsubl_u8(smooth, center));
        c = vrsraq_n_s16(c, vmulq_n_s16(delta, gain), 8);
    }
    if (satQ8 != 256) {
        const int16x8_t mid = vdupq_n_s16(128);
        const int16x8_t d = vshlq_n_s16(vsubq_s16(c, mid), 2);
        c = vaddq_s16(mid, vqrdmulhq_s16(d, vdupq_n_s16((int16_t)(satQ8 * 32))));
        c = vmaxq_s16(vdupq_n_s16(16), vminq_s16(vdupq_n_s16(240), c));
    }
    return vqmovun_s16(c);
}

static ISP_INLINE uint8_t ChromaTail(const uint8_t *a, const uint8_t *b, int16_t gain, int32_t satQ8)
{
    int32_t c = (a[0] + b[0] + 1) >> 1;
    if (gain) {
        const int32_t left = (a[-1] + b[-1] + 1) >> 1, right = (a[1] + b[1] + 1) >> 1;
        const int32_t smooth = (left + 2 * c + right + 2) >> 2;
        c += KernelArithShiftRight32((smooth - c) * gain + 128, 8u);
    }
    return KernelClampU8Range(128 + KernelArithShiftRight32((c - 128) * satQ8 + 128, 8u), 16, 240);
}

void SunxiIspChromaRowKernel(
    const uint8_t *uRow0, const uint8_t *uRow1,
    const uint8_t *vRow0, const uint8_t *vRow1,
    uint8_t *dstUv, uint32_t chromaCount, uint32_t effChroma, int32_t satQ8)
{
    const int16_t gain = (int16_t)(effChroma > 256u ? 256u : effChroma);
    uint32_t i = 0u;
    for (; i + 8u <= chromaCount; i += 8u) {
        StoreInterleavedU8(dstUv + (i << 1), Chroma8(uRow0 + i, uRow1 + i, gain, satQ8),
                           Chroma8(vRow0 + i, vRow1 + i, gain, satQ8));
    }
    for (; i < chromaCount; ++i) {
        dstUv[i << 1] = ChromaTail(uRow0 + i, uRow1 + i, gain, satQ8);
        dstUv[(i << 1) + 1u] = ChromaTail(vRow0 + i, vRow1 + i, gain, satQ8);
    }
}

#else

bool SunxiIspHasNeon(void)
{
    return false;
}

void SunxiIspDemosaicRowKernel(
    const int16_t *rM2, const int16_t *rM1, const int16_t *r0,
    const int16_t *rP1, const int16_t *rP2,
    uint8_t *dstYRow, uint8_t *dstURow, uint8_t *dstVRow,
    uint32_t count, bool isRedRow, bool firstIsGreen,
    bool enableCcm, bool useBt709, int32_t contrastQ8, int32_t brightOffset,
    const uint8_t *srgbLut)
{
    for (uint32_t x = 0u; x < count; x += 2u) {
        uint8_t uPair[2], vPair[2];
        for (uint32_t k = 0u; k < 2u; ++k) {
            const int32_t i = (int32_t)(x + k);
            const int32_t c  = r0[i];
            const int32_t n  = rM1[i],     s  = rP1[i];
            const int32_t w  = r0[i - 1],  e  = r0[i + 1];
            const int32_t nw = rM1[i - 1], ne = rM1[i + 1];
            const int32_t sw = rP1[i - 1], se = rP1[i + 1];
            const int32_t n2 = rM2[i],     s2 = rP2[i];
            const int32_t w2 = r0[i - 2],  e2 = r0[i + 2];

            const bool isG = ((k == 0u) == firstIsGreen);
            int32_t r10, g10, b10;
            if (!isG) {
                const int32_t gVal = KernelClamp10S16(
                    KernelArithShiftRight32(4 * c + 2 * (n + s + w + e) - (n2 + s2 + w2 + e2) + 4, 3u));
                const int32_t dVal = KernelClamp10S16(
                    KernelArithShiftRight32(12 * c + 4 * (nw + ne + sw + se) - 3 * (n2 + s2 + w2 + e2) + 8, 4u));
                if (isRedRow) { r10 = c; g10 = gVal; b10 = dVal; }
                else          { r10 = dVal; g10 = gVal; b10 = c; }
            } else {
                const int32_t diag = nw + ne + sw + se;
                const int32_t hVal = KernelClamp10S16(
                    KernelArithShiftRight32(10 * c + 8 * (w + e) - 2 * (diag + w2 + e2) + (n2 + s2) + 8, 4u));
                const int32_t vVal = KernelClamp10S16(
                    KernelArithShiftRight32(10 * c + 8 * (n + s) - 2 * (diag + n2 + s2) + (w2 + e2) + 8, 4u));
                if (isRedRow) { r10 = hVal; g10 = c; b10 = vVal; }
                else          { r10 = vVal; g10 = c; b10 = hVal; }
            }

            if (enableCcm) {
                const int32_t rr = KernelClamp10S16(KernelArithShiftRight32(1638 * r10 - 512 * g10 - 102 * b10 + 512, 10u));
                const int32_t gg = KernelClamp10S16(KernelArithShiftRight32(-184 * r10 + 1516 * g10 - 308 * b10 + 512, 10u));
                const int32_t bb = KernelClamp10S16(KernelArithShiftRight32( -41 * r10 - 430 * g10 + 1495 * b10 + 512, 10u));
                r10 = rr; g10 = gg; b10 = bb;
            }

            const int32_t r8 = (int32_t)srgbLut[r10];
            const int32_t g8 = (int32_t)srgbLut[g10];
            const int32_t b8 = (int32_t)srgbLut[b10];

            int32_t y, u, v;
            if (useBt709) {
                y = ((47 * r8 + 157 * g8 + 16 * b8 + 128) >> 8) + 16;
                u = KernelArithShiftRight32(-26 * r8 - 86 * g8 + 112 * b8 + 128, 8u) + 128;
                v = KernelArithShiftRight32(112 * r8 - 102 * g8 - 10 * b8 + 128, 8u) + 128;
            } else {
                y = ((66 * r8 + 129 * g8 + 25 * b8 + 128) >> 8) + 16;
                u = KernelArithShiftRight32(-38 * r8 - 74 * g8 + 112 * b8 + 128, 8u) + 128;
                v = KernelArithShiftRight32(112 * r8 - 94 * g8 - 18 * b8 + 128, 8u) + 128;
            }
            if (contrastQ8 != 256 || brightOffset != 0) {
                y = 126 + KernelArithShiftRight32((y - 126) * contrastQ8 + 128, 8u) + brightOffset;
            }
            dstYRow[i] = KernelClampU8Range(y, 16, 235);
            uPair[k]   = KernelClampU8Range(u, 16, 240);
            vPair[k]   = KernelClampU8Range(v, 16, 240);
        }
        dstURow[x >> 1] = (uint8_t)(((uint32_t)uPair[0] + (uint32_t)uPair[1] + 1u) >> 1);
        dstVRow[x >> 1] = (uint8_t)(((uint32_t)vPair[0] + (uint32_t)vPair[1] + 1u) >> 1);
    }
}

void SunxiIspSharpenRowKernel(
    const uint8_t *yPrev, const uint8_t *yCur, const uint8_t *yNext,
    uint8_t *dstY, uint32_t count, uint32_t effSharpen, uint32_t coring)
{
    if (effSharpen == 0u) {
        for (uint32_t i = 0u; i < count; ++i) dstY[i] = yCur[i];
        return;
    }
    const int32_t sGain = (int32_t)(effSharpen > 512u ? 512u : effSharpen);
    for (uint32_t i = 0u; i < count; ++i) {
        const int32_t idx = (int32_t)i;
        const int32_t blur = ((int32_t)yPrev[idx] + (int32_t)yNext[idx] +
                              (int32_t)yCur[idx - 1] + (int32_t)yCur[idx + 1] + 2) >> 2;
        const int32_t diff = (int32_t)yCur[idx] - blur;
        int32_t det = 0;
        if (diff > (int32_t)coring) {
            det = diff - (int32_t)coring;
            if (det > 48) det = 48;
        } else if (diff < -(int32_t)coring) {
            det = diff + (int32_t)coring;
            if (det < -48) det = -48;
        }
        const int32_t delta = KernelArithShiftRight32(det * sGain, 7u);
        dstY[idx] = KernelClampU8Range((int32_t)yCur[idx] + delta, 16, 235);
    }
}

void SunxiIspDownscale3To2RowKernel(
    const uint16_t *rowEvenY, const uint16_t *rowOddY,
    const uint16_t *lscX,
    uint8_t *dstYRow, uint8_t *dstURow, uint8_t *dstVRow,
    uint32_t count, uint32_t orderBits, uint32_t shift, uint32_t blackLevel,
    uint32_t effR, uint32_t effG, uint32_t effB, uint32_t baseLscY,
    bool enableCcm, bool useBt709, int32_t contrastQ8, int32_t brightOffset,
    const uint8_t *srgbLut)
{
    const uint32_t ord = orderBits & 3u;
    const uint32_t sh = shift & 15u;
    for (uint32_t x = 0u; x + 2u <= count; x += 2u) {
        uint8_t uPair[2], vPair[2];
        const uint32_t sxBase = (x >> 1) * 3u;
        for (uint32_t k = 0u; k < 2u; ++k) {
            const uint32_t sx0 = sxBase + k;
            const uint32_t sxEv = (sx0 & 1u) ? (sx0 + 1u) : sx0;
            const uint32_t sxOd = (sx0 & 1u) ? sx0 : (sx0 + 1u);
            const uint32_t p00 = ((uint32_t)rowEvenY[sxEv] >> sh) & 0x3FFu;
            const uint32_t p01 = ((uint32_t)rowEvenY[sxOd] >> sh) & 0x3FFu;
            const uint32_t p10 = ((uint32_t)rowOddY[sxEv] >> sh) & 0x3FFu;
            const uint32_t p11 = ((uint32_t)rowOddY[sxOd] >> sh) & 0x3FFu;
            uint32_t rRaw, gRaw, bRaw;
            if (ord == 0u)      { bRaw = p00; gRaw = (p01 + p10 + 1u) >> 1; rRaw = p11; }
            else if (ord == 1u) { gRaw = (p00 + p11 + 1u) >> 1; bRaw = p01; rRaw = p10; }
            else if (ord == 2u) { gRaw = (p00 + p11 + 1u) >> 1; rRaw = p01; bRaw = p10; }
            else                { rRaw = p00; gRaw = (p01 + p10 + 1u) >> 1; bRaw = p11; }

            const uint32_t rLin = (rRaw > blackLevel) ? (rRaw - blackLevel) : 0u;
            const uint32_t gLin = (gRaw > blackLevel) ? (gRaw - blackLevel) : 0u;
            const uint32_t bLin = (bRaw > blackLevel) ? (bRaw - blackLevel) : 0u;
            uint32_t gR = effR, gG = effG, gB = effB;
            if (lscX != NULL) {
                const uint32_t lsc = baseLscY + (uint32_t)lscX[x + k];
                gR = (effR * lsc + 128u) >> 8;
                gG = (effG * lsc + 128u) >> 8;
                gB = (effB * lsc + 128u) >> 8;
            }
            const uint32_t r10u = (rLin * gR + 128u) >> 8;
            const uint32_t g10u = (gLin * gG + 128u) >> 8;
            const uint32_t b10u = (bLin * gB + 128u) >> 8;
            int32_t r10 = (int32_t)(r10u > 1023u ? 1023u : r10u);
            int32_t g10 = (int32_t)(g10u > 1023u ? 1023u : g10u);
            int32_t b10 = (int32_t)(b10u > 1023u ? 1023u : b10u);

            if (enableCcm) {
                const int32_t rr = KernelClamp10S16(KernelArithShiftRight32(1638 * r10 - 512 * g10 - 102 * b10 + 512, 10u));
                const int32_t gg = KernelClamp10S16(KernelArithShiftRight32(-184 * r10 + 1516 * g10 - 308 * b10 + 512, 10u));
                const int32_t bb = KernelClamp10S16(KernelArithShiftRight32( -41 * r10 - 430 * g10 + 1495 * b10 + 512, 10u));
                r10 = rr; g10 = gg; b10 = bb;
            }
            const int32_t r8 = (int32_t)srgbLut[r10];
            const int32_t g8 = (int32_t)srgbLut[g10];
            const int32_t b8 = (int32_t)srgbLut[b10];
            int32_t y, u, v;
            if (useBt709) {
                y = ((47 * r8 + 157 * g8 + 16 * b8 + 128) >> 8) + 16;
                u = KernelArithShiftRight32(-26 * r8 - 86 * g8 + 112 * b8 + 128, 8u) + 128;
                v = KernelArithShiftRight32(112 * r8 - 102 * g8 - 10 * b8 + 128, 8u) + 128;
            } else {
                y = ((66 * r8 + 129 * g8 + 25 * b8 + 128) >> 8) + 16;
                u = KernelArithShiftRight32(-38 * r8 - 74 * g8 + 112 * b8 + 128, 8u) + 128;
                v = KernelArithShiftRight32(112 * r8 - 94 * g8 - 18 * b8 + 128, 8u) + 128;
            }
            if (contrastQ8 != 256 || brightOffset != 0) {
                y = 126 + KernelArithShiftRight32((y - 126) * contrastQ8 + 128, 8u) + brightOffset;
            }
            dstYRow[x + k] = KernelClampU8Range(y, 16, 235);
            uPair[k]       = KernelClampU8Range(u, 16, 240);
            vPair[k]       = KernelClampU8Range(v, 16, 240);
        }
        dstURow[x >> 1] = (uint8_t)(((uint32_t)uPair[0] + (uint32_t)uPair[1] + 1u) >> 1);
        dstVRow[x >> 1] = (uint8_t)(((uint32_t)vPair[0] + (uint32_t)vPair[1] + 1u) >> 1);
    }
}

void SunxiIspChromaRowKernel(
    const uint8_t *uRow0, const uint8_t *uRow1,
    const uint8_t *vRow0, const uint8_t *vRow1,
    uint8_t *dstUv, uint32_t chromaCount, uint32_t effChroma, int32_t satQ8)
{
    uint8_t uAvg[144], vAvg[144];
    const uint32_t total = chromaCount + 2u;
    for (uint32_t k = 0u; k < total; ++k) {
        const int32_t idx = (int32_t)k;
        uAvg[idx] = (uint8_t)(((uint32_t)uRow0[idx - 1] + (uint32_t)uRow1[idx - 1] + 1u) >> 1);
        vAvg[idx] = (uint8_t)(((uint32_t)vRow0[idx - 1] + (uint32_t)vRow1[idx - 1] + 1u) >> 1);
    }
    const int32_t cGain = (int32_t)(effChroma > 256u ? 256u : effChroma);
    for (uint32_t i = 0u; i < chromaCount; ++i) {
        int32_t u = (int32_t)uAvg[i + 1u];
        int32_t v = (int32_t)vAvg[i + 1u];
        if (cGain > 0) {
            const int32_t uFilt = ((int32_t)uAvg[i] + 2 * u + (int32_t)uAvg[i + 2u] + 2) >> 2;
            const int32_t vFilt = ((int32_t)vAvg[i] + 2 * v + (int32_t)vAvg[i + 2u] + 2) >> 2;
            u += KernelArithShiftRight32((uFilt - u) * cGain + 128, 8u);
            v += KernelArithShiftRight32((vFilt - v) * cGain + 128, 8u);
        }
        if (satQ8 != 256) {
            u = 128 + KernelArithShiftRight32((u - 128) * satQ8 + 128, 8u);
            v = 128 + KernelArithShiftRight32((v - 128) * satQ8 + 128, 8u);
        }
        dstUv[i << 1]        = KernelClampU8Range(u, 16, 240);
        dstUv[(i << 1) + 1u] = KernelClampU8Range(v, 16, 240);
    }
}

#endif

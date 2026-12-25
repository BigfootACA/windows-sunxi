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
    const uint16x8_t vTwo = vdupq_n_u16(2u);
    uint16_t effArr[8];
    effArr[0] = (uint16_t)effEven; effArr[1] = (uint16_t)effOdd;
    effArr[2] = (uint16_t)effEven; effArr[3] = (uint16_t)effOdd;
    effArr[4] = (uint16_t)effEven; effArr[5] = (uint16_t)effOdd;
    effArr[6] = (uint16_t)effEven; effArr[7] = (uint16_t)effOdd;
    const uint16x8_t vEff = vld1q_u16(effArr);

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
            const uint16x8_t thresh = vaddq_u16(
                vThreshBase,
                vaddq_u16(vshrq_n_u16(diffN, 1), vshrq_n_u16(maxN, 3)));

            const uint16x8_t isHot = vcgtq_u16(val, vaddq_u16(maxN, thresh));
            const uint16x8_t isDead = vcltq_u16(vaddq_u16(val, thresh), minN);
            const uint16x8_t isDef = vorrq_u16(isHot, isDead);
            const uint16x8_t sumN = vaddq_u16(vaddq_u16(n0, n1), vaddq_u16(n2, n3));
            const uint16x8_t avgN = vshrq_n_u16(vaddq_u16(sumN, vTwo), 2);
            val = vbslq_u16(isDef, avgN, val);
        }
        prevVal = curVal;
        curVal = nextVal;

        val = vqsubq_u16(val, vBlack);

        uint16x8_t vGain = vEff;
        if (lscX != NULL) {
            const uint16x8_t vLsc = vaddq_u16(vld1q_u16(lscX + i), vBaseLscY);
            const uint16x4_t gLo = vqrshrn_n_u32(
                vmull_u16(vget_low_u16(vEff), vget_low_u16(vLsc)), 8);
            const uint16x4_t gHi = vqrshrn_n_u32(
                vmull_u16(vget_high_u16(vEff), vget_high_u16(vLsc)), 8);
            vGain = vcombine_u16(gLo, gHi);
        }

        const uint16x4_t oLo = vqrshrn_n_u32(
            vmull_u16(vget_low_u16(val), vget_low_u16(vGain)), 8);
        const uint16x4_t oHi = vqrshrn_n_u32(
            vmull_u16(vget_high_u16(val), vget_high_u16(vGain)), 8);
        const uint16x8_t vOut = vminq_u16(vcombine_u16(oLo, oHi), vMask10);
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

static ISP_INLINE int16x8_t FilterGAtRb(
    int16x8_t c, int16x8_t n, int16x8_t s, int16x8_t w, int16x8_t e,
    int16x8_t n2, int16x8_t s2, int16x8_t w2, int16x8_t e2)
{
    const int16x8_t cross1 = vaddq_s16(vaddq_s16(n, s), vaddq_s16(w, e));
    const int16x8_t cross2 = vaddq_s16(vaddq_s16(n2, s2), vaddq_s16(w2, e2));
    int16x8_t acc = vaddq_s16(vshlq_n_s16(c, 2), vshlq_n_s16(cross1, 1));
    acc = vsubq_s16(acc, cross2);
    return Clamp10Vec(vshrq_n_s16(vaddq_s16(acc, vdupq_n_s16(4)), 3));
}

static ISP_INLINE int16x8_t FilterDiag(
    int16x8_t c, int16x8_t nw, int16x8_t ne, int16x8_t sw, int16x8_t se,
    int16x8_t n2, int16x8_t s2, int16x8_t w2, int16x8_t e2)
{
    const int16x8_t diag = vaddq_s16(vaddq_s16(nw, ne), vaddq_s16(sw, se));
    const int16x8_t cross2 = vaddq_s16(vaddq_s16(n2, s2), vaddq_s16(w2, e2));
    int16x8_t acc = vaddq_s16(vmulq_n_s16(c, 12), vshlq_n_s16(diag, 2));
    acc = vsubq_s16(acc, vmulq_n_s16(cross2, 3));
    return Clamp10Vec(vshrq_n_s16(vaddq_s16(acc, vdupq_n_s16(8)), 4));
}

static ISP_INLINE int16x8_t FilterHorizAtG(
    int16x8_t c, int16x8_t w, int16x8_t e,
    int16x8_t nw, int16x8_t ne, int16x8_t sw, int16x8_t se,
    int16x8_t n2, int16x8_t s2, int16x8_t w2, int16x8_t e2)
{
    const int16x8_t diag = vaddq_s16(vaddq_s16(nw, ne), vaddq_s16(sw, se));
    const int16x8_t h2 = vaddq_s16(w2, e2);
    const int16x8_t v2 = vaddq_s16(n2, s2);
    int16x8_t acc = vaddq_s16(vmulq_n_s16(c, 10), vshlq_n_s16(vaddq_s16(w, e), 3));
    acc = vsubq_s16(acc, vshlq_n_s16(vaddq_s16(diag, h2), 1));
    acc = vaddq_s16(acc, v2);
    return Clamp10Vec(vshrq_n_s16(vaddq_s16(acc, vdupq_n_s16(8)), 4));
}

static ISP_INLINE int16x8_t FilterVertAtG(
    int16x8_t c, int16x8_t n, int16x8_t s,
    int16x8_t nw, int16x8_t ne, int16x8_t sw, int16x8_t se,
    int16x8_t n2, int16x8_t s2, int16x8_t w2, int16x8_t e2)
{
    const int16x8_t diag = vaddq_s16(vaddq_s16(nw, ne), vaddq_s16(sw, se));
    const int16x8_t h2 = vaddq_s16(w2, e2);
    const int16x8_t v2 = vaddq_s16(n2, s2);
    int16x8_t acc = vaddq_s16(vmulq_n_s16(c, 10), vshlq_n_s16(vaddq_s16(n, s), 3));
    acc = vsubq_s16(acc, vshlq_n_s16(vaddq_s16(diag, v2), 1));
    acc = vaddq_s16(acc, h2);
    return Clamp10Vec(vshrq_n_s16(vaddq_s16(acc, vdupq_n_s16(8)), 4));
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

static ISP_INLINE int16x8_t LookupSrgb8Neon(int16x8_t idxVec, const uint8_t *lut)
{
    const uint64_t packed =
        ((uint64_t)lut[(uint16_t)vgetq_lane_s16(idxVec, 0)]) |
        ((uint64_t)lut[(uint16_t)vgetq_lane_s16(idxVec, 1)] << 8) |
        ((uint64_t)lut[(uint16_t)vgetq_lane_s16(idxVec, 2)] << 16) |
        ((uint64_t)lut[(uint16_t)vgetq_lane_s16(idxVec, 3)] << 24) |
        ((uint64_t)lut[(uint16_t)vgetq_lane_s16(idxVec, 4)] << 32) |
        ((uint64_t)lut[(uint16_t)vgetq_lane_s16(idxVec, 5)] << 40) |
        ((uint64_t)lut[(uint16_t)vgetq_lane_s16(idxVec, 6)] << 48) |
        ((uint64_t)lut[(uint16_t)vgetq_lane_s16(idxVec, 7)] << 56);
    return vreinterpretq_s16_u16(vmovl_u8(vcreate_u8(packed)));
}

static ISP_INLINE void Rgb10ToYuv8Vec(
    int16x8_t r10, int16x8_t g10, int16x8_t b10,
    bool enableCcm, bool useBt709, int32_t contrastQ8, int32_t brightOffset,
    const uint8_t *srgbLut,
    uint8x8_t *outY, uint8x8_t *outU, uint8x8_t *outV)
{
    if (enableCcm) {
        const int16x8_t rr = CcmDotVec(r10, g10, b10, 1638, -512, -102);
        const int16x8_t gg = CcmDotVec(r10, g10, b10, -184, 1516, -308);
        const int16x8_t bb = CcmDotVec(r10, g10, b10,  -41, -430, 1495);
        r10 = rr; g10 = gg; b10 = bb;
    }

    const int16x8_t r8 = LookupSrgb8Neon(r10, srgbLut);
    const int16x8_t g8 = LookupSrgb8Neon(g10, srgbLut);
    const int16x8_t b8 = LookupSrgb8Neon(b10, srgbLut);

    int16x8_t y16, u16, v16;
    const uint16x8_t ru = vreinterpretq_u16_s16(r8);
    const uint16x8_t gu = vreinterpretq_u16_s16(g8);
    const uint16x8_t bu = vreinterpretq_u16_s16(b8);
    if (useBt709) {
        uint16x8_t yAcc = vmlaq_n_u16(vmulq_n_u16(ru, 47u), gu, 157u);
        yAcc = vmlaq_n_u16(yAcc, bu, 16u);
        y16 = vreinterpretq_s16_u16(
            vaddq_u16(vshrq_n_u16(vaddq_u16(yAcc, vdupq_n_u16(128u)), 8), vdupq_n_u16(16u)));

        int16x8_t uAcc = vmlaq_n_s16(vmulq_n_s16(r8, -26), g8, -86);
        uAcc = vmlaq_n_s16(uAcc, b8, 112);
        u16 = vaddq_s16(vshrq_n_s16(vaddq_s16(uAcc, vdupq_n_s16(128)), 8), vdupq_n_s16(128));

        int16x8_t vAcc = vmlaq_n_s16(vmulq_n_s16(r8, 112), g8, -102);
        vAcc = vmlaq_n_s16(vAcc, b8, -10);
        v16 = vaddq_s16(vshrq_n_s16(vaddq_s16(vAcc, vdupq_n_s16(128)), 8), vdupq_n_s16(128));
    } else {
        uint16x8_t yAcc = vmlaq_n_u16(vmulq_n_u16(ru, 66u), gu, 129u);
        yAcc = vmlaq_n_u16(yAcc, bu, 25u);
        y16 = vreinterpretq_s16_u16(
            vaddq_u16(vshrq_n_u16(vaddq_u16(yAcc, vdupq_n_u16(128u)), 8), vdupq_n_u16(16u)));

        int16x8_t uAcc = vmlaq_n_s16(vmulq_n_s16(r8, -38), g8, -74);
        uAcc = vmlaq_n_s16(uAcc, b8, 112);
        u16 = vaddq_s16(vshrq_n_s16(vaddq_s16(uAcc, vdupq_n_s16(128)), 8), vdupq_n_s16(128));

        int16x8_t vAcc = vmlaq_n_s16(vmulq_n_s16(r8, 112), g8, -94);
        vAcc = vmlaq_n_s16(vAcc, b8, -18);
        v16 = vaddq_s16(vshrq_n_s16(vaddq_s16(vAcc, vdupq_n_s16(128)), 8), vdupq_n_s16(128));
    }

    if (contrastQ8 != 256 || brightOffset != 0) {
        const int16x8_t d = vsubq_s16(y16, vdupq_n_s16(126));
        const int32x4_t lo = vmull_n_s16(vget_low_s16(d), (int16_t)contrastQ8);
        const int32x4_t hi = vmull_n_s16(vget_high_s16(d), (int16_t)contrastQ8);
        const int16x8_t scaled = vcombine_s16(vqrshrn_n_s32(lo, 8), vqrshrn_n_s32(hi, 8));
        y16 = vaddq_s16(scaled, vdupq_n_s16((int16_t)(126 + brightOffset)));
    }

    *outY = vqmovun_s16(vmaxq_s16(vdupq_n_s16(16), vminq_s16(vdupq_n_s16(235), y16)));
    *outU = vqmovun_s16(vmaxq_s16(vdupq_n_s16(16), vminq_s16(vdupq_n_s16(240), u16)));
    *outV = vqmovun_s16(vmaxq_s16(vdupq_n_s16(16), vminq_s16(vdupq_n_s16(240), v16)));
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
    int16x8_t prevNOd = vsetq_lane_s16(rM1[-1], vZero, 7);
    int16x8_t prevSOd = vsetq_lane_s16(rP1[-1], vZero, 7);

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
        const int16x8_t nwEv = vextq_s16(prevNOd, nOd, 7);
        const int16x8_t neOd = vextq_s16(nEv, nextNEv, 1);
        const int16x8_t swEv = vextq_s16(prevSOd, sOd, 7);
        const int16x8_t seOd = vextq_s16(sEv, nextSEv, 1);

        int16x8_t n2Ev, n2Od, s2Ev, s2Od;
        LoadEvOd(rM2 + x, &n2Ev, &n2Od);
        LoadEvOd(rP2 + x, &s2Ev, &s2Od);

        int16x8_t rEv, gEv, bEv, rOd, gOd, bOd;
        if (!firstIsGreen) {
            const int16x8_t gAtEv = FilterGAtRb(cEv, nEv, sEv, wEv, cOd, n2Ev, s2Ev, w2Ev, eOd);
            const int16x8_t dAtEv = FilterDiag(cEv, nwEv, nOd, swEv, sOd, n2Ev, s2Ev, w2Ev, eOd);
            const int16x8_t hAtOd = FilterHorizAtG(cOd, cEv, eOd, nEv, neOd, sEv, seOd, n2Od, s2Od, wEv, e2Od);
            const int16x8_t vAtOd = FilterVertAtG(cOd, nOd, sOd, nEv, neOd, sEv, seOd, n2Od, s2Od, wEv, e2Od);
            if (isRedRow) {
                rEv = cEv;   gEv = gAtEv; bEv = dAtEv;
                rOd = hAtOd; gOd = cOd;   bOd = vAtOd;
            } else {
                rEv = dAtEv; gEv = gAtEv; bEv = cEv;
                rOd = vAtOd; gOd = cOd;   bOd = hAtOd;
            }
        } else {
            const int16x8_t hAtEv = FilterHorizAtG(cEv, wEv, cOd, nwEv, nOd, swEv, sOd, n2Ev, s2Ev, w2Ev, eOd);
            const int16x8_t vAtEv = FilterVertAtG(cEv, nEv, sEv, nwEv, nOd, swEv, sOd, n2Ev, s2Ev, w2Ev, eOd);
            const int16x8_t gAtOd = FilterGAtRb(cOd, nOd, sOd, cEv, eOd, n2Od, s2Od, wEv, e2Od);
            const int16x8_t dAtOd = FilterDiag(cOd, nEv, neOd, sEv, seOd, n2Od, s2Od, wEv, e2Od);
            if (isRedRow) {
                rEv = hAtEv; gEv = cEv;   bEv = vAtEv;
                rOd = cOd;   gOd = gAtOd; bOd = dAtOd;
            } else {
                rEv = vAtEv; gEv = cEv;   bEv = hAtEv;
                rOd = dAtOd; gOd = gAtOd; bOd = cOd;
            }
        }

        prevCEv = cEv; prevCOd = cOd; cEv = nextCEv; cOd = nextCOd;
        prevNOd = nOd; nEv = nextNEv; nOd = nextNOd;
        prevSOd = sOd; sEv = nextSEv; sOd = nextSOd;

        uint8x8_t yEv, uEv, vEv, yOd, uOd, vOd;
        Rgb10ToYuv8Vec(rEv, gEv, bEv, enableCcm, useBt709, contrastQ8, brightOffset, srgbLut, &yEv, &uEv, &vEv);
        Rgb10ToYuv8Vec(rOd, gOd, bOd, enableCcm, useBt709, contrastQ8, brightOffset, srgbLut, &yOd, &uOd, &vOd);

        StoreInterleavedU8(dstYRow + x, yEv, yOd);
        vst1_u8(dstURow + (x >> 1), vrhadd_u8(uEv, uOd));
        vst1_u8(dstVRow + (x >> 1), vrhadd_u8(vEv, vOd));
    }
}

static ISP_INLINE int16x8_t ApplyObLscGainNeon(
    uint16x8_t raw, uint16x8_t vBlack, uint16x8_t vGain, uint16x8_t vMask10)
{
    const uint16x8_t lin = vqsubq_u16(raw, vBlack);
    const uint16x4_t lo = vqrshrn_n_u32(vmull_u16(vget_low_u16(lin), vget_low_u16(vGain)), 8);
    const uint16x4_t hi = vqrshrn_n_u32(vmull_u16(vget_high_u16(lin), vget_high_u16(vGain)), 8);
    return vreinterpretq_s16_u16(vminq_u16(vcombine_u16(lo, hi), vMask10));
}

static ISP_INLINE uint16x8_t ScaleEffLscNeon(uint16x8_t vEff, uint16x8_t vLsc)
{
    const uint16x4_t lo = vqrshrn_n_u32(vmull_u16(vget_low_u16(vEff), vget_low_u16(vLsc)), 8);
    const uint16x4_t hi = vqrshrn_n_u32(vmull_u16(vget_high_u16(vEff), vget_high_u16(vLsc)), 8);
    return vcombine_u16(lo, hi);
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
    const uint16x8_t vEffR = vdupq_n_u16((uint16_t)effR);
    const uint16x8_t vEffG = vdupq_n_u16((uint16_t)effG);
    const uint16x8_t vEffB = vdupq_n_u16((uint16_t)effB);
    const uint16x8_t vBaseLscY = vdupq_n_u16((uint16_t)baseLscY);
    static const uint16_t kEvenLane[8] = {
        0xFFFFu, 0u, 0xFFFFu, 0u, 0xFFFFu, 0u, 0xFFFFu, 0u
    };
    const uint16x8_t vEvenLaneMask = vld1q_u16(kEvenLane);
    const uint32_t ord = orderBits & 3u;

    uint32_t x = 0u;
    for (; x + 16u <= count; x += 16u) {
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

        uint16x8_t gREv = vEffR, gGEv = vEffG, gBEv = vEffB;
        uint16x8_t gROd = vEffR, gGOd = vEffG, gBOd = vEffB;
        if (lscX != NULL) {
            const uint16x8x2_t lPair = vld2q_u16(lscX + x);
            const uint16x8_t lscEv = vaddq_u16(lPair.val[0], vBaseLscY);
            const uint16x8_t lscOd = vaddq_u16(lPair.val[1], vBaseLscY);
            gREv = ScaleEffLscNeon(vEffR, lscEv);
            gGEv = ScaleEffLscNeon(vEffG, lscEv);
            gBEv = ScaleEffLscNeon(vEffB, lscEv);
            gROd = ScaleEffLscNeon(vEffR, lscOd);
            gGOd = ScaleEffLscNeon(vEffG, lscOd);
            gBOd = ScaleEffLscNeon(vEffB, lscOd);
        }

        const int16x8_t r10Ev = ApplyObLscGainNeon(rRawEv, vBlack, gREv, vMask10);
        const int16x8_t g10Ev = ApplyObLscGainNeon(gRawEv, vBlack, gGEv, vMask10);
        const int16x8_t b10Ev = ApplyObLscGainNeon(bRawEv, vBlack, gBEv, vMask10);
        const int16x8_t r10Od = ApplyObLscGainNeon(rRawOd, vBlack, gROd, vMask10);
        const int16x8_t g10Od = ApplyObLscGainNeon(gRawOd, vBlack, gGOd, vMask10);
        const int16x8_t b10Od = ApplyObLscGainNeon(bRawOd, vBlack, gBOd, vMask10);

        uint8x8_t yEv, uEv, vEv, yOd, uOd, vOd;
        Rgb10ToYuv8Vec(r10Ev, g10Ev, b10Ev, enableCcm, useBt709, contrastQ8, brightOffset, srgbLut, &yEv, &uEv, &vEv);
        Rgb10ToYuv8Vec(r10Od, g10Od, b10Od, enableCcm, useBt709, contrastQ8, brightOffset, srgbLut, &yOd, &uOd, &vOd);

        StoreInterleavedU8(dstYRow + x, yEv, yOd);
        vst1_u8(dstURow + (x >> 1), vrhadd_u8(uEv, uOd));
        vst1_u8(dstVRow + (x >> 1), vrhadd_u8(vEv, vOd));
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
    const int16x8_t vZero = vdupq_n_s16(0);
    const int16x8_t vTwo = vdupq_n_s16(2);
    const int16x8_t vCoring = vdupq_n_s16((int16_t)coring);
    const int16x8_t vMaxDet = vdupq_n_s16(48);
    const int16x8_t vLo = vdupq_n_s16(16);
    const int16x8_t vHi = vdupq_n_s16(235);
    const int16_t sGain = (int16_t)(effSharpen > 512u ? 512u : effSharpen);

    uint32_t i = 0u;
    for (; i + 8u <= count; i += 8u) {
        const int16x8_t up = vreinterpretq_s16_u16(vmovl_u8(vld1_u8(yPrev + i)));
        const int16x8_t dn = vreinterpretq_s16_u16(vmovl_u8(vld1_u8(yNext + i)));
        const int16x8_t lf = vreinterpretq_s16_u16(vmovl_u8(vld1_u8((yCur - 1) + i)));
        const int16x8_t rt = vreinterpretq_s16_u16(vmovl_u8(vld1_u8((yCur + 1) + i)));
        const int16x8_t cur = vreinterpretq_s16_u16(vmovl_u8(vld1_u8(yCur + i)));

        const int16x8_t blur = vshrq_n_s16(vaddq_s16(vaddq_s16(vaddq_s16(up, dn), vaddq_s16(lf, rt)), vTwo), 2);
        const int16x8_t diff = vsubq_s16(cur, blur);
        int16x8_t mag = vminq_s16(vmaxq_s16(vsubq_s16(vabsq_s16(diff), vCoring), vZero), vMaxDet);
        const int16x8_t detail = vbslq_s16(vcltq_s16(diff, vZero), vnegq_s16(mag), mag);
        const int16x8_t delta = vshrq_n_s16(vmulq_n_s16(detail, sGain), 7);
        vst1_u8(dstY + i, vqmovun_s16(vmaxq_s16(vLo, vminq_s16(vHi, vaddq_s16(cur, delta)))));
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

void SunxiIspChromaRowKernel(
    const uint8_t *uRow0, const uint8_t *uRow1,
    const uint8_t *vRow0, const uint8_t *vRow1,
    uint8_t *dstUv, uint32_t chromaCount, uint32_t effChroma, int32_t satQ8)
{
    uint8_t uAvg[144], vAvg[144];
    const uint32_t total = chromaCount + 2u;

    uint32_t k = 0u;
    for (; k + 16u <= total; k += 16u) {
        vst1q_u8(uAvg + k, vrhaddq_u8(vld1q_u8((uRow0 - 1) + k), vld1q_u8((uRow1 - 1) + k)));
        vst1q_u8(vAvg + k, vrhaddq_u8(vld1q_u8((vRow0 - 1) + k), vld1q_u8((vRow1 - 1) + k)));
    }
    for (; k < total; ++k) {
        uAvg[k] = (uint8_t)(((uint32_t)((uRow0 - 1)[k]) + (uint32_t)((uRow1 - 1)[k]) + 1u) >> 1);
        vAvg[k] = (uint8_t)(((uint32_t)((vRow0 - 1)[k]) + (uint32_t)((vRow1 - 1)[k]) + 1u) >> 1);
    }

    const int16x8_t vTwo = vdupq_n_s16(2);
    const int16x8_t v128 = vdupq_n_s16(128);
    const int16x8_t vLo = vdupq_n_s16(16);
    const int16x8_t vHi = vdupq_n_s16(240);
    const int16_t cGain = (int16_t)(effChroma > 256u ? 256u : effChroma);

    uint32_t i = 0u;
    for (; i + 8u <= chromaCount; i += 8u) {
        int16x8_t u16 = vreinterpretq_s16_u16(vmovl_u8(vld1_u8(uAvg + i + 1u)));
        int16x8_t v16 = vreinterpretq_s16_u16(vmovl_u8(vld1_u8(vAvg + i + 1u)));

        if (cGain > 0) {
            const int16x8_t uL = vreinterpretq_s16_u16(vmovl_u8(vld1_u8(uAvg + i)));
            const int16x8_t uR = vreinterpretq_s16_u16(vmovl_u8(vld1_u8(uAvg + i + 2u)));
            const int16x8_t uFilt = vshrq_n_s16(
                vaddq_s16(vaddq_s16(uL, uR), vaddq_s16(vshlq_n_s16(u16, 1), vTwo)), 2);
            u16 = vaddq_s16(u16, vshrq_n_s16(vaddq_s16(vmulq_n_s16(vsubq_s16(uFilt, u16), cGain), v128), 8));

            const int16x8_t vL = vreinterpretq_s16_u16(vmovl_u8(vld1_u8(vAvg + i)));
            const int16x8_t vR = vreinterpretq_s16_u16(vmovl_u8(vld1_u8(vAvg + i + 2u)));
            const int16x8_t vFilt = vshrq_n_s16(
                vaddq_s16(vaddq_s16(vL, vR), vaddq_s16(vshlq_n_s16(v16, 1), vTwo)), 2);
            v16 = vaddq_s16(v16, vshrq_n_s16(vaddq_s16(vmulq_n_s16(vsubq_s16(vFilt, v16), cGain), v128), 8));
        }

        if (satQ8 != 256) {
            const int16x8_t du = vsubq_s16(u16, v128);
            u16 = vaddq_s16(vcombine_s16(
                vqrshrn_n_s32(vmull_n_s16(vget_low_s16(du), (int16_t)satQ8), 8),
                vqrshrn_n_s32(vmull_n_s16(vget_high_s16(du), (int16_t)satQ8), 8)), v128);

            const int16x8_t dv = vsubq_s16(v16, v128);
            v16 = vaddq_s16(vcombine_s16(
                vqrshrn_n_s32(vmull_n_s16(vget_low_s16(dv), (int16_t)satQ8), 8),
                vqrshrn_n_s32(vmull_n_s16(vget_high_s16(dv), (int16_t)satQ8), 8)), v128);
        }

        const uint8x8_t u8 = vqmovun_s16(vmaxq_s16(vLo, vminq_s16(vHi, u16)));
        const uint8x8_t v8 = vqmovun_s16(vmaxq_s16(vLo, vminq_s16(vHi, v16)));
        StoreInterleavedU8(dstUv + (i << 1), u8, v8);
    }

    for (; i < chromaCount; ++i) {
        int32_t u = (int32_t)uAvg[i + 1u];
        int32_t v = (int32_t)vAvg[i + 1u];
        if (cGain > 0) {
            const int32_t uFilt = ((int32_t)uAvg[i] + 2 * u + (int32_t)uAvg[i + 2u] + 2) >> 2;
            const int32_t vFilt = ((int32_t)vAvg[i] + 2 * v + (int32_t)vAvg[i + 2u] + 2) >> 2;
            u += KernelArithShiftRight32((uFilt - u) * (int32_t)cGain + 128, 8u);
            v += KernelArithShiftRight32((vFilt - v) * (int32_t)cGain + 128, 8u);
        }
        if (satQ8 != 256) {
            u = 128 + KernelArithShiftRight32((u - 128) * satQ8 + 128, 8u);
            v = 128 + KernelArithShiftRight32((v - 128) * satQ8 + 128, 8u);
        }
        dstUv[i << 1]        = KernelClampU8Range(u, 16, 240);
        dstUv[(i << 1) + 1u] = KernelClampU8Range(v, 16, 240);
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

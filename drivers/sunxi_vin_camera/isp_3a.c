/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "isp_3a.h"

static uint32_t ClampU32(uint32_t v, uint32_t lo, uint32_t hi)
{
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

/* Approximate inverse sRGB: 8-bit sRGB (0..255) -> 10-bit linear (0..1023), pure integer. */
static uint32_t Srgb8ToLinear10(uint32_t s8)
{
    static const uint16_t kS[] = {
          0u,  16u,  32u,  48u,  64u,  80u,  96u, 116u,
        128u, 144u, 160u, 176u, 192u, 208u, 224u, 240u, 255u
    };
    static const uint16_t kL[] = {
          0u,   5u,  15u,  30u,  53u,  82u, 120u, 180u,
        221u, 286u, 360u, 444u, 540u, 646u, 764u, 895u, 1023u
    };
    if (s8 >= 255u) return 1023u;
    const uint32_t n = (uint32_t)(sizeof(kS) / sizeof(kS[0]));
    for (uint32_t i = 0u; i + 1u < n; ++i) {
        if (s8 <= kS[i + 1u]) {
            const uint32_t x0 = kS[i], x1 = kS[i + 1u];
            const uint32_t y0 = kL[i], y1 = kL[i + 1u];
            const uint32_t dx = x1 - x0;
            return y0 + ((y1 - y0) * (s8 - x0) + dx / 2u) / dx;
        }
    }
    return 1023u;
}

void SunxiIspKelvinToGains(
    uint32_t kelvin,
    uint32_t *gainR,
    uint32_t *gainG,
    uint32_t *gainB)
{
    /*
     * IMX214 Planckian WB locus (Q8, G = 256):
     *   2800K warm tungsten -> low GainR (240), high GainB (640)
     *   5500K D55/daylight  -> GainR (360), GainB (410)
     *   6500K D65 daylight  -> GainR (390), GainB (365)
     *   7500K cool shade    -> high GainR (420), low GainB (330)
     */
    static const uint16_t kTemp[] = {
        2000u, 2800u, 3500u, 4500u, 5500u, 6500u, 7500u, 10000u
    };
    static const uint16_t kR[] = {
         200u,  240u,  280u,  325u,  360u,  390u,  420u,   480u
    };
    static const uint16_t kB[] = {
         740u,  640u,  555u,  470u,  410u,  365u,  330u,   270u
    };

    const uint32_t k = ClampU32(kelvin, 2000u, 10000u);
    uint32_t r = kR[4], b = kB[4];
    const uint32_t n = (uint32_t)(sizeof(kTemp) / sizeof(kTemp[0]));
    for (uint32_t i = 0u; i + 1u < n; ++i) {
        if (k <= kTemp[i + 1u]) {
            const uint32_t t0 = kTemp[i], t1 = kTemp[i + 1u];
            const uint32_t dt = t1 - t0;
            const uint32_t frac = k - t0;
            r = kR[i] + ((kR[i + 1u] - kR[i]) * frac + dt / 2u) / dt;
            b = kB[i] - ((kB[i] - kB[i + 1u]) * frac + dt / 2u) / dt;
            break;
        }
    }

    if (gainR) *gainR = r;
    if (gainG) *gainG = 256u;
    if (gainB) *gainB = b;
}

void SunxiIsp3aInit(
    SUNXI_ISP_3A_STATE *st,
    uint32_t vts,
    uint32_t initialExpLines,
    uint32_t initialGain16)
{
    if (!st) return;
    st->TargetY = 116u;
    st->DeadbandY = 10u;
    st->MinExpLines = 8u;
    st->MaxExpLines = (vts > 16u) ? (vts - 10u) : 2118u;
    st->MinGain16 = 16u;
    st->MaxGain16 = 256u;
    st->ExpLines = ClampU32(initialExpLines, st->MinExpLines, st->MaxExpLines);
    st->Gain16 = ClampU32(initialGain16, st->MinGain16, st->MaxGain16);
    /* Warm-start at IMX214 D65 daylight preset. */
    st->AwbGainR = 360u;
    st->AwbGainG = 256u;
    st->AwbGainB = 410u;
    st->ManualExposure = false;
    st->ManualGain = false;
    st->ManualWb = false;
    st->LineTimeNs = 0u;
    st->PowerLineHz = 50u;
    st->PendingSettleFrames = 0u;
    st->FrameCount = 0u;
    st->WbKelvin = 5000u;
}

void SunxiIsp3aSetMode(
    SUNXI_ISP_3A_STATE *st,
    uint32_t vts,
    uint32_t lineTimeNs)
{
    if (!st) return;
    st->MaxExpLines = (vts > 16u) ? (vts - 10u) : 2118u;
    if (st->MinExpLines > st->MaxExpLines) st->MinExpLines = st->MaxExpLines;
    st->ExpLines = ClampU32(st->ExpLines, st->MinExpLines, st->MaxExpLines);
    st->LineTimeNs = lineTimeNs;
    st->PendingSettleFrames = 0u;
}

bool SunxiIsp3aStep(
    SUNXI_ISP_3A_STATE *st,
    const SUNXI_ISP_STATS *stats,
    SUNXI_ISP_PARAMS *ispParams,
    uint32_t *outExpLines,
    uint32_t *outGain16)
{
    if (!st || !stats || stats->SampledBlocks == 0u) return false;

    const uint32_t frameIdx = st->FrameCount;
    st->FrameCount = frameIdx + 1u;

    /* 1. Grey-world AWB with highlight/dark exclusion and Planckian range clamp [180..768]. */
    const bool awbHasValid = (stats->AwbValidBlocks > 0u) ||
        (stats->AwbValidBlocks == 0u && stats->ClippedPct < 90u &&
         stats->MeanG >= 16u && stats->MeanR >= 8u && stats->MeanB >= 8u);
    if (!st->ManualWb && awbHasValid &&
        stats->MeanG >= 16u && stats->MeanR >= 8u && stats->MeanB >= 8u) {
        const uint32_t targetR = ClampU32(
            (stats->MeanG * 256u + stats->MeanR / 2u) / stats->MeanR, 180u, 768u);
        const uint32_t targetB = ClampU32(
            (stats->MeanG * 256u + stats->MeanB / 2u) / stats->MeanB, 180u, 768u);
        if (frameIdx < 8u) {
            /* Fast warm-start convergence: 1/2 IIR for first 8 frames. */
            st->AwbGainR = (st->AwbGainR + targetR + 1u) >> 1;
            st->AwbGainB = (st->AwbGainB + targetB + 1u) >> 1;
        } else {
            /* Steady-state smoothing: 7/8 old + 1/8 new. */
            st->AwbGainR = (st->AwbGainR * 7u + targetR + 4u) >> 3;
            st->AwbGainB = (st->AwbGainB * 7u + targetB + 4u) >> 3;
        }
        st->AwbGainG = 256u;
    }

    if (ispParams) {
        ispParams->GainR = st->AwbGainR;
        ispParams->GainG = st->AwbGainG;
        ispParams->GainB = st->AwbGainB;
        ispParams->AnalogGain16 = st->Gain16;
    }

    /* 2. Two-frame sensor latency guard: skip AE while previous I2C update settles. */
    if (st->PendingSettleFrames > 0u) {
        st->PendingSettleFrames--;
        if (outExpLines) *outExpLines = st->ExpLines;
        if (outGain16) *outGain16 = st->Gain16;
        return false;
    }

    /* 3. Linear-domain AE with smooth proportional highlight pullback & 50/60 Hz anti-banding. */
    const uint32_t prevExp = st->ExpLines;
    const uint32_t prevGain = st->Gain16;

    if (!st->ManualExposure || !st->ManualGain) {
        const uint32_t targetLinBase = Srgb8ToLinear10(ClampU32(st->TargetY, 16u, 235u));
        uint32_t targetLin = targetLinBase;
        if (stats->ClippedPct > 3u) {
            const uint32_t excess = stats->ClippedPct - 3u;
            const uint32_t pullback = ClampU32(
                (excess * targetLinBase) / 64u, 0u, targetLinBase >> 1);
            targetLin = targetLinBase - pullback;
        }

        const uint32_t rawCurLin = (stats->MeanLinearY > 0u || stats->MeanY == 0u)
            ? stats->MeanLinearY
            : Srgb8ToLinear10(stats->MeanY);
        const uint32_t curLin = (rawCurLin < 4u) ? 4u : rawCurLin;

        uint32_t deadbandLin = (st->TargetY > 0u)
            ? ((targetLinBase * st->DeadbandY) / st->TargetY)
            : 12u;
        if (deadbandLin < 8u) deadbandLin = 8u;

        const uint32_t diff = (curLin > targetLin) ? (curLin - targetLin) : (targetLin - curLin);
        if (diff > deadbandLin) {
            const uint64_t curProduct = (uint64_t)st->ExpLines * st->Gain16;
            uint64_t wantProduct = (curProduct * targetLin) / curLin;
            if (wantProduct > curProduct * 2u) wantProduct = curProduct * 2u;
            if (wantProduct < curProduct / 2u) wantProduct = curProduct / 2u;
            /* Damped linear update (5/8 toward target) for fast, overshoot-free settle. */
            uint64_t nextProduct = (curProduct * 3u + wantProduct * 5u + 4u) >> 3;

            const uint64_t minProd = (uint64_t)st->MinExpLines * st->MinGain16;
            const uint64_t maxProd = (uint64_t)st->MaxExpLines * st->MaxGain16;
            if (nextProduct < minProd) nextProduct = minProd;
            if (nextProduct > maxProd) nextProduct = maxProd;

            uint32_t newExp = st->ExpLines;
            uint32_t newGain = st->Gain16;

            if (!st->ManualExposure && !st->ManualGain) {
                /* Exposure-first up to MaxExpLines at MinGain16, then analog gain. */
                if (nextProduct <= (uint64_t)st->MaxExpLines * st->MinGain16) {
                    newGain = st->MinGain16;
                    newExp = ClampU32((uint32_t)(nextProduct / st->MinGain16), st->MinExpLines, st->MaxExpLines);
                } else {
                    newExp = st->MaxExpLines;
                    newGain = ClampU32((uint32_t)(nextProduct / st->MaxExpLines), st->MinGain16, st->MaxGain16);
                }
            } else if (!st->ManualExposure) {
                newExp = ClampU32((uint32_t)(nextProduct / st->Gain16), st->MinExpLines, st->MaxExpLines);
            } else {
                newGain = ClampU32((uint32_t)(nextProduct / st->ExpLines), st->MinGain16, st->MaxGain16);
            }

            /* 50/60 Hz anti-banding: snap exposure to integer multiple of 10ms / 8.333ms. */
            if (!st->ManualExposure && st->LineTimeNs > 0u &&
                (st->PowerLineHz == 50u || st->PowerLineHz == 60u)) {
                const uint32_t halfPeriodNs = (st->PowerLineHz == 50u) ? 10000000u : 8333333u;
                const uint32_t halfPeriodLines = (halfPeriodNs + st->LineTimeNs / 2u) / st->LineTimeNs;
                if (halfPeriodLines > 0u && newExp >= halfPeriodLines) {
                    uint32_t mult = (newExp + halfPeriodLines / 2u) / halfPeriodLines;
                    if (mult == 0u) mult = 1u;
                    while (mult > 1u && mult * halfPeriodLines > st->MaxExpLines) {
                        --mult;
                    }
                    if (mult * halfPeriodLines <= st->MaxExpLines) {
                        newExp = mult * halfPeriodLines;
                        if (!st->ManualGain) {
                            newGain = ClampU32(
                                (uint32_t)((nextProduct + newExp / 2u) / newExp),
                                st->MinGain16, st->MaxGain16);
                        }
                    }
                }
            }

            st->ExpLines = newExp;
            st->Gain16 = newGain;
        }
    }

    if (ispParams) {
        ispParams->AnalogGain16 = st->Gain16;
    }
    if (outExpLines) *outExpLines = st->ExpLines;
    if (outGain16) *outGain16 = st->Gain16;

    const uint32_t expDiff = (st->ExpLines > prevExp)
        ? (st->ExpLines - prevExp)
        : (prevExp - st->ExpLines);
    const bool changed = (expDiff * 50u >= prevExp && expDiff >= 2u) || (st->Gain16 != prevGain);
    if (changed) {
        st->PendingSettleFrames = 2u;
    }
    return changed;
}

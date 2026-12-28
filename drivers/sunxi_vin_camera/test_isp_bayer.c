/* SPDX-License-Identifier: GPL-2.0-or-later */
#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "isp_bayer.h"
#include "isp_3a.h"

extern bool SunxiIspHasNeon(void);

static int g_Fail = 0;
#define CHECK(c) do { \
    if (!(c)) { \
        ++g_Fail; \
        printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); \
    } \
} while (0)

static void SetBayerPixel(
    uint16_t *buf, uint32_t w, uint32_t x, uint32_t y,
    SUNXI_BAYER_ORDER order, uint16_t r, uint16_t g, uint16_t b, uint32_t shift)
{
    uint16_t v = g;
    const uint32_t oy = y & 1u, ox = x & 1u;
    switch (order) {
    case SunxiBayerBggr:
        if (oy == 0u && ox == 0u) v = b;
        else if (oy == 1u && ox == 1u) v = r;
        break;
    case SunxiBayerGbrg:
        if (oy == 0u && ox == 1u) v = b;
        else if (oy == 1u && ox == 0u) v = r;
        break;
    case SunxiBayerGrbg:
        if (oy == 0u && ox == 1u) v = r;
        else if (oy == 1u && ox == 0u) v = b;
        break;
    case SunxiBayerRggb:
    default:
        if (oy == 0u && ox == 0u) v = r;
        else if (oy == 1u && ox == 1u) v = b;
        break;
    }
    buf[(size_t)y * w + x] = (uint16_t)(v << shift);
}

static void FillBayer10(
    uint16_t *buf, uint32_t w, uint32_t h,
    SUNXI_BAYER_ORDER order, uint16_t r, uint16_t g, uint16_t b, uint32_t shift)
{
    for (uint32_t y = 0u; y < h; ++y) {
        for (uint32_t x = 0u; x < w; ++x) {
            SetBayerPixel(buf, w, x, y, order, r, g, b, shift);
        }
    }
}

/* 1. Test all 4 Bayer phases on White, Black, Gray (CCM invariance), Red, Green, Blue, and 1:1 edge sharpness. */
static void TestAllBayerOrdersAndCcm(uint32_t shift)
{
    const uint32_t w = 64u, h = 64u;
    uint16_t raw[64 * 64];
    uint8_t y[64 * 64], uv[64 * 32];
    SUNXI_ISP_PARAMS p;
    SUNXI_ISP_STATS st;

    for (uint32_t ord = 0u; ord < 4u; ++ord) {
        const SUNXI_BAYER_ORDER order = (SUNXI_BAYER_ORDER)ord;
        SunxiIspDefaultParams(&p);
        p.Order = order;
        p.EnableLsc = false; /* flat test for exact center/corner neutral verification */

        /* Pure White (1023) -> Y = 235, U = 128, V = 128 */
        FillBayer10(raw, w, h, order, 1023u, 1023u, 1023u, shift);
        CHECK(SunxiIspBayer10ToNv12((const uint8_t *)raw, w, h, w * 2u, y, uv, w, h, w, w, &p, &st));
        CHECK(st.DetectedShift == shift);
        CHECK(y[32u * w + 32u] == 235u);
        CHECK(uv[16u * w + 32u] == 128u && uv[16u * w + 33u] == 128u);
        CHECK(st.ClippedPct == 100u);
        CHECK(st.AwbValidBlocks == 0u);

        /* Pure Black (<= 64) -> Y = 16, U = 128, V = 128 */
        FillBayer10(raw, w, h, order, 64u, 64u, 64u, shift);
        CHECK(SunxiIspBayer10ToNv12((const uint8_t *)raw, w, h, w * 2u, y, uv, w, h, w, w, &p, &st));
        CHECK(y[0] == 16u && y[32u * w + 32u] == 16u);
        CHECK(uv[0] == 128u && uv[1] == 128u);
        CHECK(st.AwbValidBlocks == 0u);

        /* Neutral mid-gray (320) with CCM ON -> exact neutral U = 128, V = 128 across entire frame */
        p.EnableCcm = true;
        FillBayer10(raw, w, h, order, 320u, 320u, 320u, shift);
        CHECK(SunxiIspBayer10ToNv12((const uint8_t *)raw, w, h, w * 2u, y, uv, w, h, w, w, &p, &st));
        CHECK(st.AwbValidBlocks == st.SampledBlocks);
        for (uint32_t i = 0u; i < w * (h / 2u); i += 2u) {
            CHECK(uv[i] == 128u && uv[i + 1u] == 128u);
        }

        /* Pure Red -> high V (>215), low U (<110), border pixels clean too */
        FillBayer10(raw, w, h, order, 850u, 64u, 64u, shift);
        CHECK(SunxiIspBayer10ToNv12((const uint8_t *)raw, w, h, w * 2u, y, uv, w, h, w, w, &p, &st));
        CHECK(uv[16u * w + 33u] > 215u && uv[16u * w + 32u] < 110u);
        CHECK(uv[1] > 215u && uv[0] < 110u);

        /* Pure Green -> low U (<90), low V (<90) */
        FillBayer10(raw, w, h, order, 64u, 850u, 64u, shift);
        CHECK(SunxiIspBayer10ToNv12((const uint8_t *)raw, w, h, w * 2u, y, uv, w, h, w, w, &p, &st));
        CHECK(uv[16u * w + 32u] < 90u && uv[16u * w + 33u] < 90u);

        /* Pure Blue -> high U (>215), low V (<125) */
        FillBayer10(raw, w, h, order, 64u, 64u, 850u, shift);
        CHECK(SunxiIspBayer10ToNv12((const uint8_t *)raw, w, h, w * 2u, y, uv, w, h, w, w, &p, &st));
        CHECK(uv[16u * w + 32u] > 215u && uv[16u * w + 33u] < 125u);

        /* 1:1 Vertical step edge sharpness: x < 32 dark (100), x >= 32 bright (800) */
        for (uint32_t yy = 0u; yy < h; ++yy) {
            for (uint32_t xx = 0u; xx < w; ++xx) {
                const uint16_t v = (xx < 32u) ? 100u : 800u;
                SetBayerPixel(raw, w, xx, yy, order, v, v, v, shift);
            }
        }
        CHECK(SunxiIspBayer10ToNv12((const uint8_t *)raw, w, h, w * 2u, y, uv, w, h, w, w, &p, &st));
        /* Verify crisp 1-pixel transition at x=30..33 (full 1:1 localization, not 2x2 blocky) */
        CHECK(y[32u * w + 30u] < 72u);
        CHECK(y[32u * w + 31u] < 115u);
        CHECK(y[32u * w + 32u] > 195u);
        CHECK(y[32u * w + 33u] > 200u);
        CHECK((int32_t)y[32u * w + 32u] - (int32_t)y[32u * w + 31u] > 90);

        /* 1-pixel checkerboard (even+odd pixels alternating) with DPC off to test full 1:1 detail */
        p.EnableDpc = false;
        p.EnableSharpen = false;
        for (uint32_t yy = 0u; yy < h; ++yy) {
            for (uint32_t xx = 0u; xx < w; ++xx) {
                const uint16_t v = (((xx >> 1) + (yy >> 1)) & 1u) ? 700u : 150u;
                SetBayerPixel(raw, w, xx, yy, order, v, v, v, shift);
            }
        }
        CHECK(SunxiIspBayer10ToNv12((const uint8_t *)raw, w, h, w * 2u, y, uv, w, h, w, w, &p, &st));
        /* Adjacent 2x2 tiles must stay strongly separated */
        CHECK(y[32u * w + 32u] < 130u && y[32u * w + 34u] > 180u);
    }
}

/* 2. Test DPC hot-pixel and dead-pixel removal. */
static void TestDpc(void)
{
    const uint32_t w = 64u, h = 64u;
    uint16_t raw[64 * 64];
    uint8_t yDpcOn[64 * 64], yDpcOff[64 * 64], uv[64 * 32];
    SUNXI_ISP_PARAMS p;
    SunxiIspDefaultParams(&p);
    p.EnableLsc = false;
    p.EnableSharpen = false;

    /* Uniform gray (250) with an isolated hot pixel (1020) at (32, 32) and dead pixel (0) at (20, 20) */
    FillBayer10(raw, w, h, p.Order, 250u, 250u, 250u, 0u);
    raw[32u * w + 32u] = 1020u;
    raw[20u * w + 20u] = 0u;

    p.EnableDpc = false;
    CHECK(SunxiIspBayer10ToNv12((const uint8_t *)raw, w, h, w * 2u, yDpcOff, uv, w, h, w, w, &p, NULL));
    p.EnableDpc = true;
    CHECK(SunxiIspBayer10ToNv12((const uint8_t *)raw, w, h, w * 2u, yDpcOn, uv, w, h, w, w, &p, NULL));

    const uint8_t bgY = yDpcOn[10u * w + 10u];
    CHECK(yDpcOff[32u * w + 32u] > bgY + 25u); /* visible bright spike without DPC */
    CHECK(yDpcOn[32u * w + 32u] == bgY);       /* completely removed with DPC */
    CHECK(yDpcOff[20u * w + 20u] + 10u < bgY); /* visible dark dip without DPC */
    CHECK(yDpcOn[20u * w + 20u] == bgY);       /* completely removed with DPC */
}

/* 3. Test Radial LSC corner brightening vs center invariance. */
static void TestLsc(void)
{
    const uint32_t w = 160u, h = 120u;
    uint16_t *raw = (uint16_t *)malloc((size_t)w * h * 2u);
    uint8_t *yOn = (uint8_t *)malloc((size_t)w * h);
    uint8_t *yOff = (uint8_t *)malloc((size_t)w * h);
    uint8_t *uv = (uint8_t *)malloc((size_t)w * (h / 2u));
    CHECK(raw && yOn && yOff && uv);

    SUNXI_ISP_PARAMS p;
    SunxiIspDefaultParams(&p);
    p.EnableSharpen = false;
    FillBayer10(raw, w, h, p.Order, 300u, 300u, 300u, 0u);

    p.EnableLsc = false;
    CHECK(SunxiIspBayer10ToNv12((const uint8_t *)raw, w, h, w * 2u, yOff, uv, w, h, w, w, &p, NULL));
    p.EnableLsc = true;
    p.LscStrength = 96u;
    CHECK(SunxiIspBayer10ToNv12((const uint8_t *)raw, w, h, w * 2u, yOn, uv, w, h, w, w, &p, NULL));

    /* Center must be unchanged (~1.0x), corners must be significantly brighter (~1.375x linear) */
    CHECK(yOn[(h / 2u) * w + (w / 2u)] == yOff[(h / 2u) * w + (w / 2u)]);
    CHECK(yOn[0] > yOff[0] + 15u);
    CHECK(yOn[(h - 1u) * w + (w - 1u)] > yOff[(h - 1u) * w + (w - 1u)] + 15u);

    free(uv); free(yOff); free(yOn); free(raw);
}

/* 4. Test BT.709 vs BT.601, Brightness, Contrast, Saturation, and Gain-Adaptive Sharpen/ChromaDenoise. */
static void TestColorSpaceAndControls(void)
{
    const uint32_t w = 64u, h = 64u;
    uint16_t raw[64 * 64];
    uint8_t yA[64 * 64], uvA[64 * 32];
    uint8_t yB[64 * 64], uvB[64 * 32];
    SUNXI_ISP_PARAMS p;

    /* Pure Green: BT.709 has higher G luma weight (157/256) than BT.601 (129/256) */
    SunxiIspDefaultParams(&p);
    p.EnableLsc = false;
    p.EnableSharpen = false;
    FillBayer10(raw, w, h, p.Order, 64u, 700u, 64u, 0u);

    p.UseBt709 = true;
    CHECK(SunxiIspBayer10ToNv12((const uint8_t *)raw, w, h, w * 2u, yA, uvA, w, h, w, w, &p, NULL));
    p.UseBt709 = false;
    CHECK(SunxiIspBayer10ToNv12((const uint8_t *)raw, w, h, w * 2u, yB, uvB, w, h, w, w, &p, NULL));
    CHECK(yA[32u * w + 32u] > yB[32u * w + 32u] + 15u);

    /* Brightness +50 vs -50 */
    SunxiIspDefaultParams(&p);
    p.EnableLsc = false;
    FillBayer10(raw, w, h, p.Order, 300u, 300u, 300u, 0u);
    p.Brightness = 50;
    CHECK(SunxiIspBayer10ToNv12((const uint8_t *)raw, w, h, w * 2u, yA, uvA, w, h, w, w, &p, NULL));
    p.Brightness = -50;
    CHECK(SunxiIspBayer10ToNv12((const uint8_t *)raw, w, h, w * 2u, yB, uvB, w, h, w, w, &p, NULL));
    CHECK(yA[32u * w + 32u] > yB[32u * w + 32u] + 80u);

    /* Contrast 0 -> flat 126; Contrast 200 -> stretches dark/bright apart */
    for (uint32_t yy = 0u; yy < h; ++yy) {
        for (uint32_t xx = 0u; xx < w; ++xx) {
            const uint16_t v = (xx < 32u) ? 180u : 500u;
            SetBayerPixel(raw, w, xx, yy, p.Order, v, v, v, 0u);
        }
    }
    SunxiIspDefaultParams(&p);
    p.EnableLsc = false;
    p.EnableSharpen = false;
    p.Contrast = 0u;
    CHECK(SunxiIspBayer10ToNv12((const uint8_t *)raw, w, h, w * 2u, yA, uvA, w, h, w, w, &p, NULL));
    CHECK(yA[32u * w + 16u] == 126u && yA[32u * w + 48u] == 126u);
    p.Contrast = 200u;
    CHECK(SunxiIspBayer10ToNv12((const uint8_t *)raw, w, h, w * 2u, yB, uvB, w, h, w, w, &p, NULL));
    CHECK(yB[32u * w + 48u] > yB[32u * w + 16u] + 100u);

    /* Saturation 0 -> exact grayscale (U=128, V=128); Saturation 200 -> stronger chroma than 100 */
    SunxiIspDefaultParams(&p);
    p.EnableLsc = false;
    FillBayer10(raw, w, h, p.Order, 500u, 300u, 300u, 0u);
    p.Saturation = 0u;
    CHECK(SunxiIspBayer10ToNv12((const uint8_t *)raw, w, h, w * 2u, yA, uvA, w, h, w, w, &p, NULL));
    CHECK(uvA[16u * w + 32u] == 128u && uvA[16u * w + 33u] == 128u);
    p.Saturation = 100u;
    CHECK(SunxiIspBayer10ToNv12((const uint8_t *)raw, w, h, w * 2u, yA, uvA, w, h, w, w, &p, NULL));
    p.Saturation = 200u;
    CHECK(SunxiIspBayer10ToNv12((const uint8_t *)raw, w, h, w * 2u, yB, uvB, w, h, w, w, &p, NULL));
    CHECK(uvB[16u * w + 33u] > uvA[16u * w + 33u] + 15u);

    /* Gain-adaptive chroma denoise: stronger smoothing of chroma spike at AnalogGain16=256 vs 16 */
    FillBayer10(raw, w, h, p.Order, 300u, 300u, 300u, 0u);
    for (uint32_t yy = 0u; yy < h; ++yy) {
        SetBayerPixel(raw, w, 32u, yy, p.Order, 700u, 200u, 200u, 0u);
        SetBayerPixel(raw, w, 33u, yy, p.Order, 700u, 200u, 200u, 0u);
    }
    SunxiIspDefaultParams(&p);
    p.EnableLsc = false;
    p.EnableDpc = false;
    p.AnalogGain16 = 16u;
    CHECK(SunxiIspBayer10ToNv12((const uint8_t *)raw, w, h, w * 2u, yA, uvA, w, h, w, w, &p, NULL));
    p.AnalogGain16 = 256u;
    CHECK(SunxiIspBayer10ToNv12((const uint8_t *)raw, w, h, w * 2u, yB, uvB, w, h, w, w, &p, NULL));
    /* At high analog gain, chroma peak at x=32..33 is smoothed down closer to neutral 128 */
    CHECK(uvB[16u * w + 33u] < uvA[16u * w + 33u]);
}

/* 5. Test multi-band split + SunxiIspMergeStats BIT-EXACT equality vs single-call SunxiIspBayer10ToNv12. */
static void TestMultiBandBitExact(void)
{
    const uint32_t sw = 320u, sh = 180u;
    uint16_t *raw = (uint16_t *)malloc((size_t)sw * sh * 2u);
    uint8_t *ySingle = (uint8_t *)malloc((size_t)sw * sh);
    uint8_t *uvSingle = (uint8_t *)malloc((size_t)sw * (sh / 2u));
    uint8_t *yMulti = (uint8_t *)malloc((size_t)sw * sh);
    uint8_t *uvMulti = (uint8_t *)malloc((size_t)sw * (sh / 2u));
    CHECK(raw && ySingle && uvSingle && yMulti && uvMulti);

    /* Non-trivial gradient + edge + color + hot pixel pattern */
    for (uint32_t y = 0u; y < sh; ++y) {
        for (uint32_t x = 0u; x < sw; ++x) {
            uint32_t v = 120u + ((x * 3u + y * 5u) & 0x1FFu);
            if (((x / 16u) ^ (y / 16u)) & 1u) v += 180u;
            if (v > 1000u) v = 1000u;
            raw[(size_t)y * sw + x] = (uint16_t)(v << 6);
        }
    }
    raw[44u * sw + 130u] = (uint16_t)(1023u << 6); /* hot pixel near tile & band boundary */

    SUNXI_ISP_PARAMS p;
    SunxiIspDefaultParams(&p);
    p.GainR = 340u;
    p.GainG = 256u;
    p.GainB = 390u;
    p.Brightness = 5;
    p.Contrast = 110u;
    p.Saturation = 115u;

    /* 5a. 1:1 mode split into 4 uneven even-aligned bands */
    SUNXI_ISP_STATS stSingle, stBands[4], stMerged;
    CHECK(SunxiIspBayer10ToNv12(
        (const uint8_t *)raw, sw, sh, sw * 2u, ySingle, uvSingle, sw, sh, sw, sw, &p, &stSingle));

    const uint32_t cuts[5] = { 0u, 36u, 90u, 142u, sh };
    for (uint32_t b = 0u; b < 4u; ++b) {
        CHECK(SunxiIspBayer10ToNv12Band(
            (const uint8_t *)raw, sw, sh, sw * 2u, yMulti, uvMulti, sw, sh, sw, sw,
            cuts[b], cuts[b + 1u], &p, &stBands[b]));
    }
    SunxiIspMergeStats(&stMerged, stBands, 4u);

    CHECK(memcmp(ySingle, yMulti, (size_t)sw * sh) == 0);
    CHECK(memcmp(uvSingle, uvMulti, (size_t)sw * (sh / 2u)) == 0);
    CHECK(stMerged.MeanY == stSingle.MeanY);
    CHECK(stMerged.MeanLinearY == stSingle.MeanLinearY);
    CHECK(stMerged.MeanR == stSingle.MeanR);
    CHECK(stMerged.MeanG == stSingle.MeanG);
    CHECK(stMerged.MeanB == stSingle.MeanB);
    CHECK(stMerged.ClippedPct == stSingle.ClippedPct);
    CHECK(stMerged.DetectedShift == stSingle.DetectedShift);
    CHECK(stMerged.SampledBlocks == stSingle.SampledBlocks);
    CHECK(stMerged.AwbValidBlocks == stSingle.AwbValidBlocks);

    /* 5b. Downscale mode (320x180 -> 200x120) split into 3 bands */
    const uint32_t dw = 200u, dh = 120u;
    CHECK(SunxiIspBayer10ToNv12(
        (const uint8_t *)raw, sw, sh, sw * 2u, ySingle, uvSingle, dw, dh, dw, dw, &p, &stSingle));
    const uint32_t dCuts[4] = { 0u, 34u, 82u, dh };
    for (uint32_t b = 0u; b < 3u; ++b) {
        CHECK(SunxiIspBayer10ToNv12Band(
            (const uint8_t *)raw, sw, sh, sw * 2u, yMulti, uvMulti, dw, dh, dw, dw,
            dCuts[b], dCuts[b + 1u], &p, &stBands[b]));
    }
    SunxiIspMergeStats(&stMerged, stBands, 3u);
    CHECK(memcmp(ySingle, yMulti, (size_t)dw * dh) == 0);
    CHECK(memcmp(uvSingle, uvMulti, (size_t)dw * (dh / 2u)) == 0);
    CHECK(stMerged.MeanY == stSingle.MeanY);
    CHECK(stMerged.MeanLinearY == stSingle.MeanLinearY);
    CHECK(stMerged.MeanR == stSingle.MeanR && stMerged.MeanG == stSingle.MeanG && stMerged.MeanB == stSingle.MeanB);
    CHECK(stMerged.SampledBlocks == stSingle.SampledBlocks && stMerged.AwbValidBlocks == stSingle.AwbValidBlocks);

    /* 5c. 3:2 Downscale (300x180 -> 200x120, exercises NEON + 2-px tail + all 4 Bayer orders) in 32-row chunks */
    const uint32_t sw32 = 300u, sh32 = 180u, dw32 = 200u, dh32 = 120u;
    for (uint32_t ord = 0u; ord < 4u; ++ord) {
        p.Order = (SUNXI_BAYER_ORDER)ord;
        p.RawShift = SunxiIspDetectRawShift((const uint8_t *)raw, sw32, sh32, sw * 2u);
        CHECK(p.RawShift == 6u);
        CHECK(SunxiIspBayer10ToNv12(
            (const uint8_t *)raw, sw32, sh32, sw * 2u, ySingle, uvSingle, dw32, dh32, dw32, dw32, &p, &stSingle));
        SUNXI_ISP_STATS acc = { 0 };
        bool have = false;
        for (uint32_t y0 = 0u; y0 < dh32; y0 += 32u) {
            const uint32_t y1 = (y0 + 32u > dh32) ? dh32 : (y0 + 32u);
            SUNXI_ISP_STATS cs;
            CHECK(SunxiIspBayer10ToNv12Band(
                (const uint8_t *)raw, sw32, sh32, sw * 2u, yMulti, uvMulti, dw32, dh32, dw32, dw32,
                y0, y1, &p, &cs));
            if (!have) { acc = cs; have = true; }
            else {
                SUNXI_ISP_STATS pair[2] = { acc, cs };
                SunxiIspMergeStats(&acc, pair, 2u);
            }
        }
        CHECK(memcmp(ySingle, yMulti, (size_t)dw32 * dh32) == 0);
        CHECK(memcmp(uvSingle, uvMulti, (size_t)dw32 * (dh32 / 2u)) == 0);
        CHECK(acc.MeanY == stSingle.MeanY && acc.MeanLinearY == stSingle.MeanLinearY);
        CHECK(acc.MeanR == stSingle.MeanR && acc.MeanG == stSingle.MeanG && acc.MeanB == stSingle.MeanB);
    }

    free(uvMulti); free(yMulti); free(uvSingle); free(ySingle); free(raw);
}

/* 6. Test 3A: linear AE convergence, 2-frame latency guard, 50/60Hz anti-banding, smooth highlight pullback, AWB & Kelvin. */
static void Test3aController(void)
{
    /* 6a. Kelvin-to-gains monotonicity (2800K -> 7500K) */
    uint32_t prevR = 0u, prevB = 9999u;
    for (uint32_t k = 2800u; k <= 7500u; k += 470u) {
        uint32_t r = 0u, g = 0u, b = 0u;
        SunxiIspKelvinToGains(k, &r, &g, &b);
        CHECK(g == 256u);
        CHECK(r > prevR);
        CHECK(b < prevB);
        CHECK(r >= 180u && r <= 768u);
        CHECK(b >= 180u && b <= 768u);
        prevR = r;
        prevB = b;
    }

    /* 6b. Linear AE convergence + 2-frame latency guard + AWB warm-start & convergence */
    SUNXI_ISP_3A_STATE ae;
    SUNXI_ISP_PARAMS p;
    SunxiIspDefaultParams(&p);
    SunxiIsp3aInit(&ae, 2128u, 100u, 16u);
    CHECK(ae.AwbGainR == 360u && ae.AwbGainG == 256u && ae.AwbGainB == 410u);

    uint32_t updates = 0u;
    for (int f = 0; f < 30; ++f) {
        /* Linear scene brightness proportional to ExpLines * Gain16 */
        const uint32_t prod = ae.ExpLines * ae.Gain16;
        uint32_t linG = prod / 120u;
        uint32_t linR = (prod * 13u) / 1200u; /* slightly reddish cast -> GainR < 256 */
        uint32_t linB = (prod * 7u) / 1200u;  /* blue deficient -> GainB > 350 */
        if (linG > 950u) linG = 950u;
        if (linR > 950u) linR = 950u;
        if (linB > 950u) linB = 950u;

        SUNXI_ISP_STATS st;
        memset(&st, 0, sizeof(st));
        st.SampledBlocks = 100u;
        st.AwbValidBlocks = 100u;
        st.MeanR = linR;
        st.MeanG = linG;
        st.MeanB = linB;
        st.MeanLinearY = (54u * linR + 183u * linG + 19u * linB + 128u) >> 8;
        st.MeanY = 100u;

        const uint32_t settleBefore = ae.PendingSettleFrames;
        uint32_t expL = 0u, gain16 = 0u;
        const bool updated = SunxiIsp3aStep(&ae, &st, &p, &expL, &gain16);
        if (settleBefore > 0u) {
            CHECK(!updated);
            CHECK(ae.PendingSettleFrames == settleBefore - 1u);
        }
        if (updated) {
            CHECK(ae.PendingSettleFrames == 2u);
            ++updates;
        }
    }
    CHECK(updates >= 2u && updates <= 10u);
    /* Converged linear luma ~ 180 -> prod ~ 21600 -> ExpLines ~ 1350 at Gain=16 */
    CHECK(ae.ExpLines >= 1100u && ae.ExpLines <= 1650u);
    CHECK(p.GainR < 220u && p.GainR >= 180u);
    CHECK(p.GainB > 330u && p.GainB <= 768u);
    CHECK(p.AnalogGain16 == ae.Gain16);

    /* 6c. AWB highlight exclusion: all-clipped frame must NOT drift AWB gains */
    const uint32_t savedR = ae.AwbGainR, savedB = ae.AwbGainB;
    SUNXI_ISP_STATS clipSt;
    memset(&clipSt, 0, sizeof(clipSt));
    clipSt.SampledBlocks = 100u;
    clipSt.AwbValidBlocks = 0u;
    clipSt.ClippedPct = 100u;
    clipSt.MeanLinearY = 1020u;
    clipSt.MeanY = 235u;
    SunxiIsp3aStep(&ae, &clipSt, &p, NULL, NULL);
    CHECK(ae.AwbGainR == savedR && ae.AwbGainB == savedB);

    /* 6d. Smooth proportional highlight pullback (ClippedPct 0% vs 10% vs 25%) */
    SUNXI_ISP_3A_STATE ae0, ae10, ae25;
    SunxiIsp3aInit(&ae0, 2128u, 1000u, 16u);
    SunxiIsp3aInit(&ae10, 2128u, 1000u, 16u);
    SunxiIsp3aInit(&ae25, 2128u, 1000u, 16u);
    SUNXI_ISP_STATS s0, s10, s25;
    memset(&s0, 0, sizeof(s0));
    s0.SampledBlocks = 100u; s0.AwbValidBlocks = 100u;
    s0.MeanLinearY = 180u; s0.MeanY = 116u; s0.MeanR = 180u; s0.MeanG = 180u; s0.MeanB = 180u;
    s10 = s0; s10.ClippedPct = 10u;
    s25 = s0; s25.ClippedPct = 25u;
    SunxiIsp3aStep(&ae0, &s0, NULL, NULL, NULL);
    SunxiIsp3aStep(&ae10, &s10, NULL, NULL, NULL);
    SunxiIsp3aStep(&ae25, &s25, NULL, NULL, NULL);
    CHECK(ae0.ExpLines == 1000u);            /* at target with 0% clip -> steady */
    CHECK(ae10.ExpLines < ae0.ExpLines);     /* 10% clip -> gentle pullback */
    CHECK(ae25.ExpLines < ae10.ExpLines);    /* 25% clip -> stronger pullback */

    /* At the sensor floor one line can be more than a 10% change. */
    SunxiIsp3aInit(&ae, 2128u, 9u, 16u);
    CHECK(SunxiIsp3aStep(&ae, &clipSt, NULL, NULL, NULL));
    CHECK(ae.ExpLines == 8u);

    /* EV is time, so switching to 60 Hz must not reuse 30 Hz line counts. */
    SunxiIsp3aSetMode(&ae, 2128u, 15650u);
    CHECK(SunxiIspExposureLines(-8, &ae) == 250u);
    CHECK(SunxiIspExposureLines(-1, &ae) == 2118u);
    SunxiIsp3aSetMode(&ae, 1278u, 13042u);
    CHECK(SunxiIspExposureLines(-8, &ae) == 300u);
    CHECK(SunxiIspExposureLines(-1, &ae) == 1268u);
    CHECK(SunxiIspExposureLines(-100, &ae) == SunxiIspExposureLines(-11, &ae));

    /* 6e. 50 Hz and 60 Hz anti-banding quantization */
    SUNXI_ISP_3A_STATE ae50, ae60;
    SunxiIsp3aInit(&ae50, 2128u, 900u, 16u);
    SunxiIsp3aSetMode(&ae50, 2128u, 15700u); /* 50Hz half-period = 10ms / 15.7us = 637 lines */
    ae50.PowerLineHz = 50u;
    SUNXI_ISP_STATS sDark;
    memset(&sDark, 0, sizeof(sDark));
    sDark.SampledBlocks = 100u; sDark.AwbValidBlocks = 100u;
    sDark.MeanLinearY = 100u; sDark.MeanY = 85u;
    sDark.MeanR = 100u; sDark.MeanG = 100u; sDark.MeanB = 100u;
    CHECK(SunxiIsp3aStep(&ae50, &sDark, NULL, NULL, NULL));
    CHECK(ae50.ExpLines == 1274u || ae50.ExpLines == 637u || ae50.ExpLines == 1911u);

    SunxiIsp3aInit(&ae60, 2128u, 900u, 16u);
    SunxiIsp3aSetMode(&ae60, 2128u, 15700u); /* 60Hz half-period = 8.333ms / 15.7us = 531 lines */
    ae60.PowerLineHz = 60u;
    CHECK(SunxiIsp3aStep(&ae60, &sDark, NULL, NULL, NULL));
    CHECK(ae60.ExpLines % 531u == 0u);
}

/* 7. Test 1080p performance + 720p anti-aliased downscale + test pattern. */
static void Test1080pAnd720p(void)
{
    const uint32_t sw = 1920u, sh = 1080u;
    uint16_t *raw = (uint16_t *)malloc((size_t)sw * sh * 2u);
    uint8_t *nv12 = (uint8_t *)malloc((size_t)sw * sh * 3u / 2u);
    CHECK(raw != NULL && nv12 != NULL);
    FillBayer10(raw, sw, sh, SunxiBayerBggr, 512u, 512u, 512u, 0u);

    SUNXI_ISP_PARAMS p;
    SUNXI_ISP_STATS st;
    SunxiIspDefaultParams(&p);

    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (int i = 0; i < 5; ++i) {
        CHECK(SunxiIspBayer10ToNv12(
            (const uint8_t *)raw, sw, sh, sw * 2u,
            nv12, nv12 + (size_t)sw * sh, sw, sh, sw, sw, &p, &st));
    }
    clock_gettime(CLOCK_MONOTONIC, &t1);
    double ms = ((t1.tv_sec - t0.tv_sec) * 1000.0 + (t1.tv_nsec - t0.tv_nsec) / 1e6) / 5.0;
    printf("1080p Bayer10->NV12 (%s) avg: %.2f ms/frame (MeanY=%u, MeanLinY=%u)\n",
           SunxiIspHasNeon() ? "ARM64-NEON" : "scalar", ms, st.MeanY, st.MeanLinearY);
    CHECK(st.MeanY > 150u && st.MeanY < 220u);

    /* Benchmark 1080p->720p (3:2 fast path) with LSC ON */
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (int i = 0; i < 5; ++i) {
        CHECK(SunxiIspBayer10ToNv12(
            (const uint8_t *)raw, sw, sh, sw * 2u,
            nv12, nv12 + 1280u * 720u, 1280u, 720u, 1280u, 1280u, &p, &st));
    }
    clock_gettime(CLOCK_MONOTONIC, &t1);
    double ms720 = ((t1.tv_sec - t0.tv_sec) * 1000.0 + (t1.tv_nsec - t0.tv_nsec) / 1e6) / 5.0;
    printf("720p  Bayer10->NV12 (%s) avg: %.2f ms/frame (MeanY=%u, MeanLinY=%u)\n",
           SunxiIspHasNeon() ? "ARM64-NEON" : "scalar", ms720, st.MeanY, st.MeanLinearY);
    CHECK(st.MeanY > 150u && st.MeanY < 220u);

    /* Downscale 1920x1080 -> 1280x720 with alternating 1-cell stripes (anti-aliased, no moire dropout) */
    for (uint32_t y = 0u; y < sh; ++y) {
        for (uint32_t x = 0u; x < sw; ++x) {
            const uint16_t v = ((x / 2u) & 1u) ? 700u : 200u;
            SetBayerPixel(raw, sw, x, y, SunxiBayerBggr, v, v, v, 0u);
        }
    }
    p.EnableLsc = false;
    CHECK(SunxiIspBayer10ToNv12(
        (const uint8_t *)raw, sw, sh, sw * 2u,
        nv12, nv12 + 1280u * 720u, 1280u, 720u, 1280u, 1280u, &p, &st));
    /* Row 360: dx=0 covers [0,2) (dark=200), dx=1 covers [1,3) (blended), rowMean ~ 150 */
    const uint8_t yDark = nv12[360u * 1280u + 0u];
    const uint8_t yBlend = nv12[360u * 1280u + 1u];
    uint32_t rowSum = 0u;
    for (uint32_t x = 0u; x < 1280u; ++x) rowSum += nv12[360u * 1280u + x];
    const uint32_t rowMean = rowSum / 1280u;
    CHECK(yBlend > yDark + 15u); /* proves anti-aliased area blending rather than nearest-neighbor */
    CHECK(rowMean > 135u && rowMean < 185u);

    /* 3:1 area downscale 1920x1080 -> 640x360 on fine stripes: smooth anti-aliased output */
    CHECK(SunxiIspBayer10ToNv12(
        (const uint8_t *)raw, sw, sh, sw * 2u,
        nv12, nv12 + 640u * 360u, 640u, 360u, 640u, 640u, &p, &st));
    uint32_t rowSum360 = 0u;
    for (uint32_t x = 0u; x < 640u; ++x) rowSum360 += nv12[180u * 640u + x];
    const uint32_t rowMean360 = rowSum360 / 640u;
    CHECK(rowMean360 > 135u && rowMean360 < 185u);

    /* Test pattern generator + NV12 metering helper */
    SunxiIspGenerateTestPatternNv12(nv12, nv12 + 1280u * 720u, 1280u, 720u, 1280u, 1280u, 3u);
    CHECK(nv12[0] == 235u);
    SUNXI_ISP_STATS nv12St;
    memset(nv12, 126, 1280u * 720u);
    memset(nv12 + 1280u * 720u, 128, 1280u * 360u);
    SunxiIspDefaultParams(&p);
    SunxiIspMeterNv12(nv12, nv12 + 1280u * 720u, 1280u, 720u, 1280u, 1280u, &p, &nv12St);
    CHECK(nv12St.SampledBlocks == 256u && nv12St.MeanY == 126u && nv12St.ClippedPct == 0u);
    CHECK(nv12St.AwbValidBlocks == 256u && nv12St.MeanR == nv12St.MeanG && nv12St.MeanB == nv12St.MeanG);

    free(nv12);
    free(raw);
}

static void TestHwMeter(void)
{
    uint8_t y[32 * 36], uv[16 * 36];
    SUNXI_ISP_PARAMS p;
    SUNXI_ISP_STATS s;
    SUNXI_ISP_3A_STATE ae;
    SunxiIspDefaultParams(&p);
    SunxiIsp3aInit(&ae, 2128u, 1000u, 16u);
    p.GainR = ae.AwbGainR;
    p.GainB = ae.AwbGainB;
    memset(y, 116, sizeof(y));
    memset(uv, 128, sizeof(uv));
    SunxiIspMeterNv12(y, uv, 32, 32, 36, 36, &p, &s);
    CHECK(s.MeanLinearY == 180u && s.AwbValidBlocks == 256u);
    CHECK(s.MeanR == 128u && s.MeanG == 180u && s.MeanB == 112u);
    CHECK(!SunxiIsp3aStep(&ae, &s, &p, NULL, NULL));
    CHECK(ae.AwbGainR == 360u && ae.AwbGainB == 411u);
    /* Chroma of an unsettled page must not feed AWB. AE remains active. */
    memset(uv, 145, sizeof(uv));
    SunxiIspMeterNv12(y, uv, 32, 32, 36, 36, NULL, &s);
    CHECK(!s.AwbValidBlocks && !s.MeanR && !s.MeanG && !s.MeanB && s.MeanY == 116u);
    CHECK(!SunxiIsp3aStep(&ae, &s, &p, NULL, NULL));
    CHECK(ae.AwbGainR == 360u && ae.AwbGainB == 411u);
    memset(uv, 235, sizeof(uv));
    SunxiIspMeterNv12(y, uv, 32, 32, 36, 36, &p, &s);
    CHECK(!s.AwbValidBlocks && !s.MeanR);
    memset(y, 16, sizeof(y));
    SunxiIspMeterNv12(y, uv, 32, 32, 36, 36, &p, &s);
    CHECK(!s.MeanLinearY && !s.AwbValidBlocks && !s.ClippedPct);
    memset(y, 235, sizeof(y));
    SunxiIspMeterNv12(y, uv, 32, 32, 36, 36, &p, &s);
    CHECK(s.MeanLinearY == 1023u && s.ClippedPct == 100u && !s.AwbValidBlocks);
}

static void TestHwNv12Controls(void)
{
    /* Non-vector tail, odd padding, every byte code in Y and UV. */
    enum { W = 258, H = 4, S = 265, N = W * H * 3 / 2 };
    uint8_t src[S * H * 3 / 2], out[N + 1], scalar[N + 1];
    SUNXI_ISP_PARAMS p;
    SunxiIspDefaultParams(&p);
    for (unsigned i = 0; i < sizeof(src); ++i) src[i] = (uint8_t)i;
    memset(out, 0xa5, sizeof(out));
    memset(scalar, 0xa5, sizeof(scalar));
    CHECK(!SunxiIspCopyNv12(out, N, src, sizeof(src) - 1u, W, H, S, &p, true));
    CHECK(!SunxiIspCopyNv12(out, N - 1u, src, sizeof(src), W, H, S, &p, true));
    CHECK(!SunxiIspCopyNv12(out, N, src, sizeof(src), W, H, W - 1u, &p, false));
    CHECK(!SunxiIspCopyNv12(out, N, src, sizeof(src), 0, 0, 0, &p, false));
    CHECK(!SunxiIspCopyNv12(out, N, src, sizeof(src), 2u, 0xfffffffeu, 0xffffffffu, &p, true));
    CHECK(out[0] == 0xa5u && out[N] == 0xa5u);
    CHECK(SunxiIspCopyNv12(out, N, src, N, W, H, W, &p, true));
    CHECK(!memcmp(out, src, N) && out[N] == 0xa5u);
    for (int c = 0; c <= 200; ++c) {
        p.Contrast = (uint32_t)c;
        p.Saturation = 200u - (uint32_t)c;
        p.Brightness = c - 100;
        CHECK(SunxiIspCopyNv12(out, N, src, sizeof(src), W, H, S, &p, true));
        CHECK(SunxiIspCopyNv12(scalar, N, src, sizeof(src), W, H, S, &p, false));
        CHECK(!memcmp(out, scalar, N + 1) && out[N] == 0xa5u);
        for (unsigned i = 0; i < N; ++i) {
            const int luma = i < W * H;
            const int x = src[(i / W) * S + i % W];
            const int gain = ((luma ? c : 200 - c) * 256 + 50) / 100;
            const int pivot = luma ? 126 : 128, maxCode = luma ? 235 : 240;
            const int product = (x - pivot) * gain + 128;
            int expect = pivot + product / 256 - (product < 0 && product % 256 != 0);
            if (luma) expect += p.Brightness * 110 / 100;
            expect = expect < 16 ? 16 : (expect > maxCode ? maxCode : expect);
            CHECK(out[i] == (c == 100 ? x : expect));
        }
    }
}

int main(void)
{
    TestHwMeter();
    TestHwNv12Controls();
    TestAllBayerOrdersAndCcm(0u);
    TestAllBayerOrdersAndCcm(6u);
    TestDpc();
    TestLsc();
    TestColorSpaceAndControls();
    TestMultiBandBitExact();
    Test3aController();
    Test1080pAnd720p();
    if (g_Fail) {
        printf("test_isp_bayer FAIL (%d)\n", g_Fail);
        return 1;
    }
    printf("test_isp_bayer PASS (%s)\n", SunxiIspHasNeon() ? "ARM64-NEON" : "scalar");
    return 0;
}

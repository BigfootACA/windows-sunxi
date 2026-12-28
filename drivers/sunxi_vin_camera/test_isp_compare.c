/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Emit deterministic NV12 samples for scalar vs ARM64 NEON comparison.
 * Only synthetic Bayer input is used. Include the padding in the comparison. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "isp_bayer.h"

static unsigned cases;

static int RunCase(unsigned w, unsigned h, unsigned outW, unsigned outH,
                   unsigned variant, bool stress)
{
    const unsigned stride = w + 10u, outStride = outW + 7u;
    const size_t size = (size_t)outStride * (outH + outH / 2u);
    uint16_t *raw = malloc((size_t)stride * h * sizeof(*raw));
    uint8_t *out = malloc(size);
    if (!raw || !out) {
        free(raw);
        free(out);
        return 1;
    }
    SUNXI_ISP_PARAMS p;
    SunxiIspDefaultParams(&p);
    p.RawShift = variant & 1u ? 6u : 0u;
    p.Order = (SUNXI_BAYER_ORDER)(variant & 3u);
    p.UseBt709 = (variant & 4u) == 0;
    p.EnableDpc = (variant & 8u) == 0;
    p.EnableCcm = (variant & 2u) == 0;
    if (!stress) {
        p.GainR = 240u + 31u * variant;
        p.GainB = 615u - 25u * variant;
        p.EnableLsc = (variant & 4u) == 0;
        p.EnableSharpen = (variant & 1u) == 0;
        p.AnalogGain16 = 16u * (1u + variant);
        if (variant & 8u) {
            p.Saturation = 25u * (variant - 7u);
            p.Brightness = (int32_t)(variant * 25u) - 300;
            p.Contrast = 200u - 25u * (variant - 8u);
        }
    } else {
        /* Exercise both sides of the NEON gain limit with and without
         * radial correction. The extreme gains are synthetic inputs. */
        static const uint32_t gains[] = {
            0u, 1u, 127u, 256u, 767u, 768u, 1535u, 2729u,
            2730u, 2731u, 4095u, 8191u, 8192u, 16384u
        };
        const unsigned count = sizeof(gains) / sizeof(gains[0]);
        const unsigned i = (variant >> 2) % count;
        p.RawShift = variant & 1u ? 0u : 6u;
        p.EnableLsc = (variant & 2u) != 0;
        p.BlackLevel = variant & 64u ? 511u : 0u;
        p.LscStrength = 512u;
        p.GainR = gains[i];
        p.GainB = gains[(i + 3u) % count];
        p.GainG = gains[(i + 7u) % count];
        p.SharpenStrength = 512u;
        p.ChromaDenoise = 256u;
        p.Brightness = variant & 1u ? -100 : 100;
        p.Contrast = variant & 1u ? 0u : 200u;
        p.Saturation = 200u;
        p.EnableSharpen = true;
        p.AnalogGain16 = variant & 8u ? 256u : 16u;
    }

    uint32_t seed = stress ? 12345u + variant : 12345u;
    for (unsigned i = 0; i < stride * h; ++i) {
        seed = seed * 1664525u + 1013904223u;
        raw[i] = (uint16_t)((seed >> 22) << p.RawShift);
    }
    memset(out, 0xa5, size);
    const bool ok = SunxiIspBayer10ToNv12((uint8_t *)raw, w, h, stride * 2u,
        out, out + (size_t)outStride * outH, outW, outH, outStride, outStride, &p, NULL);
    const int failed = !ok || fwrite(out, 1, size, stdout) != size;
    free(out);
    free(raw);
    ++cases;
    return failed;
}

int main(void)
{
    static const unsigned widths[] = { 16, 18, 32, 78, 238, 240, 242, 254, 320, 480, 1920, 3840 };
    for (unsigned v = 0u; v < 16u; ++v) {
        for (size_t i = 0; i < sizeof(widths) / sizeof(widths[0]); ++i)
            if (RunCase(widths[i], 24, widths[i], 24, v, false)) return 1;
        if (RunCase(1920, 36, 1280, 24, v, false) ||
            RunCase(390, 42, 260, 28, v, false)) return 1;
    }

    static const unsigned edges[] = {
        4, 6, 12, 14, 16, 18, 24, 32, 78, 222, 236, 238, 240, 242,
        244, 254, 256, 260, 320, 474, 480, 482
    };
    for (unsigned v = 0u; v < 128u; ++v) {
        for (size_t i = 0; i < sizeof(edges) / sizeof(edges[0]); ++i)
            if (RunCase(edges[i], 24, edges[i], 24, v, true)) return 1;
        if (RunCase(1024, 4, 1024, 4, v, true) ||
            RunCase(32, 6, 32, 6, v, true) ||
            RunCase(390, 42, 260, 28, v, true) ||
            RunCase(1440, 24, 960, 16, v, true)) return 1;
    }
    fprintf(stderr, "NV12 comparison cases: %u\n", cases);
    return 0;
}

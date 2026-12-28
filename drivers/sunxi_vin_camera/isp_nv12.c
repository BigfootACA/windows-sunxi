/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Fuse KS VideoProcAmp adjustments with the hardware NV12 -> KS copy. */
#include "isp_bayer.h"
#ifdef _KERNEL_MODE
#define CopyBytes(d,s,n) RtlCopyMemory((d),(s),(n))
#else
#include <string.h>
#define CopyBytes(d,s,n) memcpy((d),(s),(n))
#endif

#if (defined(_M_ARM64) || defined(__aarch64__)) && !defined(SUNXI_ISP_DISABLE_NEON)
#define ISP_NV12_NEON 1
#if defined(_M_ARM64)
#include <arm64_neon.h>
#else
#include <arm_neon.h>
#endif

static uint8x8_t Adjust8(uint8x8_t src, int16x8_t center, int16x8_t gain, int16x8_t bias)
{
    int16x8_t delta = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(src)), center);
    /* Rounded doubling high multiply computes (delta * gainQ8 + 128) >> 8
     * exactly: delta*4 and gainQ8*32 both fit signed 16 bits at 200%. */
    int16x8_t value = vqrdmulhq_s16(vshlq_n_s16(delta, 2), gain);
    return vqmovun_s16(vaddq_s16(value, bias));
}
#else
#define ISP_NV12_NEON 0
#endif

static void CopyPlane(uint8_t *dst, const uint8_t *src, uint32_t width, uint32_t rows,
                      uint32_t stride, int32_t center, int32_t gainQ8, int32_t offset,
                      int32_t high, bool useNeon)
{
    if (gainQ8 == 256 && !offset) {
        if (stride == width) {
            CopyBytes(dst, src, (size_t)width * rows);
        } else {
            for (uint32_t y = 0; y < rows; ++y)
                CopyBytes(dst + (size_t)y * width, src + (size_t)y * stride, width);
        }
        return;
    }
    const int32_t bias = center + offset;
    for (uint32_t y = 0u; y < rows; ++y) {
        uint32_t x = 0u;
#if ISP_NV12_NEON
        if (useNeon) {
            const int16x8_t pivot = vdupq_n_s16((int16_t)center);
            const int16x8_t gain = vdupq_n_s16((int16_t)(gainQ8 * 32));
            const int16x8_t add = vdupq_n_s16((int16_t)bias);
            const uint8x16_t lo = vdupq_n_u8(16u), hi = vdupq_n_u8((uint8_t)high);
            for (; width - x >= 16u; x += 16u) {
                const uint8x16_t in = vld1q_u8(src + x);
                const uint8x16_t out = vcombine_u8(Adjust8(vget_low_u8(in), pivot, gain, add),
                                                   Adjust8(vget_high_u8(in), pivot, gain, add));
                vst1q_u8(dst + x, vminq_u8(hi, vmaxq_u8(lo, out)));
            }
        }
#else
        (void)useNeon;
#endif
        for (; x < width; ++x) {
            /* Add a multiple of 256 so negative shifts are well-defined. */
            int32_t v = ((((int32_t)src[x] - center) * gainQ8 + 128 + 65536) >> 8) - 256 + bias;
            dst[x] = (uint8_t)(v < 16 ? 16 : (v > high ? high : v));
        }
        src += stride;
        dst += width;
    }
}

bool SunxiIspCopyNv12(uint8_t *dst, uint32_t dstBytes, const uint8_t *src, uint32_t srcBytes,
                      uint32_t width, uint32_t height, uint32_t stride,
                      const SUNXI_ISP_PARAMS *params, bool useNeon)
{
    const uint64_t rows = (uint64_t)height + height / 2u;
    if (!dst || !src || !params || !width || !height || ((width | height) & 1u) ||
        stride < width || rows > srcBytes / stride || rows > dstBytes / width) return false;

    if (width == stride && !params->Brightness && params->Contrast == 100u && params->Saturation == 100u) {
        CopyBytes(dst, src, (size_t)width * (size_t)rows);
        return true;
    }

    const int32_t bright = params->Brightness < -100 ? -100 :
        (params->Brightness > 100 ? 100 : params->Brightness);
    const int32_t contrast = (int32_t)(params->Contrast > 200u ? 200u : params->Contrast);
    const int32_t saturation = (int32_t)(params->Saturation > 200u ? 200u : params->Saturation);
    CopyPlane(dst, src, width, height, stride, 126, (contrast * 256 + 50) / 100,
              bright * 110 / 100, 235, useNeon);
    CopyPlane(dst + (size_t)width * height, src + (size_t)stride * height, width, height / 2u,
              stride, 128, (saturation * 256 + 50) / 100, 0, 240, useNeon);
    return true;
}

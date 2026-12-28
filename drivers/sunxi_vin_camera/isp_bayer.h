/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#ifdef _KERNEL_MODE
#include <ntddk.h>
typedef INT8   int8_t;
typedef INT16  int16_t;
typedef INT32  int32_t;
typedef INT64  int64_t;
typedef UINT8  uint8_t;
typedef UINT16 uint16_t;
typedef UINT32 uint32_t;
typedef UINT64 uint64_t;
#ifndef __cplusplus
typedef BOOLEAN bool;
#ifndef true
#define true  TRUE
#define false FALSE
#endif
#endif
#else
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#endif

/*
 * Integer-only software ISP: RAW10 (16-bit LE) Bayer -> NV12 (BT.709/BT.601) + 3A metering.
 * Uses pure integer / ARM64 NEON integer intrinsics (no floating-point math).
 * In Windows kernel mode, callers must wrap ISP calls with
 * KeSaveFloatingPointState / KeRestoreFloatingPointState on ARM64.
 */

/* NEON scales Q8 gains by four before a signed 16-bit multiply.
 * A lens shading factor of up to 768/256 can triple the gain. */
#define SUNXI_ISP_NEON_MAX_GAIN_Q8(lsc) ((lsc) ? (8191u / 3u) : 8191u)

typedef enum _SUNXI_BAYER_ORDER {
    SunxiBayerBggr = 0u,    /* IMX214 default: R0=[B,Gb], R1=[Gr,R] */
    SunxiBayerGbrg = 1u,
    SunxiBayerGrbg = 2u,
    SunxiBayerRggb = 3u
} SUNXI_BAYER_ORDER;

typedef struct _SUNXI_ISP_PARAMS {
    SUNXI_BAYER_ORDER Order;
    uint32_t RawShift;        /* 0 for bits [9:0], 6 for bits [15:6]; 0xFFFFFFFF = auto */
    uint32_t BlackLevel;      /* 10-bit black level offset (default 64) */
    uint32_t GainR;           /* Q8 fixed-point (256 = 1.0x) */
    uint32_t GainG;           /* Q8 fixed-point (256 = 1.0x) */
    uint32_t GainB;           /* Q8 fixed-point (256 = 1.0x) */
    bool EnableCcm;           /* 3x3 IMX214 linear CCM (default true) */
    bool EnableLsc;           /* Radial lens shading correction (default true) */
    bool EnableDpc;           /* Defect pixel correction (default true) */
    bool EnableSharpen;       /* Gain-adaptive luma unsharp mask (default true) */
    bool UseBt709;            /* BT.709 limited-range NV12 (default true; false = BT.601) */
    uint32_t LscStrength;     /* Q8 corner boost (default 96 -> ~37.5%) */
    uint32_t SharpenStrength; /* Q8 luma unsharp strength (default 48) */
    uint32_t ChromaDenoise;   /* Q8 3-tap horizontal chroma denoise (default 64) */
    uint32_t AnalogGain16;    /* 16..256 (1x..16x), scales adaptive denoise/sharpen */
    int32_t Brightness;       /* -100..+100 (default 0) */
    uint32_t Contrast;        /* 0..200 (default 100) */
    uint32_t Saturation;      /* 0..200 (default 100) */
} SUNXI_ISP_PARAMS;

typedef struct _SUNXI_ISP_STATS {
    uint32_t MeanY;           /* 0..255 center-weighted output luma */
    uint32_t MeanLinearY;     /* 0..1023 center-weighted linear pre-gamma luma for AE */
    uint32_t MeanR;           /* 0..1023 linear pre-AWB mean excluding clipped/dark blocks */
    uint32_t MeanG;           /* 0..1023 linear pre-AWB mean excluding clipped/dark blocks */
    uint32_t MeanB;           /* 0..1023 linear pre-AWB mean excluding clipped/dark blocks */
    uint32_t ClippedPct;      /* 0..100 percentage of saturated linear samples */
    uint32_t DetectedShift;   /* 0 or 6 */
    uint32_t SampledBlocks;
    uint32_t AwbValidBlocks;
    /* Exact band-merge accumulators (populated by SunxiIspBayer10ToNv12Band). */
    uint64_t SumY;
    uint64_t SumLinearY;
    uint64_t SumWeight;
    uint64_t SumR;
    uint64_t SumG;
    uint64_t SumB;
    uint32_t ClippedBlocks;
} SUNXI_ISP_STATS;

void SunxiIspDefaultParams(SUNXI_ISP_PARAMS *params);

/* Detect RAW10 bit alignment (0 for bits [9:0], 6 for bits [15:6]) once per frame. */
uint32_t SunxiIspDetectRawShift(
    const uint8_t *srcRaw,
    uint32_t srcW,
    uint32_t srcH,
    uint32_t srcStrideBytes);

/*
 * Process a horizontal band [bandY0, bandY1) (even row bounds in dst coordinates)
 * of RAW10 Bayer -> NV12. Thread-safe across disjoint bands of the same frame:
 * reads only srcRaw and writes only dstY[bandY0..bandY1-1] and
 * dstUv[bandY0/2..bandY1/2-1]. Bit-exact with single-call SunxiIspBayer10ToNv12.
 */
bool SunxiIspBayer10ToNv12Band(
    const uint8_t *srcRaw,
    uint32_t srcW,
    uint32_t srcH,
    uint32_t srcStrideBytes,
    uint8_t *dstY,
    uint8_t *dstUv,
    uint32_t dstW,
    uint32_t dstH,
    uint32_t dstStrideY,
    uint32_t dstStrideUv,
    uint32_t bandY0,
    uint32_t bandY1,
    const SUNXI_ISP_PARAMS *params,
    SUNXI_ISP_STATS *statsOut);

/* Merge per-band stats produced by SunxiIspBayer10ToNv12Band into full-frame stats. */
void SunxiIspMergeStats(
    SUNXI_ISP_STATS *dst,
    const SUNXI_ISP_STATS *bands,
    uint32_t count);

/*
 * Convert full frame RAW10 (16-bit LE, srcW x srcH, srcStrideBytes >= srcW * 2)
 * to NV12 (dstW x dstH, dstStrideY >= dstW, dstStrideUv >= dstW).
 * Supports 1:1 (5x5 Malvar-He-Cutler demosaic) and anti-aliased area downscaling
 * (dstW <= srcW, dstH <= srcH; all even).
 */
bool SunxiIspBayer10ToNv12(
    const uint8_t *srcRaw,
    uint32_t srcW,
    uint32_t srcH,
    uint32_t srcStrideBytes,
    uint8_t *dstY,
    uint8_t *dstUv,
    uint32_t dstW,
    uint32_t dstH,
    uint32_t dstStrideY,
    uint32_t dstStrideUv,
    const SUNXI_ISP_PARAMS *params,
    SUNXI_ISP_STATS *statsOut);

/* Copy a hardware NV12 DMA slot to packed NV12, applying user controls.
 * Source planes share stride. useNeon requires saved SIMD state in kernel mode. */
bool SunxiIspCopyNv12(uint8_t *dst, uint32_t dstBytes, const uint8_t *src, uint32_t srcBytes,
                      uint32_t width, uint32_t height, uint32_t stride,
                      const SUNXI_ISP_PARAMS *params, bool useNeon);

/* Generate an animated SMPTE-like color bar NV12 frame (for self-test / fallback). */
void SunxiIspGenerateTestPatternNv12(
    uint8_t *dstY,
    uint8_t *dstUv,
    uint32_t width,
    uint32_t height,
    uint32_t strideY,
    uint32_t strideUv,
    uint32_t frameIndex);

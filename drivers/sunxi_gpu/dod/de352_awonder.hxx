/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Allwinner A733 / DE352 AWonder 1.1 hardware post-processing pipeline:
 *   - Disp0/1 Debanding (0x287000 / 0x2A7000): H/V luma+chroma debanding + dither
 *   - VI0 Edge Sharpness / LTI / Peaking (0x106000): 10-level LTI + Peaking + Gaussian
 *   - VI0/VI1 Spatial Noise Reduction (0x106400 / 0x126400): Y/U/V SNR + line detect
 *   - VI0/UI0 Color Domain Conversion (0x108000 / 0x1C8000): 17x17x17 3D LUT (4,913
 *     vertices across 8 tetrahedral banks) + 1024-entry GTM curve
 *   - VI0/VI1 Fresh Color Management (0x111000 / 0x131000): Hue/Sat/Lum + CSC
 *
 * Register offsets and bitfields verified against Allwinner DE352 BSP (sun60iw2).
 * Pure integer arithmetic (no floating-point register usage in kernel mode).
 */
#pragma once

#include <ntddk.h>

/* Bitmask of DE352 AWonder 1.1 hardware engines */
#define DE352_AWONDER_MOD_DEBAND   (1u << 0) /* Disp0/1 debanding (0x287000 / 0x2A7000) */
#define DE352_AWONDER_MOD_SHARP    (1u << 1) /* VI0 edge sharpness / LTI / peaking (0x106000) */
#define DE352_AWONDER_MOD_SNR      (1u << 2) /* VI0 spatial noise reduction (0x106400) */
#define DE352_AWONDER_MOD_CDC_LUT  (1u << 3) /* VI0/UI0 17x17x17 3D LUT + GTM (0x108000/0x1C8000) */
#define DE352_AWONDER_MOD_FCM      (1u << 4) /* VI0 fresh color management (0x111000) */
#define DE352_AWONDER_MOD_ALL      0x1Fu

/* 17x17x17 3D LUT presets (pure integer parametric LUT generation) */
#define DE352_AWONDER_LUT_BYPASS   0u
#define DE352_AWONDER_LUT_IDENTITY 1u
#define DE352_AWONDER_LUT_WARM     2u
#define DE352_AWONDER_LUT_COOL     3u
#define DE352_AWONDER_LUT_VIVID    4u
#define DE352_AWONDER_LUT_CUSTOM   5u /* uses GainR/G/B, ContrastQ8, SaturationQ8 */

struct SUNXI_DE352_AWONDER_STATE {
    ULONG EnableMask;         /* DE352_AWONDER_MOD_* active bitmask */
    ULONG DemoEnableMask;     /* split-screen demo window bitmask (deband/sharp/snr) */
    ULONG DemoLeftPct;        /* 0..100 */
    ULONG DemoRightPct;       /* 0..100 */
    ULONG DemoTopPct;         /* 0..100 */
    ULONG DemoBottomPct;      /* 0..100 */

    /* Deband (Disp0/1) */
    ULONG DebandOutputBits;   /* 8 or 10 */
    ULONG DebandColorSpace;   /* 0=RGB, 1=YUV, 2=BT2020 */
    ULONG DebandStepTh;       /* 0..63 (default 16) */
    ULONG DebandEdgeTh;       /* 0..63 (default 16) */
    ULONG DebandDitherEn;     /* 0 or 1 */

    /* Sharpness (VI0) */
    ULONG SharpLtiLevel;      /* 0..9 */
    ULONG SharpPeakLevel;     /* 0..9 */

    /* Spatial Noise Reduction (VI0) */
    ULONG SnrStrengthY;       /* 0..31 */
    ULONG SnrStrengthU;       /* 0..31 */
    ULONG SnrStrengthV;       /* 0..31 */
    ULONG SnrLineThHor;       /* 0..255 */
    ULONG SnrLineThVer;       /* 0..255 */

    /* CDC 17x17x17 3D LUT (VI0 & UI0) */
    ULONG CdcLutPreset;       /* DE352_AWONDER_LUT_* */
    ULONG CdcTargetUi0;       /* 0 = VI0 (0x108000), 1 = UI0 (0x1C8000), 2 = both */
    ULONG CdcGainRQ8;         /* Q8 (256 = 1.0, range 64..512) */
    ULONG CdcGainGQ8;         /* Q8 (256 = 1.0, range 64..512) */
    ULONG CdcGainBQ8;         /* Q8 (256 = 1.0, range 64..512) */
    ULONG CdcContrastQ8;      /* Q8 (256 = 1.0, range 128..384) */
    ULONG CdcSaturationQ8;    /* Q8 (256 = 1.0, range 0..512) */
    ULONG CdcGtmEn;           /* 0 or 1 (enable 1024-entry GTM curve) */

    ULONG UpdateCount;
};

struct SUNXI_DE352_AWONDER_MMIO {
    ULONG DebandCtl;
    ULONG DebandSize;
    ULONG SharpCtl;
    ULONG SharpStrengths;
    ULONG SharpD0Boost;
    ULONG SnrCtl;
    ULONG SnrStrength;
    ULONG CdcVi0Ctl;
    ULONG CdcUi0Ctl;
    ULONG CdcLutSample0;      /* lut0[0]   (0,0,0) */
    ULONG CdcLutSampleMid;    /* lut0[364] (mid-gray vertex) */
    ULONG CdcLutSampleMax;    /* lut0[728] (16,16,16) */
    ULONG FcmCtl;
};

VOID De352AwonderInitDefault(SUNXI_DE352_AWONDER_STATE *st);

VOID De352AwonderApply(
    PUCHAR de,
    ULONG dispIndex,
    ULONG outWidth,
    ULONG outHeight,
    const SUNXI_DE352_AWONDER_STATE *st);

VOID De352AwonderQueryMmio(
    PUCHAR de,
    ULONG dispIndex,
    SUNXI_DE352_AWONDER_MMIO *out);

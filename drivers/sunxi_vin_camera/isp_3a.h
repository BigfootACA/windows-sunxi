/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#include "isp_bayer.h"

/*
 * Integer-only Auto-Exposure (AE) & Auto-White-Balance (AWB) controller
 * for IMX214 / sunxi_vin_camera.
 * Features linear-domain AE feedback, 2-frame sensor latency settle guard,
 * smooth proportional highlight pullback, 50/60 Hz anti-banding, and
 * highlight/dark-excluding Planckian-clamped AWB.
 */

typedef struct _SUNXI_ISP_3A_STATE {
    uint32_t TargetY;             /* target mean sRGB luma (default 116 / 255) */
    uint32_t DeadbandY;           /* hysteresis deadband (default 10) */
    uint32_t MinExpLines;         /* default 8 */
    uint32_t MaxExpLines;         /* VTS - 10 (e.g. 2118 for 1080p) */
    uint32_t MinGain16;           /* 16 = 1.0x */
    uint32_t MaxGain16;           /* 256 = 16.0x */
    uint32_t ExpLines;            /* current coarse integration lines */
    uint32_t Gain16;              /* current analog gain (16 = 1x) */
    uint32_t AwbGainR;            /* Q8 fixed-point (256 = 1.0x) */
    uint32_t AwbGainG;            /* Q8 fixed-point (256 = 1.0x) */
    uint32_t AwbGainB;            /* Q8 fixed-point (256 = 1.0x) */
    bool ManualExposure;
    bool ManualGain;
    bool ManualWb;
    uint32_t LineTimeNs;          /* ns per line, e.g. 15700; 0 disables anti-banding */
    uint32_t PowerLineHz;         /* 50, 60, or 0; default 50 */
    uint32_t PendingSettleFrames; /* 2-frame sensor latency guard */
    uint32_t FrameCount;
    uint32_t AwbSamples;          /* valid feedback events since last manual WB */
    uint32_t WbKelvin;            /* manual WB color temperature (default 5000) */
} SUNXI_ISP_3A_STATE;

void SunxiIsp3aInit(
    SUNXI_ISP_3A_STATE *st,
    uint32_t vts,
    uint32_t initialExpLines,
    uint32_t initialGain16);

/* Update sensor mode timing (VTS and line time in ns for 50/60 Hz anti-banding). */
void SunxiIsp3aSetMode(
    SUNXI_ISP_3A_STATE *st,
    uint32_t vts,
    uint32_t lineTimeNs);

/* Convert KS exposure (log2 seconds) with the current sensor line period. */
uint32_t SunxiIspExposureLines(int32_t ev, const SUNXI_ISP_3A_STATE *st);

/* Map color temperature in Kelvin (2800K tungsten .. 7500K shade) to Q8 WB gains. */
void SunxiIspKelvinToGains(
    uint32_t kelvin,
    uint32_t *gainR,
    uint32_t *gainG,
    uint32_t *gainB);

/*
 * Feed per-frame metering stats from SunxiIspBayer10ToNv12 into AE/AWB.
 * Writes updated AWB gains and AnalogGain16 into *ispParams (if non-NULL).
 * Returns true if sensor exposure/gain changed enough to warrant an I2C update.
 */
bool SunxiIsp3aStep(
    SUNXI_ISP_3A_STATE *st,
    const SUNXI_ISP_STATS *stats,
    SUNXI_ISP_PARAMS *ispParams,
    uint32_t *outExpLines,
    uint32_t *outGain16);

/*
 * Lightweight center-weighted metering on an NV12 frame produced by hardware
 * ISP0 + VIPP0 (subsampled 16x16 grid = 256 samples, pure integer).
 * Pass the applied ISP gains, or NULL to defer AWB while the new page loads.
 */
void SunxiIspMeterNv12(
    const uint8_t *yPlane,
    const uint8_t *uvPlane,
    uint32_t width,
    uint32_t height,
    uint32_t strideY,
    uint32_t strideUv,
    const SUNXI_ISP_PARAMS *applied,
    SUNXI_ISP_STATS *statsOut);

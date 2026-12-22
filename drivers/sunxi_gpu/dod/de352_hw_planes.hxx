#pragma once
/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <ntddk.h>
extern "C" {
#include <dispmprt.h>
#include "de352_planes.h"
}

/*
 * Kernel-mode DE352 hardware plane & hardware cursor compositor.
 *
 * Manages:
 *   - DE352 top channel/port muxing (DE_VCH2CORE_MUX 0x8028, DE_UCH2CORE_MUX 0x802C,
 *     DE_PORT2CHN_MUX_V2 0x8030/0x8034).
 *   - Direct MMIO programming of VI0/VI1/UI0/UI1 (disp0) and UI3 (disp1) OVL + BLD.
 *   - KMDOD 64x64 hardware cursor buffer (below 4 GiB WC contiguous memory) routed
 *     to DE352 UI1 (BLD0 port 3) with Porter-Duff SRCOVER alpha blending.
 *   - WDDM Multi-Plane Overlay (MPO) validation & atomic plane commit backend.
 */

struct SUNXI_HW_CURSOR {
    UCHAR *Pixels;             /* 64x64x4 ARGB8888 WC contiguous buffer */
    PHYSICAL_ADDRESS Phys;
    SIZE_T Bytes;
    ULONG Width;
    ULONG Height;
    LONG HotX;
    LONG HotY;
    LONG X;
    LONG Y;
    bool Allocated;
    bool HasShape;
    bool Visible;
};

/*
 * DE352 per-display hardware Gamma LUT (1024x10-bit RGB) + 3x4 Color Matrix.
 * Disp0 base = DE + 0x289000, Disp1 base = DE + 0x2A9000.
 */
constexpr ULONG DE352_GAMMA_LUT_LEN = 1024u;

struct SUNXI_HW_GAMMA {
    D3DDDI_GAMMARAMP_TYPE Type;
    bool LutEnabled;
    bool CmEnabled;
    ULONG UpdateCount;
    ULONG Lut[DE352_GAMMA_LUT_LEN]; /* packed (R10 << 20) | (G10 << 10) | B10 */
    ULONG CmCoeff[12];              /* 3x4 20-bit signed two's complement Q10 */
};

/* Parse and validate a WDDM D3DKMDT_GAMMA_RAMP into SUNXI_HW_GAMMA (pure integer, zero FP). */
NTSTATUS De352GammaSetRamp(SUNXI_HW_GAMMA *gamma, const D3DKMDT_GAMMA_RAMP *ramp);

/* Program DE352 hardware Gamma LUT + 3x4 Color Matrix registers for dispIndex (0 or 1). */
VOID De352GammaApply(PUCHAR de, ULONG dispIndex, ULONG outWidth, ULONG outHeight, const SUNXI_HW_GAMMA *gamma);

/* Read back live DE352 hardware cursor & Gamma/CM MMIO registers for diagnostic verification. */
VOID De352QueryLiveDisplayRegs(
    PUCHAR de,
    ULONG dispIndex,
    ULONG *outUi1Ctl,
    ULONG *outBldEn,
    ULONG *outBldRout,
    ULONG *outGammaCtl,
    ULONG *outCmEn,
    ULONG outLutSamples[8],
    ULONG outCmDiag[3]);

/* Apply a validated DE352_PLANE_PLAN directly to DE352 OVL/BLD/TOP mux MMIO. */
VOID De352HwApplyPlanePlan(PUCHAR de, const DE352_PLANE_PLAN *plan);

/* Hardware cursor lifecycle & update helpers. */
NTSTATUS De352CursorInit(SUNXI_HW_CURSOR *cur);
VOID De352CursorDestroy(SUNXI_HW_CURSOR *cur);
NTSTATUS De352CursorSetShape(SUNXI_HW_CURSOR *cur, const DXGKARG_SETPOINTERSHAPE *shape);
VOID De352CursorSetPosition(SUNXI_HW_CURSOR *cur, const DXGKARG_SETPOINTERPOSITION *pos);

/*
 * Compose primary scanout + optional MPO overlays + optional hardware cursor
 * onto dispIndex (0 = RTMX0/BLD0, 1 = RTMX1/BLD1).
 */
NTSTATUS De352ComposeSourcePlanes(
    PUCHAR de,
    ULONG dispIndex,
    ULONG outWidth,
    ULONG outHeight,
    ULONGLONG primaryPhys,
    ULONG primaryPitch,
    const DE352_PLANE_DESC *overlays,
    ULONG overlayCount,
    const SUNXI_HW_CURSOR *cursor,
    bool primaryTfbc16x4 = false,
    DE352_PIXEL_FORMAT primaryFmt = De352FmtXrgb8888);

/* Validate an MPO overlay configuration against DE352 hardware capabilities. */
NTSTATUS De352MpoValidateOverlays(
    ULONG dispIndex,
    ULONG outWidth,
    ULONG outHeight,
    ULONGLONG primaryPhys,
    ULONG primaryPitch,
    const DE352_PLANE_DESC *overlays,
    ULONG overlayCount);

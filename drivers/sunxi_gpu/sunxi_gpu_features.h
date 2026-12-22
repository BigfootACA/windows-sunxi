#pragma once
/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "dod/edid.h"

/*
 * Unified sunxi_gpu feature mask.
 *
 * Every subsystem in sunxi_gpu.sys is gated by the intersection of:
 *   1. BuildMask     (compile-time ceiling: SUNXI_GPU_BUILD_FEATURE_MASK)
 *   2. FirmwareMask  (runtime hardware grants derived from ACPI _DSD)
 *   3. AcpiMask      (optional ACPI _DSD integer "sunxi,feature-mask", default ~0)
 *   4. RegistryMask  (optional Parameters\FeatureMask DWORD, default ~0)
 *
 * EffectiveMask = BuildMask & FirmwareMask & AcpiMask & RegistryMask.
 */
#define SUNXI_GPU_FEAT_GOP_SCANOUT   (1u << 0)  /* 0x0001: Boot GOP framebuffer handover */
#define SUNXI_GPU_FEAT_HDMI_DDC_HPD  (1u << 1)  /* 0x0002: HDMI DDC EDID + HPD polling */
#define SUNXI_GPU_FEAT_HDMI_MODESET  (1u << 2)  /* 0x0004: HDMI DE352 + TCON-TV0 + DW-HDMI + PHY modeset & DPMS */
#define SUNXI_GPU_FEAT_DP            (1u << 3)  /* 0x0008: DisplayPort / eDP (TCON-TV1 + Trilinear DP 1.4 + ComboPHY0) */
#define SUNXI_GPU_FEAT_DP_ALT        (1u << 4)  /* 0x0010: USB-C DP-Alt Mode (GUID_SUNXI_DP_ALT_INTERFACE client) */
#define SUNXI_GPU_FEAT_DSI           (1u << 5)  /* 0x0020: MIPI DSI0 (VO0 + TCON-LCD0 + DSI0 v1 + DSI0 ComboPHY) */
#define SUNXI_GPU_FEAT_DUAL_DISPLAY  (1u << 6)  /* 0x0040: DE352 dual-mixer (RTMX0 + RTMX1, 2 VidPN sources) */
#define SUNXI_GPU_FEAT_GPU_CORE      (1u << 7)  /* 0x0080: 3D GPU core backend (PowerVR / Mali) */
#define SUNXI_GPU_FEAT_GPU_RENDER    (1u << 8)  /* 0x0100: Full WDDM render DDI (DxgkInitialize vs Display-Only) */
#define SUNXI_GPU_FEAT_HW_CURSOR     (1u << 9)  /* 0x0200: DE352 hardware ARGB8888 cursor plane (UI1 / BLD pipe 1) */
#define SUNXI_GPU_FEAT_HW_PLANES     (1u << 10) /* 0x0400: DE352 multi-plane overlay (MPO: UI0/UI1 + VI0/VI1 YUV) */

#define SUNXI_GPU_FEAT_DISPLAY_ALL   (SUNXI_GPU_FEAT_GOP_SCANOUT  | \
                                      SUNXI_GPU_FEAT_HDMI_DDC_HPD | \
                                      SUNXI_GPU_FEAT_HDMI_MODESET | \
                                      SUNXI_GPU_FEAT_DP           | \
                                      SUNXI_GPU_FEAT_DP_ALT       | \
                                      SUNXI_GPU_FEAT_DSI          | \
                                      SUNXI_GPU_FEAT_DUAL_DISPLAY | \
                                      SUNXI_GPU_FEAT_HW_CURSOR    | \
                                      SUNXI_GPU_FEAT_HW_PLANES)

#define SUNXI_GPU_FEAT_ALL           (SUNXI_GPU_FEAT_DISPLAY_ALL | \
                                      SUNXI_GPU_FEAT_GPU_CORE    | \
                                      SUNXI_GPU_FEAT_GPU_RENDER)

#ifndef SUNXI_GPU_BUILD_FEATURE_MASK
#define SUNXI_GPU_BUILD_FEATURE_MASK SUNXI_GPU_FEAT_ALL
#endif

static __inline uint32_t SunxiGpuResolveFeatureMask(
    uint32_t buildMask,
    uint32_t firmwareMask,
    uint32_t acpiMask,
    uint32_t registryMask)
{
    uint32_t eff = buildMask & firmwareMask & acpiMask & registryMask;

    /* Enforce logical dependencies so partial masks never misconfigure hardware. */
    if ((eff & SUNXI_GPU_FEAT_DP) == 0u) {
        eff &= ~SUNXI_GPU_FEAT_DP_ALT;
    }
    if ((eff & SUNXI_GPU_FEAT_HDMI_MODESET) == 0u &&
        (eff & SUNXI_GPU_FEAT_DP) == 0u &&
        (eff & SUNXI_GPU_FEAT_DSI) == 0u) {
        /* Hardware planes/cursor require DE352 MMIO access. */
        eff &= ~(SUNXI_GPU_FEAT_HW_CURSOR | SUNXI_GPU_FEAT_HW_PLANES);
    }
    if ((eff & SUNXI_GPU_FEAT_GPU_CORE) == 0u) {
        eff &= ~SUNXI_GPU_FEAT_GPU_RENDER;
    }
    return eff;
}

static __inline bool SunxiGpuHasFeature(uint32_t mask, uint32_t bit)
{
    return (mask & bit) != 0u;
}

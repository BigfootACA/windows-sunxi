#pragma once
/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "edid.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Allwinner A733 (sun60iw2) DE352 Multi-Plane Hardware Overlay & Cursor Planner.
 *
 * DE352 Mode 1 channel routing (verified against de_ovl_platform.c / de_bld_platform.c):
 *   Disp0 (BLD0 @ DE+0x281000, up to 4 hardware planes):
 *     port 0 = VI0 (DE+0x101000) - YUV (NV12/NV21/YUYV) or RGB, hardware coarse scaler
 *     port 1 = VI1 (DE+0x121000) - YUV or RGB
 *     port 2 = UI0 (DE+0x1C1000) - Primary RGB/ARGB plane
 *     port 3 = UI1 (DE+0x1E1000) - Overlay / Hardware Cursor ARGB8888 plane
 *   Disp1 (BLD1 @ DE+0x2A1000):
 *     port 0 = UI3 (DE+0x221000) - Primary RGB/ARGB plane (4 sub-layers)
 */

#define DE352_MAX_PLANES_PER_DISP   4u
#define DE352_MAX_CURSOR_DIM        64u

/* DE352 OVL register base offsets from DE base (0x05000000) */
#define DE352_OVL_VI0_BASE          0x101000u
#define DE352_OVL_VI1_BASE          0x121000u
#define DE352_OVL_VI2_BASE          0x141000u
#define DE352_OVL_UI0_BASE          0x1C1000u
#define DE352_OVL_UI1_BASE          0x1E1000u
#define DE352_OVL_UI2_BASE          0x201000u
#define DE352_OVL_UI3_BASE          0x221000u
#define DE352_BLD0_BASE             0x281000u
#define DE352_BLD1_BASE             0x2A1000u

/* DE352 per-channel 10-bit CCSC offsets from DE base (chn_base + 0x00800) */
#define DE352_CSC_VI0_BASE          0x100800u
#define DE352_CSC_VI1_BASE          0x120800u
#define DE352_CSC_UI0_BASE          0x1C0800u
#define DE352_CSC_UI1_BASE          0x1E0800u
#define DE352_CSC_UI3_BASE          0x220800u

/* DE352 per-channel Scaler offsets from DE base (chn_base + 0x04000; VI0=ASU, others=VSU8) */
#define DE352_SCALER_VI0_BASE       0x104000u
#define DE352_SCALER_VI1_BASE       0x124000u
#define DE352_SCALER_UI0_BASE       0x1C4000u
#define DE352_SCALER_UI1_BASE       0x1E4000u
#define DE352_SCALER_UI3_BASE       0x224000u

/* DE352 TFBD (Tile Frame Buffer Decoder, PowerVR FBCDC v13 16x4) offsets from DE base */
#define DE352_TFBD_VI0_BASE         0x105400u
#define DE352_TFBD_VI1_BASE         0x125400u
#define DE352_TFBD_UI0_BASE         0x1C5400u
#define DE352_TFBD_UI1_BASE         0x1E5400u

#define DE352_SCALER_MIN_DIM        8u
#define DE352_SCALER_MAX_STRETCH    8u
#define DE352_SCALER_MAX_SHRINK     4u

typedef enum {
    De352CscBypass       = 0,  /* RGB pass-through */
    De352CscBt709Limited = 1,  /* YCbCr BT.709 Studio (16..235) -> Full RGB */
    De352CscBt709Full    = 2,  /* YCbCr BT.709 Full (0..255) -> Full RGB */
    De352CscBt601Limited = 3,  /* YCbCr BT.601 Studio (16..235) -> Full RGB */
    De352CscBt601Full    = 4,  /* YCbCr BT.601 Full (0..255) -> Full RGB */
} DE352_CSC_MODE;

/* Porter-Duff blend control register values (de_bld.c) */
#define DE352_BLD_MODE_SRC          0x00010001u
#define DE352_BLD_MODE_SRCOVER      0x03010301u

typedef enum {
    De352ChanVi0 = 0,
    De352ChanVi1 = 1,
    De352ChanUi0 = 2,
    De352ChanUi1 = 3,
    De352ChanUi3 = 4,
} DE352_CHANNEL_ID;

typedef enum {
    De352FmtArgb8888    = 0,  /* hw 0x00, 32bpp */
    De352FmtAbgr8888    = 1,  /* hw 0x01, 32bpp */
    De352FmtXrgb8888    = 2,  /* hw 0x04, 32bpp */
    De352FmtXbgr8888    = 3,  /* hw 0x05, 32bpp */
    De352FmtRgb565      = 4,  /* hw 0x0A, 16bpp */
    De352FmtNv12        = 5,  /* hw 0x08 (VI only), YUV420 semi-planar UV */
    De352FmtNv21        = 6,  /* hw 0x09 (VI only), YUV420 semi-planar VU */
    De352FmtYuyv        = 7,  /* hw 0x03 (VI only), YUV422 interleaved */
    De352FmtArgb2101010 = 8,  /* hw 0x14, 32bpp 10-bit HDR RGB (A2R10G10B10) */
    De352FmtAbgr2101010 = 9,  /* hw 0x16, 32bpp 10-bit HDR RGB (A2B10G10R10) */
} DE352_PIXEL_FORMAT;

typedef struct {
    bool enabled;
    DE352_CHANNEL_ID channel;
    DE352_PIXEL_FORMAT format;
    uint32_t z_order;            /* 0 = bottom (primary), higher = on top */
    uint8_t global_alpha;        /* 0..255 (255 = opaque) */
    bool ignore_pixel_alpha;     /* true for XRGB / opaque planes */
    bool premultiplied;          /* true if RGB already premultiplied by alpha */

    /* Source buffer crop (in pixels) */
    uint32_t src_x;
    uint32_t src_y;
    uint32_t src_w;
    uint32_t src_h;

    /* Destination rectangle on screen (signed X/Y to allow off-screen cursor clipping) */
    int32_t dst_x;
    int32_t dst_y;
    uint32_t dst_w;
    uint32_t dst_h;

    /* Physical plane base addresses & strides (plane 0 = RGB/Y, plane 1 = UV for NV12/NV21) */
    uint64_t phys_addr[2];
    uint32_t pitch[2];

    /* Optional DE352 TFBD compressed scanout (PowerVR FBCDC v13 lossless 16x4).
     * When true, phys_addr[0] points to the start of the BO (256-byte aligned header
     * followed by compressed body); fb_width/fb_height hold the full buffer dimensions
     * (0 = src_x + src_w / src_y + src_h). */
    bool tfbc_16x4;
    uint32_t fb_width;
    uint32_t fb_height;

    /* Color space conversion mode for YUV planes (0 = default BT.709 limited on YUV). */
    DE352_CSC_MODE csc_mode;
} DE352_PLANE_DESC;

typedef struct {
    bool active;
    bool is_vi;
    bool is_yuv;
    bool is_asu;                 /* true for VI0 (ASU), false for VSU8 */
    bool tfbd_en;
    bool csc_en;
    bool scale_en;
    DE352_CHANNEL_ID channel;
    DE352_CSC_MODE csc_mode;
    uint8_t global_alpha;
    uint32_t ovl_base;
    uint32_t csc_base;           /* DE352_CSC_*_BASE */
    uint32_t scaler_base;        /* DE352_SCALER_*_BASE */
    uint32_t tfbd_base;          /* DE352_TFBD_*_BASE (0 if channel lacks TFBD) */
    uint32_t bld_port;           /* port index inside BLD0/BLD1 */
    uint32_t attctl;             /* OVL layer 0 CTL register value */
    uint32_t mbsize;             /* (h-1)<<16 | (w-1) */
    uint32_t win_size;           /* OVL output window size */
    uint32_t pitch0;
    uint32_t pitch1;
    uint32_t laddr0;
    uint32_t laddr1;
    uint32_t haddr0;
    uint32_t haddr1;
    /* TFBD register block values (valid when tfbd_en == true) */
    uint32_t tfbd_ctrl;
    uint32_t tfbd_src_size;
    uint32_t tfbd_crop_coor;
    uint32_t tfbd_crop_size;
    uint32_t tfbd_y_laddr;
    uint32_t tfbd_haddr;
    uint32_t tfbd_ovl_size;
    uint32_t tfbd_ovl_coor;
    uint32_t tfbd_fmt_seq;
    /* ASU / VSU8 hardware scaler parameters (valid when scale_en == true) */
    uint32_t scale_mode;         /* 0=RGB/444/YUYV-VSU8, 1=YUV420/422 */
    uint32_t scale_lb_mode;      /* ASU 2-line mode for RGB > 2048 px */
    uint32_t scale_out_size;     /* (dst_h-1)<<16 | (dst_w-1) */
    uint32_t scale_y_in_size;    /* (src_h-1)<<16 | (src_w-1) */
    uint32_t scale_c_in_size;    /* (c_h-1)<<16 | (c_w-1) */
    uint32_t scale_y_hstep;      /* Q20 (1.0 = 0x100000) */
    uint32_t scale_y_vstep;      /* Q20 */
    uint32_t scale_y_hphase;     /* Q20 */
    uint32_t scale_y_vphase;     /* Q20 */
    uint32_t scale_c_hstep;      /* Q20 */
    uint32_t scale_c_vstep;      /* Q20 */
    uint32_t scale_c_hphase;     /* Q20 */
    uint32_t scale_c_vphase;     /* Q20 (24-bit signed, -0.25 = 0xFC0000 for YUV420) */
    uint32_t bld_in_size;
    uint32_t bld_in_coord;
    bool premultiplied;
} DE352_HW_PLANE_REG;

typedef struct {
    uint32_t disp_index;
    uint32_t out_width;
    uint32_t out_height;
    uint32_t bld_base;
    uint32_t pipe_count;         /* Active pipes sorted bottom-to-top (0..4) */
    DE352_HW_PLANE_REG pipes[DE352_MAX_PLANES_PER_DISP];
    uint32_t bld_en;
    uint32_t bld_rout_ctl;
    uint32_t bld_premul_ctl;
} DE352_PLANE_PLAN;

/* Format capability helpers */
bool De352FormatIsYuv(DE352_PIXEL_FORMAT fmt);
bool De352ChannelIsVi(DE352_CHANNEL_ID ch);
uint32_t De352FormatHwCode(DE352_PIXEL_FORMAT fmt, uint32_t *out_vi_ui_sel, uint32_t *out_bpp0);
uint32_t De352ChannelOvlBase(DE352_CHANNEL_ID ch);
uint32_t De352ChannelCscBase(DE352_CHANNEL_ID ch);
uint32_t De352ChannelScalerBase(DE352_CHANNEL_ID ch);
uint32_t De352ChannelLineBuffer(DE352_CHANNEL_ID ch);
uint32_t De352ChannelTfbdBase(DE352_CHANNEL_ID ch);
uint32_t De352Tfbc16x4HeaderBytes(uint32_t width, uint32_t height);

/*
 * Validate, clip against [0..out_w, 0..out_h), sort by z_order, and build the
 * complete DE352 OVL + BLD register plan for display 0 or 1.
 */
bool De352PlanPlanes(
    uint32_t disp_index,
    uint32_t out_width,
    uint32_t out_height,
    const DE352_PLANE_DESC *planes,
    uint32_t plane_count,
    DE352_PLANE_PLAN *out_plan);

/*
 * Convert a Windows WDDM pointer bitmap (Monochrome 1bpp AND+XOR, Color 32bpp
 * ARGB, or MaskedColor 32bpp) into a 64x64 linear ARGB8888 hardware cursor.
 * cursor_type: 0 = Monochrome, 1 = Color, 2 = MaskedColor.
 */
bool De352ConvertCursorToArgb(
    uint32_t cursor_type,
    uint32_t width,
    uint32_t height,
    uint32_t src_pitch,
    const uint8_t *src_pixels,
    uint32_t *dst_argb64x64);

#ifdef __cplusplus
}
#endif

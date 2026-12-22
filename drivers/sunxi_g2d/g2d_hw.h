/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef SUNXI_G2D_HW_H
#define SUNXI_G2D_HW_H

#ifdef _KERNEL_MODE
#include <ntddk.h>
typedef UINT8  uint8_t;
typedef UINT16 uint16_t;
typedef UINT32 uint32_t;
typedef UINT64 uint64_t;
typedef INT32  int32_t;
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
 * Allwinner A733 (sun60iw2) G2D: MMIO base 0x05440000, 0x30000 bytes,
 * GIC SPI 51 (GSIV 83). Register layout as in the Allwinner BSP
 * (drivers/g2d/g2d_rcq: g2d_mixer_type.h, g2d_top_type.h,
 * g2d_rotate_type.h); only the facts (offsets, bit positions, codes) are
 * used here. The mixer is programmed directly (no RCQ command queue):
 * write the registers, enable the finish interrupt, set start.
 */
#define SUNXI_G2D_MIN_MMIO_BYTES       0x29000u

/* Block bases */
#define SUNXI_G2D_TOP_BASE             0x00000u
#define SUNXI_G2D_MIXER_BASE           0x00100u
#define SUNXI_G2D_BLD_BASE             0x00400u
#define SUNXI_G2D_V0_BASE              0x00800u
#define SUNXI_G2D_UI0_BASE             0x01000u
#define SUNXI_G2D_UI1_BASE             0x01800u
#define SUNXI_G2D_UI2_BASE             0x02000u
#define SUNXI_G2D_WB_BASE              0x03000u
#define SUNXI_G2D_VSU_BASE             0x08000u
#define SUNXI_G2D_ROT_BASE             0x28000u

/* TOP */
#define SUNXI_G2D_SCLK_GATE            0x00000u
#define SUNXI_G2D_HCLK_GATE            0x00004u
#define SUNXI_G2D_AHB_RST              0x00008u /* 1 = out of reset */
#define SUNXI_G2D_SCLK_DIV             0x0000Cu
#define SUNXI_G2D_VERSION              0x00010u /* IP version in [31:16] */
#define SUNXI_G2D_MCLK_GATE            0x00018u /* bit 0 */
#define SUNXI_G2D_RCQ_IRQ_CTL          0x00020u
#define SUNXI_G2D_RCQ_STATUS           0x00024u
#define SUNXI_G2D_RCQ_CTRL             0x00028u

#define SUNXI_G2D_GATE_MIXER           (1u << 0)
#define SUNXI_G2D_GATE_ROT             (1u << 1)
#define SUNXI_G2D_RST_MIXER_RELEASE    (1u << 0)
#define SUNXI_G2D_RST_ROT_RELEASE      (1u << 1)
#define SUNXI_G2D_MCLK_GATE_EN         (1u << 0)

/* MIXER global */
#define SUNXI_G2D_MIXER_CTL            0x00100u
#define SUNXI_G2D_MIXER_INT            0x00104u
#define SUNXI_G2D_MIXER_CTL_START      (1u << 31)
#define SUNXI_G2D_MIXER_INT_FINISH     (1u << 0) /* write 1 to clear */
#define SUNXI_G2D_MIXER_INT_FINISH_EN  (1u << 4)

/* Overlay layer attribute (V0 and UI), common bits */
#define SUNXI_G2D_LAY_ATTR_EN          (1u << 0)
#define SUNXI_G2D_LAY_ALPHA_PIXEL      (0u << 1)
#define SUNXI_G2D_LAY_ALPHA_GLOBAL     (1u << 1)
#define SUNXI_G2D_LAY_ALPHA_MIXED      (2u << 1)
#define SUNXI_G2D_LAY_FILL_EN          (1u << 4)
#define SUNXI_G2D_LAY_FMT_SHIFT        8u       /* V0: 6 bits, UI: 5 bits */
#define SUNXI_G2D_LAY_PREMUL_SHIFT     16u
#define SUNXI_G2D_LAY_PREMUL           (1u << 16) /* layer multiplies its colour by its alpha */
#define SUNXI_G2D_LAY_GALPHA_SHIFT     24u

/* V0 video layer (YUV capable, feeds the scaler) */
#define SUNXI_G2D_V0_ATTR              (SUNXI_G2D_V0_BASE + 0x00u)
#define SUNXI_G2D_V0_MEM               (SUNXI_G2D_V0_BASE + 0x04u) /* (h-1)<<16 | (w-1) */
#define SUNXI_G2D_V0_COOR              (SUNXI_G2D_V0_BASE + 0x08u)
#define SUNXI_G2D_V0_PITCH0            (SUNXI_G2D_V0_BASE + 0x0Cu) /* bytes */
#define SUNXI_G2D_V0_PITCH1            (SUNXI_G2D_V0_BASE + 0x10u)
#define SUNXI_G2D_V0_PITCH2            (SUNXI_G2D_V0_BASE + 0x14u)
#define SUNXI_G2D_V0_LADDR0            (SUNXI_G2D_V0_BASE + 0x18u)
#define SUNXI_G2D_V0_LADDR1            (SUNXI_G2D_V0_BASE + 0x1Cu)
#define SUNXI_G2D_V0_LADDR2            (SUNXI_G2D_V0_BASE + 0x20u)
#define SUNXI_G2D_V0_FILLC             (SUNXI_G2D_V0_BASE + 0x24u)
#define SUNXI_G2D_V0_HADDR             (SUNXI_G2D_V0_BASE + 0x28u) /* [7:0]=0, [15:8]=1, [23:16]=2 */
#define SUNXI_G2D_V0_WINSIZE           (SUNXI_G2D_V0_BASE + 0x2Cu)
#define SUNXI_G2D_V0_HDS0              (SUNXI_G2D_V0_BASE + 0x30u)
#define SUNXI_G2D_V0_HDS1              (SUNXI_G2D_V0_BASE + 0x34u)
#define SUNXI_G2D_V0_VDS0              (SUNXI_G2D_V0_BASE + 0x38u)
#define SUNXI_G2D_V0_VDS1              (SUNXI_G2D_V0_BASE + 0x3Cu)

/* UI layers (RGB only); offsets inside one UI block */
#define SUNXI_G2D_UI_ATTR              0x00u
#define SUNXI_G2D_UI_MEM               0x04u
#define SUNXI_G2D_UI_COOR              0x08u
#define SUNXI_G2D_UI_PITCH             0x0Cu
#define SUNXI_G2D_UI_LADDR             0x10u
#define SUNXI_G2D_UI_FILLC             0x14u
#define SUNXI_G2D_UI_HADDR             0x18u
#define SUNXI_G2D_UI_WINSIZE           0x1Cu

/* Blender */
#define SUNXI_G2D_BLD_EN_CTRL          (SUNXI_G2D_BLD_BASE + 0x00u)
#define SUNXI_G2D_BLD_FILLC(i)         (SUNXI_G2D_BLD_BASE + 0x10u + 4u * (i))
#define SUNXI_G2D_BLD_MEM_SIZE(i)      (SUNXI_G2D_BLD_BASE + 0x20u + 4u * (i))
#define SUNXI_G2D_BLD_MEM_COOR(i)      (SUNXI_G2D_BLD_BASE + 0x30u + 4u * (i))
#define SUNXI_G2D_BLD_PREMUL           (SUNXI_G2D_BLD_BASE + 0x40u)
#define SUNXI_G2D_BLD_BK_COLOR         (SUNXI_G2D_BLD_BASE + 0x44u)
#define SUNXI_G2D_BLD_OUT_SIZE         (SUNXI_G2D_BLD_BASE + 0x48u)
#define SUNXI_G2D_BLD_CTRL             (SUNXI_G2D_BLD_BASE + 0x4Cu) /* Porter-Duff factors */
#define SUNXI_G2D_BLD_CK_CTRL          (SUNXI_G2D_BLD_BASE + 0x50u)
#define SUNXI_G2D_BLD_CK_CFG           (SUNXI_G2D_BLD_BASE + 0x54u)
#define SUNXI_G2D_BLD_OUT_COLOR        (SUNXI_G2D_BLD_BASE + 0x60u)
#define SUNXI_G2D_BLD_ROP_CTRL         (SUNXI_G2D_BLD_BASE + 0x80u)
#define SUNXI_G2D_BLD_ROP_CH3_INDEX0   (SUNXI_G2D_BLD_BASE + 0x84u)
#define SUNXI_G2D_BLD_CS_CTRL          (SUNXI_G2D_BLD_BASE + 0x100u)
/* CSCn: three rows (R/Y, G/U, B/V) of { c0, c1, c2, const } */
#define SUNXI_G2D_BLD_CSC(n, i)        (SUNXI_G2D_BLD_BASE + 0x110u + 0x30u * (n) + 4u * (i))

#define SUNXI_G2D_BLD_P0_FCEN          (1u << 0)
#define SUNXI_G2D_BLD_P1_FCEN          (1u << 1)
#define SUNXI_G2D_BLD_P0_EN            (1u << 8)
#define SUNXI_G2D_BLD_P1_EN            (1u << 9)
#define SUNXI_G2D_BLD_OUT_PREMUL       (1u << 0)
#define SUNXI_G2D_BLD_OUT_YUV          (1u << 1) /* blender works in YUV (video source) */
#define SUNXI_G2D_BLD_ROP_DEFAULT      0xF0u
#define SUNXI_G2D_BLD_ROP_CH3_DEFAULT  0x41000u
#define SUNXI_G2D_BLD_YUV_BLACK        0x00108080u

/* Write-back */
#define SUNXI_G2D_WB_ATTR              (SUNXI_G2D_WB_BASE + 0x00u) /* format [5:0] */
#define SUNXI_G2D_WB_SIZE              (SUNXI_G2D_WB_BASE + 0x04u)
#define SUNXI_G2D_WB_PITCH0            (SUNXI_G2D_WB_BASE + 0x08u)
#define SUNXI_G2D_WB_PITCH1            (SUNXI_G2D_WB_BASE + 0x0Cu)
#define SUNXI_G2D_WB_PITCH2            (SUNXI_G2D_WB_BASE + 0x10u)
#define SUNXI_G2D_WB_LADDR0            (SUNXI_G2D_WB_BASE + 0x14u)
#define SUNXI_G2D_WB_HADDR0            (SUNXI_G2D_WB_BASE + 0x18u)
#define SUNXI_G2D_WB_LADDR1            (SUNXI_G2D_WB_BASE + 0x1Cu)
#define SUNXI_G2D_WB_HADDR1            (SUNXI_G2D_WB_BASE + 0x20u)
#define SUNXI_G2D_WB_LADDR2            (SUNXI_G2D_WB_BASE + 0x24u)
#define SUNXI_G2D_WB_HADDR2            (SUNXI_G2D_WB_BASE + 0x28u)

/* Video scaler (VSU) */
#define SUNXI_G2D_VSU_CTRL             (SUNXI_G2D_VSU_BASE + 0x00u)
#define SUNXI_G2D_VSU_OUT_SIZE         (SUNXI_G2D_VSU_BASE + 0x40u)
#define SUNXI_G2D_VSU_GLB_ALPHA        (SUNXI_G2D_VSU_BASE + 0x44u)
#define SUNXI_G2D_VSU_Y_SIZE           (SUNXI_G2D_VSU_BASE + 0x80u)
#define SUNXI_G2D_VSU_Y_HSTEP          (SUNXI_G2D_VSU_BASE + 0x88u)
#define SUNXI_G2D_VSU_Y_VSTEP          (SUNXI_G2D_VSU_BASE + 0x8Cu)
#define SUNXI_G2D_VSU_Y_HPHASE         (SUNXI_G2D_VSU_BASE + 0x90u)
#define SUNXI_G2D_VSU_Y_VPHASE         (SUNXI_G2D_VSU_BASE + 0x98u)
#define SUNXI_G2D_VSU_C_SIZE           (SUNXI_G2D_VSU_BASE + 0xC0u)
#define SUNXI_G2D_VSU_C_HSTEP          (SUNXI_G2D_VSU_BASE + 0xC8u)
#define SUNXI_G2D_VSU_C_VSTEP          (SUNXI_G2D_VSU_BASE + 0xCCu)
#define SUNXI_G2D_VSU_C_HPHASE         (SUNXI_G2D_VSU_BASE + 0xD0u)
#define SUNXI_G2D_VSU_C_VPHASE         (SUNXI_G2D_VSU_BASE + 0xD8u)
#define SUNXI_G2D_VSU_Y_HCOEF(p)       (SUNXI_G2D_VSU_BASE + 0x200u + 4u * (p))
#define SUNXI_G2D_VSU_Y_VCOEF(p)       (SUNXI_G2D_VSU_BASE + 0x300u + 4u * (p))
#define SUNXI_G2D_VSU_C_HCOEF(p)       (SUNXI_G2D_VSU_BASE + 0x400u + 4u * (p))

#define SUNXI_G2D_VSU_EN               (1u << 0)
#define SUNXI_G2D_VSU_COEF_ACCESS      (1u << 8)
#define SUNXI_G2D_VSU_FILTER_YUV       (1u << 16) /* semi-planar / planar YUV source */
#define SUNXI_G2D_VSU_PHASES           32u
#define SUNXI_G2D_VSU_STEP_FRAC_BITS   19u
#define SUNXI_G2D_VSU_MAX_IN_WIDTH     2048u      /* wider inputs need the V0 coarse decimator */

/* Rotator */
#define SUNXI_G2D_ROT_CTL              (SUNXI_G2D_ROT_BASE + 0x00u)
#define SUNXI_G2D_ROT_INT              (SUNXI_G2D_ROT_BASE + 0x04u)
#define SUNXI_G2D_ROT_TIMEOUT          (SUNXI_G2D_ROT_BASE + 0x08u)
#define SUNXI_G2D_ROT_IFMT             (SUNXI_G2D_ROT_BASE + 0x20u)
#define SUNXI_G2D_ROT_ISIZE            (SUNXI_G2D_ROT_BASE + 0x24u)
#define SUNXI_G2D_ROT_IPITCH0          (SUNXI_G2D_ROT_BASE + 0x30u)
#define SUNXI_G2D_ROT_ILADDR0          (SUNXI_G2D_ROT_BASE + 0x40u)
#define SUNXI_G2D_ROT_IHADDR0          (SUNXI_G2D_ROT_BASE + 0x44u)
#define SUNXI_G2D_ROT_OSIZE            (SUNXI_G2D_ROT_BASE + 0x84u)
#define SUNXI_G2D_ROT_OPITCH0          (SUNXI_G2D_ROT_BASE + 0x90u)
#define SUNXI_G2D_ROT_OLADDR0          (SUNXI_G2D_ROT_BASE + 0xA0u)
#define SUNXI_G2D_ROT_OHADDR0          (SUNXI_G2D_ROT_BASE + 0xA4u)

#define SUNXI_G2D_ROT_CTL_MODE_ROT     (1u << 0)  /* mode_sel [1:0] = 1 */
#define SUNXI_G2D_ROT_CTL_DEGREE_SHIFT 4u         /* [5:4]: 0, 90, 180, 270 */
#define SUNXI_G2D_ROT_CTL_VFLIP        (1u << 6)
#define SUNXI_G2D_ROT_CTL_HFLIP        (1u << 7)
#define SUNXI_G2D_ROT_CTL_START        (1u << 31)
#define SUNXI_G2D_ROT_INT_FINISH       (1u << 0)  /* write 1 to clear */
#define SUNXI_G2D_ROT_INT_FINISH_EN    (1u << 16)

/* Hardware format codes */
#define SUNXI_G2D_HWFMT_ARGB8888       0x00u /* memory B,G,R,A = DXGI B8G8R8A8 */
#define SUNXI_G2D_HWFMT_RGB565         0x0Au
#define SUNXI_G2D_HWFMT_YUYV           0x20u /* memory Y0,U0,Y1,V0 */
#define SUNXI_G2D_HWFMT_NV12           0x28u /* Y plane + U,V interleaved */
#define SUNXI_G2D_HWFMT_NV21           0x29u /* Y plane + V,U interleaved */
#define SUNXI_G2D_HWFMT_LAST_RGB       0x17u /* codes above are YUV */

/* Driver-level pixel format IDs (BLIT_BGRA8 = 1, BLIT_RGB565 = 2) */
#define SUNXI_G2D_FMT_BGRA8            1u
#define SUNXI_G2D_FMT_RGB565           2u
#define SUNXI_G2D_FMT_NV12             3u
#define SUNXI_G2D_FMT_NV21             4u
#define SUNXI_G2D_FMT_YUYV             5u
/* Video formats, interface 2 (SunxiG2dHwStartVideo only). Memory order. */
#define SUNXI_G2D_FMT_UYVY             6u  /* U0 Y0 V0 Y1 */
#define SUNXI_G2D_FMT_YVYU             7u  /* Y0 V0 Y1 U0 */
#define SUNXI_G2D_FMT_VYUY             8u  /* V0 Y0 U0 Y1 */
#define SUNXI_G2D_FMT_NV16             9u  /* Y plane + U,V interleaved, 4:2:2 */
#define SUNXI_G2D_FMT_NV61             10u /* Y plane + V,U interleaved, 4:2:2 */
#define SUNXI_G2D_FMT_I422             11u /* Y, U, V planes, 4:2:2 */
#define SUNXI_G2D_FMT_I420             12u /* Y, U, V planes, 4:2:0 */
#define SUNXI_G2D_FMT_YV12             13u /* Y, V, U planes, 4:2:0 (plane 1 is V) */
#define SUNXI_G2D_FMT_RGBA8            14u /* R G B A */
#define SUNXI_G2D_FMT_RGB24            15u /* B G R (D3DFMT_R8G8B8 / Windows 24-bit DIB) */
/* More RGB orders (memory byte order, low address first) and YUV layouts: video path only. */
#define SUNXI_G2D_FMT_BGRX8            16u /* B G R x  (DXGI B8G8R8X8) */
#define SUNXI_G2D_FMT_RGBX8            17u /* R G B x */
#define SUNXI_G2D_FMT_ABGR8            18u /* A B G R */
#define SUNXI_G2D_FMT_ARGB8            19u /* A R G B */
#define SUNXI_G2D_FMT_BGR24            20u /* R G B */
#define SUNXI_G2D_FMT_BGR565           21u /* 16-bit: B [15:11], G, R [4:0] */
#define SUNXI_G2D_FMT_BGRA4            22u /* 16-bit: A [15:12], R, G, B [3:0] (DXGI B4G4R4A4) */
#define SUNXI_G2D_FMT_BGR5A1           23u /* 16-bit: A [15], R, G, B [4:0] (DXGI B5G5R5A1) */
#define SUNXI_G2D_FMT_RGB10A2          24u /* 32-bit: A [31:30], B, G, R [9:0] (DXGI R10G10B10A2) */
#define SUNXI_G2D_FMT_BGR10A2          25u /* 32-bit: A [31:30], R, G, B [9:0] */
#define SUNXI_G2D_FMT_Y8               26u /* luma only */
#define SUNXI_G2D_FMT_NV24             27u /* Y plane + U,V interleaved, 4:4:4 */
#define SUNXI_G2D_FMT_NV42             28u /* Y plane + V,U interleaved, 4:4:4 */
#define SUNXI_G2D_FMT_I444             29u /* Y, U, V planes, 4:4:4 */

#define SUNXI_G2D_HWFMT_ABGR8888       0x01u
#define SUNXI_G2D_HWFMT_RGB888         0x08u
#define SUNXI_G2D_HWFMT_UYVY           0x21u
#define SUNXI_G2D_HWFMT_YVYU           0x22u
#define SUNXI_G2D_HWFMT_VYUY           0x23u
#define SUNXI_G2D_HWFMT_NV16           0x24u
#define SUNXI_G2D_HWFMT_NV61           0x25u
#define SUNXI_G2D_HWFMT_YUV422P        0x26u
#define SUNXI_G2D_HWFMT_YUV420P        0x2Au
/* BSP g2d_fmt_enh: the 32-bit word's channel order, most significant first. */
#define SUNXI_G2D_HWFMT_RGBA8888       0x02u /* memory A,B,G,R */
#define SUNXI_G2D_HWFMT_BGRA8888       0x03u /* memory A,R,G,B */
#define SUNXI_G2D_HWFMT_XRGB8888       0x04u /* memory B,G,R,x */
#define SUNXI_G2D_HWFMT_XBGR8888       0x05u /* memory R,G,B,x */
#define SUNXI_G2D_HWFMT_BGR888         0x09u /* memory R,G,B */
#define SUNXI_G2D_HWFMT_BGR565         0x0Bu
#define SUNXI_G2D_HWFMT_ARGB4444       0x0Cu
#define SUNXI_G2D_HWFMT_ARGB1555       0x10u
#define SUNXI_G2D_HWFMT_ARGB2101010    0x14u
#define SUNXI_G2D_HWFMT_ABGR2101010    0x15u
#define SUNXI_G2D_HWFMT_Y8             0x30u
#define SUNXI_G2D_HWFMT_NV24           0x31u /* YUV444UVC_V1U1V0U0: memory U,V */
#define SUNXI_G2D_HWFMT_NV42           0x32u
#define SUNXI_G2D_HWFMT_YUV444P        0x33u

/* Largest mixer layer the driver accepts (the size fields hold 13 bits). */
#define SUNXI_G2D_MAX_DIM              4096u
#define SUNXI_G2D_MAX_ROT_DIM          4096u

/* Porter-Duff blend modes */
typedef enum {
    SunxiG2dBlendSrc     = 0u,
    SunxiG2dBlendSrcOver = 1u,
    SunxiG2dBlendDstOver = 2u,
    SunxiG2dBlendSrcIn   = 3u,
    SunxiG2dBlendDstIn   = 4u,
    SunxiG2dBlendAdd     = 5u
} SUNXI_G2D_BLEND_MODE;

typedef enum {
    SunxiG2dRot0    = 0u,
    SunxiG2dRot90   = 1u,
    SunxiG2dRot180  = 2u,
    SunxiG2dRot270  = 3u,
    SunxiG2dFlipH   = 4u,
    SunxiG2dFlipV   = 5u
} SUNXI_G2D_ROT_MODE;

typedef struct {
    void *Context;
    uint32_t (*Read32)(void *ctx, uint32_t offset);
    void (*Write32)(void *ctx, uint32_t offset, uint32_t value);
} SUNXI_G2D_HW_IO;

typedef struct {
    uint64_t DstPhys;
    uint32_t Width;
    uint32_t Height;
    uint32_t DstPitch;
    uint32_t Format; /* SUNXI_G2D_FMT_BGRA8 or SUNXI_G2D_FMT_RGB565 */
    uint32_t FillArgb;
    uint32_t DstX;
    uint32_t DstY;
} SUNXI_G2D_FILL_DESC;

typedef struct {
    uint64_t SrcPhys;
    uint64_t DstPhys;
    uint32_t Width;
    uint32_t Height;
    uint32_t SrcPitch;
    uint32_t DstPitch;
    uint32_t Format; /* SUNXI_G2D_FMT_BGRA8 or SUNXI_G2D_FMT_RGB565 */
    uint32_t SrcX;
    uint32_t SrcY;
    uint32_t DstX;
    uint32_t DstY;
} SUNXI_G2D_BLIT_DESC;

typedef struct {
    uint64_t SrcPhys;       /* foreground (top layer) */
    uint64_t BgPhys;        /* background (bottom layer) */
    uint64_t DstPhys;
    uint32_t Width;
    uint32_t Height;
    uint32_t SrcPitch;
    uint32_t BgPitch;
    uint32_t DstPitch;
    uint32_t Format;        /* BGRA8 or RGB565 */
    SUNXI_G2D_BLEND_MODE Mode;
    uint8_t  GlobalAlpha;   /* 0..255 */
    uint8_t  UseGlobalAlpha;/* 0=pixel, 1=global, 2=pixel*global */
    uint16_t Reserved;
} SUNXI_G2D_BLEND_DESC;

typedef struct {
    uint64_t SrcPhys0;      /* Y or packed RGB/YUYV */
    uint64_t SrcPhys1;      /* UV plane for NV12/NV21 */
    uint64_t DstPhys0;
    uint64_t DstPhys1;
    uint32_t SrcWidth;
    uint32_t SrcHeight;
    uint32_t DstWidth;
    uint32_t DstHeight;
    uint32_t SrcPitch0;
    uint32_t SrcPitch1;
    uint32_t DstPitch0;
    uint32_t DstPitch1;
    uint32_t SrcFormat;     /* SUNXI_G2D_FMT_* */
    uint32_t DstFormat;     /* SUNXI_G2D_FMT_BGRA8 / RGB565 */
    bool     Bt709;
} SUNXI_G2D_SCALE_CSC_DESC;

typedef struct {
    uint64_t SrcPhys;
    uint64_t DstPhys;
    uint32_t SrcWidth;
    uint32_t SrcHeight;
    uint32_t SrcPitch;
    uint32_t DstPitch;
    uint32_t Format;
    SUNXI_G2D_ROT_MODE Mode;
} SUNXI_G2D_ROT_DESC;

typedef enum {
    SunxiG2dColorBt601  = 0u,
    SunxiG2dColorBt709  = 1u,
    SunxiG2dColorBt2020 = 2u
} SUNXI_G2D_COLOR_SPACE;

#define SUNXI_G2D_VIDEO_SRC_FULL_RANGE (1u << 0) /* YUV source uses 0..255 */
#define SUNXI_G2D_VIDEO_DST_FULL_RANGE (1u << 1) /* YUV destination uses 0..255 */
/* Ignore the source's per-pixel alpha (global alpha 0xFF): a plain copy /
 * format conversion. Without it the blender does source-over against
 * nothing, so pixels with alpha 0 come out black (a D3D present blt copies
 * colours whatever their alpha). */
#define SUNXI_G2D_VIDEO_OPAQUE         (1u << 2)

/* One surface of a video job: up to three planes (Y / packed, U or UV, V),
 * byte pitches, the whole surface size and the rectangle used in it. For
 * 4:2:x formats the rectangle's x (and y for 4:2:0) must be even. */
typedef struct {
    uint64_t Phys[3];
    uint32_t Pitch[3];
    uint32_t Format;       /* SUNXI_G2D_FMT_* */
    uint32_t Width;        /* surface */
    uint32_t Height;
    uint32_t X;            /* rectangle */
    uint32_t Y;
    uint32_t W;
    uint32_t H;
} SUNXI_G2D_VIDEO_SURFACE;

/* Scale + colour conversion between any two video/RGB surfaces, rectangle
 * to rectangle (interface 2). YUV -> YUV is converted in YUV; YUV <-> RGB
 * through the blender CSC; RGB -> RGB is a (scaled) format conversion. */
typedef struct {
    SUNXI_G2D_VIDEO_SURFACE Src;
    SUNXI_G2D_VIDEO_SURFACE Dst;
    SUNXI_G2D_COLOR_SPACE ColorSpace;
    uint32_t Flags;        /* SUNXI_G2D_VIDEO_* */
} SUNXI_G2D_VIDEO_DESC;

/* Largest output width of the scaler; wider inputs are decimated first. */
#define SUNXI_G2D_VSU_MAX_OUT_WIDTH    2048u

uint32_t SunxiG2dHwReadVersion(const SUNXI_G2D_HW_IO *io);
void SunxiG2dHwResetAll(const SUNXI_G2D_HW_IO *io);
void SunxiG2dHwQuiesce(const SUNXI_G2D_HW_IO *io);
bool SunxiG2dHwStartFill(const SUNXI_G2D_HW_IO *io, const SUNXI_G2D_FILL_DESC *desc);
bool SunxiG2dHwStartBlit(const SUNXI_G2D_HW_IO *io, const SUNXI_G2D_BLIT_DESC *desc);
bool SunxiG2dHwStartBlend(const SUNXI_G2D_HW_IO *io, const SUNXI_G2D_BLEND_DESC *desc);
bool SunxiG2dHwStartScaleCsc(const SUNXI_G2D_HW_IO *io, const SUNXI_G2D_SCALE_CSC_DESC *desc);
bool SunxiG2dHwStartRotate(const SUNXI_G2D_HW_IO *io, const SUNXI_G2D_ROT_DESC *desc);
bool SunxiG2dHwStartVideo(const SUNXI_G2D_HW_IO *io, const SUNXI_G2D_VIDEO_DESC *desc);

/* Exposed for the host test: the CSC rows (12 words) the video path uses. */
void SunxiG2dHwCscTable(bool toRgb, SUNXI_G2D_COLOR_SPACE cs, bool fullRange, uint32_t out[12]);

/* Returns bitmask: bit 0 = mixer completed, bit 1 = rotator completed. */
uint32_t SunxiG2dHwAckIrq(const SUNXI_G2D_HW_IO *io);

/* Exposed for the host test: one CSC row set (12 words) for limited-range
 * YUV to full-range RGB, BT.601 (bt709 = false) or BT.709. */
void SunxiG2dHwCscYuvToRgb(bool bt709, uint32_t out[12]);

#endif

#pragma once
/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "edid.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    DSI_FMT_RGB888  = 0, /* 24 bpp, DT 0x3E */
    DSI_FMT_RGB666  = 1, /* 24 bpp unpacked, DT 0x2E */
    DSI_FMT_RGB666P = 2, /* 18 bpp packed, DT 0x1E */
    DSI_FMT_RGB565  = 3, /* 16 bpp, DT 0x0E */
} DSI_PIXEL_FORMAT;

typedef enum {
    DSI_MODE_VIDEO_BURST      = 0,
    DSI_MODE_VIDEO_SYNC_PULSE = 1,
    DSI_MODE_VIDEO_SYNC_EVENT = 2,
    DSI_MODE_COMMAND          = 3,
} DSI_VIDEO_MODE;

/* MIPI DSI processor-to-peripheral packet data types. */
#define DSI_DT_VSS           0x01u
#define DSI_DT_VSE           0x11u
#define DSI_DT_HSS           0x21u
#define DSI_DT_HSE           0x31u
#define DSI_DT_GEN_WR_0P     0x03u
#define DSI_DT_GEN_WR_1P     0x13u
#define DSI_DT_GEN_WR_2P     0x23u
#define DSI_DT_DCS_WR_0P     0x05u
#define DSI_DT_DCS_WR_1P     0x15u
#define DSI_DT_DCS_RD_0P     0x06u
#define DSI_DT_BLK           0x19u
#define DSI_DT_GEN_LONG_WR   0x29u
#define DSI_DT_DCS_LONG_WR   0x39u
#define DSI_DT_MAX_RET_SIZE  0x37u
#define DSI_DT_PPS_WR        0x0Au /* VESA DSC 1.1 Picture Parameter Set */
#define DSI_DT_COMPRESSED    0x0Bu /* MIPI DSI Compressed Pixel Stream (DSC 1.1) */
#define DSI_DT_PIXEL_RGB888  0x3Eu

typedef struct {
    uint32_t n;       /* PLL feedback N (actual multiplier written to reg) */
    uint32_t p;       /* Pre-divider register field (0 => /1) */
    uint32_t m0;      /* HS div0 register field (div - 1) */
    uint32_t m1;      /* HS div1 register field (div - 1) */
    uint32_t m2;      /* LS div0 register field (div - 1) */
    uint32_t m3;      /* LS div1 register field (div - 1) */
    uint32_t vco_hz;
    uint32_t hs_hz;
    uint32_t ls_hz;
} DSI_DISPLL_CONFIG;

typedef struct {
    uint32_t bpp;
    uint32_t dsi_div;
    uint32_t pixel_dt;
    uint32_t pixel_wc;
    uint32_t hsa_wc;
    uint32_t hbp_wc;
    uint32_t hfp_wc;
    uint32_t hblk_wc;
    uint32_t vblk_wc;
    uint32_t drq_mode;
    uint32_t drq_set;
    uint32_t burst_line_num;
    uint32_t burst_sync_point;
    uint32_t burst_edge0;
    uint32_t burst_edge1;
    uint32_t burst_tri_delay;
    uint32_t hsa_hse_dis;
    uint32_t hbp_dis;
    uint32_t tcon_start_delay;
    uint32_t tcon_block_space;
    uint32_t tcon_safe_period;
} DSI_TIMING_PARAMS;

uint32_t DsiFormatBpp(DSI_PIXEL_FORMAT fmt);
uint8_t  DsiCalcEcc(uint32_t hdr24);
uint16_t DsiCalcCrc16(const uint8_t *data, size_t len);
uint16_t DsiCalcCrc16Repeat(uint8_t byte_val, size_t count);

bool DsiCalcDispll(
    uint32_t ref_hz,
    uint32_t pixel_clk_hz,
    uint32_t lanes,
    DSI_PIXEL_FORMAT fmt,
    DSI_VIDEO_MODE mode,
    DSI_DISPLL_CONFIG *out);

bool DsiCalcTimingParams(
    const DOD_TIMING *timing,
    uint32_t lanes,
    DSI_PIXEL_FORMAT fmt,
    DSI_VIDEO_MODE mode,
    DSI_TIMING_PARAMS *out);

/*
 * Build a complete wire-format MIPI DSI LP packet (short = 4 bytes, long = 4 + len + 2 bytes)
 * suitable for writing into Allwinner DSI_CMD_TX (max 256 bytes).
 */
size_t DsiBuildPacket(
    uint8_t vc,
    uint8_t dt,
    const uint8_t *payload,
    size_t payload_len,
    uint8_t *out_buf,
    size_t out_cap);

/*
 * Validate an ACPI `_DSD` `sunxi,dsi-init-seq` buffer formatted as a concatenation
 * of records: [delay_ms:u8, dt:u8, len:u8, payload[len]].
 * Returns true if well-formed and writes command count to *out_cmd_count.
 */
bool DsiValidateInitSeq(const uint8_t *buf, size_t len, uint32_t *out_cmd_count);

/*
 * VESA DSC 1.1 over MIPI DSI0 (#40):
 * Supports 3:1 RGB888 -> 8 bpp compressed stream with 128-byte PPS packet (DT=0x0A).
 */
typedef struct {
    uint32_t pic_width;
    uint32_t pic_height;
    uint32_t slice_width;
    uint32_t slice_height;
    uint32_t bpc;           /* 8 or 10 */
    uint32_t bpp_x16;       /* target bits_per_pixel * 16 (e.g. 8*16 = 128 for 3:1 RGB888) */
    uint32_t chunk_size;    /* bytes per compressed slice line */
    uint32_t slices_per_line;
    uint8_t  pps[128];
} DSI_DSC11_CONFIG;

bool DsiCalcDsc11Params(
    uint32_t width,
    uint32_t height,
    uint32_t slices_per_line,
    uint32_t slice_height,
    uint32_t bpc,
    uint32_t compressed_bpp,
    DSI_DSC11_CONFIG *out);

size_t DsiBuildDscPpsPacket(
    uint8_t vc,
    const DSI_DSC11_CONFIG *dsc,
    uint8_t *out_buf,
    size_t out_cap);

/*
 * Allwinner A733 TCON-LCD0 Dual-Channel LVDS & Parallel RGB calculators (#40).
 */
typedef struct {
    bool     dual_link;     /* false=single 4-lane, true=dual 8-lane */
    bool     bit_width_18;  /* false=24-bit (8-bit/ch), true=18-bit (6-bit/ch) */
    bool     jeida_mode;    /* false=VESA/NS, true=JEIDA */
    uint32_t lvds_if_reg;   /* TCON0_LVDS_IF_REG (0x84) */
    uint32_t lvds_ana0_reg; /* TCON0_LVDS_ANA0 (0x220) */
    uint32_t lvds_ana1_reg; /* TCON0_LVDS_ANA1 (0x224) */
    uint32_t dclk_div;      /* TCON0 DCLK divider (7 for single/dual LVDS) */
    uint32_t tcon_basic0;
    uint32_t tcon_basic1;
    uint32_t tcon_basic2;
    uint32_t tcon_basic3;
} TCON_LVDS_CONFIG;

bool TconLcdCalcLvdsParams(
    const DOD_TIMING *timing,
    bool dual_link,
    bool bit_width_18,
    bool jeida_mode,
    TCON_LVDS_CONFIG *out);

typedef struct {
    uint32_t bus_bits;      /* 16, 18, or 24 */
    bool     de_active_high;
    bool     dclk_invert;
    uint32_t hv_if_reg;     /* TCON0_HV_IF_REG (0x58) */
    uint32_t io_pol_reg;    /* TCON0_IO_POL_REG (0x88) */
    uint32_t tcon_basic0;
    uint32_t tcon_basic1;
    uint32_t tcon_basic2;
    uint32_t tcon_basic3;
} TCON_RGB_CONFIG;

bool TconLcdCalcRgbParams(
    const DOD_TIMING *timing,
    uint32_t bus_bits,
    bool de_active_high,
    bool dclk_invert,
    TCON_RGB_CONFIG *out);

#ifdef __cplusplus
}
#endif

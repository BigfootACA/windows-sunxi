/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "dsi_calc.h"
#include <string.h>

uint32_t DsiFormatBpp(DSI_PIXEL_FORMAT fmt)
{
    switch (fmt) {
    case DSI_FMT_RGB888:  return 24u;
    case DSI_FMT_RGB666:  return 24u;
    case DSI_FMT_RGB666P: return 18u;
    case DSI_FMT_RGB565:  return 16u;
    default:              return 0u;
    }
}

/* MIPI DSI 24-bit header Hamming(24,6) ECC per MIPI DSI specification. */
uint8_t DsiCalcEcc(uint32_t hdr24)
{
    static const uint32_t kMasks[6] = {
        0x00F12CB7u, /* P0: bits 0,1,2,4,5,7,10,11,13,16,20,21,22,23 */
        0x00F2555Bu, /* P1: bits 0,1,3,4,6,8,10,12,14,17,20,21,22,23 */
        0x00749A6Du, /* P2: bits 0,2,3,5,6,9,11,12,15,18,20,21,22 */
        0x00B8E38Eu, /* P3: bits 1,2,3,7,8,9,13,14,15,19,20,21,23 */
        0x00DF03F0u, /* P4: bits 4,5,6,7,8,9,16,17,18,19,20,22,23 */
        0x00EFFC00u, /* P5: bits 10,11,12,13,14,15,16,17,18,19,21,22,23 */
    };
    uint8_t ecc = 0u;
    uint32_t h = hdr24 & 0x00FFFFFFu;

    for (uint32_t p = 0u; p < 6u; ++p) {
        uint32_t v = h & kMasks[p];
        v ^= v >> 16;
        v ^= v >> 8;
        v ^= v >> 4;
        v ^= v >> 2;
        v ^= v >> 1;
        ecc |= (uint8_t)((v & 1u) << p);
    }
    return ecc;
}

uint16_t DsiCalcCrc16(const uint8_t *data, size_t len)
{
    uint16_t crc = 0xFFFFu;
    if (!data && len > 0u) return crc;

    for (size_t i = 0u; i < len; ++i) {
        uint8_t cur = data[i];
        for (uint32_t b = 0u; b < 8u; ++b) {
            if (((crc ^ cur) & 1u) != 0u) {
                crc = (uint16_t)((crc >> 1) ^ 0x8408u);
            } else {
                crc = (uint16_t)(crc >> 1);
            }
            cur >>= 1;
        }
    }
    return crc;
}

uint16_t DsiCalcCrc16Repeat(uint8_t byte_val, size_t count)
{
    uint16_t crc = 0xFFFFu;
    for (size_t i = 0u; i < count; ++i) {
        uint8_t cur = byte_val;
        for (uint32_t b = 0u; b < 8u; ++b) {
            if (((crc ^ cur) & 1u) != 0u) {
                crc = (uint16_t)((crc >> 1) ^ 0x8408u);
            } else {
                crc = (uint16_t)(crc >> 1);
            }
            cur >>= 1;
        }
    }
    return crc;
}

bool DsiCalcDispll(
    uint32_t ref_hz,
    uint32_t pixel_clk_hz,
    uint32_t lanes,
    DSI_PIXEL_FORMAT fmt,
    DSI_VIDEO_MODE mode,
    DSI_DISPLL_CONFIG *out)
{
    if (!out || (ref_hz != 24000000u && ref_hz != 26000000u)) return false;
    if (pixel_clk_hz == 0u || lanes == 0u || lanes > 4u) return false;
    uint32_t bpp = DsiFormatBpp(fmt);
    if (bpp == 0u || (bpp % lanes) != 0u) return false;

    uint64_t eff_pclk = pixel_clk_hz;
    if (mode == DSI_MODE_VIDEO_BURST) {
        eff_pclk = (eff_pclk * 10ULL) / 9ULL;
    }
    const uint32_t lcd_div = bpp / lanes;
    const uint64_t target_ls = eff_pclk;
    const uint64_t target_hs = eff_pclk * (uint64_t)lcd_div;
    if (target_hs == 0ULL || target_hs > 2520000000ULL) return false;

    /*
     * Prefer the BSP sunxi_displl_clk_set_rate low-VCO solution (lowest M with
     * VCO >= 1260 MHz, e.g. 26 MHz * 49 = 1274 MHz for 70 MHz 4-lane RGB888)
     * so Windows DISPLL reprogramming matches firmware and keeps ComboPHY/panel
     * lock stable. Fall back to the general [1260, 2520] MHz search if exact
     * HS/LS factoring is unavailable.
     */
    const uint64_t kVcoMin = 1260000000ULL;
    const uint64_t kVcoMax = 2520000000ULL;

    for (uint32_t m = 1u; m <= 64u; ++m) {
        uint64_t vco_ideal = target_hs * (uint64_t)m;
        if (vco_ideal < kVcoMin) continue;
        if (vco_ideal > kVcoMax) break;

        uint32_t n = (uint32_t)((vco_ideal + (ref_hz / 2u)) / (uint64_t)ref_hz);
        if (n < 12u || n > 255u) break;
        uint64_t vco = (uint64_t)ref_hz * (uint64_t)n;
        if (vco < kVcoMin) {
            ++n;
            vco = (uint64_t)ref_hz * (uint64_t)n;
        }
        if (n > 255u || vco > kVcoMax) break;

        /* Factor HS divider m = m0 * m1 (m0 in 1..4, m1 in 1..16). */
        uint32_t m0 = 1u, m1 = m;
        if (m1 > 16u) {
            for (m0 = 2u; m0 <= 4u; ++m0) {
                if ((m % m0) == 0u && (m / m0) <= 16u) {
                    m1 = m / m0;
                    break;
                }
            }
        }
        if (m0 > 4u || m1 > 16u || (m0 * m1) != m) break;

        /* Factor LS divider m * lcd_div = m2 * m3 (m2 in 1..4, m3 in 1..16). */
        uint32_t ls_div = m * lcd_div;
        uint32_t m2 = 0u, m3 = 0u;
        if ((ls_div % 3u) == 0u && (ls_div / 3u) <= 16u) {
            m2 = 3u; m3 = ls_div / 3u;
        } else if ((ls_div % 4u) == 0u && (ls_div / 4u) <= 16u) {
            m2 = 4u; m3 = ls_div / 4u;
        } else if ((ls_div % 2u) == 0u && (ls_div / 2u) <= 16u) {
            m2 = 2u; m3 = ls_div / 2u;
        } else if (ls_div <= 16u) {
            m2 = 1u; m3 = ls_div;
        }
        if (m2 == 0u) break;

        memset(out, 0, sizeof(*out));
        out->n = n;
        out->p = 0u;
        out->m0 = m0 - 1u;
        out->m1 = m1 - 1u;
        out->m2 = m2 - 1u;
        out->m3 = m3 - 1u;
        out->vco_hz = (uint32_t)vco;
        out->hs_hz = (uint32_t)(vco / (uint64_t)(m0 * m1));
        out->ls_hz = (uint32_t)(vco / (uint64_t)(m2 * m3));
        return true;
    }

    uint64_t best_err = ~0ULL;
    DSI_DISPLL_CONFIG best;
    memset(&best, 0, sizeof(best));
    bool found = false;

    for (uint32_t m0 = 1u; m0 <= 4u; ++m0) {
        for (uint32_t m1 = 1u; m1 <= 16u; ++m1) {
            uint32_t m_hs = m0 * m1;
            uint64_t vco_ideal = target_hs * (uint64_t)m_hs;
            if (vco_ideal < kVcoMin || vco_ideal > kVcoMax) continue;

            uint32_t n = (uint32_t)((vco_ideal + (ref_hz / 2u)) / (uint64_t)ref_hz);
            if (n < 12u || n > 255u) continue;
            uint64_t vco = (uint64_t)ref_hz * (uint64_t)n;
            if (vco < kVcoMin || vco > kVcoMax) continue;

            uint64_t actual_hs = vco / (uint64_t)m_hs;
            uint64_t hs_err = (actual_hs > target_hs) ? (actual_hs - target_hs) : (target_hs - actual_hs);

            /* Find best LS divider (m2 in 1..4, m3 in 1..16). */
            uint32_t best_m2 = 1u, best_m3 = 1u;
            uint64_t best_ls_err = ~0ULL;
            uint64_t best_ls = 0ULL;
            for (uint32_t m2 = 1u; m2 <= 4u; ++m2) {
                for (uint32_t m3 = 1u; m3 <= 16u; ++m3) {
                    uint64_t actual_ls = vco / (uint64_t)(m2 * m3);
                    uint64_t ls_err = (actual_ls > target_ls) ? (actual_ls - target_ls) : (target_ls - actual_ls);
                    if (ls_err < best_ls_err) {
                        best_ls_err = ls_err;
                        best_m2 = m2;
                        best_m3 = m3;
                        best_ls = actual_ls;
                    }
                }
            }

            uint64_t score = hs_err + best_ls_err * (uint64_t)lcd_div;
            if (score < best_err) {
                best_err = score;
                best.n = n;
                best.p = 0u;
                best.m0 = m0 - 1u;
                best.m1 = m1 - 1u;
                best.m2 = best_m2 - 1u;
                best.m3 = best_m3 - 1u;
                best.vco_hz = (uint32_t)vco;
                best.hs_hz = (uint32_t)actual_hs;
                best.ls_hz = (uint32_t)best_ls;
                found = true;
            }
        }
    }

    if (!found) return false;
    *out = best;
    return true;
}

bool DsiCalcTimingParams(
    const DOD_TIMING *timing,
    uint32_t lanes,
    DSI_PIXEL_FORMAT fmt,
    DSI_VIDEO_MODE mode,
    DSI_TIMING_PARAMS *out)
{
    if (!timing || !out || timing->width == 0u || timing->height == 0u ||
        lanes == 0u || lanes > 4u) {
        return false;
    }
    const uint32_t bpp = DsiFormatBpp(fmt);
    if (bpp == 0u || (bpp % lanes) != 0u) return false;

    const uint32_t x = timing->width;
    const uint32_t hfp = timing->hfront;
    const uint32_t hspw = timing->hsync;
    const uint32_t hbp = timing->hback;
    const uint32_t ht = x + hfp + hspw + hbp;
    const uint32_t vbp = timing->vback;
    const uint32_t dsi_div = bpp / lanes;

    memset(out, 0, sizeof(*out));
    out->bpp = bpp;
    out->dsi_div = dsi_div;
    out->pixel_dt = (mode == DSI_MODE_COMMAND)
                        ? DSI_DT_DCS_LONG_WR
                        : (DSI_DT_PIXEL_RGB888 - 0x10u * (uint32_t)fmt);
    out->pixel_wc = (mode == DSI_MODE_COMMAND)
                        ? (1u + (x * bpp) / 8u)
                        : ((x * bpp) / 8u);

    if (mode == DSI_MODE_VIDEO_BURST) {
        const uint32_t sync_point = 40u;
        uint32_t line_num = (ht * bpp) / (8u * lanes);
        line_num = (line_num * 10u) / 9u;
        uint32_t edge1 = sync_point + ((x + hbp + hspw + 20u) * bpp) / (8u * lanes);
        if (edge1 > line_num) edge1 = line_num;
        uint32_t edge0 = edge1 + ((x + 40u) * dsi_div) / 8u;
        edge0 = (edge0 > line_num) ? (edge0 - line_num) : 1u;

        out->hsa_hse_dis = 1u;
        out->hbp_dis = 0u;
        out->hsa_wc = 0u;
        uint32_t hbp_bytes = (hbp * bpp) / 8u;
        out->hbp_wc = (hbp_bytes > 14u) ? (hbp_bytes - 14u) : 0u;
        out->hfp_wc = 0u;
        out->vblk_wc = 0u;

        uint32_t hblk = (4u + out->hbp_wc + 2u) + out->pixel_wc;
        uint32_t pad = 4u - ((4u + (4u + hblk + 2u)) % 4u);
        out->hbp_wc += pad;
        out->hblk_wc = hblk + pad;

        out->drq_mode = 1u;
        out->burst_line_num = line_num;
        out->burst_sync_point = sync_point;
        out->burst_edge0 = edge0;
        out->burst_edge1 = edge1;
        out->burst_tri_delay = (ht / 10u) * 2u;
    } else if (mode != DSI_MODE_COMMAND) {
        uint32_t hsa_bytes = (hspw * bpp) / 8u;
        uint32_t hbp_bytes = (hbp * bpp) / 8u;
        uint32_t hblk_bytes = ((ht - hspw) * bpp) / 8u;
        uint32_t hfp_bytes = (hfp * bpp) / 8u;

        out->hsa_wc  = (hsa_bytes > 10u) ? (hsa_bytes - 10u) : 0u;
        out->hbp_wc  = (hbp_bytes > 10u) ? (hbp_bytes - 10u) : 0u;
        out->hblk_wc = (hblk_bytes > 10u) ? (hblk_bytes - 10u) : 0u;
        out->hfp_wc  = (hfp_bytes > 12u) ? (hfp_bytes - 12u) : 0u;
        out->vblk_wc = (lanes == 4u) ? 4u : 0u;

        if (ht > x + hbp + hspw + 20u) {
            out->drq_mode = 1u;
            out->drq_set = ((ht - x - hbp - hspw - 20u) * bpp) / 32u;
        } else {
            out->drq_mode = 0u;
            out->drq_set = 0u;
        }
    }

    uint32_t delay_line = (vbp > 3u) ? 3u : vbp;
    uint32_t sdelay = (delay_line * ht) / 8u;
    out->tcon_start_delay = (sdelay > 0u) ? (sdelay - 1u) : 0u;

    uint32_t space_raw = (ht * 24u) / (dsi_div * 4u);
    out->tcon_block_space = (space_raw > (x + 40u)) ? (space_raw - x - 40u) : 0u;
    out->tcon_safe_period = (uint32_t)(((uint64_t)timing->hz * 15ULL) / 1000000ULL);
    return true;
}

static bool IsShortPacketDt(uint8_t dt)
{
    switch (dt & 0x3Fu) {
    case DSI_DT_GEN_WR_0P:
    case DSI_DT_GEN_WR_1P:
    case DSI_DT_GEN_WR_2P:
    case DSI_DT_DCS_WR_0P:
    case DSI_DT_DCS_WR_1P:
    case DSI_DT_DCS_RD_0P:
    case DSI_DT_MAX_RET_SIZE:
    case 0x04u: /* GEN_RD_0P */
    case 0x14u: /* GEN_RD_1P */
    case 0x24u: /* GEN_RD_2P */
        return true;
    default:
        return false;
    }
}

size_t DsiBuildPacket(
    uint8_t vc,
    uint8_t dt,
    const uint8_t *payload,
    size_t payload_len,
    uint8_t *out_buf,
    size_t out_cap)
{
    if (!out_buf || out_cap < 4u) return 0u;
    if (payload_len > 0u && !payload) return 0u;

    const uint8_t di = (uint8_t)(((vc & 0x03u) << 6) | (dt & 0x3Fu));
    if (IsShortPacketDt(dt)) {
        if (payload_len > 2u) return 0u;
        uint8_t d0 = (payload_len >= 1u) ? payload[0] : 0u;
        uint8_t d1 = (payload_len >= 2u) ? payload[1] : 0u;
        uint32_t hdr = (uint32_t)di | ((uint32_t)d0 << 8) | ((uint32_t)d1 << 16);
        out_buf[0] = di;
        out_buf[1] = d0;
        out_buf[2] = d1;
        out_buf[3] = DsiCalcEcc(hdr);
        return 4u;
    }

    if (payload_len > 250u || out_cap < payload_len + 6u) return 0u;
    uint32_t hdr = (uint32_t)di |
                   ((uint32_t)(payload_len & 0xFFu) << 8) |
                   ((uint32_t)((payload_len >> 8) & 0xFFu) << 16);
    out_buf[0] = di;
    out_buf[1] = (uint8_t)(payload_len & 0xFFu);
    out_buf[2] = (uint8_t)((payload_len >> 8) & 0xFFu);
    out_buf[3] = DsiCalcEcc(hdr);
    if (payload_len > 0u) {
        memcpy(out_buf + 4u, payload, payload_len);
    }
    uint16_t crc = DsiCalcCrc16(payload, payload_len);
    out_buf[4u + payload_len] = (uint8_t)(crc & 0xFFu);
    out_buf[5u + payload_len] = (uint8_t)(crc >> 8);
    return payload_len + 6u;
}

bool DsiValidateInitSeq(const uint8_t *buf, size_t len, uint32_t *out_cmd_count)
{
    if (out_cmd_count) *out_cmd_count = 0u;
    if (len == 0u) return true;
    if (!buf) return false;

    size_t pos = 0u;
    uint32_t count = 0u;
    while (pos < len) {
        if (len - pos < 3u) return false;
        uint8_t dt = buf[pos + 1u];
        uint8_t plen = buf[pos + 2u];
        pos += 3u;
        if (len - pos < plen) return false;
        if (IsShortPacketDt(dt) && plen > 2u) return false;
        if (!IsShortPacketDt(dt) && plen > 250u) return false;
        pos += plen;
        count++;
    }
    if (out_cmd_count) *out_cmd_count = count;
    return true;
}

bool DsiCalcDsc11Params(
    uint32_t width,
    uint32_t height,
    uint32_t slices_per_line,
    uint32_t slice_height,
    uint32_t bpc,
    uint32_t compressed_bpp,
    DSI_DSC11_CONFIG *out)
{
    if (!out || width == 0u || height == 0u || slices_per_line == 0u || slice_height == 0u) return false;
    if ((width % slices_per_line) != 0u || (height % slice_height) != 0u) return false;
    if (bpc != 8u && bpc != 10u) return false;
    if (compressed_bpp < 6u || compressed_bpp > 16u) return false;

    memset(out, 0, sizeof(*out));
    out->pic_width = width;
    out->pic_height = height;
    out->slices_per_line = slices_per_line;
    out->slice_width = width / slices_per_line;
    out->slice_height = slice_height;
    out->bpc = bpc;
    out->bpp_x16 = compressed_bpp * 16u;
    out->chunk_size = (out->slice_width * compressed_bpp + 7u) / 8u;

    /* VESA DSC 1.1 Picture Parameter Set (128 bytes, big-endian fields per DSC 1.1 Table 4-1). */
    uint8_t *p = out->pps;
    p[0] = 0x11u; /* dsc_version_major=1, dsc_version_minor=1 */
    p[1] = 0x00u; /* pps_identifier */
    p[3] = (uint8_t)((bpc << 4) | 9u); /* bits_per_component | linebuf_depth=9 */
    p[4] = (uint8_t)(0x10u | ((out->bpp_x16 >> 8) & 0x03u)); /* block_pred_enable=1 | convert_rgb=1 */
    p[5] = (uint8_t)(out->bpp_x16 & 0xFFu);
    p[6] = (uint8_t)(height >> 8);
    p[7] = (uint8_t)(height & 0xFFu);
    p[8] = (uint8_t)(width >> 8);
    p[9] = (uint8_t)(width & 0xFFu);
    p[10] = (uint8_t)(slice_height >> 8);
    p[11] = (uint8_t)(slice_height & 0xFFu);
    p[12] = (uint8_t)(out->slice_width >> 8);
    p[13] = (uint8_t)(out->slice_width & 0xFFu);
    p[14] = (uint8_t)(out->chunk_size >> 8);
    p[15] = (uint8_t)(out->chunk_size & 0xFFu);
    /* Standard RC parameters for 8-bpc 8-bpp DSC 1.1 */
    p[16] = 0x02u; p[17] = 0x00u; /* initial_xmit_delay = 512 */
    p[18] = 0x02u; p[19] = 0x10u; /* initial_dec_delay = 528 */
    p[21] = 32u;                  /* initial_scale_value = 32 */
    p[38] = 0x20u; p[39] = 0x00u; /* rc_model_size = 8192 */
    p[40] = 0x06u;                /* rc_edge_factor = 6 */
    p[41] = 11u;                  /* rc_quant_incr_limit0 */
    p[42] = 11u;                  /* rc_quant_incr_limit1 */
    p[43] = 0x33u;                /* rc_tgt_offset_hi=3, lo=3 */
    return true;
}

size_t DsiBuildDscPpsPacket(
    uint8_t vc,
    const DSI_DSC11_CONFIG *dsc,
    uint8_t *out_buf,
    size_t out_cap)
{
    if (!dsc || !out_buf) return 0u;
    return DsiBuildPacket(vc, DSI_DT_PPS_WR, dsc->pps, sizeof(dsc->pps), out_buf, out_cap);
}

bool TconLcdCalcLvdsParams(
    const DOD_TIMING *timing,
    bool dual_link,
    bool bit_width_18,
    bool jeida_mode,
    TCON_LVDS_CONFIG *out)
{
    if (!timing || !out || timing->width == 0u || timing->height == 0u) return false;
    const uint32_t htotal = timing->width + timing->hfront + timing->hsync + timing->hback;
    const uint32_t vtotal = timing->height + timing->vfront + timing->vsync + timing->vback;
    const uint32_t hbp = timing->hsync + timing->hback;
    const uint32_t vbp = timing->vsync + timing->vback;
    if (htotal <= timing->width || vtotal <= timing->height || hbp == 0u || vbp == 0u) return false;

    memset(out, 0, sizeof(*out));
    out->dual_link = dual_link;
    out->bit_width_18 = bit_width_18;
    out->jeida_mode = jeida_mode;
    /* Allwinner TCON0_LVDS_IF_REG (0x84): bit31=en, bit30=dual_link, bit27=18bit, bit26=jeida, bit25:24=clk_mode */
    out->lvds_if_reg = (1u << 31) |
                       (dual_link ? (1u << 30) : 0u) |
                       (bit_width_18 ? (1u << 27) : 0u) |
                       (jeida_mode ? (1u << 26) : 0u);
    /* LVDS analog enable (lane0..3 + clk + bias + driver current, dual enables ana1 too) */
    out->lvds_ana0_reg = 0x3F310000u;
    out->lvds_ana1_reg = dual_link ? 0x3F310000u : 0u;
    out->dclk_div = 7u;
    out->tcon_basic0 = ((timing->width - 1u) << 16) | (timing->height - 1u);
    out->tcon_basic1 = ((htotal - 1u) << 16) | (hbp - 1u);
    out->tcon_basic2 = ((vtotal * 2u) << 16) | (vbp - 1u);
    out->tcon_basic3 = ((timing->hsync - 1u) << 16) | (timing->vsync - 1u);
    return true;
}

bool TconLcdCalcRgbParams(
    const DOD_TIMING *timing,
    uint32_t bus_bits,
    bool de_active_high,
    bool dclk_invert,
    TCON_RGB_CONFIG *out)
{
    if (!timing || !out || timing->width == 0u || timing->height == 0u) return false;
    if (bus_bits != 16u && bus_bits != 18u && bus_bits != 24u) return false;
    const uint32_t htotal = timing->width + timing->hfront + timing->hsync + timing->hback;
    const uint32_t vtotal = timing->height + timing->vfront + timing->vsync + timing->vback;
    const uint32_t hbp = timing->hsync + timing->hback;
    const uint32_t vbp = timing->vsync + timing->vback;
    if (htotal <= timing->width || vtotal <= timing->height || hbp == 0u || vbp == 0u) return false;

    memset(out, 0, sizeof(*out));
    out->bus_bits = bus_bits;
    out->de_active_high = de_active_high;
    out->dclk_invert = dclk_invert;
    /* TCON0_HV_IF_REG (0x58): 0 = 24-bit parallel RGB */
    out->hv_if_reg = 0u;
    /* TCON0_IO_POL_REG (0x88): bit27=DE_inv, bit26=DCLK_inv, bit25=HSYNC_pol, bit24=VSYNC_pol */
    out->io_pol_reg = (!de_active_high ? (1u << 27) : 0u) |
                      (dclk_invert ? (1u << 26) : 0u) |
                      ((timing->flags & DOD_TIMING_HSYNC_POS) ? (1u << 25) : 0u) |
                      ((timing->flags & DOD_TIMING_VSYNC_POS) ? (1u << 24) : 0u);
    out->tcon_basic0 = ((timing->width - 1u) << 16) | (timing->height - 1u);
    out->tcon_basic1 = ((htotal - 1u) << 16) | (hbp - 1u);
    out->tcon_basic2 = ((vtotal * 2u) << 16) | (vbp - 1u);
    out->tcon_basic3 = ((timing->hsync - 1u) << 16) | (timing->vsync - 1u);
    return true;
}

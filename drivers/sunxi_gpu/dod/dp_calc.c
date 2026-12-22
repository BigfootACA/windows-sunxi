/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "dp_calc.h"
#include <string.h>

#define DP_TU_SYMBOLS 64u

uint8_t DpLinkRateToCode(uint32_t link_rate_mbps)
{
    switch (link_rate_mbps) {
    case DP_LINK_RATE_RBR_MBPS:  return 0x06u;
    case DP_LINK_RATE_HBR_MBPS:  return 0x0Au;
    case DP_LINK_RATE_HBR2_MBPS: return 0x14u;
    default:                     return 0u;
    }
}

uint32_t DpCalcPixelMode(uint32_t pixel_clk_hz, uint32_t pclk_limit_khz)
{
    uint32_t pclk_khz = pixel_clk_hz / 1000u;
    uint32_t mode = 1u;

    if (pclk_limit_khz == 0u) return 1u;
    while (pclk_khz > pclk_limit_khz && mode < 4u) {
        pclk_khz /= 2u;
        mode *= 2u;
    }
    return mode;
}

bool DpParseSinkCaps(const uint8_t dpcd[15], DP_SINK_CAPS *out)
{
    if (!dpcd || !out) return false;
    memset(out, 0, sizeof(*out));

    if (dpcd[0] == 0u || dpcd[0] == 0xFFu) return false;
    out->rev = dpcd[0];

    switch (dpcd[1]) {
    case 0x06u: out->max_link_rate_mbps = DP_LINK_RATE_RBR_MBPS;  break;
    case 0x0Au: out->max_link_rate_mbps = DP_LINK_RATE_HBR_MBPS;  break;
    case 0x14u: /* HBR2 */
    case 0x1Eu: /* HBR3 clamped to controller max HBR2 */
        out->max_link_rate_mbps = DP_LINK_RATE_HBR2_MBPS;
        break;
    default:
        if (dpcd[1] > 0x14u) out->max_link_rate_mbps = DP_LINK_RATE_HBR2_MBPS;
        else if (dpcd[1] > 0x0Au) out->max_link_rate_mbps = DP_LINK_RATE_HBR_MBPS;
        else if (dpcd[1] >= 0x06u) out->max_link_rate_mbps = DP_LINK_RATE_RBR_MBPS;
        else return false;
        break;
    }

    uint32_t lanes = (uint32_t)(dpcd[2] & 0x1Fu);
    if (lanes >= 4u) lanes = 4u;
    else if (lanes >= 2u) lanes = 2u;
    else if (lanes == 1u) lanes = 1u;
    else return false;

    out->max_lane_count = lanes;
    out->enhanced_frame = (dpcd[2] & 0x80u) != 0u;
    out->tps3_supported = (dpcd[2] & 0x40u) != 0u;
    out->fast_train     = (dpcd[3] & 0x40u) != 0u;
    out->assr_supported = (dpcd[13] & 0x01u) != 0u;

    uint8_t rd_intv = (uint8_t)(dpcd[14] & 0x7Fu);
    switch (rd_intv) {
    case 0x01u: out->cr_interval_us = 4000u;  out->eq_interval_us = 4000u;  break;
    case 0x02u: out->cr_interval_us = 8000u;  out->eq_interval_us = 8000u;  break;
    case 0x03u: out->cr_interval_us = 12000u; out->eq_interval_us = 12000u; break;
    case 0x04u: out->cr_interval_us = 16000u; out->eq_interval_us = 16000u; break;
    default:    out->cr_interval_us = 100u;   out->eq_interval_us = 400u;   break;
    }
    return true;
}

bool DpComputeStreamForLink(
    const DOD_TIMING *timing,
    uint32_t link_rate_mbps,
    uint32_t lane_count,
    uint32_t bpc,
    uint32_t pclk_limit_khz,
    DP_STREAM_CONFIG *out)
{
    if (!timing || !out || timing->hz == 0u || timing->width == 0u || timing->height == 0u) {
        return false;
    }
    uint8_t bw_code = DpLinkRateToCode(link_rate_mbps);
    if (bw_code == 0u) return false;
    if (lane_count != 1u && lane_count != 2u && lane_count != 4u) return false;

    uint32_t depth_code;
    switch (bpc) {
    case 6u:  depth_code = 0u; break;
    case 8u:  depth_code = 1u; break;
    case 10u: depth_code = 2u; break;
    case 12u: depth_code = 3u; break;
    default:  return false;
    }
    const uint32_t bpp = bpc * 3u;
    const uint32_t pclk_khz = timing->hz / 1000u;
    if (pclk_khz == 0u) return false;

    /* Available link bandwidth in MB/s (8b/10b: 1 symbol = 1 byte = rate / 10). */
    const uint64_t total_bw_mbs = ((uint64_t)lane_count * (uint64_t)link_rate_mbps) / 10ULL;
    if (total_bw_mbs == 0ULL) return false;

    /* Valid symbols per 64-symbol TU, scaled by 1000:
     *   64 * (pclk_hz * bpp / 8) / (total_bw_mbs * 1e6) * 1000
     * = (pclk_khz * 8 * bpp) / total_bw_mbs
     */
    const uint64_t data_per_tu = ((uint64_t)pclk_khz * 8ULL * (uint64_t)bpp) / total_bw_mbs;
    if (data_per_tu == 0ULL || data_per_tu > 64000ULL) {
        return false;
    }

    const uint32_t tu_int = (uint32_t)(data_per_tu / 1000ULL);
    const uint32_t tu_frac = (uint32_t)(((data_per_tu % 1000ULL) * 16ULL) / 1000ULL);
    const uint32_t tu_reg = (((tu_frac << 8) | (tu_int & 0xFFu)) << 16) | DP_TU_SYMBOLS;

    const uint32_t hstart = timing->hsync + timing->hback;
    const uint32_t link_half_khz = link_rate_mbps * 50u;
    const uint32_t sec_win = (uint32_t)(((uint64_t)hstart * (uint64_t)link_half_khz) / (uint64_t)pclk_khz);

    const uint32_t sym_cnt = (timing->width * bpp + 7u) / 8u;
    const uint32_t data_cnt = (sym_cnt + lane_count - 1u) / lane_count;

    memset(out, 0, sizeof(*out));
    out->link_rate_mbps  = link_rate_mbps;
    out->bw_code         = bw_code;
    out->lane_count      = lane_count;
    out->bpc             = bpc;
    out->bpp             = bpp;
    out->pixel_mode      = DpCalcPixelMode(timing->hz, pclk_limit_khz);
    out->tu_reg          = tu_reg;
    out->tu_valid_x1000  = (uint32_t)data_per_tu;
    out->mvid            = pclk_khz & 0x00FFFFFFu;
    out->nvid            = (link_rate_mbps * 100u) & 0x00FFFFFFu;
    out->sec_data_window = sec_win;
    out->user_data_cnt   = data_cnt;
    out->misc0           = (depth_code << 5); /* RGB, async clock */
    return true;
}

bool DpComputeStreamConfig(
    const DOD_TIMING *timing,
    uint32_t max_rate_mbps,
    uint32_t max_lanes,
    uint32_t bpc,
    uint32_t pclk_limit_khz,
    bool usb_dp_concurrent,
    DP_STREAM_CONFIG *out)
{
    /* USB3+DP concurrent mode on Cadence ComboPHY0 supports 2.7G & 5.4G, max 2 lanes. */
    if (usb_dp_concurrent && max_lanes > 2u) {
        max_lanes = 2u;
    }

    static const uint32_t kRates[] = {
        DP_LINK_RATE_RBR_MBPS,
        DP_LINK_RATE_HBR_MBPS,
        DP_LINK_RATE_HBR2_MBPS
    };

    /* Prefer full negotiated lane count, choosing lowest valid rate first for margin. */
    uint32_t lane_candidates[3];
    uint32_t nlanes = 0u;
    if (max_lanes >= 4u) lane_candidates[nlanes++] = 4u;
    if (max_lanes >= 2u) lane_candidates[nlanes++] = 2u;
    if (max_lanes >= 1u) lane_candidates[nlanes++] = 1u;

    for (uint32_t li = 0u; li < nlanes; ++li) {
        for (uint32_t ri = 0u; ri < 3u; ++ri) {
            uint32_t rate = kRates[ri];
            if (rate > max_rate_mbps) continue;
            if (usb_dp_concurrent && rate == DP_LINK_RATE_RBR_MBPS) continue;
            if (DpComputeStreamForLink(timing, rate, lane_candidates[li], bpc, pclk_limit_khz, out)) {
                return true;
            }
        }
    }
    return false;
}

bool DpCheckCrDone(const uint8_t link_status[6], uint32_t lane_count)
{
    if (!link_status || lane_count == 0u || lane_count > 4u) return false;
    for (uint32_t i = 0u; i < lane_count; ++i) {
        uint8_t nibble = (uint8_t)((link_status[i / 2u] >> ((i & 1u) * 4u)) & 0x0Fu);
        if ((nibble & 0x01u) == 0u) return false;
    }
    return true;
}

bool DpCheckEqDone(const uint8_t link_status[6], uint32_t lane_count)
{
    if (!link_status || lane_count == 0u || lane_count > 4u) return false;
    if ((link_status[2] & 0x01u) == 0u) return false; /* INTERLANE_ALIGN_DONE */
    for (uint32_t i = 0u; i < lane_count; ++i) {
        uint8_t nibble = (uint8_t)((link_status[i / 2u] >> ((i & 1u) * 4u)) & 0x0Fu);
        if ((nibble & 0x07u) != 0x07u) return false; /* CR + EQ + SYMBOL_LOCK */
    }
    return true;
}

bool DpExtractAdjust(
    const uint8_t link_status[6],
    uint32_t lane_count,
    uint8_t sw[4],
    uint8_t pre[4])
{
    bool changed = false;
    if (!link_status || !sw || !pre || lane_count > 4u) return false;
    for (uint32_t i = 0u; i < lane_count; ++i) {
        uint8_t byte = link_status[4u + (i / 2u)];
        uint8_t shift = (uint8_t)((i & 1u) * 4u);
        uint8_t req_sw  = (uint8_t)((byte >> shift) & 0x03u);
        uint8_t req_pre = (uint8_t)((byte >> (shift + 2u)) & 0x03u);
        if (req_sw + req_pre > 3u) {
            req_pre = (uint8_t)(3u - req_sw);
        }
        if (sw[i] != req_sw || pre[i] != req_pre) {
            changed = true;
        }
        sw[i] = req_sw;
        pre[i] = req_pre;
    }
    return changed;
}

uint8_t DpEncodeTrainingLane(uint8_t sw, uint8_t pre)
{
    if (sw > 3u) sw = 3u;
    if (pre > 3u) pre = 3u;
    uint8_t v = (uint8_t)((sw & 0x03u) | ((pre & 0x03u) << 3));
    if (sw == 3u) v |= (1u << 2);  /* MAX_SWING_REACHED */
    if (pre == 3u) v |= (1u << 5); /* MAX_PRE-EMPHASIS_REACHED */
    return v;
}

DP_ALT_MODE_DECODED DpAltDecode(uint32_t pin_assignment, uint32_t orientation)
{
    DP_ALT_MODE_DECODED d;
    memset(&d, 0, sizeof(d));
    d.reverse = (orientation == 2u); /* SunxiDpAltOrientationReverse */

    switch (pin_assignment) {
    case 1u: /* Pin C: 4-lane DP */
    case 3u: /* Pin E: 4-lane DP */
        d.active = true;
        d.usb_dp_concurrent = false;
        d.max_lanes = 4u;
        break;
    case 2u: /* Pin D: 2-lane DP + USB3 */
    case 4u: /* Pin F: 2-lane DP + USB3 */
        d.active = true;
        d.usb_dp_concurrent = true;
        d.max_lanes = 2u;
        break;
    default:
        d.active = false;
        d.usb_dp_concurrent = false;
        d.max_lanes = 0u;
        break;
    }
    return d;
}

uint32_t DpCombo0BuildLaneRemapReg(const uint32_t lane_remap[4], bool reverse)
{
    uint32_t val = 0u;
    if (!lane_remap) return 0x3210u;
    if (!reverse) {
        val |= (lane_remap[0] & 0xFu) << 0;
        val |= (lane_remap[1] & 0xFu) << 4;
        val |= (lane_remap[2] & 0xFu) << 8;
        val |= (lane_remap[3] & 0xFu) << 12;
    } else {
        val |= (lane_remap[3] & 0xFu) << 0;
        val |= (lane_remap[2] & 0xFu) << 4;
        val |= (lane_remap[1] & 0xFu) << 8;
        val |= (lane_remap[0] & 0xFu) << 12;
    }
    return val;
}

uint32_t DpCombo0PhysicalLane(
    uint32_t logical_lane,
    bool usb_dp_concurrent,
    bool reverse,
    const uint32_t typec_remap[4])
{
    if (logical_lane > 3u) logical_lane = 3u;
    if (!usb_dp_concurrent || !typec_remap) {
        return logical_lane;
    }
    return reverse ? typec_remap[3u - logical_lane] : typec_remap[logical_lane];
}

typedef struct {
    uint16_t txdrv;
    uint16_t mgnfs_outer; /* lanes 0 and 3 */
    uint16_t mgnfs_inner; /* lanes 1 and 2 */
    uint16_t cpost;
} DP_DRIVE_ROW;

static const DP_DRIVE_ROW kDrive5g4[4][4] = {
    { {0x0003u, 0x0025u, 0x0024u, 0x0000u}, {0x00A3u, 0x001Eu, 0x001Du, 0x000Au},
      {0x00B2u, 0x0011u, 0x0010u, 0x001Cu}, {0x00B2u, 0x0001u, 0x0000u, 0x0027u} },
    { {0x0002u, 0x001Du, 0x001Cu, 0x0000u}, {0x00B2u, 0x0012u, 0x0011u, 0x000Au},
      {0x00B2u, 0x0001u, 0x0000u, 0x001Eu}, {0x00B2u, 0x0001u, 0x0000u, 0x001Eu} },
    { {0x0002u, 0x0010u, 0x000Fu, 0x0000u}, {0x00B2u, 0x0000u, 0x0000u, 0x000Fu},
      {0x00B2u, 0x0000u, 0x0000u, 0x000Fu}, {0x00B2u, 0x0000u, 0x0000u, 0x000Fu} },
    { {0x00B2u, 0x0000u, 0x0000u, 0x0000u}, {0x00B2u, 0x0000u, 0x0000u, 0x0000u},
      {0x00B2u, 0x0000u, 0x0000u, 0x0000u}, {0x00B2u, 0x0000u, 0x0000u, 0x0000u} },
};

static const DP_DRIVE_ROW kDrive2g7[4][4] = {
    { {0x0003u, 0x0028u, 0x0026u, 0x0000u}, {0x00B2u, 0x0024u, 0x0023u, 0x0008u},
      {0x00B2u, 0x001Cu, 0x001Bu, 0x0016u}, {0x00B2u, 0x000Bu, 0x000Au, 0x0023u} },
    { {0x0003u, 0x001Fu, 0x001Eu, 0x0000u}, {0x00B2u, 0x001Au, 0x0019u, 0x000Au},
      {0x00B2u, 0x000Au, 0x0009u, 0x0019u}, {0x00B2u, 0x000Au, 0x0009u, 0x0019u} },
    { {0x0003u, 0x0010u, 0x000Eu, 0x0000u}, {0x0082u, 0x0000u, 0x0000u, 0x0011u},
      {0x0082u, 0x0000u, 0x0000u, 0x0011u}, {0x0082u, 0x0000u, 0x0000u, 0x0011u} },
    { {0x0003u, 0x0000u, 0x0000u, 0x0000u}, {0x0003u, 0x0000u, 0x0000u, 0x0000u},
      {0x0003u, 0x0000u, 0x0000u, 0x0000u}, {0x0003u, 0x0000u, 0x0000u, 0x0000u} },
};

static const DP_DRIVE_ROW kDrive1g62[4][4] = {
    { {0x0003u, 0x0027u, 0x0027u, 0x0000u}, {0x00A2u, 0x0023u, 0x0023u, 0x000Au},
      {0x0092u, 0x001Au, 0x001Au, 0x0016u}, {0x00B2u, 0x000Eu, 0x000Eu, 0x0020u} },
    { {0x0003u, 0x0020u, 0x0020u, 0x0000u}, {0x00A2u, 0x0019u, 0x0018u, 0x000Cu},
      {0x00B2u, 0x000Du, 0x000Cu, 0x0017u}, {0x00B2u, 0x000Du, 0x000Cu, 0x0017u} },
    { {0x0003u, 0x0010u, 0x000Fu, 0x0000u}, {0x00B2u, 0x0004u, 0x0003u, 0x0010u},
      {0x00B2u, 0x0004u, 0x0003u, 0x0010u}, {0x00B2u, 0x0004u, 0x0003u, 0x0010u} },
    { {0x0003u, 0x0000u, 0x0000u, 0x0000u}, {0x0003u, 0x0000u, 0x0000u, 0x0000u},
      {0x0003u, 0x0000u, 0x0000u, 0x0000u}, {0x0003u, 0x0000u, 0x0000u, 0x0000u} },
};

bool DpCombo0GetDriveParams(
    uint32_t link_rate_mbps,
    uint32_t logical_lane,
    uint8_t sw,
    uint8_t pre,
    DP_PHY_DRIVE_PARAMS *out)
{
    if (!out || logical_lane > 3u || sw > 3u || pre > 3u) return false;
    const DP_DRIVE_ROW *row = NULL;
    if (link_rate_mbps == DP_LINK_RATE_HBR2_MBPS) row = &kDrive5g4[sw][pre];
    else if (link_rate_mbps == DP_LINK_RATE_HBR_MBPS) row = &kDrive2g7[sw][pre];
    else if (link_rate_mbps == DP_LINK_RATE_RBR_MBPS) row = &kDrive1g62[sw][pre];
    else return false;

    const bool outer = (logical_lane == 0u || logical_lane == 3u);
    out->txdrv = row->txdrv;
    out->mgnfs = outer ? row->mgnfs_outer : row->mgnfs_inner;
    out->cpost = row->cpost;
    return true;
}

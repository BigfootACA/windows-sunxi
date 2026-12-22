/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifdef SUNXI_WDM
#include <ntddk.h>
#endif
#include "edid.h"
#include <string.h>

#define DOD_PCLK_MIN_HZ  25000000u
#define DOD_PCLK_MAX_HZ 340000000u

/* Standard progressive CEA-861 VIC timings (all progressive, non-pixel-repeated). */
static const DOD_TIMING g_cea_vics[] = {
    /* VIC  1:  640x480@60   */ {  25175000u,  640,  16,  96,  48,  480, 10,  2, 33, 0u,  1 },
    /* VIC  2:  720x480@60   */ {  27000000u,  720,  16,  62,  60,  480,  9,  6, 30, 0u,  2 },
    /* VIC  3:  720x480@60   */ {  27000000u,  720,  16,  62,  60,  480,  9,  6, 30, 0u,  3 },
    /* VIC  4: 1280x720@60   */ {  74250000u, 1280, 110,  40, 220,  720,  5,  5, 20, 3u,  4 },
    /* VIC 16: 1920x1080@60  */ { 148500000u, 1920,  88,  44, 148, 1080,  4,  5, 36, 3u, 16 },
    /* VIC 17:  720x576@50   */ {  27000000u,  720,  12,  64,  68,  576,  5,  5, 39, 0u, 17 },
    /* VIC 18:  720x576@50   */ {  27000000u,  720,  12,  64,  68,  576,  5,  5, 39, 0u, 18 },
    /* VIC 19: 1280x720@50   */ {  74250000u, 1280, 440,  40, 220,  720,  5,  5, 20, 3u, 19 },
    /* VIC 31: 1920x1080@50  */ { 148500000u, 1920, 528,  44, 148, 1080,  4,  5, 36, 3u, 31 },
    /* VIC 32: 1920x1080@24  */ {  74250000u, 1920, 638,  44, 148, 1080,  4,  5, 36, 3u, 32 },
    /* VIC 33: 1920x1080@25  */ {  74250000u, 1920, 528,  44, 148, 1080,  4,  5, 36, 3u, 33 },
    /* VIC 34: 1920x1080@30  */ {  74250000u, 1920,  88,  44, 148, 1080,  4,  5, 36, 3u, 34 },
    /* VIC 63: 1920x1080@120 */ { 297000000u, 1920,  88,  44, 148, 1080,  4,  5, 36, 3u, 63 },
    /* VIC 64: 1920x1080@100 */ { 297000000u, 1920, 528,  44, 148, 1080,  4,  5, 36, 3u, 64 },
    /* VIC 93: 3840x2160@24  */ { 297000000u, 3840,1276,  88, 296, 2160,  8, 10, 72, 3u, 93 },
    /* VIC 94: 3840x2160@25  */ { 297000000u, 3840,1056,  88, 296, 2160,  8, 10, 72, 3u, 94 },
    /* VIC 95: 3840x2160@30  */ { 297000000u, 3840, 176,  88, 296, 2160,  8, 10, 72, 3u, 95 },
    /* VIC 98: 4096x2160@24  */ { 297000000u, 4096,1020,  88, 296, 2160,  8, 10, 72, 3u, 98 },
    /* VIC 99: 4096x2160@25  */ { 297000000u, 4096, 968,  88, 128, 2160,  8, 10, 72, 3u, 99 },
    /* VIC100: 4096x2160@30  */ { 297000000u, 4096,  88,  88, 128, 2160,  8, 10, 72, 3u,100 },
};

/* Common VESA DMT progressive modes for Standard / Established Timing matching. */
static const DOD_TIMING g_dmt_modes[] = {
    /*  640x480@60  */ {  25175000u,  640,  16,  96,  48,  480, 10,  2, 33, 0u,  1 },
    /*  800x600@60  */ {  40000000u,  800,  40, 128,  88,  600,  1,  4, 23, 3u,  0 },
    /* 1024x768@60  */ {  65000000u, 1024,  24, 136, 160,  768,  3,  6, 29, 0u,  0 },
    /* 1280x720@60  */ {  74250000u, 1280, 110,  40, 220,  720,  5,  5, 20, 3u,  4 },
    /* 1280x800@60  */ {  83500000u, 1280,  72, 128, 200,  800,  3,  6, 22, 2u,  0 },
    /* 1280x960@60  */ { 108000000u, 1280,  96, 112, 312,  960,  1,  3, 36, 3u,  0 },
    /* 1280x1024@60 */ { 108000000u, 1280,  48, 112, 248, 1024,  1,  3, 38, 3u,  0 },
    /* 1280x1024@75 */ { 135000000u, 1280,  16, 144, 248, 1024,  1,  3, 38, 3u,  0 },
    /* 1360x768@60  */ {  85500000u, 1360,  64, 112, 256,  768,  3,  6, 18, 3u,  0 },
    /* 1366x768@60  */ {  85500000u, 1366,  70, 143, 213,  768,  3,  3, 24, 3u,  0 },
    /* 1440x900@60  */ { 106500000u, 1440,  80, 152, 232,  900,  3,  6, 25, 2u,  0 },
    /* 1600x900@60  */ { 108000000u, 1600,  24,  80,  96,  900,  1,  3, 96, 3u,  0 },
    /* 1600x1200@60 */ { 162000000u, 1600,  64, 192, 304, 1200,  1,  3, 46, 3u,  0 },
    /* 1680x1050@60 */ { 146250000u, 1680, 104, 176, 280, 1050,  3,  6, 30, 2u,  0 },
    /* 1920x1080@60 */ { 148500000u, 1920,  88,  44, 148, 1080,  4,  5, 36, 3u, 16 },
    /* 1920x1200@60 */ { 154000000u, 1920,  48,  32,  80, 1200,  3,  6, 26, 1u,  0 },
    /* 2560x1440@60 */ { 241500000u, 2560,  48,  32,  80, 1440,  3,  5, 33, 1u,  0 },
};

bool DodTimingEqual(const DOD_TIMING *a, const DOD_TIMING *b)
{
    return a && b &&
           a->hz == b->hz && a->width == b->width &&
           a->hfront == b->hfront && a->hsync == b->hsync && a->hback == b->hback &&
           a->height == b->height &&
           a->vfront == b->vfront && a->vsync == b->vsync && a->vback == b->vback &&
           a->flags == b->flags && a->vic == b->vic;
}

static uint32_t TimingRefreshHz(const DOD_TIMING *t)
{
    uint64_t ht = (uint64_t)t->width + t->hfront + t->hsync + t->hback;
    uint64_t vt = (uint64_t)t->height + t->vfront + t->vsync + t->vback;
    if (!ht || !vt) return 0;
    return (uint32_t)(((uint64_t)t->hz + (ht * vt) / 2u) / (ht * vt));
}

static uint32_t LookupCeaVic(const DOD_TIMING *t)
{
    for (size_t i = 0; i < sizeof(g_cea_vics) / sizeof(g_cea_vics[0]); ++i) {
        const DOD_TIMING *c = &g_cea_vics[i];
        if (c->width == t->width && c->height == t->height &&
            c->hfront == t->hfront && c->hsync == t->hsync && c->hback == t->hback &&
            c->vfront == t->vfront && c->vsync == t->vsync && c->vback == t->vback &&
            c->hz == t->hz) {
            return c->vic;
        }
    }
    return 0;
}

static bool TimingSane(const DOD_TIMING *t)
{
    if (!t || t->hz < DOD_PCLK_MIN_HZ || t->hz > DOD_PCLK_MAX_HZ) return false;
    if (t->width < 640u || t->width > 4096u || t->height < 480u || t->height > 2160u) return false;
    if (!t->hfront || !t->hsync || !t->hback || !t->vfront || !t->vsync || !t->vback) return false;
    uint32_t hblank = t->hfront + t->hsync + t->hback;
    uint32_t vblank = t->vfront + t->vsync + t->vback;
    /* DW HDMI FC_INVBLANK / FC_VSYNCINDELAY / FC_VSYNCINWIDTH are 8-bit registers. */
    if (hblank > 4095u || vblank > 255u || t->vfront > 255u || t->vsync > 255u) return false;
    /* TCON-TV0 requires start_delay = vblank - 5 >= 1 -> vblank >= 6. */
    if (vblank < 6u) return false;
    if ((t->flags & ~(DOD_TIMING_HSYNC_POS | DOD_TIMING_VSYNC_POS)) != 0u) return false;
    return true;
}

static void AddMode(DOD_EDID_INFO *out, const DOD_TIMING *candidate)
{
    if (!TimingSane(candidate) || out->mode_count >= DOD_MAX_MODES) return;
    DOD_TIMING t = *candidate;
    if (t.vic == 0u) t.vic = LookupCeaVic(&t);
    uint32_t hz = TimingRefreshHz(&t);
    for (uint32_t i = 0; i < out->mode_count; ++i) {
        if (out->modes[i].width == t.width && out->modes[i].height == t.height) {
            uint32_t ehz = TimingRefreshHz(&out->modes[i]);
            uint32_t diff = (ehz > hz) ? (ehz - hz) : (hz - ehz);
            if (diff <= 1u) {
                /* Keep earlier (preferred/DTD) timing, but fill in VIC if missing. */
                if (out->modes[i].vic == 0u && t.vic != 0u) out->modes[i].vic = t.vic;
                return;
            }
        }
    }
    out->modes[out->mode_count++] = t;
}

static void ParseDtd(DOD_EDID_INFO *out, const uint8_t *d)
{
    uint32_t pclk_10khz = (uint32_t)d[0] | ((uint32_t)d[1] << 8);
    if (pclk_10khz == 0u) return;
    /* Reject interlaced (bit 7), stereo (bits 6:5 != 0), non-digital-separate sync (bits 4:3 != 3). */
    if ((d[17] & 0x80u) != 0u) return;
    if ((d[17] & 0x60u) != 0u) return;
    if ((d[17] & 0x18u) != 0x18u) return;

    uint32_t w = (uint32_t)d[2] | (((uint32_t)(d[4] & 0xF0u)) << 4);
    uint32_t hb = (uint32_t)d[3] | (((uint32_t)(d[4] & 0x0Fu)) << 8);
    uint32_t h = (uint32_t)d[5] | (((uint32_t)(d[7] & 0xF0u)) << 4);
    uint32_t vb = (uint32_t)d[6] | (((uint32_t)(d[7] & 0x0Fu)) << 8);
    uint32_t hf = (uint32_t)d[8] | (((uint32_t)(d[11] & 0xC0u)) << 2);
    uint32_t hs = (uint32_t)d[9] | (((uint32_t)(d[11] & 0x30u)) << 4);
    uint32_t vf = (uint32_t)(d[10] >> 4) | (((uint32_t)(d[11] & 0x0Cu)) << 2);
    uint32_t vs = (uint32_t)(d[10] & 0x0Fu) | (((uint32_t)(d[11] & 0x03u)) << 4);
    if (hf + hs >= hb || vf + vs >= vb) return;

    DOD_TIMING t;
    t.hz = pclk_10khz * 10000u;
    t.width = w;
    t.hfront = hf;
    t.hsync = hs;
    t.hback = hb - hf - hs;
    t.height = h;
    t.vfront = vf;
    t.vsync = vs;
    t.vback = vb - vf - vs;
    t.flags = ((d[17] & 0x02u) ? DOD_TIMING_HSYNC_POS : 0u) |
              ((d[17] & 0x04u) ? DOD_TIMING_VSYNC_POS : 0u);
    t.vic = 0u;
    AddMode(out, &t);
}

static void AddDmtMatch(DOD_EDID_INFO *out, uint32_t w, uint32_t h, uint32_t refresh)
{
    for (size_t i = 0; i < sizeof(g_dmt_modes) / sizeof(g_dmt_modes[0]); ++i) {
        if (g_dmt_modes[i].width == w && g_dmt_modes[i].height == h) {
            uint32_t r = TimingRefreshHz(&g_dmt_modes[i]);
            uint32_t diff = (r > refresh) ? (r - refresh) : (refresh - r);
            if (diff <= 1u) {
                AddMode(out, &g_dmt_modes[i]);
                return;
            }
        }
    }
}

static void ParseCtaBlock(DOD_EDID_INFO *out, const uint8_t *b)
{
    if (b[0] != 0x02u || b[1] < 1u) return;
    uint32_t dtd_off = b[2];
    if (dtd_off > 127u) return;

    /* Data Block Collection (CTA rev >= 3) at offsets 4..dtd_off-1. */
    if (b[1] >= 3u && dtd_off >= 4u) {
        uint32_t pos = 4u;
        while (pos < dtd_off) {
            uint8_t hdr = b[pos++];
            uint32_t tag = (hdr >> 5) & 7u;
            uint32_t len = hdr & 31u;
            if (pos + len > dtd_off) break;

            if (tag == 2u) {
                /* Video Data Block: Short Video Descriptors. */
                for (uint32_t j = 0; j < len; ++j) {
                    uint8_t svd = b[pos + j];
                    uint32_t vic = (svd <= 64u || (svd >= 129u && svd <= 192u)) ? (svd & 0x7Fu) : svd;
                    for (size_t k = 0; k < sizeof(g_cea_vics) / sizeof(g_cea_vics[0]); ++k) {
                        if (g_cea_vics[k].vic == vic) {
                            AddMode(out, &g_cea_vics[k]);
                            break;
                        }
                    }
                }
            } else if (tag == 3u && len >= 3u) {
                /* Vendor-Specific Data Block: HDMI 1.4 (00-0C-03) or HDMI Forum (C4-5D-D8). */
                if (b[pos] == 0x03u && b[pos + 1] == 0x0Cu && b[pos + 2] == 0x00u) {
                    out->is_hdmi = true;
                    if (len >= 6u) {
                        uint8_t dc = b[pos + 5];
                        if (dc & 0x10u) out->color.deep_color_10b = true;
                        if (dc & 0x20u) out->color.deep_color_12b = true;
                    }
                } else if (b[pos] == 0xD8u && b[pos + 1] == 0x5Du && b[pos + 2] == 0xC4u) {
                    out->is_hdmi = true;
                    if (len >= 10u) {
                        uint16_t vmin = (uint16_t)(b[pos + 8] & 0x3Fu);
                        uint16_t vmax = (uint16_t)(((uint16_t)(b[pos + 8] & 0xC0u) << 2) | b[pos + 9]);
                        if (vmin > 0u && vmax >= vmin) {
                            out->vrr.vrr_capable = true;
                            out->vrr.hdmi21_vrr = true;
                            out->vrr.min_vfreq = vmin;
                            out->vrr.max_vfreq = vmax;
                        }
                    }
                } else if (b[pos] == 0x1Au && b[pos + 1] == 0x00u && b[pos + 2] == 0x00u && len >= 7u) {
                    uint16_t vmin = b[pos + 5];
                    uint16_t vmax = b[pos + 6];
                    if (vmin > 0u && vmax >= vmin) {
                        out->vrr.vrr_capable = true;
                        out->vrr.freesync = true;
                        if (!out->vrr.min_vfreq || vmin < out->vrr.min_vfreq) out->vrr.min_vfreq = vmin;
                        if (vmax > out->vrr.max_vfreq) out->vrr.max_vfreq = vmax;
                    }
                }
            } else if (tag == 7u && len >= 2u) {
                /* CTA-861 Extended Tag Data Block. */
                uint8_t ext = b[pos];
                if (ext == 0x05u && len >= 3u) {
                    /* Colorimetry Data Block (CTA-861-G 7.5.5). */
                    uint8_t c0 = b[pos + 1];
                    uint8_t c1 = b[pos + 2];
                    if (c0 & 0x40u) out->color.bt2020_rgb = true;
                    if (c0 & 0x20u) out->color.bt2020_ycc = true;
                    if (c1 & 0x80u) out->color.dci_p3 = true;
                } else if (ext == 0x06u && len >= 3u) {
                    /* HDR Static Metadata Data Block (CTA-861-G 7.5.13). */
                    uint8_t eotf = b[pos + 1];
                    if (eotf & 0x01u) out->color.hdr_sdr = true;
                    if (eotf & 0x04u) out->color.hdr_st2084 = true;
                    if (eotf & 0x08u) out->color.hdr_hlg = true;
                    if (len >= 4u) out->color.hdr_max_lum = b[pos + 3];
                    if (len >= 5u) out->color.hdr_max_fall = b[pos + 4];
                    if (len >= 6u) out->color.hdr_min_lum = b[pos + 5];
                }
            }
            pos += len;
        }
    }

    if (dtd_off >= 4u) {
        for (uint32_t pos = dtd_off; pos + 18u <= 127u; pos += 18u) {
            if (b[pos] == 0u && b[pos + 1] == 0u) break;
            ParseDtd(out, b + pos);
        }
    }
}

bool DodEdidChecksumOk(const uint8_t *block128)
{
    if (!block128) return false;
    uint32_t sum = 0u;
    for (uint32_t i = 0; i < 128u; ++i) sum += block128[i];
    return (sum & 0xFFu) == 0u;
}

bool DodEdidParse(const uint8_t *edid, size_t length, DOD_EDID_INFO *out)
{
    static const uint8_t header[8] = {0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00};
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    if (!edid || length < 128u || (length % 128u) != 0u) return false;
    if (memcmp(edid, header, 8u) != 0 || !DodEdidChecksumOk(edid)) return false;
    if (edid[18] != 1u) return false;

    /* Base EDID 10-bit CIE 1931 chromaticity coordinates (bytes 0x19..0x22). */
    out->color.rx = (uint16_t)(((uint32_t)edid[27] << 2) | ((edid[25] >> 6) & 3u));
    out->color.ry = (uint16_t)(((uint32_t)edid[28] << 2) | ((edid[25] >> 4) & 3u));
    out->color.gx = (uint16_t)(((uint32_t)edid[29] << 2) | ((edid[25] >> 2) & 3u));
    out->color.gy = (uint16_t)(((uint32_t)edid[30] << 2) | (edid[25] & 3u));
    out->color.bx = (uint16_t)(((uint32_t)edid[31] << 2) | ((edid[26] >> 6) & 3u));
    out->color.by = (uint16_t)(((uint32_t)edid[32] << 2) | ((edid[26] >> 4) & 3u));
    out->color.wx = (uint16_t)(((uint32_t)edid[33] << 2) | ((edid[26] >> 2) & 3u));
    out->color.wy = (uint16_t)(((uint32_t)edid[34] << 2) | (edid[26] & 3u));

    uint32_t total_blocks = (uint32_t)(length / 128u);
    uint32_t declared_blocks = 1u + (uint32_t)edid[126];
    if (declared_blocks < total_blocks) total_blocks = declared_blocks;
    if (total_blocks > 8u) total_blocks = 8u;

    /* 1. Base block DTDs (preferred mode first) and Monitor Range Limits (0xFD). */
    for (uint32_t i = 0; i < 4u; ++i) {
        const uint8_t *d = edid + 54u + i * 18u;
        if (d[0] == 0u && d[1] == 0u && d[2] == 0u && d[3] == 0xFDu) {
            uint16_t vmin = d[5] + ((d[4] & 0x01u) ? 255u : 0u);
            uint16_t vmax = d[6] + ((d[4] & 0x02u) ? 255u : 0u);
            if (vmin > 0u && vmax >= vmin) {
                if (!out->vrr.min_vfreq) out->vrr.min_vfreq = vmin;
                if (!out->vrr.max_vfreq) out->vrr.max_vfreq = vmax;
            }
        } else {
            ParseDtd(out, d);
        }
    }

    /* 2. Extension blocks (CTA-861 SVD/VSDB/DTD; skip unknown extension tags gracefully). */
    for (uint32_t blk = 1u; blk < total_blocks; ++blk) {
        const uint8_t *b = edid + blk * 128u;
        if (!DodEdidChecksumOk(b)) continue;
        if (b[0] == 0x02u) ParseCtaBlock(out, b);
    }

    /* 3. Base block Standard Timings (offsets 0x26..0x35). */
    for (uint32_t i = 0; i < 8u; ++i) {
        uint8_t b0 = edid[38u + i * 2u];
        uint8_t b1 = edid[39u + i * 2u];
        if ((b0 == 0x01u && b1 == 0x01u) || (b0 == 0x00u && b1 == 0x00u)) continue;
        uint32_t w = ((uint32_t)b0 + 31u) * 8u;
        uint32_t aspect = (b1 >> 6) & 3u;
        uint32_t refresh = (uint32_t)(b1 & 0x3Fu) + 60u;
        uint32_t h = 0u;
        if (aspect == 0u) h = (edid[19] >= 3u) ? (w * 10u) / 16u : w;
        else if (aspect == 1u) h = (w * 3u) / 4u;
        else if (aspect == 2u) h = (w * 4u) / 5u;
        else h = (w * 9u) / 16u;
        AddDmtMatch(out, w, h, refresh);
    }

    /* 4. Base block Established Timings (offsets 0x23..0x25). */
    if (edid[35] & 0x20u) AddDmtMatch(out, 640u, 480u, 60u);
    if (edid[35] & 0x01u) AddDmtMatch(out, 800u, 600u, 60u);
    if (edid[36] & 0x08u) AddDmtMatch(out, 1024u, 768u, 60u);
    if (edid[36] & 0x01u) AddDmtMatch(out, 1280u, 1024u, 75u);

    out->valid = true;
    return true;
}

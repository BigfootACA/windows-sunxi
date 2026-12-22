/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "de352_planes.h"

static void ZeroMem(void *p, size_t n)
{
    uint8_t *b = (uint8_t *)p;
    for (size_t i = 0u; i < n; ++i) b[i] = 0u;
}

bool De352FormatIsYuv(DE352_PIXEL_FORMAT fmt)
{
    return fmt == De352FmtNv12 || fmt == De352FmtNv21 || fmt == De352FmtYuyv;
}

bool De352ChannelIsVi(DE352_CHANNEL_ID ch)
{
    return ch == De352ChanVi0 || ch == De352ChanVi1;
}

uint32_t De352FormatHwCode(DE352_PIXEL_FORMAT fmt, uint32_t *out_vi_ui_sel, uint32_t *out_bpp0)
{
    uint32_t code = 0x04u;
    uint32_t sel = 1u; /* 1 = RGB/UI format space, 0 = YUV */
    uint32_t bpp = 4u;

    switch (fmt) {
    case De352FmtArgb8888:    code = 0x00u; sel = 1u; bpp = 4u; break;
    case De352FmtAbgr8888:    code = 0x01u; sel = 1u; bpp = 4u; break;
    case De352FmtXrgb8888:    code = 0x04u; sel = 1u; bpp = 4u; break;
    case De352FmtXbgr8888:    code = 0x05u; sel = 1u; bpp = 4u; break;
    case De352FmtRgb565:      code = 0x0Au; sel = 1u; bpp = 2u; break;
    case De352FmtNv12:        code = 0x08u; sel = 0u; bpp = 1u; break;
    case De352FmtNv21:        code = 0x09u; sel = 0u; bpp = 1u; break;
    case De352FmtYuyv:        code = 0x03u; sel = 0u; bpp = 2u; break;
    case De352FmtArgb2101010: code = 0x14u; sel = 1u; bpp = 4u; break;
    case De352FmtAbgr2101010: code = 0x16u; sel = 1u; bpp = 4u; break;
    }
    if (out_vi_ui_sel) *out_vi_ui_sel = sel;
    if (out_bpp0) *out_bpp0 = bpp;
    return code;
}

uint32_t De352ChannelOvlBase(DE352_CHANNEL_ID ch)
{
    switch (ch) {
    case De352ChanVi0: return DE352_OVL_VI0_BASE;
    case De352ChanVi1: return DE352_OVL_VI1_BASE;
    case De352ChanUi0: return DE352_OVL_UI0_BASE;
    case De352ChanUi1: return DE352_OVL_UI1_BASE;
    case De352ChanUi3: return DE352_OVL_UI3_BASE;
    }
    return DE352_OVL_UI0_BASE;
}

uint32_t De352ChannelCscBase(DE352_CHANNEL_ID ch)
{
    switch (ch) {
    case De352ChanVi0: return DE352_CSC_VI0_BASE;
    case De352ChanVi1: return DE352_CSC_VI1_BASE;
    case De352ChanUi0: return DE352_CSC_UI0_BASE;
    case De352ChanUi1: return DE352_CSC_UI1_BASE;
    case De352ChanUi3: return DE352_CSC_UI3_BASE;
    }
    return DE352_CSC_UI0_BASE;
}

uint32_t De352ChannelScalerBase(DE352_CHANNEL_ID ch)
{
    switch (ch) {
    case De352ChanVi0: return DE352_SCALER_VI0_BASE;
    case De352ChanVi1: return DE352_SCALER_VI1_BASE;
    case De352ChanUi0: return DE352_SCALER_UI0_BASE;
    case De352ChanUi1: return DE352_SCALER_UI1_BASE;
    case De352ChanUi3: return DE352_SCALER_UI3_BASE;
    }
    return DE352_SCALER_UI0_BASE;
}

uint32_t De352ChannelLineBuffer(DE352_CHANNEL_ID ch)
{
    switch (ch) {
    case De352ChanVi0: return 4096u;
    case De352ChanVi1: return 2560u;
    case De352ChanUi0: return 2560u;
    case De352ChanUi1: return 2560u;
    case De352ChanUi3: return 2048u;
    }
    return 2048u;
}

uint32_t De352ChannelTfbdBase(DE352_CHANNEL_ID ch)
{
    switch (ch) {
    case De352ChanVi0: return DE352_TFBD_VI0_BASE;
    case De352ChanVi1: return DE352_TFBD_VI1_BASE;
    case De352ChanUi0: return DE352_TFBD_UI0_BASE;
    case De352ChanUi1: return DE352_TFBD_UI1_BASE;
    case De352ChanUi3: return 0u; /* DE352 UI3 lacks TFBD */
    }
    return 0u;
}

uint32_t De352Tfbc16x4HeaderBytes(uint32_t width, uint32_t height)
{
    const uint32_t wt = (width + 15u) / 16u;
    const uint32_t ht = (height + 3u) / 4u;
    return ((wt * ht * 8u) + 255u) & ~255u;
}

static bool ChannelToBldPort(uint32_t disp_index, DE352_CHANNEL_ID ch, uint32_t *out_port)
{
    if (disp_index == 0u) {
        /* BLD0 Mode 1 (v0v1u0u1): port 0=VI0, 1=VI1, 2=UI0, 3=UI1 */
        switch (ch) {
        case De352ChanVi0: *out_port = 0u; return true;
        case De352ChanVi1: *out_port = 1u; return true;
        case De352ChanUi0: *out_port = 2u; return true;
        case De352ChanUi1: *out_port = 3u; return true;
        default: return false;
        }
    } else {
        /* BLD1 Mode 0 (u3): port 0=UI3 */
        if (ch == De352ChanUi3) {
            *out_port = 0u;
            return true;
        }
        return false;
    }
}

bool De352PlanPlanes(
    uint32_t disp_index,
    uint32_t out_width,
    uint32_t out_height,
    const DE352_PLANE_DESC *planes,
    uint32_t plane_count,
    DE352_PLANE_PLAN *out_plan)
{
    if (!planes || !out_plan || disp_index > 1u || out_width == 0u || out_height == 0u ||
        out_width > 4096u || out_height > 4096u || plane_count == 0u || plane_count > DE352_MAX_PLANES_PER_DISP) {
        return false;
    }

    ZeroMem(out_plan, sizeof(*out_plan));
    out_plan->disp_index = disp_index;
    out_plan->out_width = out_width;
    out_plan->out_height = out_height;
    out_plan->bld_base = (disp_index == 0u) ? DE352_BLD0_BASE : DE352_BLD1_BASE;

    /* Collect enabled plane indices and sort ascending by z_order (insertion sort). */
    uint32_t order[DE352_MAX_PLANES_PER_DISP];
    uint32_t n_enabled = 0u;
    bool ch_used[8] = { false };

    for (uint32_t i = 0u; i < plane_count; ++i) {
        if (!planes[i].enabled) continue;
        if ((uint32_t)planes[i].channel >= 8u || ch_used[(uint32_t)planes[i].channel]) return false;
        ch_used[(uint32_t)planes[i].channel] = true;
        order[n_enabled++] = i;
    }

    for (uint32_t i = 1u; i < n_enabled; ++i) {
        uint32_t key = order[i];
        uint32_t j = i;
        while (j > 0u && planes[order[j - 1u]].z_order > planes[key].z_order) {
            order[j] = order[j - 1u];
            --j;
        }
        order[j] = key;
    }

    uint32_t pipe_idx = 0u;
    for (uint32_t oi = 0u; oi < n_enabled; ++oi) {
        const DE352_PLANE_DESC *p = &planes[order[oi]];
        const bool is_vi = De352ChannelIsVi(p->channel);
        const bool is_yuv = De352FormatIsYuv(p->format);

        if (is_yuv && !is_vi) return false; /* YUV only supported on VI channels */
        if (p->src_w == 0u || p->src_h == 0u || p->dst_w == 0u || p->dst_h == 0u) return false;
        if (p->phys_addr[0] == 0ULL || p->pitch[0] == 0u) return false;
        if ((p->format == De352FmtNv12 || p->format == De352FmtNv21) &&
            (p->phys_addr[1] == 0ULL || p->pitch[1] == 0u)) {
            return false;
        }

        const bool is_scaled = (p->src_w != p->dst_w || p->src_h != p->dst_h);
        const bool need_scaler = is_yuv || is_scaled;
        if (need_scaler) {
            if (p->src_w < DE352_SCALER_MIN_DIM || p->src_h < DE352_SCALER_MIN_DIM ||
                p->dst_w < DE352_SCALER_MIN_DIM || p->dst_h < DE352_SCALER_MIN_DIM) {
                return false;
            }
            if ((uint64_t)p->dst_w * DE352_SCALER_MAX_SHRINK < (uint64_t)p->src_w ||
                (uint64_t)p->src_w * DE352_SCALER_MAX_STRETCH < (uint64_t)p->dst_w ||
                (uint64_t)p->dst_h * DE352_SCALER_MAX_SHRINK < (uint64_t)p->src_h ||
                (uint64_t)p->src_h * DE352_SCALER_MAX_STRETCH < (uint64_t)p->dst_h) {
                return false;
            }
        }

        uint32_t bld_port = 0u;
        if (!ChannelToBldPort(disp_index, p->channel, &bld_port)) return false;

        /* Clip destination rectangle against [0, out_width) x [0, out_height). */
        int32_t x0 = p->dst_x;
        int32_t y0 = p->dst_y;
        int32_t x1 = p->dst_x + (int32_t)p->dst_w;
        int32_t y1 = p->dst_y + (int32_t)p->dst_h;

        if (x1 <= 0 || y1 <= 0 || x0 >= (int32_t)out_width || y0 >= (int32_t)out_height) {
            /* Completely off-screen (e.g. cursor moved past edge): omit cleanly. */
            continue;
        }

        uint32_t crop_left = 0u;
        uint32_t crop_top = 0u;
        if (x0 < 0) { crop_left = (uint32_t)(-x0); x0 = 0; }
        if (y0 < 0) { crop_top = (uint32_t)(-y0); y0 = 0; }
        if (x1 > (int32_t)out_width)  x1 = (int32_t)out_width;
        if (y1 > (int32_t)out_height) y1 = (int32_t)out_height;

        const uint32_t vis_w = (uint32_t)(x1 - x0);
        const uint32_t vis_h = (uint32_t)(y1 - y0);
        if (vis_w == 0u || vis_h == 0u) continue;

        /* Compute source crop and 20-bit fractional phase (1.0 = 0x100000). */
        uint32_t y_hstep = is_scaled ? (uint32_t)(((uint64_t)p->src_w << 20) / p->dst_w) : 0x100000u;
        uint32_t y_vstep = is_scaled ? (uint32_t)(((uint64_t)p->src_h << 20) / p->dst_h) : 0x100000u;
        uint32_t y_hphase = 0u;
        uint32_t y_vphase = 0u;
        uint32_t sx = p->src_x;
        uint32_t sy = p->src_y;
        uint32_t sw = p->src_w;
        uint32_t sh = p->src_h;

        if (!is_scaled) {
            sx = p->src_x + crop_left;
            sy = p->src_y + crop_top;
            sw = vis_w;
            sh = vis_h;
        } else {
            if (crop_left > 0u) {
                const uint64_t off_q20 = (uint64_t)crop_left * (uint64_t)y_hstep;
                sx = p->src_x + (uint32_t)(off_q20 >> 20);
                y_hphase = (uint32_t)(off_q20 & 0xFFFFFu);
            }
            if (crop_top > 0u) {
                const uint64_t off_q20 = (uint64_t)crop_top * (uint64_t)y_vstep;
                sy = p->src_y + (uint32_t)(off_q20 >> 20);
                y_vphase = (uint32_t)(off_q20 & 0xFFFFFu);
            }
            if (vis_w < p->dst_w) {
                const uint64_t span_q20 = (uint64_t)vis_w * (uint64_t)y_hstep + (uint64_t)y_hphase;
                sw = (uint32_t)((span_q20 + 0xFFFFFu) >> 20);
                const uint32_t max_sw = (p->src_x + p->src_w > sx) ? (p->src_x + p->src_w - sx) : 0u;
                if (sw > max_sw) sw = max_sw;
            }
            if (vis_h < p->dst_h) {
                const uint64_t span_q20 = (uint64_t)vis_h * (uint64_t)y_vstep + (uint64_t)y_vphase;
                sh = (uint32_t)((span_q20 + 0xFFFFFu) >> 20);
                const uint32_t max_sh = (p->src_y + p->src_h > sy) ? (p->src_y + p->src_h - sy) : 0u;
                if (sh > max_sh) sh = max_sh;
            }
        }

        /* NV12/NV21 require even crop coordinates and dimensions; YUYV requires even X/W. */
        if (p->format == De352FmtNv12 || p->format == De352FmtNv21) {
            sx &= ~1u;
            sy &= ~1u;
            sw &= ~1u;
            sh &= ~1u;
            if (sw < 2u || sh < 2u) continue;
        } else if (p->format == De352FmtYuyv) {
            sx &= ~1u;
            sw &= ~1u;
            if (sw < 2u || sh < 1u) continue;
        }

        const bool pipe_scale = is_yuv || (sw != vis_w) || (sh != vis_h);
        if (pipe_scale) {
            if (sw < DE352_SCALER_MIN_DIM || sh < DE352_SCALER_MIN_DIM ||
                vis_w < DE352_SCALER_MIN_DIM || vis_h < DE352_SCALER_MIN_DIM) {
                return false;
            }
            if (sw > De352ChannelLineBuffer(p->channel)) {
                return false;
            }
        }

        DE352_HW_PLANE_REG *hp = &out_plan->pipes[pipe_idx];
        hp->active = true;
        hp->is_vi = is_vi;
        hp->is_yuv = is_yuv;
        hp->is_asu = (p->channel == De352ChanVi0);
        hp->channel = p->channel;
        hp->global_alpha = p->global_alpha;
        hp->ovl_base = De352ChannelOvlBase(p->channel);
        hp->csc_base = De352ChannelCscBase(p->channel);
        hp->scaler_base = De352ChannelScalerBase(p->channel);
        hp->tfbd_base = De352ChannelTfbdBase(p->channel);
        hp->bld_port = bld_port;
        hp->premultiplied = p->premultiplied;
        hp->csc_en = is_yuv;
        hp->csc_mode = is_yuv
            ? ((p->csc_mode != De352CscBypass) ? p->csc_mode : De352CscBt709Limited)
            : De352CscBypass;

        if (p->tfbc_16x4) {
            if (hp->tfbd_base == 0u || is_yuv) return false;
            uint32_t fmt_seq = 0u;
            switch (p->format) {
            case De352FmtArgb8888:
            case De352FmtXrgb8888:
                fmt_seq = 0x2103u; /* B8G8R8A8 / B8G8R8X8 in memory */
                break;
            case De352FmtAbgr8888:
            case De352FmtXbgr8888:
                fmt_seq = 0x0123u; /* R8G8B8A8 / R8G8B8X8 in memory */
                break;
            default:
                return false;
            }
            const uint32_t fb_w = p->fb_width ? p->fb_width : (p->src_x + p->src_w);
            const uint32_t fb_h = p->fb_height ? p->fb_height : (p->src_y + p->src_h);
            if (fb_w == 0u || fb_h == 0u || fb_w > 8192u || fb_h > 8192u ||
                (fb_w & 15u) != 0u || (fb_h & 3u) != 0u ||
                sx + sw > fb_w || sy + sh > fb_h) {
                return false;
            }
            const uint32_t hdr_bytes = De352Tfbc16x4HeaderBytes(fb_w, fb_h);
            const uint64_t y_addr = p->phys_addr[0] + hdr_bytes;
            /* Matches Allwinner DE352 de_tfbd.c:338-406 (TFBD_RGBA8888 = 0x0C, lossless = 0). */
            uint32_t tctrl = 1u; /* en = 1, fc_en = 0 */
            tctrl |= (p->ignore_pixel_alpha ? 1u : 2u) << 2; /* alpha_mode[3:2] */
            tctrl |= (0x0Cu & 0x7Fu) << 8;                   /* fmt[14:8] = TFBD_RGBA8888 */
            tctrl |= ((uint32_t)p->global_alpha) << 24;      /* glb_alpha[31:24] */

            hp->tfbd_en = true;
            hp->tfbd_ctrl = tctrl;
            hp->tfbd_src_size = ((fb_h - 1u) << 16) | (fb_w - 1u);
            hp->tfbd_crop_coor = (sy << 16) | sx;
            hp->tfbd_crop_size = ((sh - 1u) << 16) | (sw - 1u);
            hp->tfbd_y_laddr = (uint32_t)(y_addr & 0xFFFFFFFFULL);
            hp->tfbd_haddr = (uint32_t)((y_addr >> 32) & 0xFFULL);
            hp->tfbd_ovl_size = ((sh - 1u) << 16) | (sw - 1u);
            hp->tfbd_ovl_coor = 0u;
            hp->tfbd_fmt_seq = fmt_seq;
        } else {
            uint32_t vi_ui_sel = 1u;
            uint32_t bpp0 = 4u;
            const uint32_t hw_fmt = De352FormatHwCode(p->format, &vi_ui_sel, &bpp0);

            const uint64_t addr0 = p->phys_addr[0] + (uint64_t)sy * p->pitch[0] + (uint64_t)sx * bpp0;
            uint64_t addr1 = 0ULL;
            if (p->format == De352FmtNv12 || p->format == De352FmtNv21) {
                addr1 = p->phys_addr[1] + (uint64_t)(sy / 2u) * p->pitch[1] + (uint64_t)sx;
            }

            /* Build OVL attctl register (matches de_ovl_type.h / de_ovl.c). */
            uint32_t ctl = 1u; /* en = 1 */
            ctl |= (p->ignore_pixel_alpha ? 1u : 2u) << 1; /* alpha_mode: 1=global, 2=pixel*global */
            ctl |= (hw_fmt & 0x1Fu) << 8;
            if (is_vi) {
                ctl |= (vi_ui_sel & 1u) << 15;
            }
            if (p->premultiplied) {
                ctl |= (1u << 16); /* lay_premul = 1 (premultiplied input) */
            }
            ctl |= ((uint32_t)p->global_alpha) << 24;

            hp->tfbd_en = false;
            hp->attctl = ctl;
            hp->mbsize = ((sh - 1u) << 16) | (sw - 1u);
            hp->win_size = hp->mbsize;
            hp->pitch0 = p->pitch[0];
            hp->pitch1 = p->pitch[1];
            hp->laddr0 = (uint32_t)(addr0 & 0xFFFFFFFFULL);
            hp->laddr1 = (uint32_t)(addr1 & 0xFFFFFFFFULL);
            hp->haddr0 = (uint32_t)((addr0 >> 32) & 0xFFULL);
            hp->haddr1 = (uint32_t)((addr1 >> 32) & 0xFFULL);
        }

        hp->bld_in_size = ((vis_h - 1u) << 16) | (vis_w - 1u);
        hp->bld_in_coord = ((uint32_t)y0 << 16) | ((uint32_t)x0 & 0xFFFFu);

        hp->scale_en = pipe_scale;
        if (pipe_scale) {
            uint32_t cw = sw;
            uint32_t ch = sh;
            uint32_t c_hstep = y_hstep;
            uint32_t c_vstep = y_vstep;
            uint32_t c_hphase = y_hphase;
            uint32_t c_vphase = y_vphase;
            uint32_t smode = 0u;

            if (p->format == De352FmtNv12 || p->format == De352FmtNv21) {
                cw = sw >> 1;
                ch = sh >> 1;
                c_hstep = y_hstep >> 1;
                c_vstep = y_vstep >> 1;
                c_hphase = y_hphase >> 1;
                /* H.264/MPEG-2 YUV420 vertical chroma siting: -0.25 in Q20 (24-bit signed). */
                c_vphase = ((y_vphase >> 1) - 0x040000u) & 0xFFFFFFu;
                smode = 1u;
            } else if (p->format == De352FmtYuyv) {
                cw = sw >> 1;
                c_hstep = y_hstep >> 1;
                c_hphase = y_hphase >> 1;
                smode = hp->is_asu ? 1u : 0u; /* ASU mode=1 for 422; VSU8 mode=0 for interleaved YUYV */
            }

            hp->scale_mode = smode;
            hp->scale_lb_mode = (hp->is_asu && !is_yuv && sw > 2048u) ? 1u : 0u;
            hp->scale_out_size = hp->bld_in_size;
            hp->scale_y_in_size = ((sh - 1u) << 16) | (sw - 1u);
            hp->scale_c_in_size = ((ch - 1u) << 16) | (cw - 1u);
            hp->scale_y_hstep = y_hstep;
            hp->scale_y_vstep = y_vstep;
            hp->scale_y_hphase = y_hphase & 0xFFFFFFu;
            hp->scale_y_vphase = y_vphase & 0xFFFFFFu;
            hp->scale_c_hstep = c_hstep;
            hp->scale_c_vstep = c_vstep;
            hp->scale_c_hphase = c_hphase & 0xFFFFFFu;
            hp->scale_c_vphase = c_vphase & 0xFFFFFFu;
        }

        out_plan->bld_en |= (1u << (pipe_idx + 8u));
        if (pipe_idx == 0u) out_plan->bld_en |= 1u; /* pipe0 fill color background */
        out_plan->bld_rout_ctl |= (bld_port & 0xFu) << (pipe_idx * 4u);
        if (p->premultiplied) {
            out_plan->bld_premul_ctl |= (1u << pipe_idx);
        }

        ++pipe_idx;
    }

    out_plan->pipe_count = pipe_idx;
    return pipe_idx > 0u;
}

bool De352ConvertCursorToArgb(
    uint32_t cursor_type,
    uint32_t width,
    uint32_t height,
    uint32_t src_pitch,
    const uint8_t *src_pixels,
    uint32_t *dst_argb64x64)
{
    if (!src_pixels || !dst_argb64x64 || width == 0u || height == 0u ||
        width > DE352_MAX_CURSOR_DIM || height > DE352_MAX_CURSOR_DIM) {
        return false;
    }

    ZeroMem(dst_argb64x64, DE352_MAX_CURSOR_DIM * DE352_MAX_CURSOR_DIM * sizeof(uint32_t));

    if (cursor_type == 0u) {
        /* Monochrome: 1bpp AND mask followed by height rows of 1bpp XOR mask. */
        const uint32_t min_pitch = (width + 7u) / 8u;
        if (src_pitch < min_pitch) return false;
        const uint8_t *and_plane = src_pixels;
        const uint8_t *xor_plane = src_pixels + (size_t)height * src_pitch;

        for (uint32_t y = 0u; y < height; ++y) {
            for (uint32_t x = 0u; x < width; ++x) {
                const uint8_t mask = (uint8_t)(0x80u >> (x & 7u));
                const bool and_bit = (and_plane[y * src_pitch + (x >> 3)] & mask) != 0u;
                const bool xor_bit = (xor_plane[y * src_pitch + (x >> 3)] & mask) != 0u;

                uint32_t argb = 0x00000000u; /* transparent (AND=1, XOR=0) */
                if (!and_bit && !xor_bit) {
                    argb = 0xFF000000u; /* opaque black */
                } else if (!and_bit && xor_bit) {
                    argb = 0xFFFFFFFFu; /* opaque white */
                } else if (and_bit && xor_bit) {
                    /* Inverted pixel approximation: high-contrast semi-opaque white */
                    argb = 0xC0FFFFFFu;
                }
                dst_argb64x64[y * DE352_MAX_CURSOR_DIM + x] = argb;
            }
        }
        return true;
    }

    if (cursor_type == 1u || cursor_type == 2u) {
        /* Color (32bpp ARGB8888) or MaskedColor (alpha byte 0xFF = XOR/transparent, 0x00 = opaque). */
        if (src_pitch < width * 4u) return false;
        for (uint32_t y = 0u; y < height; ++y) {
            const uint8_t *row = src_pixels + (size_t)y * src_pitch;
            for (uint32_t x = 0u; x < width; ++x) {
                uint32_t px = (uint32_t)row[x * 4u + 0u] |
                              ((uint32_t)row[x * 4u + 1u] << 8) |
                              ((uint32_t)row[x * 4u + 2u] << 16) |
                              ((uint32_t)row[x * 4u + 3u] << 24);
                if (cursor_type == 2u) {
                    const uint32_t mask_byte = (px >> 24) & 0xFFu;
                    const uint32_t rgb = px & 0x00FFFFFFu;
                    if (mask_byte == 0u) {
                        px = 0xFF000000u | rgb;
                    } else {
                        px = (rgb == 0u) ? 0x00000000u : (0xC0000000u | rgb);
                    }
                }
                dst_argb64x64[y * DE352_MAX_CURSOR_DIM + x] = px;
            }
        }
        return true;
    }

    return false;
}

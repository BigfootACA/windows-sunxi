/* SPDX-License-Identifier: GPL-2.0-or-later */
/* H.264 bitstream reader, SPS/PPS/VUI/scaling-list and slice header parsing. */
#include "sunxi_h264_dec_internal.h"

/* ---- bits ------------------------------------------------------------------ */

static uint32_t Bits(BR *b, unsigned n)
{
    uint32_t v = 0;
    while (n--) {
        if (b->pos >= b->nbits) {
            b->err = 1;
            return 0;
        }
        v = (v << 1) | ((b->d[b->pos >> 3] >> (7u - (b->pos & 7u))) & 1u);
        b->pos++;
    }
    return v;
}

static uint32_t Ue(BR *b)
{
    unsigned zeros = 0;
    while (!b->err && Bits(b, 1) == 0) {
        if (++zeros > 31) {
            b->err = 1;
            return 0;
        }
    }
    if (b->err || zeros == 0) return 0;
    return ((1u << zeros) - 1u) + Bits(b, zeros);
}

/* Ue for an element with a known largest value: anything above is an error (and 0). */
static uint32_t UeMax(BR *b, uint32_t max)
{
    const uint32_t v = Ue(b);
    if (v > max) {
        b->err = 1;
        return 0;
    }
    return v;
}

static int32_t Se(BR *b)
{
    const uint32_t k = Ue(b);
    return (k & 1u) ? (int32_t)((k + 1u) / 2u) : -(int32_t)(k / 2u);
}

/* Is there syntax left before the trailing bits? */
static int MoreRbspData(const BR *b)
{
    size_t n = b->nbits;
    while (n > 0 && !((b->d[(n - 1) >> 3] >> (7u - ((n - 1) & 7u))) & 1u)) n--;
    return n > 0 && b->pos < n - 1;
}

/* Drops the emulation prevention bytes; returns the new length. */
size_t sunxi_h264_unescape(const uint8_t *in, size_t n, uint8_t *out)
{
    size_t o = 0;
    int zeros = 0;
    for (size_t i = 0; i < n; ++i) {
        if (zeros >= 2 && in[i] == 3) {
            zeros = 0;
            continue;
        }
        out[o++] = in[i];
        zeros = in[i] == 0 ? zeros + 1 : 0;
    }
    return o;
}

/* ---- parameter sets ---------------------------------------------------------- */

/* Tables of the standard (H.264 7.3.2.1.1.1, tables 7-3 and 7-4), in coding (zigzag) order. */
static const uint8_t kDef4Intra[16] = { 6, 13, 13, 20, 20, 20, 28, 28, 28, 28, 32, 32, 32, 37, 37, 42 };
static const uint8_t kDef4Inter[16] = { 10, 14, 14, 20, 20, 20, 24, 24, 24, 24, 27, 27, 27, 30, 30, 34 };
static const uint8_t kDef8Intra[64] = {
    6, 10, 10, 13, 11, 13, 16, 16, 16, 16, 18, 18, 18, 18, 18, 23, 23, 23, 23, 23, 23, 25, 25, 25, 25, 25, 25, 25, 27, 27, 27, 27,
    27, 27, 27, 27, 29, 29, 29, 29, 29, 29, 29, 31, 31, 31, 31, 31, 31, 33, 33, 33, 33, 33, 36, 36, 36, 36, 38, 38, 38, 40, 40, 42 };
static const uint8_t kDef8Inter[64] = {
    9, 13, 13, 15, 13, 15, 17, 17, 17, 17, 19, 19, 19, 19, 19, 21, 21, 21, 21, 21, 21, 22, 22, 22, 22, 22, 22, 22, 24, 24, 24, 24,
    24, 24, 24, 24, 25, 25, 25, 25, 25, 25, 25, 27, 27, 27, 27, 27, 27, 28, 28, 28, 28, 28, 30, 30, 30, 30, 32, 32, 32, 33, 33, 35 };
const uint8_t sunxi_h264_zigzag4[16] = { 0, 1, 4, 8, 5, 2, 3, 6, 9, 12, 13, 10, 7, 11, 14, 15 };
const uint8_t sunxi_h264_zigzag8[64] = {
    0, 1, 8, 16, 9, 2, 3, 10, 17, 24, 32, 25, 18, 11, 4, 5, 12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6, 7, 14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63 };

/* One list as coded. Returns 1 for "use the default list". */
static int ScalingList(BR *b, uint8_t *list, int size)
{
    int last = 8, next = 8, useDefault = 0;
    for (int j = 0; j < size; ++j) {
        if (next != 0) {
            const int32_t delta = Se(b);
            if (delta < -128 || delta > 127) b->err = 1;    /* delta_scale: -128..127 */
            next = (last + (b->err ? 0 : delta) + 256) % 256;
            if (j == 0 && next == 0) useDefault = 1;
        }
        list[j] = (uint8_t)(next == 0 ? last : next);
        last = list[j];
    }
    return useDefault;
}

static void DefaultList(uint8_t sl4[6][16], uint8_t sl8[2][64], int i)
{
    if (i < 6) memcpy(sl4[i], i < 3 ? kDef4Intra : kDef4Inter, 16);
    else memcpy(sl8[i - 6], i == 6 ? kDef8Intra : kDef8Inter, 64);
}

/* A list that is not sent: rule set A (defaults), or B (the sequence's lists) when ruleB is given. */
static void FallbackList(uint8_t sl4[6][16], uint8_t sl8[2][64], int i, const SPS *ruleB)
{
    if (i < 6) {
        if (i == 0 || i == 3) {
            if (ruleB) memcpy(sl4[i], ruleB->sl4[i], 16);
            else DefaultList(sl4, sl8, i);
        } else {
            memcpy(sl4[i], sl4[i - 1], 16);
        }
    } else if (ruleB) {
        memcpy(sl8[i - 6], ruleB->sl8[i - 6], 64);
    } else {
        DefaultList(sl4, sl8, i);
    }
}

static void ParseScalingMatrix(BR *b, uint8_t sl4[6][16], uint8_t sl8[2][64], int count, const SPS *ruleB)
{
    for (int i = 0; i < count; ++i) {
        if (Bits(b, 1)) {
            uint8_t tmp[64];
            const int size = i < 6 ? 16 : 64;
            const int useDefault = ScalingList(b, tmp, size);
            if (i >= 8) continue;       /* chroma 8x8 lists of 4:4:4 */
            if (useDefault) DefaultList(sl4, sl8, i);
            else memcpy(i < 6 ? sl4[i] : sl8[i - 6], tmp, (size_t)size);
        } else if (i < 8) {
            FallbackList(sl4, sl8, i, ruleB);
        }
    }
}

static int IsHighProfile(int p)
{
    return p == 100 || p == 110 || p == 122 || p == 244 || p == 44 || p == 83 || p == 86 || p == 118 ||
           p == 128 || p == 138 || p == 139 || p == 134 || p == 135;
}

/* hrd_parameters() (E.1.2): read past it. */
static void SkipHrd(BR *b)
{
    const uint32_t cpbCnt = UeMax(b, 31) + 1u;
    (void)Bits(b, 8);                   /* bit_rate_scale, cpb_size_scale */
    for (uint32_t i = 0; i < cpbCnt && !b->err; ++i) {
        (void)Ue(b);                    /* bit_rate_value_minus1 */
        (void)Ue(b);                    /* cpb_size_value_minus1 */
        (void)Bits(b, 1);               /* cbr_flag */
    }
    (void)Bits(b, 20);                  /* four delay and offset lengths */
}

/* vui_parameters() (E.1.1). Leaves v->present 0 if they are broken. */
static void ParseVui(BR *b, VUI *v)
{
    memset(v, 0, sizeof(*v));
    v->colour_primaries = v->transfer = v->matrix = 2;
    if (Bits(b, 1)) {
        v->aspect_idc = (int)Bits(b, 8);
        if (v->aspect_idc == 255) {
            v->sar_w = (int)Bits(b, 16);
            v->sar_h = (int)Bits(b, 16);
        }
    }
    if (Bits(b, 1)) (void)Bits(b, 1);   /* overscan */
    if (Bits(b, 1)) {
        (void)Bits(b, 3);               /* video_format */
        v->full_range = (int)Bits(b, 1);
        if (Bits(b, 1)) {
            v->colour_primaries = (int)Bits(b, 8);
            v->transfer = (int)Bits(b, 8);
            v->matrix = (int)Bits(b, 8);
        }
    }
    if (Bits(b, 1)) {                   /* chroma sample locations */
        (void)Ue(b);
        (void)Ue(b);
    }
    v->timing = (int)Bits(b, 1);
    if (v->timing) {
        v->num_units_in_tick = Bits(b, 32);
        v->time_scale = Bits(b, 32);
        v->fixed_rate = (int)Bits(b, 1);
    }
    const int nalHrd = (int)Bits(b, 1);
    if (nalHrd) SkipHrd(b);
    const int vclHrd = (int)Bits(b, 1);
    if (vclHrd) SkipHrd(b);
    if (nalHrd || vclHrd) (void)Bits(b, 1);     /* low_delay_hrd_flag */
    (void)Bits(b, 1);                   /* pic_struct_present_flag */
    v->restriction = (int)Bits(b, 1);
    if (v->restriction) {
        (void)Bits(b, 1);               /* motion_vectors_over_pic_boundaries_flag */
        (void)Ue(b);                    /* max_bytes_per_pic_denom */
        (void)Ue(b);                    /* max_bits_per_mb_denom */
        (void)Ue(b);                    /* log2_max_mv_length_horizontal */
        (void)Ue(b);                    /* log2_max_mv_length_vertical */
        v->max_num_reorder = (int)UeMax(b, 16);
        v->max_dec_frame_buffering = (int)UeMax(b, 16);
    }
    v->present = !b->err;
}

int sunxi_h264_parse_sps(DEC *d, const uint8_t *rbsp, size_t n)
{
    SPS *sp = &d->spsTmp;               /* was a static; the moved lines below still call it s */
#define s (*sp)
    BR b = { rbsp, n * 8, 8, 0 };
    memset(&s, 0, sizeof(s));
    s.profile = (int)Bits(&b, 8);
    s.constraint_flags = (int)Bits(&b, 8);
    s.level = (int)Bits(&b, 8);
    const uint32_t id = Ue(&b);
    if (b.err || id > 31) return -1;
    s.chroma_format_idc = 1;
    s.bit_depth_luma = s.bit_depth_chroma = 8;
    memset(s.sl4, 16, sizeof(s.sl4));
    memset(s.sl8, 16, sizeof(s.sl8));
    if (IsHighProfile(s.profile)) {
        s.chroma_format_idc = (int)UeMax(&b, 3);
        if (s.chroma_format_idc == 3) (void)Bits(&b, 1);
        s.bit_depth_luma = 8 + (int)UeMax(&b, 6);
        s.bit_depth_chroma = 8 + (int)UeMax(&b, 6);
        (void)Bits(&b, 1);
        s.scaling_present = (int)Bits(&b, 1);
        if (s.scaling_present) ParseScalingMatrix(&b, s.sl4, s.sl8, s.chroma_format_idc != 3 ? 8 : 12, NULL);
    }
    s.log2_max_frame_num = 4 + (int)UeMax(&b, 12);
    s.poc_type = (int)UeMax(&b, 2);
    if (s.poc_type == 0) {
        s.log2_max_poc_lsb = 4 + (int)UeMax(&b, 12);
    } else if (s.poc_type == 1) {
        s.delta_always_zero = (int)Bits(&b, 1);
        s.offset_non_ref = Se(&b);
        s.offset_top_bottom = Se(&b);
        s.poc_cycle_len = (int)UeMax(&b, 255);
        if (s.poc_cycle_len > 255) return -1;
        for (int i = 0; i < s.poc_cycle_len; ++i) s.offset_ref_frame[i] = Se(&b);
    }
    s.max_num_ref_frames = (int)UeMax(&b, 16);
    s.gaps_allowed = (int)Bits(&b, 1);
    s.width_mbs = (int)UeMax(&b, 255) + 1;
    s.height_map_units = (int)UeMax(&b, 255) + 1;
    s.frame_mbs_only = (int)Bits(&b, 1);
    if (!s.frame_mbs_only) s.mbaff = (int)Bits(&b, 1);
    s.direct_8x8 = (int)Bits(&b, 1);
    if (Bits(&b, 1)) {
        s.crop_l = (int)UeMax(&b, 65535);
        s.crop_r = (int)UeMax(&b, 65535);
        s.crop_t = (int)UeMax(&b, 65535);
        s.crop_b = (int)UeMax(&b, 65535);
    }
    if (b.err || s.log2_max_frame_num > 16 || s.log2_max_poc_lsb > 16 || s.poc_type > 2 ||
        s.max_num_ref_frames > 16 || s.width_mbs > 256 || s.height_map_units > 256) {
        return -1;
    }
    /* The VUI only describes; if it is broken, it is as if it were not there. */
    BR v = b;
    if (Bits(&v, 1) && !v.err) ParseVui(&v, &s.vui);
    s.valid = 1;
    d->sps[id] = s;
#undef s
    return 0;
}

int sunxi_h264_parse_pps(DEC *d, const uint8_t *rbsp, size_t n)
{
    PPS *pp = &d->ppsTmp;               /* was a static; the moved lines below still call it p */
#define p (*pp)
    BR b = { rbsp, n * 8, 8, 0 };
    memset(&p, 0, sizeof(p));
    const uint32_t id = Ue(&b);
    const uint32_t spsId = Ue(&b);
    if (b.err || id > 255 || spsId > 31) return -1;
    p.sps_id = (int)spsId;
    p.cabac = (int)Bits(&b, 1);
    p.bottom_field_pic_order = (int)Bits(&b, 1);
    p.num_slice_groups = (int)UeMax(&b, 7) + 1;
    if (b.err) return -1;
    if (p.num_slice_groups > 1) {       /* its syntax is not parsed: slices that use it are refused */
        p.valid = 1;
        d->pps[id] = p;
        return 0;
    }
    p.num_ref[0] = (int)UeMax(&b, 31) + 1;
    p.num_ref[1] = (int)UeMax(&b, 31) + 1;
    p.weighted_pred = (int)Bits(&b, 1);
    p.weighted_bipred_idc = (int)Bits(&b, 2);
    p.pic_init_qp = Se(&b);
    (void)Se(&b);
    p.chroma_qp_off = Se(&b);
    p.deblocking_control = (int)Bits(&b, 1);
    p.constrained_intra = (int)Bits(&b, 1);
    p.redundant_pic_cnt = (int)Bits(&b, 1);
    p.second_chroma_qp_off = p.chroma_qp_off;
    if (!b.err && MoreRbspData(&b)) {
        const SPS *sps = d->sps[spsId].valid ? &d->sps[spsId] : NULL;
        p.transform_8x8 = (int)Bits(&b, 1);
        p.scaling_present = (int)Bits(&b, 1);
        if (p.scaling_present) {
            if (!sps) return -1;        /* the fall-back rules need the sequence's lists */
            memcpy(p.sl4, sps->sl4, sizeof(p.sl4));
            memcpy(p.sl8, sps->sl8, sizeof(p.sl8));
            const int lists8 = (sps->chroma_format_idc != 3 ? 2 : 6) * p.transform_8x8;
            ParseScalingMatrix(&b, p.sl4, p.sl8, 6 + lists8, sps->scaling_present ? sps : NULL);
        }
        p.second_chroma_qp_off = Se(&b);
    }
    if (b.err || p.num_ref[0] > 32 || p.num_ref[1] > 32 || p.weighted_bipred_idc > 2) return -1;
    /* ranges of 7.4.2.2 (pic_init_qp: down to -26 - 6 * 6 for 14 bits) */
    if (p.pic_init_qp < -26 - 36 || p.pic_init_qp > 25 || p.chroma_qp_off < -12 || p.chroma_qp_off > 12 ||
        p.second_chroma_qp_off < -12 || p.second_chroma_qp_off > 12) {
        return -1;
    }
    p.valid = 1;
    d->pps[id] = p;
#undef p
    return 0;
}

/* ---- slice header ------------------------------------------------------------ */

/* 0 = parsed; -1 = broken; 1 = a kind of slice this decoder does not handle (why says which). */
int sunxi_h264_parse_slice(DEC *d, const uint8_t *rbsp, size_t n, int nalType, int nalRefIdc, SLICE *s, const char **why)
{
    BR b = { rbsp, n * 8, 8, 0 };
    memset(s, 0, sizeof(*s));
    s->nal_ref_idc = nalRefIdc;
    s->idr = nalType == 5;
    s->first_mb = (int)UeMax(&b, 256u * 256u * 2u);
    uint32_t st = Ue(&b);
    if (b.err || st > 9) return -1;
    st %= 5;
    if (st > 2) { *why = "SP/SI slice"; return 1; }
    s->slice_type = (int)st;
    const uint32_t ppsId = Ue(&b);
    if (b.err || ppsId > 255 || !d->pps[ppsId].valid) return -1;
    const PPS *pps = &d->pps[ppsId];
    if (!d->sps[pps->sps_id].valid) return -1;
    const SPS *sps = &d->sps[pps->sps_id];
    s->pps_id = (int)ppsId;
    if (pps->num_slice_groups > 1) { *why = "slice groups"; return 1; }
    if (sps->chroma_format_idc != 1 || sps->bit_depth_luma != 8 || sps->bit_depth_chroma != 8) {
        *why = "not 8-bit 4:2:0";
        return 1;
    }

    s->frame_num = (int)Bits(&b, (unsigned)sps->log2_max_frame_num);
    if (!sps->frame_mbs_only) {
        s->field_pic = (int)Bits(&b, 1);
        if (s->field_pic) s->bottom_field = (int)Bits(&b, 1);
    }
    if (s->idr) s->idr_pic_id = (int)UeMax(&b, 65535);
    if (sps->poc_type == 0) {
        s->poc_lsb = (int)Bits(&b, (unsigned)sps->log2_max_poc_lsb);
        if (pps->bottom_field_pic_order && !s->field_pic) s->delta_poc_bottom = Se(&b);
    } else if (sps->poc_type == 1 && !sps->delta_always_zero) {
        s->delta_poc[0] = Se(&b);
        if (pps->bottom_field_pic_order && !s->field_pic) s->delta_poc[1] = Se(&b);
    }
    if (pps->redundant_pic_cnt) s->redundant_pic_cnt = (int)UeMax(&b, 127);
    if (st == SliceB) s->direct_spatial = (int)Bits(&b, 1);

    if (st != SliceI) {
        const int lists = st == SliceB ? 2 : 1;
        s->num_ref[0] = pps->num_ref[0];
        if (st == SliceB) s->num_ref[1] = pps->num_ref[1];
        if (Bits(&b, 1)) {
            s->num_ref[0] = (int)UeMax(&b, 31) + 1;
            if (st == SliceB) s->num_ref[1] = (int)UeMax(&b, 31) + 1;
        }
        if (b.err || s->num_ref[0] > 32 || s->num_ref[1] > 32) return -1;

        for (int l = 0; l < lists; ++l) {
            if (!Bits(&b, 1)) continue;
            for (;;) {
                const uint32_t idc = Ue(&b);
                if (b.err || idc > 3 || s->rplm_count[l] >= 66) return -1;
                if (idc == 3) break;
                s->rplm[l][s->rplm_count[l]].idc = (uint8_t)idc;
                s->rplm[l][s->rplm_count[l]].val = Ue(&b);
                s->rplm_count[l]++;
            }
        }

        if ((pps->weighted_pred && st == SliceP) || (pps->weighted_bipred_idc == 1 && st == SliceB)) {
            s->use_weights = 1;
            s->luma_denom = (int)UeMax(&b, 7);
            s->chroma_denom = (int)UeMax(&b, 7);
            if (b.err || s->luma_denom > 7 || s->chroma_denom > 7) return -1;
            for (int l = 0; l < lists; ++l) {
                for (int i = 0; i < s->num_ref[l]; ++i) {
                    SUNXI_VE_H264_WEIGHT *w = &s->w[l][i];
                    w->LumaWeight = (int16_t)(1 << s->luma_denom);
                    w->ChromaWeight[0] = w->ChromaWeight[1] = (int16_t)(1 << s->chroma_denom);
                    if (Bits(&b, 1)) {
                        w->LumaWeight = (int16_t)Se(&b);
                        w->LumaOffset = (int16_t)Se(&b);
                    }
                    if (Bits(&b, 1)) {
                        for (int j = 0; j < 2; ++j) {
                            w->ChromaWeight[j] = (int16_t)Se(&b);
                            w->ChromaOffset[j] = (int16_t)Se(&b);
                        }
                    }
                }
            }
        }
    }

    if (nalRefIdc != 0) {
        if (s->idr) {
            s->no_output_of_prior_pics = (int)Bits(&b, 1);
            s->long_term_reference = (int)Bits(&b, 1);
        } else if (Bits(&b, 1)) {
            s->adaptive_marking = 1;
            for (;;) {
                const uint32_t op = Ue(&b);
                if (b.err || op > 6 || s->mmco_count >= 66) return -1;
                if (op == 0) break;
                uint32_t a = 0, c = 0;
                if (op != 5) a = Ue(&b);    /* 1,3: difference of picture numbers; 2: long-term number; 4: maximum + 1; 6: index */
                if (op == 3) c = Ue(&b);    /* the long-term index it gets */
                s->mmco[s->mmco_count].op = (int)op;
                s->mmco[s->mmco_count].a = a;
                s->mmco[s->mmco_count].b = c;
                s->mmco_count++;
            }
        }
    }

    if (pps->cabac && st != SliceI) s->cabac_init_idc = (int)UeMax(&b, 2);
    const int32_t qpDelta = Se(&b);
    if (qpDelta < -128 || qpDelta > 128) return -1; /* keeps the sum below in range; CheckSlice checks the QP */
    s->slice_qp = 26 + pps->pic_init_qp + qpDelta;
    if (pps->deblocking_control) {
        s->disable_deblock = (int)UeMax(&b, 2);
        if (s->disable_deblock != 1) {
            s->alpha = Se(&b);
            s->beta = Se(&b);
        }
    }
    s->header_bits = (uint32_t)b.pos;
    return b.err ? -1 : 0;
}

/* Ranges the moved code relies on and the driver checks again (7.4.3). NULL if the slice is fine. */
const char *sunxi_h264_check_slice(const SLICE *s, const SPS *sps)
{
    const int maxPicNum = 1 << sps->log2_max_frame_num;
    const int picSizeInMbs = sps->width_mbs * sps->height_map_units * (sps->frame_mbs_only ? 1 : 2);
    const int mbaffFrame = sps->mbaff && !s->field_pic;
    if (s->first_mb * (1 + mbaffFrame) >= picSizeInMbs) return "first_mb_in_slice beyond the picture";
    if (s->slice_qp < 0 || s->slice_qp > 51) return "slice QP out of range";
    if (s->alpha < -6 || s->alpha > 6 || s->beta < -6 || s->beta > 6) return "deblocking offsets out of range";
    for (int l = 0; l < 2; ++l) {
        for (int k = 0; k < s->rplm_count[l]; ++k) {
            if (s->rplm[l][k].idc < 2 && s->rplm[l][k].val >= (uint32_t)maxPicNum) {
                return "reference list modification out of range";
            }
        }
    }
    for (int k = 0; k < s->mmco_count; ++k) {
        const int op = s->mmco[k].op;
        if ((op == 1 || op == 3) && s->mmco[k].a >= (uint32_t)maxPicNum) return "marking operation out of range";
        if ((op == 2 && s->mmco[k].a >= (uint32_t)maxPicNum) || (op == 3 && s->mmco[k].b > 15) ||
            (op == 4 && s->mmco[k].a > 16) || (op == 6 && s->mmco[k].a > 15)) {
            return "marking operation out of range";
        }
    }
    return NULL;
}

/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * H.264 decoding front end for sunxi_cedar_ve: see sunxi_h264_dec.h.
 *
 * The parsing, order count, reference marking and reference list code was
 * moved here from tools/ve-h264-test.c, where it was checked against the
 * engine on all test streams; changes to it are limited to taking a decoder
 * instance instead of globals and to range checks that only matter for
 * broken streams. New here: streaming input, slot management and output in
 * display order (H.264 C.4.5.3), written from the specification.
 */
#include "sunxi_h264_dec_internal.h"

int sunxi_h264_fail(DEC *d, int rc, const char *why)
{
    d->errText = why;
    return rc;
}

/* ---- slice submission and NAL dispatch --------------------------------------- */

static int DecodeSlice(DEC *d, const SLICE *s, const uint8_t *nal, size_t nalBytes)
{
    SUNXI_VE_H264_PARAMS *pp = &d->params;  /* was a static; the moved lines below still call it p */
#define p (*pp)
    const PPS *pps = &d->pps[s->pps_id];
    const SPS *sps = &d->sps[pps->sps_id];
    int lists[2][33];
    const char *why = "";
    memset(lists, 0, sizeof(lists));
    if (s->slice_type != SliceI && sunxi_h264_build_ref_lists(d, s, sps, lists, d->slot, &why) != 0) {
        d->ss[d->slot].error = 1;
        return sunxi_h264_fail(d, SUNXI_H264_ERR_CORRUPT, why);
    }

    memset(&p, 0, sizeof(p));
    p.PicWidthInMbs = (uint16_t)sps->width_mbs;
    p.PicHeightInMapUnits = (uint16_t)sps->height_map_units;
    p.ChromaFormatIdc = 1;
    p.FrameMbsOnly = (uint8_t)sps->frame_mbs_only;
    p.MbAdaptiveFrameField = (uint8_t)sps->mbaff;
    p.Direct8x8Inference = (uint8_t)sps->direct_8x8;
    p.EntropyCodingMode = (uint8_t)pps->cabac;
    p.Transform8x8Mode = (uint8_t)pps->transform_8x8;
    p.ConstrainedIntraPred = (uint8_t)pps->constrained_intra;
    p.WeightedPred = (uint8_t)pps->weighted_pred;
    p.WeightedBipredIdc = (uint8_t)pps->weighted_bipred_idc;
    p.NumRefIdxL0DefaultActive = (uint8_t)pps->num_ref[0];
    p.NumRefIdxL1DefaultActive = (uint8_t)pps->num_ref[1];
    p.ChromaQpIndexOffset = (int8_t)pps->chroma_qp_off;
    p.SecondChromaQpIndexOffset = (int8_t)pps->second_chroma_qp_off;
    p.SliceType = (uint8_t)s->slice_type;
    p.NalRefIdc = (uint8_t)s->nal_ref_idc;
    p.FirstSliceOfPicture = (uint8_t)(d->slices == 0);
    p.DirectSpatialMvPred = (uint8_t)s->direct_spatial;
    p.CabacInitIdc = (uint8_t)s->cabac_init_idc;
    p.DisableDeblockingFilterIdc = (uint8_t)s->disable_deblock;
    p.SliceAlphaC0OffsetDiv2 = (int8_t)s->alpha;
    p.SliceBetaOffsetDiv2 = (int8_t)s->beta;
    p.SliceQp = (uint8_t)s->slice_qp;
    p.NumRefIdxL0Active = (uint8_t)s->num_ref[0];
    p.NumRefIdxL1Active = (uint8_t)s->num_ref[1];
    p.FirstMbInSlice = (uint32_t)s->first_mb;
    p.UseWeightTable = (uint8_t)s->use_weights;
    p.LumaLog2WeightDenom = (uint8_t)s->luma_denom;
    p.ChromaLog2WeightDenom = (uint8_t)s->chroma_denom;
    memcpy(p.Weights, s->w, sizeof(p.Weights));
    for (int l = 0; l < 2; ++l) {
        for (int i = 0; i < s->num_ref[l]; ++i) p.RefList[l][i] = (uint8_t)(lists[l][i] << 1);
    }
    if (sps->scaling_present || pps->scaling_present) {
        const uint8_t (*sl4)[16] = pps->scaling_present ? pps->sl4 : sps->sl4;
        const uint8_t (*sl8)[64] = pps->scaling_present ? pps->sl8 : sps->sl8;
        p.UseScalingLists = 1;
        for (int k = 0; k < 6; ++k) for (int j = 0; j < 16; ++j) p.Scaling4x4[k][sunxi_h264_zigzag4[j]] = sl4[k][j];
        for (int k = 0; k < 2; ++k) for (int j = 0; j < 64; ++j) p.Scaling8x8[k][sunxi_h264_zigzag8[j]] = sl8[k][j];
    }
    p.CurrentFrame = (uint8_t)d->slot;
    for (int i = 0; i < d->slots; ++i) {
        const FRAME *f = &d->dpb[i];
        if (i != d->slot && !f->is_ref) continue;
        SUNXI_VE_H264_FRAME *o = &p.Frames[i];
        o->LumaPhys = 1;                /* "in use": the driver puts the addresses in */
        o->TopFieldOrderCnt = f->top_poc;
        o->BottomFieldOrderCnt = f->bottom_poc;
        o->Structure = sps->mbaff ? SUNXI_VE_H264_PIC_MBAFF : SUNXI_VE_H264_PIC_FRAME;
        o->TopIsReference = o->BottomIsReference = (uint8_t)(i == d->slot ? s->nal_ref_idc != 0 : 1);
    }

    sunxi_h264_slice_info *si = &d->sliceInfo;
    memset(si, 0, sizeof(*si));
    si->decode_index = (uint32_t)d->pictures;
    si->slice_index = (uint32_t)d->slices;
    si->slice_type = (uint32_t)s->slice_type;
    si->idr = (uint32_t)s->idr;
    si->dropped_outputs = d->ss[d->slot].dropped;
    si->first_mb = (uint32_t)s->first_mb;
    si->slice_qp = s->slice_qp;
    si->use_weights = (uint32_t)s->use_weights;
    for (int l = 0; l < 2; ++l) {
        for (int i = 0; i < s->num_ref[l]; ++i) {
            const FRAME *f = &d->dpb[lists[l][i]];
            si->ref_poc[l][i] = sunxi_h264_poc(f);
            si->ref_long_term_idx[l][i] = f->is_long ? f->long_idx : -1;
        }
    }
    d->slices++;
    if (d->prm.callbacks.decode_slice &&
        d->prm.callbacks.decode_slice(d->prm.callback_ctx, &p, nal, nalBytes, s->header_bits, si) != 0) {
        d->badSlices++;
        d->ss[d->slot].error = 1;
        return sunxi_h264_fail(d, SUNXI_H264_ERR_BACKEND, "the back end failed a slice");
    }
#undef p
    return SUNXI_H264_OK;
}

static void MarkOpenPictureBad(DEC *d)
{
    if (d->open) d->ss[d->slot].error = 1;
}

/*
 * One NAL unit (header byte first, trailing zeros removed). OK; BLOCKED,
 * FORMAT_CHANGE or STOPPED with the NAL unit not used (it comes again); an
 * error with it used.
 */
static int ProcessNal(DEC *d, const uint8_t *nal, size_t len, uint64_t tag)
{
    if (len == 0) return SUNXI_H264_OK;
    const int type = nal[0] & 0x1F, refIdc = (nal[0] >> 5) & 3;
    int rc;
    if (type == 7 || type == 8) {
        if ((rc = sunxi_h264_finish_picture(d)) != SUNXI_H264_OK) return rc;
        if (len > sizeof(d->full)) {
            return sunxi_h264_fail(d, SUNXI_H264_ERR_CORRUPT, type == 7 ? "broken sequence parameter set" : "broken picture parameter set");
        }
        const size_t n = sunxi_h264_unescape(nal, len, d->full);
        if ((type == 7 ? sunxi_h264_parse_sps(d, d->full, n) : sunxi_h264_parse_pps(d, d->full, n)) != 0) {
            return sunxi_h264_fail(d, SUNXI_H264_ERR_CORRUPT, type == 7 ? "broken sequence parameter set" : "broken picture parameter set");
        }
    } else if (type == 1 || type == 5) {
        SLICE s;
        const char *why = "";
        const size_t n = sunxi_h264_unescape(nal, len < sizeof(d->rbsp) ? len : sizeof(d->rbsp), d->rbsp);
        rc = sunxi_h264_parse_slice(d, d->rbsp, n, type, refIdc, &s, &why);
        if (rc < 0) {
            MarkOpenPictureBad(d);
            return sunxi_h264_fail(d, SUNXI_H264_ERR_CORRUPT, "broken slice header");
        }
        if (rc > 0) {
            if ((rc = sunxi_h264_finish_picture(d)) != SUNXI_H264_OK) return rc;
            d->needIdr = 1;
            return sunxi_h264_fail(d, SUNXI_H264_ERR_UNSUPPORTED, why);
        }
        if (s.redundant_pic_cnt > 0) return SUNXI_H264_OK;
        if (s.field_pic) {
            if ((rc = sunxi_h264_finish_picture(d)) != SUNXI_H264_OK) return rc;
            d->needIdr = 1;
            return sunxi_h264_fail(d, SUNXI_H264_ERR_UNSUPPORTED, "field pictures");
        }
        const char *bad = sunxi_h264_check_slice(&s, &d->sps[d->pps[s.pps_id].sps_id]);
        if (bad) {
            MarkOpenPictureBad(d);
            return sunxi_h264_fail(d, SUNXI_H264_ERR_CORRUPT, bad);
        }
        if (sunxi_h264_is_new_picture(d, &s)) {
            if ((rc = sunxi_h264_finish_picture(d)) != SUNXI_H264_OK) return rc;
            if (d->needIdr && !s.idr) return SUNXI_H264_OK;     /* skipped until an IDR picture */
            if ((rc = sunxi_h264_start_picture(d, &s, tag)) != SUNXI_H264_OK) return rc;
            d->needIdr = 0;
        }
        return DecodeSlice(d, &s, nal, len);
    } else if (type >= 2 && type <= 4) {
        if ((rc = sunxi_h264_finish_picture(d)) != SUNXI_H264_OK) return rc;
        d->needIdr = 1;
        return sunxi_h264_fail(d, SUNXI_H264_ERR_UNSUPPORTED, "data partitioning");
    } else if (type == 6 || type == 9 || type == 10 || type == 11) {
        return sunxi_h264_finish_picture(d);        /* SEI, delimiter, end of sequence or stream: the picture is complete */
    }
    return SUNXI_H264_OK;               /* filler, extensions, prefixes, reserved: ignored */
}

/* ---- input ---------------------------------------------------------------------- */

static uint64_t TagAt(const DEC *d, size_t pos)
{
    uint64_t tag = 0;
    for (size_t i = 0; i < d->markCount && d->marks[i].pos <= pos; ++i) tag = d->marks[i].tag;
    return tag;
}

static void DropInput(DEC *d)
{
    d->inLen = 0;
    d->nalStart = NO_NAL;
    d->scan = 0;
    d->markCount = 0;
    d->auEndCount = 0;
}

/* Moves what is still needed to the front of the buffer. */
static void Compact(DEC *d)
{
    size_t keep = d->nalStart != NO_NAL ? d->nalStart : (d->scan < d->inLen ? d->scan : d->inLen);
    if (keep == 0) return;
    memmove(d->in, d->in + keep, d->inLen - keep);
    d->inLen -= keep;
    if (d->nalStart != NO_NAL) d->nalStart -= keep;
    d->scan = d->scan > keep ? d->scan - keep : 0;
    /* the last chunk that starts at or before the cut stays, at 0 */
    size_t first = 0;
    for (size_t i = 0; i < d->markCount; ++i) if (d->marks[i].pos <= keep) first = i;
    size_t o = 0;
    for (size_t i = first; i < d->markCount; ++i, ++o) {
        d->marks[o].tag = d->marks[i].tag;
        d->marks[o].pos = d->marks[i].pos > keep ? d->marks[i].pos - keep : 0;
    }
    d->markCount = o;
    o = 0;
    for (size_t i = 0; i < d->auEndCount; ++i) {
        if (d->auEnds[i] >= keep) d->auEnds[o++] = d->auEnds[i] - keep;
    }
    d->auEndCount = o;
}

static int Grow(void **p, size_t *cap, size_t need, size_t unit)
{
    if (need <= *cap) return 0;
    size_t n = *cap ? *cap : 16;
    while (n < need) n *= 2;
    void *q = realloc(*p, n * unit);
    if (!q) return -1;
    *p = q;
    *cap = n;
    return 0;
}

static int Append(DEC *d, const uint8_t *data, size_t bytes, int mark, uint64_t tag)
{
    if (bytes == 0) return SUNXI_H264_OK;
    if (Grow((void **)&d->in, &d->inCap, d->inLen + bytes, 1) != 0) return sunxi_h264_fail(d, SUNXI_H264_ERR_NO_MEMORY, "out of memory");
    if (mark) {
        if (Grow((void **)&d->marks, &d->markCap, d->markCount + 1, sizeof(TAGMARK)) != 0) {
            return sunxi_h264_fail(d, SUNXI_H264_ERR_NO_MEMORY, "out of memory");
        }
        d->marks[d->markCount].pos = d->inLen;
        d->marks[d->markCount].tag = tag;
        d->markCount++;
    }
    memcpy(d->in + d->inLen, data, bytes);
    d->inLen += bytes;
    return SUNXI_H264_OK;
}

/* A start code after what is buffered, so that the last NAL unit counts as complete. */
static int AppendBoundary(DEC *d, int auEnd)
{
    static const uint8_t kStart[3] = { 0, 0, 1 };
    int rc = Append(d, kStart, sizeof(kStart), 0, 0);
    if (rc != SUNXI_H264_OK) return rc;
    if (auEnd) {
        if (Grow((void **)&d->auEnds, &d->auEndCap, d->auEndCount + 1, sizeof(size_t)) != 0) {
            return sunxi_h264_fail(d, SUNXI_H264_ERR_NO_MEMORY, "out of memory");
        }
        d->auEnds[d->auEndCount++] = d->inLen;
    }
    return SUNXI_H264_OK;
}

/* end_of_au positions that every complete NAL unit before them has passed */
static int ReachAuEnds(DEC *d)
{
    while (d->auEndCount > 0 && d->nalStart != NO_NAL && d->auEnds[0] <= d->nalStart) {
        memmove(d->auEnds, d->auEnds + 1, (d->auEndCount - 1) * sizeof(size_t));
        d->auEndCount--;
        const int rc = sunxi_h264_finish_picture(d);
        if (rc != SUNXI_H264_OK) return rc;
    }
    return SUNXI_H264_OK;
}

static size_t FindStartCode(const uint8_t *p, size_t from, size_t len)
{
    for (size_t i = from; i + 3 <= len; ++i) {
        if (p[i + 2] > 1) {
            i += 2;                     /* no start code can end at i + 2 */
            continue;
        }
        if (p[i] == 0 && p[i + 1] == 0 && p[i + 2] == 1) return i;
    }
    return NO_NAL;
}

static int Process(DEC *d)
{
    if (d->stopped) {
        DropInput(d);
        return SUNXI_H264_STOPPED;
    }
    Compact(d);
    for (;;) {
        int rc = ReachAuEnds(d);
        if (rc != SUNXI_H264_OK) break;
        if (d->nalStart == NO_NAL) {
            const size_t sc = FindStartCode(d->in, d->scan, d->inLen);
            if (sc == NO_NAL) {
                d->scan = d->inLen >= 2 ? d->inLen - 2 : 0;
                Compact(d);
                return SUNXI_H264_OK;
            }
            d->nalStart = d->scan = sc + 3;
            continue;
        }
        const size_t from = d->scan > d->nalStart ? d->scan : d->nalStart;
        const size_t sc = FindStartCode(d->in, from, d->inLen);
        if (sc == NO_NAL) {
            d->scan = d->inLen >= 2 && d->inLen - 2 > d->nalStart ? d->inLen - 2 : d->nalStart;
            if (d->inLen - d->nalStart > NAL_MAX_BYTES) {
                d->nalStart = NO_NAL;
                d->scan = d->inLen;
                Compact(d);
                return sunxi_h264_fail(d, SUNXI_H264_ERR_CORRUPT, "NAL unit too large");
            }
            Compact(d);
            return SUNXI_H264_OK;
        }
        size_t len = sc - d->nalStart;
        while (len > 0 && d->in[d->nalStart + len - 1] == 0) len--;    /* zeros in front of the next start code */
        rc = ProcessNal(d, d->in + d->nalStart, len, TagAt(d, d->nalStart));
        if (rc == SUNXI_H264_BLOCKED || rc == SUNXI_H264_FORMAT_CHANGE) {
            d->scan = d->nalStart;      /* the NAL unit comes again */
            return rc;
        }
        if (rc == SUNXI_H264_STOPPED) break;
        d->nalStart = d->scan = sc + 3;
        if (rc != SUNXI_H264_OK) return rc;
    }
    /* stopped */
    DropInput(d);
    return SUNXI_H264_STOPPED;
}

/* ---- interface -------------------------------------------------------------------- */

void sunxi_h264_dec_default_params(sunxi_h264_dec_params *params)
{
    if (!params) return;
    memset(params, 0, sizeof(*params));
    params->extra_slots = 1;
    params->max_slots = SUNXI_VE_H264_MAX_FRAMES;
}

int sunxi_h264_dec_create(const sunxi_h264_dec_params *params, sunxi_h264_dec **out)
{
    if (!out) return SUNXI_H264_ERR_INVALID_ARG;
    *out = NULL;
    sunxi_h264_dec_params prm;
    if (params) prm = *params;
    else sunxi_h264_dec_default_params(&prm);
    if (prm.max_slots == 0 || prm.max_slots > SUNXI_VE_H264_MAX_FRAMES) prm.max_slots = SUNXI_VE_H264_MAX_FRAMES;
    if (prm.extra_slots > prm.max_slots - 2u) return SUNXI_H264_ERR_INVALID_ARG;   /* one reference and the current picture at least */
    DEC *d = (DEC *)calloc(1, sizeof(DEC));
    if (!d) return SUNXI_H264_ERR_NO_MEMORY;
    d->prm = prm;
    d->epoch = -1;
    d->nalStart = NO_NAL;
    d->errText = "";
    *out = d;
    return SUNXI_H264_OK;
}

void sunxi_h264_dec_destroy(sunxi_h264_dec *dec)
{
    if (!dec) return;
    free(dec->in);
    free(dec->marks);
    free(dec->auEnds);
    free(dec);
}

int sunxi_h264_dec_feed(sunxi_h264_dec *dec, const void *data, size_t bytes, uint64_t tag)
{
    if (!dec || (!data && bytes)) return SUNXI_H264_ERR_INVALID_ARG;
    if (dec->stopped) return SUNXI_H264_STOPPED;
    const int rc = Append(dec, (const uint8_t *)data, bytes, 1, tag);
    if (rc != SUNXI_H264_OK) return rc;
    return Process(dec);
}

int sunxi_h264_dec_feed_nal(sunxi_h264_dec *dec, const void *nal, size_t bytes, uint64_t tag)
{
    static const uint8_t kStart[3] = { 0, 0, 1 };
    if (!dec || (!nal && bytes)) return SUNXI_H264_ERR_INVALID_ARG;
    if (dec->stopped) return SUNXI_H264_STOPPED;
    int rc = Append(dec, kStart, sizeof(kStart), 0, 0);     /* ends whatever feed left open */
    if (rc == SUNXI_H264_OK) rc = Append(dec, (const uint8_t *)nal, bytes, 1, tag);
    if (rc == SUNXI_H264_OK) rc = AppendBoundary(dec, 0);
    if (rc != SUNXI_H264_OK) return rc;
    return Process(dec);
}

int sunxi_h264_dec_end_of_au(sunxi_h264_dec *dec)
{
    if (!dec) return SUNXI_H264_ERR_INVALID_ARG;
    if (dec->stopped) return SUNXI_H264_STOPPED;
    const int rc = AppendBoundary(dec, 1);
    if (rc != SUNXI_H264_OK) return rc;
    return Process(dec);
}

int sunxi_h264_dec_drain(sunxi_h264_dec *dec)
{
    if (!dec) return SUNXI_H264_ERR_INVALID_ARG;
    if (!dec->stopped) {
        int rc = AppendBoundary(dec, 0);
        if (rc != SUNXI_H264_OK) return rc;
        rc = Process(dec);
        if (rc != SUNXI_H264_OK && rc != SUNXI_H264_STOPPED) return rc;
        DropInput(dec);
        (void)sunxi_h264_finish_picture(dec);       /* a request to stop changes nothing here */
    }
    sunxi_h264_bump_all(dec);
    return SUNXI_H264_OK;
}

void sunxi_h264_dec_flush(sunxi_h264_dec *dec)
{
    if (!dec) return;
    DropInput(dec);
    dec->open = 0;
    for (int i = 0; i < MAX_SLOTS; ++i) {
        SLOTSTATE *q = &dec->ss[i];
        q->current = q->waiting = q->queued = 0;
        dec->dpb[i].is_ref = 0;
    }
    dec->outHead = dec->outCount = 0;
    dec->droppedPending = 0;
    dec->needIdr = 1;
    dec->stopped = 0;
    dec->havePrevRef = 0;
}

int sunxi_h264_dec_get_output(sunxi_h264_dec *dec, sunxi_h264_output *out)
{
    if (!dec || !out) return SUNXI_H264_ERR_INVALID_ARG;
    if (dec->outCount == 0) return SUNXI_H264_NEED_MORE_DATA;
    const uint32_t slot = dec->outQueue[dec->outHead];
    dec->outHead = (dec->outHead + 1) % MAX_SLOTS;
    dec->outCount--;
    SLOTSTATE *q = &dec->ss[slot];
    q->queued = 0;
    q->held = 1;
    memset(out, 0, sizeof(*out));
    out->slot = slot;
    out->display_index = dec->displayCount++;
    out->decode_index = q->decode_index;
    out->poc = q->poc;
    out->idr = q->idr;
    out->error = q->error;
    out->tag = q->tag;
    out->width = q->width;
    out->height = q->height;
    out->crop_x = q->crop_x;
    out->crop_y = q->crop_y;
    out->coded_width = q->coded_width;
    out->coded_height = q->coded_height;
    return SUNXI_H264_OK;
}

int sunxi_h264_dec_release(sunxi_h264_dec *dec, uint32_t slot)
{
    if (!dec || slot >= MAX_SLOTS || !dec->ss[slot].held) return SUNXI_H264_ERR_INVALID_ARG;
    dec->ss[slot].held = 0;
    return SUNXI_H264_OK;
}

int sunxi_h264_dec_get_format(const sunxi_h264_dec *dec, sunxi_h264_format *format)
{
    if (!dec || !format) return SUNXI_H264_ERR_INVALID_ARG;
    if (!dec->haveFormat) return SUNXI_H264_NEED_MORE_DATA;
    *format = dec->fmt;
    return SUNXI_H264_OK;
}

int sunxi_h264_dec_format_changed(sunxi_h264_dec *dec)
{
    if (!dec || !dec->formatChanged) return 0;
    dec->formatChanged = 0;
    return 1;
}

const char *sunxi_h264_dec_error_text(const sunxi_h264_dec *dec)
{
    return dec && dec->errText ? dec->errText : "";
}

const char *sunxi_h264_status_text(int status)
{
    switch (status) {
    case SUNXI_H264_OK: return "ok";
    case SUNXI_H264_NEED_MORE_DATA: return "need more data";
    case SUNXI_H264_BLOCKED: return "blocked: release picture slots";
    case SUNXI_H264_STOPPED: return "stopped";
    case SUNXI_H264_FORMAT_CHANGE: return "format change: release every picture slot";
    case SUNXI_H264_ERR_UNSUPPORTED: return "unsupported stream feature";
    case SUNXI_H264_ERR_BACKEND: return "back end failure";
    case SUNXI_H264_ERR_NO_MEMORY: return "out of memory";
    case SUNXI_H264_ERR_CORRUPT: return "corrupt data";
    case SUNXI_H264_ERR_INVALID_ARG: return "invalid argument";
    default: return "?";
    }
}

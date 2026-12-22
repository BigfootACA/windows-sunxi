/* SPDX-License-Identifier: GPL-2.0-or-later */
/* H.264 POC, reference lists, reference marking, DPB slot management and format negotiation. */
#include "sunxi_h264_dec_internal.h"

/* ---- order counts, lists, marking --------------------------------------------- */

int sunxi_h264_poc(const FRAME *f)
{
    return f->top_poc < f->bottom_poc ? f->top_poc : f->bottom_poc;
}

static int FrameNumWrap(const FRAME *f, const SLICE *s, const SPS *sps)
{
    return f->frame_num > s->frame_num ? f->frame_num - (1 << sps->log2_max_frame_num) : f->frame_num;
}

/* Order counts of a valid stream fit 32 bits; a broken one must not overflow on the way. */
static int Wrap32(int64_t v)
{
    return (int)(int32_t)(uint32_t)(uint64_t)v;
}

static void ComputePoc(DEC *d, const SLICE *s, const SPS *sps, FRAME *cur)
{
    const int maxFrameNum = 1 << sps->log2_max_frame_num;
    if (s->idr) {
        d->prevPocMsb = d->prevPocLsb = 0;
        d->prevFrameNumOffset = 0;
        d->prevFrameNum = 0;
    }
    d->frameNumOffset = s->idr ? 0 : Wrap32((int64_t)d->prevFrameNumOffset + (d->prevFrameNum > s->frame_num ? maxFrameNum : 0));

    if (sps->poc_type == 0) {
        const int64_t maxLsb = (int64_t)1 << sps->log2_max_poc_lsb;
        const int64_t lsb = s->poc_lsb, prevLsb = d->prevPocLsb;
        if (lsb < prevLsb && prevLsb - lsb >= maxLsb / 2) d->pocMsb = Wrap32(d->prevPocMsb + maxLsb);
        else if (lsb > prevLsb && lsb - prevLsb > maxLsb / 2) d->pocMsb = Wrap32(d->prevPocMsb - maxLsb);
        else d->pocMsb = d->prevPocMsb;
        cur->top_poc = Wrap32((int64_t)d->pocMsb + s->poc_lsb);
        cur->bottom_poc = Wrap32((int64_t)cur->top_poc + s->delta_poc_bottom);
    } else if (sps->poc_type == 1) {
        int64_t absFrameNum = sps->poc_cycle_len != 0 ? (int64_t)d->frameNumOffset + s->frame_num : 0;
        if (s->nal_ref_idc == 0 && absFrameNum > 0) absFrameNum--;
        int64_t expected = 0;
        if (absFrameNum > 0) {
            int64_t perCycle = 0;
            for (int i = 0; i < sps->poc_cycle_len; ++i) perCycle += sps->offset_ref_frame[i];
            expected = ((absFrameNum - 1) / sps->poc_cycle_len) * perCycle;
            for (int i = 0; i <= (absFrameNum - 1) % sps->poc_cycle_len; ++i) expected += sps->offset_ref_frame[i];
        }
        if (s->nal_ref_idc == 0) expected += sps->offset_non_ref;
        cur->top_poc = Wrap32(expected + s->delta_poc[0]);
        cur->bottom_poc = Wrap32((int64_t)cur->top_poc + sps->offset_top_bottom + s->delta_poc[1]);
    } else {
        const int t = s->idr ? 0 : Wrap32(2 * ((int64_t)d->frameNumOffset + s->frame_num) - (s->nal_ref_idc == 0 ? 1 : 0));
        cur->top_poc = cur->bottom_poc = t;
    }
}

/* Slot order by a key, ascending. */
static void SortSlots(int *slots, const int *keys, int n, int descending)
{
    for (int i = 1; i < n; ++i) {
        const int s = slots[i];
        int j = i;
        while (j > 0 && (descending ? keys[slots[j - 1]] < keys[s] : keys[slots[j - 1]] > keys[s])) {
            slots[j] = slots[j - 1];
            j--;
        }
        slots[j] = s;
    }
}

/* Reference lists of a slice of a frame, as slots. 0 on success, else why is set. */
int sunxi_h264_build_ref_lists(DEC *d, const SLICE *s, const SPS *sps, int lists[2][33], int cur, const char **why)
{
    int wrap[MAX_SLOTS], poc[MAX_SLOTS], lidx[MAX_SLOTS];
    int sh[MAX_SLOTS], lg[MAX_SLOTS], nSh = 0, nLg = 0;
    const int curPoc = sunxi_h264_poc(&d->dpb[cur]);
    for (int i = 0; i < d->slots; ++i) {
        const FRAME *f = &d->dpb[i];
        wrap[i] = FrameNumWrap(f, s, sps);
        poc[i] = sunxi_h264_poc(f);
        lidx[i] = f->long_idx;
        if (i == cur || !f->is_ref) continue;
        if (f->is_long) lg[nLg++] = i;
        else sh[nSh++] = i;
    }
    SortSlots(lg, lidx, nLg, 0);

    int init[2][MAX_SLOTS * 2], len[2] = { 0, 0 };
    if (s->slice_type == SliceP) {
        SortSlots(sh, wrap, nSh, 1);
        for (int i = 0; i < nSh; ++i) init[0][len[0]++] = sh[i];
        for (int i = 0; i < nLg; ++i) init[0][len[0]++] = lg[i];
    } else {
        int before[MAX_SLOTS], after[MAX_SLOTS], nB = 0, nA = 0;
        for (int i = 0; i < nSh; ++i) {
            if (poc[sh[i]] < curPoc) before[nB++] = sh[i];
            else after[nA++] = sh[i];
        }
        SortSlots(before, poc, nB, 1);
        SortSlots(after, poc, nA, 0);
        for (int i = 0; i < nB; ++i) init[0][len[0]++] = before[i];
        for (int i = 0; i < nA; ++i) init[0][len[0]++] = after[i];
        for (int i = 0; i < nA; ++i) init[1][len[1]++] = after[i];
        for (int i = 0; i < nB; ++i) init[1][len[1]++] = before[i];
        for (int i = 0; i < nLg; ++i) {
            init[0][len[0]++] = lg[i];
            init[1][len[1]++] = lg[i];
        }
        if (len[1] > 1 && memcmp(init[0], init[1], (size_t)len[1] * sizeof(int)) == 0) {
            const int t = init[1][0];
            init[1][0] = init[1][1];
            init[1][1] = t;
        }
    }

    const int maxPicNum = 1 << sps->log2_max_frame_num;
    for (int l = 0; l < (s->slice_type == SliceB ? 2 : 1); ++l) {
        const int num = s->num_ref[l];
        if (len[l] == 0) {
            *why = l == 0 ? "no reference frame for list 0" : "no reference frame for list 1";
            return -1;
        }
        /* A list shorter than the slice says: not valid, but harmless if the entries are not used. */
        for (int i = 0; i < num; ++i) lists[l][i] = init[l][i < len[l] ? i : 0];

        int pred = s->frame_num, refIdx = 0;
        for (int k = 0; k < s->rplm_count[l] && refIdx < num; ++k) {
            const uint32_t idc = s->rplm[l][k].idc, val = s->rplm[l][k].val;
            int pic = -1;
            if (idc < 2) {
                const int diff = (int)val + 1;
                if (idc == 0) pred = pred - diff < 0 ? pred - diff + maxPicNum : pred - diff;
                else pred = pred + diff >= maxPicNum ? pred + diff - maxPicNum : pred + diff;
                const int picNum = pred > s->frame_num ? pred - maxPicNum : pred;
                for (int i = 0; i < nSh; ++i) if (wrap[sh[i]] == picNum) pic = sh[i];
            } else {
                for (int i = 0; i < nLg; ++i) if (lidx[lg[i]] == (int)val) pic = lg[i];
            }
            if (pic < 0) {
                *why = l == 0 ? "list 0 reordering names a picture that is not a reference"
                              : "list 1 reordering names a picture that is not a reference";
                return -1;
            }
            for (int c = num; c > refIdx; --c) lists[l][c] = lists[l][c - 1];
            lists[l][refIdx++] = pic;
            int nn = refIdx;
            for (int c = refIdx; c <= num; ++c) if (lists[l][c] != pic) lists[l][nn++] = lists[l][c];
        }
    }
    return 0;
}

/* Reference marking after the picture is decoded. Returns 1 if "forget everything" was among it. */
static int MarkPicture(DEC *d, const SLICE *s, const SPS *sps, int cur)
{
    FRAME *c = &d->dpb[cur];
    int mmco5 = 0, curLong = 0;
    if (s->nal_ref_idc == 0) {
        c->is_ref = 0;
        return 0;
    }
    if (s->idr) {
        for (int i = 0; i < d->slots; ++i) if (i != cur) d->dpb[i].is_ref = 0;
        if (s->long_term_reference) {
            curLong = 1;
            c->long_idx = 0;
        }
    } else if (s->adaptive_marking) {
        for (int k = 0; k < s->mmco_count; ++k) {
            const int op = s->mmco[k].op;
            const int a = (int)s->mmco[k].a, b = (int)s->mmco[k].b;
            const int picNumX = s->frame_num - (a + 1);
            for (int i = 0; i < d->slots; ++i) {
                FRAME *f = &d->dpb[i];
                if (i == cur || !f->is_ref) continue;
                switch (op) {
                case 1: if (!f->is_long && FrameNumWrap(f, s, sps) == picNumX) f->is_ref = 0; break;
                case 2: if (f->is_long && f->long_idx == a) f->is_ref = 0; break;
                case 3:
                    if (f->is_long && f->long_idx == b) f->is_ref = 0;      /* the index changes hands */
                    break;
                case 4: if (f->is_long && f->long_idx >= a) f->is_ref = 0; break;
                case 5: f->is_ref = 0; break;
                case 6: if (f->is_long && f->long_idx == a) f->is_ref = 0; break;
                default: break;
                }
            }
            if (op == 3) {
                for (int i = 0; i < d->slots; ++i) {
                    FRAME *f = &d->dpb[i];
                    if (i != cur && f->is_ref && !f->is_long && FrameNumWrap(f, s, sps) == picNumX) {
                        f->is_long = 1;
                        f->long_idx = b;
                    }
                }
            } else if (op == 5) {
                mmco5 = 1;
            } else if (op == 6) {
                curLong = 1;
                c->long_idx = a;
            }
        }
    }

    /* The sliding window, and the same as a safety net behind explicit marking that left too many. */
    if (!s->idr && !curLong) {
        const int limit = sps->max_num_ref_frames > 1 ? sps->max_num_ref_frames : 1;
        for (;;) {
            int n = 0, oldest = -1;
            for (int i = 0; i < d->slots; ++i) {
                const FRAME *f = &d->dpb[i];
                if (i == cur || !f->is_ref) continue;
                n++;
                if (!f->is_long && (oldest < 0 || FrameNumWrap(f, s, sps) < FrameNumWrap(&d->dpb[oldest], s, sps))) oldest = i;
            }
            if (n < limit || oldest < 0) break;
            d->dpb[oldest].is_ref = 0;
        }
    }

    c->is_ref = 1;
    c->is_long = curLong;
    c->frame_num = mmco5 ? 0 : s->frame_num;
    if (mmco5) {
        const int t = sunxi_h264_poc(c);
        c->top_poc = Wrap32((int64_t)c->top_poc - t);
        c->bottom_poc = Wrap32((int64_t)c->bottom_poc - t);
    }
    return mmco5;
}

/* ---- slots and output (C.4.5.3) ------------------------------------------------ */

static int SlotFree(const DEC *d, int i)
{
    const SLOTSTATE *q = &d->ss[i];
    return !d->dpb[i].is_ref && !q->current && !q->waiting && !q->queued && !q->held;
}

/* Frames in the DPB: references and pictures waiting for output (not the one being decoded). */
static int DpbFullness(const DEC *d, int *waiting)
{
    int n = 0, w = 0;
    for (int i = 0; i < d->slots; ++i) {
        const SLOTSTATE *q = &d->ss[i];
        if (q->current) continue;
        if (q->waiting) w++;
        if (q->waiting || d->dpb[i].is_ref) n++;
    }
    if (waiting) *waiting = w;
    return n;
}

/* Outputs the waiting picture of the lowest order count. 0 if none waits. */
static int BumpOne(DEC *d)
{
    int best = -1;
    for (int i = 0; i < d->slots; ++i) {
        const SLOTSTATE *q = &d->ss[i];
        if (!q->waiting || q->current) continue;
        if (best < 0 || q->poc < d->ss[best].poc ||
            (q->poc == d->ss[best].poc && q->decode_index < d->ss[best].decode_index)) {
            best = i;
        }
    }
    if (best < 0) return 0;
    d->ss[best].waiting = 0;
    d->ss[best].queued = 1;
    d->outQueue[(d->outHead + d->outCount) % MAX_SLOTS] = (uint32_t)best;
    d->outCount++;
    return 1;
}

void sunxi_h264_bump_all(DEC *d)
{
    while (BumpOne(d)) {
    }
}

/* Counted, so that the next picture that starts can tell the caller. */
static void DiscardWaiting(DEC *d)
{
    for (int i = 0; i < MAX_SLOTS; ++i) {
        if (d->ss[i].waiting) d->droppedPending++;
        d->ss[i].waiting = 0;
    }
}

/* ---- configuration ------------------------------------------------------------ */

/* MaxDpbMbs of table A-1 for a level_idc; 0 if the level is not known. */
static uint32_t MaxDpbMbs(int profile, int constraintFlags, int level)
{
    switch (level) {
    case 9: case 10: return 396;
    case 11: return (constraintFlags & 0x10) && (profile == 66 || profile == 77 || profile == 88) ? 396 : 900;
    case 12: case 13: case 20: return 2376;
    case 21: return 4752;
    case 22: case 30: return 8100;
    case 31: return 18000;
    case 32: return 20480;
    case 40: case 41: return 32768;
    case 42: return 34816;
    case 50: return 110400;
    case 51: case 52: return 184320;
    case 60: case 61: case 62: return 696320;
    default: return 0;
    }
}

static void SampleAspect(const VUI *v, uint32_t *num, uint32_t *den)
{
    /* table E-1 */
    static const uint8_t kSar[17][2] = { { 0, 0 }, { 1, 1 }, { 12, 11 }, { 10, 11 }, { 16, 11 }, { 40, 33 },
                                         { 24, 11 }, { 20, 11 }, { 32, 11 }, { 80, 33 }, { 18, 11 }, { 15, 11 },
                                         { 64, 33 }, { 160, 99 }, { 4, 3 }, { 3, 2 }, { 2, 1 } };
    *num = *den = 0;
    if (!v->present) return;
    if (v->aspect_idc == 255) {
        if (v->sar_w && v->sar_h) *num = (uint32_t)v->sar_w, *den = (uint32_t)v->sar_h;
    } else if (v->aspect_idc > 0 && v->aspect_idc < 17) {
        *num = kSar[v->aspect_idc][0];
        *den = kSar[v->aspect_idc][1];
    }
}

/* The format a sequence parameter set gives. 0, or an error with errText set. */
static int MakeFormat(DEC *d, const SPS *sps, sunxi_h264_format *f)
{
    memset(f, 0, sizeof(*f));
    const int cropUnitY = 2 * (2 - sps->frame_mbs_only);
    const int w = sps->width_mbs * 16, h = sps->height_map_units * 16 * (sps->frame_mbs_only ? 1 : 2);
    const int cropX = 2 * sps->crop_l, cropY = cropUnitY * sps->crop_t;
    const int cropW = w - 2 * (sps->crop_l + sps->crop_r);
    const int cropH = h - cropUnitY * (sps->crop_t + sps->crop_b);
    if (cropW <= 0 || cropH <= 0) return sunxi_h264_fail(d, SUNXI_H264_ERR_CORRUPT, "cropping leaves no picture");
    if (h > 4096) return sunxi_h264_fail(d, SUNXI_H264_ERR_UNSUPPORTED, "picture higher than 4096 lines");
    f->width = (uint32_t)cropW;
    f->height = (uint32_t)cropH;
    f->crop_x = (uint32_t)cropX;
    f->crop_y = (uint32_t)cropY;
    f->coded_width = (uint32_t)w;
    f->coded_height = (uint32_t)h;
    f->width_mbs = (uint32_t)sps->width_mbs;
    f->height_map_units = (uint32_t)sps->height_map_units;
    f->frame_mbs_only = (uint32_t)sps->frame_mbs_only;
    f->mbaff = (uint32_t)sps->mbaff;
    f->direct_8x8_inference = (uint32_t)sps->direct_8x8;
    f->frame_bytes = (uint32_t)w * (uint32_t)h * 3u / 2u;
    f->max_num_ref_frames = (uint32_t)sps->max_num_ref_frames;
    f->profile_idc = (uint32_t)sps->profile;
    f->constraint_flags = (uint32_t)sps->constraint_flags;
    f->level_idc = (uint32_t)sps->level;

    const VUI *v = &sps->vui;
    if (v->present && v->timing && v->num_units_in_tick && v->time_scale) {
        if ((v->time_scale & 1u) == 0) {
            f->fps_num = v->time_scale / 2u;
            f->fps_den = v->num_units_in_tick;
        } else if (v->num_units_in_tick <= 0x7FFFFFFFu) {
            f->fps_num = v->time_scale;
            f->fps_den = v->num_units_in_tick * 2u;
        }
        f->fixed_frame_rate = (uint32_t)v->fixed_rate;
    }
    SampleAspect(v, &f->sar_num, &f->sar_den);
    f->video_full_range = v->present ? (uint32_t)v->full_range : 0u;
    f->colour_primaries = v->present ? (uint32_t)v->colour_primaries : 2u;
    f->transfer_characteristics = v->present ? (uint32_t)v->transfer : 2u;
    f->matrix_coefficients = v->present ? (uint32_t)v->matrix : 2u;

    /* DPB size (A.3.1 h, E.2.1) and the slots it takes */
    const uint32_t frameMbs = (uint32_t)sps->width_mbs * (uint32_t)sps->height_map_units * (sps->frame_mbs_only ? 1u : 2u);
    const uint32_t maxDpbMbs = MaxDpbMbs(sps->profile, sps->constraint_flags, sps->level);
    uint32_t levelFrames = maxDpbMbs ? maxDpbMbs / frameMbs : 16u;
    if (levelFrames > 16u) levelFrames = 16u;
    const int restricted = v->present && v->restriction;
    uint32_t dpb = restricted ? (uint32_t)v->max_dec_frame_buffering : levelFrames;
    if (dpb < (uint32_t)sps->max_num_ref_frames) dpb = (uint32_t)sps->max_num_ref_frames;
    if (dpb < 1u) dpb = 1u;
    uint32_t reorder = dpb;
    if (restricted) {
        reorder = (uint32_t)v->max_num_reorder;
    } else if ((sps->constraint_flags & 0x10) &&
               (sps->profile == 44 || sps->profile == 86 || sps->profile == 100 || sps->profile == 110 ||
                sps->profile == 122 || sps->profile == 244)) {
        reorder = 0;                    /* intra profiles (E.2.1) */
    }
    const uint32_t extra = d->prm.extra_slots, maxSlots = d->prm.max_slots;
    if (dpb + 1u + extra > maxSlots) {
        const uint32_t refs = sps->max_num_ref_frames > 0 ? (uint32_t)sps->max_num_ref_frames : 1u;
        if (restricted || refs + 1u + extra > maxSlots) {
            return sunxi_h264_fail(d, SUNXI_H264_ERR_UNSUPPORTED, "the stream needs more picture slots than the engine has");
        }
        dpb = maxSlots - 1u - extra;    /* no limit signalled: the level's worst case does not fit */
        f->dpb_capped = 1;
    }
    if (reorder > dpb) reorder = dpb;
    f->dpb_frames = dpb;
    f->num_reorder_frames = reorder;
    f->extra_slots = extra;
    f->slots = dpb + 1u + extra;
    return 0;
}

static int NeedsConfigure(const sunxi_h264_format *a, const sunxi_h264_format *b)
{
    return a->width_mbs != b->width_mbs || a->height_map_units != b->height_map_units ||
           a->frame_mbs_only != b->frame_mbs_only || a->direct_8x8_inference != b->direct_8x8_inference ||
           a->slots != b->slots;
}

/* ---- pictures -------------------------------------------------------------------- */

int sunxi_h264_finish_picture(DEC *d)
{
    if (!d->open) return SUNXI_H264_OK;
    d->open = 0;
    const SLICE *s = &d->first;
    const SPS *sps = &d->sps[d->pps[s->pps_id].sps_id];
    FRAME *cur = &d->dpb[d->slot];
    SLOTSTATE *q = &d->ss[d->slot];
    const int index = d->pictures++;

    sunxi_h264_picture_info info;
    memset(&info, 0, sizeof(info));
    info.decode_index = (uint32_t)index;
    info.slot = (uint32_t)d->slot;
    info.slice_type = (uint32_t)s->slice_type;
    info.idr = (uint32_t)s->idr;
    info.nal_ref_idc = (uint32_t)s->nal_ref_idc;
    info.frame_num = (uint32_t)s->frame_num;
    info.top_poc = cur->top_poc;
    info.bottom_poc = cur->bottom_poc;
    info.slices = (uint32_t)d->slices;
    info.failed_slices = (uint32_t)d->badSlices;

    const int mmco5 = MarkPicture(d, s, sps, d->slot);
    if (mmco5) d->epoch++;
    if (s->nal_ref_idc != 0) {
        d->prevPocMsb = mmco5 ? 0 : d->pocMsb;
        d->prevPocLsb = mmco5 ? cur->top_poc : s->poc_lsb;
        d->prevRefFrameNum = mmco5 ? 0 : s->frame_num;
        d->havePrevRef = 1;
    }
    d->prevFrameNum = mmco5 ? 0 : s->frame_num;
    d->prevFrameNumOffset = mmco5 ? 0 : d->frameNumOffset;

    /* store it (C.4.5.1, C.4.5.2) and output what has to go */
    if (d->badSlices) q->error = 1;
    q->current = 0;
    q->waiting = 1;
    q->poc = sunxi_h264_poc(cur);
    for (;;) {
        int waiting = 0;
        const int full = DpbFullness(d, &waiting);
        if (full <= d->dpbFrames && waiting <= d->reorderFrames) break;
        if (!BumpOne(d)) break;
    }

    info.poc = q->poc;
    info.mmco5 = (uint32_t)mmco5;
    info.error = q->error;
    info.dropped_outputs = q->dropped;
    info.tag = q->tag;
    if (d->prm.callbacks.picture_done && d->prm.callbacks.picture_done(d->prm.callback_ctx, &info) != 0) {
        d->stopped = 1;
        return SUNXI_H264_STOPPED;
    }
    return SUNXI_H264_OK;
}

int sunxi_h264_start_picture(DEC *d, const SLICE *s, uint64_t tag)
{
    const int spsId = d->pps[s->pps_id].sps_id;
    const SPS *sps = &d->sps[spsId];
    int mmco5 = 0;
    for (int k = 0; k < s->mmco_count; ++k) if (s->mmco[k].op == 5) mmco5 = 1;

    /* activation of the sequence parameter set */
    sunxi_h264_format f;
    int rc = MakeFormat(d, sps, &f);
    if (rc != 0) {
        d->needIdr = 1;
        return rc;
    }
    const int reconfigure = !d->configured || NeedsConfigure(&d->fmt, &f);
    if (d->configured && !s->idr && (reconfigure || spsId != d->activeSps)) {
        d->needIdr = 1;
        return sunxi_h264_fail(d, SUNXI_H264_ERR_CORRUPT, "sequence parameter set changes without an IDR picture");
    }

    /* C.4.4: an IDR picture or "forget everything" outputs all earlier pictures first */
    if (s->idr) {
        for (int i = 0; i < MAX_SLOTS; ++i) d->dpb[i].is_ref = 0;
        if (s->no_output_of_prior_pics) DiscardWaiting(d);
        else sunxi_h264_bump_all(d);
    } else if (mmco5) {
        sunxi_h264_bump_all(d);
    } else if (d->havePrevRef) {
        /* gaps in frame_num (7.4.3, 8.2.5.2) */
        const int maxFrameNum = 1 << sps->log2_max_frame_num;
        if (s->frame_num != d->prevRefFrameNum && s->frame_num != (d->prevRefFrameNum + 1) % maxFrameNum) {
            d->needIdr = 1;
            return sunxi_h264_fail(d, SUNXI_H264_ERR_UNSUPPORTED, "gaps in frame_num");
        }
    }

    if (reconfigure) {
        for (int i = 0; i < MAX_SLOTS; ++i) {
            if (!SlotFree(d, i)) return SUNXI_H264_FORMAT_CHANGE;   /* every slot back first */
        }
        d->configured = 0;
        if (d->prm.callbacks.configure && d->prm.callbacks.configure(d->prm.callback_ctx, &f) != 0) {
            d->needIdr = 1;
            return sunxi_h264_fail(d, SUNXI_H264_ERR_BACKEND, "the back end could not be configured");
        }
        d->configured = 1;
        d->slots = (int)f.slots;
        memset(d->dpb, 0, sizeof(d->dpb));
    }
    if (!d->haveFormat || memcmp(&d->fmt, &f, sizeof(f)) != 0) d->formatChanged = 1;
    d->fmt = f;
    d->haveFormat = 1;
    d->activeSps = spsId;
    d->dpbFrames = (int)f.dpb_frames;
    d->reorderFrames = (int)f.num_reorder_frames;

    int slot = -1;
    for (int i = 0; i < d->slots && slot < 0; ++i) if (SlotFree(d, i)) slot = i;
    if (slot < 0) {
        int held = 0;
        for (int i = 0; i < d->slots; ++i) held += d->ss[i].queued || d->ss[i].held;
        if (held || BumpOne(d)) return SUNXI_H264_BLOCKED;
        /* only references: the marking went wrong (a broken stream) */
        for (int i = 0; i < MAX_SLOTS; ++i) d->dpb[i].is_ref = 0;
        d->needIdr = 1;
        return sunxi_h264_fail(d, SUNXI_H264_ERR_CORRUPT, "no free picture slot");
    }

    if (s->idr) d->epoch++;
    memset(&d->dpb[slot], 0, sizeof(FRAME));
    ComputePoc(d, s, sps, &d->dpb[slot]);
    d->slot = slot;
    d->first = *s;
    d->open = 1;
    d->slices = d->badSlices = 0;
    SLOTSTATE *q = &d->ss[slot];
    memset(q, 0, sizeof(*q));
    q->current = 1;
    q->decode_index = (uint32_t)d->pictures;
    q->idr = (uint32_t)s->idr;
    q->tag = tag;
    q->error = s->first_mb != 0;        /* the start of the picture is missing */
    q->dropped = d->droppedPending;
    d->droppedPending = 0;
    q->width = d->fmt.width;
    q->height = d->fmt.height;
    q->crop_x = d->fmt.crop_x;
    q->crop_y = d->fmt.crop_y;
    q->coded_width = d->fmt.coded_width;
    q->coded_height = d->fmt.coded_height;
    if (s->idr) {
        d->prevRefFrameNum = s->frame_num;
        d->havePrevRef = 1;
    }
    return SUNXI_H264_OK;
}

int sunxi_h264_is_new_picture(const DEC *d, const SLICE *s)
{
    const SLICE *p = &d->first;
    if (!d->open || s->first_mb == 0) return 1;
    return s->frame_num != p->frame_num || s->pps_id != p->pps_id || s->field_pic != p->field_pic ||
           s->bottom_field != p->bottom_field || (s->nal_ref_idc == 0) != (p->nal_ref_idc == 0) ||
           s->idr != p->idr || (s->idr && s->idr_pic_id != p->idr_pic_id) || s->poc_lsb != p->poc_lsb ||
           s->delta_poc_bottom != p->delta_poc_bottom || s->delta_poc[0] != p->delta_poc[0] ||
           s->delta_poc[1] != p->delta_poc[1];
}
